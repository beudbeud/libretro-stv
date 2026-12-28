/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* stvio.cpp - ST-V I/O Emulation
**  Copyright (C) 2022 Mednafen Team
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

#include "ss.h"
#include <mednafen/mednafen.h>
#include <mednafen/hash/crc.h>
#include <mednafen/hash/sha256.h>
#include "ak93c45.h"

#include "stvio.h"
#include "smpc.h"
#include "sound.h"

#include "input/gun.h"

#include "cart.h"
#include "cart/stv.h"

namespace MDFN_IEN_SS
{

static unsigned ControlScheme;
static bool     HasRax = false;
static bool     HasPrinter = false;

static uint8* DPtr[13];

static uint8 DataDir;
static uint8 DataOut[0x8];
static uint8 DataIn[0x8];

static uint32 CoinPending;
static int32 CoinActiveCounter;

static uint8 HammerX, HammerY;

/* Trackball (PORT-G counter mode). TrackCounter[] are free-running 16-bit
 * accumulators fed by STVIO_SetTrackball(); the game writes IOGA offset 0x06
 * with bit7=0 to latch a baseline into TrackBaseline[], then reads the per-axis
 * delta one byte at a time (selector auto-increments). Mirrors MAME's stv ioga. */
static uint8  IogaMode;        /* IOGA MODE register (offset 0x0e); bit7 = PORT-G counter mode */
static uint8  IogaPortG;       /* PORT-G select/latch (offset 0x06): bit0=byte, bits1-2=axis */
static uint16 TrackCounter[4];
static uint16 TrackBaseline[4];

/* Medal hopper (Hashire Patrol Car family). The game drives the hopper motor
 * via IOGA offset 0x03 bit7 (MAME hop_ioga_w) and counts medal-out pulses on
 * PORTA bit1 (active-high, MAME reads hopper->line_r). While the motor runs we
 * emulate the dispenser by toggling HopperLine every 100 ms — matching MAME's
 * HOPPER(..., attotime::from_msec(100)) — so the payout completes instead of
 * timing out ("error 3"). HopperCounter accumulates microseconds.
 *
 * The game PWM-strobes the motor bit (rapid 0x80/0x00 on PORT-D, which also
 * carries the coin-counter outputs), so a single-shot read of bit7 in the
 * per-poll UpdateInput would usually catch it low and never accumulate. We keep
 * the motor "energized" for STV_HOPPER_HOLD_US past each strobe (time-based, so
 * it's robust to the SMPC poll cadence) which bridges the strobe gaps. */
static bool   HopperMotor;        /* last bit7 written to PORT-D */
static int32  HopperHold;         /* µs the motor stays "energized" after a strobe */
static bool   HopperLine;
static int32  HopperCounter;
#define STV_HOPPER_PERIOD_US 100000  /* 100 ms half-period */
#define STV_HOPPER_HOLD_US    50000  /* keep motor energized 50 ms past each strobe */

/* Mahjong/hanafuda panel: 5 rows of active-low keys per player, on PORT-A (1P)
 * and PORT-B (2P). The game selects rows with 0 bits on PORT-E while that port
 * is an output; with PORT-E as an input the ports read the joystick instead.
 * Same matrix as MAME's stvmp inputs. */
static uint8 MahjongRows[2][5];

static uint8 prev_sctrl;
static uint8 prev_ectrl;
static AK93C45 eep;

static IODevice_Gun gun;

void STVIO_SetInput(unsigned port, const char* type, uint8* ptr)
{
 assert(port < 13);

 if(port < 12)
 {
  if(ControlScheme == STV_CONTROL_HAMMER)
  {
   if(port != 0 || strcmp(type, "gun"))
    ptr = nullptr;
  }
  else if(port < 2 && strcmp(type, "gamepad"))
   ptr = nullptr;
 }

 DPtr[port] = ptr;
}

void STVIO_SetCrosshairsColor(unsigned port, uint32 color)
{
 if(!port)
  gun.SetCrosshairsColor(color);
}

/* Medal cabinets: hopper, door and medal sensors, with or without a trackball. */
bool STVIO_IsMedalCabinet(void)
{
 return ControlScheme == STV_CONTROL_TRACKBALL || ControlScheme == STV_CONTROL_MEDAL;
}

bool STVIO_IsTrackball(void)
{
 return ControlScheme == STV_CONTROL_TRACKBALL;
}

void STVIO_SetTrackball(int dx, int dy)
{
 if(ControlScheme != STV_CONTROL_TRACKBALL)
  return;

 /* Saturate the delta since the game's last latch to a signed byte. Nerae
  * Super Goal latches only every 2 frames and sign-extends the low byte of the
  * counter, so more than 127 counts between two latches flips the direction
  * (a full stick deflection at 400 % sensitivity is 164 counts per frame).
  * ponytail: clamps the free-running counter too, so a game that latched only
  * once at boot would stall at +/-127; none of the four trackball games does. */
 const int axes[2] = { dx, dy };
 for(unsigned i = 0; i < 2; i++)
 {
  int delta = (int16)(uint16)(TrackCounter[i] - TrackBaseline[i]) + axes[i];
  if(delta > 127) delta = 127;
  else if(delta < -127) delta = -127;
  TrackCounter[i] = (uint16)(TrackBaseline[i] + delta);
 }
}

bool STVIO_IsMahjong(void)
{
 return ControlScheme == STV_CONTROL_MAHJONG;
}

void STVIO_SetMahjong(unsigned player, uint32 keys)
{
 static const struct { uint8 row, bit; } matrix[STV_MJ__COUNT] =
 {
  /* A..G */ { 0, 5 }, { 1, 5 }, { 2, 5 }, { 3, 5 }, { 0, 4 }, { 1, 4 }, { 2, 4 },
  /* H..N */ { 3, 4 }, { 0, 7 }, { 1, 7 }, { 2, 7 }, { 3, 7 }, { 0, 6 }, { 1, 6 },
  /* Kan, Pon, Chi, Reach, Ron */ { 0, 0 }, { 3, 6 }, { 2, 6 }, { 1, 0 }, { 2, 0 },
  /* Bet, Flip-flop, Start     */ { 1, 1 }, { 4, 6 }, { 0, 1 },
 };

 assert(player < 2);

 memset(MahjongRows[player], 0xFF, sizeof(MahjongRows[player]));
 for(unsigned i = 0; i < STV_MJ__COUNT; i++)
  if((keys >> i) & 1)
   MahjongRows[player][matrix[i].row] &= ~(1U << matrix[i].bit);
}

void STVIO_TransformInput(void)
{
 /* DPtr[12] must be set via MDFNI_SetInput(12, 0) "builtin" before Emulate() */
 if(MDFN_LIKELY(DPtr[12] != nullptr))
  *DPtr[12] &= ~0x01; // Zero SS reset button bit to SMPC.
}

void STVIO_UpdateInput(int32 elapsed_time)
{
 memset(DataIn, 0xFF, sizeof(DataIn));

 if(0)
 {
  //memset(DataIn, 0x00, sizeof(DataIn));
  //DataIn[0x2] = 0xFF;
 }
 else if(ControlScheme == STV_CONTROL_HAMMER)
 {
  uint8 tmp_data[2 + 2 + 1];
  int16 nom_x, nom_y;
  int x, y;

  memset(tmp_data, 0, sizeof(tmp_data));

  if(DPtr[0])
  {
   memcpy(tmp_data, DPtr[0], 4);
   tmp_data[4] = DPtr[0][4] & 0x1;
  }

  nom_x = (int16)MDFN_de16lsb(tmp_data + 0);
  nom_y = (int16)MDFN_de16lsb(tmp_data + 2);
  x = ((nom_x * 193) + 32768) >> 16;
  y = ((nom_y + 7) * 49 + 128) >> 8; //55;

  //   printf("%d %d\n", nom_x, nom_y);

  if((tmp_data[4] & 0x01) && x >= (0 - 3) && x <= (62 + 3) && y >= (0 - 3) && y <= (46 + 3))
  {
   HammerX = std::min<int32>(62, std::max<int32>(0, x));
   HammerY = std::min<int32>(46, std::max<int32>(0, y));

   // HAMMERTIME:
   DataIn[0x2] &= ~0x10;
  }

  DataIn[0x0] = ((HammerX >> 4) & 0x3) | ((HammerX & 0x1) << 5) | ((HammerX & 0x2) << 3) | ((HammerX & 0x4) << 5) | ((HammerX & 0x8) << 3);
  DataIn[0x1] = ((HammerY >> 4) & 0x3) | ((HammerY & 0x1) << 5) | ((HammerY & 0x2) << 3) | ((HammerY & 0x4) << 5) | ((HammerY & 0x8) << 3);

  //
  //
  //
  gun.UpdateInput(tmp_data, elapsed_time);
 }
 else if(STVIO_IsMedalCabinet())
 {
  /* Medal/hopper cabinet (Hashire Patrol Car family). PORTA/PORTB carry
   * active-high hardware sensors that must read 0 when idle, unlike the
   * active-low 0xFF default — otherwise the boot self-test fails ("error no 4").
   * Idle states mirror MAME's patocar input ports. */
  const uint16 tmp = DPtr[0] ? MDFN_de16lsb(DPtr[0] + 0x0) : 0;

  /* Hopper: while the motor runs, toggle the medal-out sensor every 100 ms so
   * the game counts dispensed medals and the payout completes. Idle (motor off)
   * the line stays low, otherwise the game flags a jam. */
  /* The game PWM-strobes the motor bit (rapid 0x80/0x00), so sampling the
   * instantaneous bit would mostly catch it low and never accumulate. Treat the
   * motor as energized while the last write held it on OR a strobe occurred
   * within the last STV_HOPPER_HOLD_US (time-based, robust to call cadence). */
  if(HopperHold > 0)
   HopperHold -= elapsed_time;
  const bool motor_on = HopperMotor || (HopperHold > 0);
  if(motor_on)
  {
   HopperCounter += elapsed_time;
   while(HopperCounter >= STV_HOPPER_PERIOD_US)
   {
    HopperCounter -= STV_HOPPER_PERIOD_US;
    HopperLine = !HopperLine;
   }
  }
  else
  {
   HopperLine = false;
   HopperCounter = 0;
  }

  DataIn[0x0] = 0xFC | (HopperLine ? 0x02 : 0x00);  // PORTA: bit0 hopper switch, bit1 hopper line (active high)
  DataIn[0x1] = 0xFD;  // PORTB: bit1 door switch — idle low

  // PORTC buttons (active low): Select (bit4 START1) ← Start, Power (bit5 BUTTON1) ← RETRO A.
  if(tmp & 0x0800) DataIn[0x2] &= ~0x10;  // Start  → Select Button
  // Microman Battle Charge has its Power button on PORTA bit5 instead.
  if(tmp & 0x0100) DataIn[(ControlScheme == STV_CONTROL_MEDAL) ? 0x0 : 0x2] &= ~0x20;  // RETRO A → Power Button

  // PORTB (active low): medal slot (bit5), "Button 5" / magnet sensor (bits 2-3).
  if(tmp & 0x0004) DataIn[0x1] &= ~0x20;  // RETRO Y → Insert medal
  if(tmp & 0x0002) DataIn[0x1] &= ~0x0C;  // RETRO X → Button 5 / Magnet Sensor
 }
 else
 {
  for(unsigned i = 0; i < 2; i++)
  {
   uint16 tmp = DPtr[i] ? MDFN_de16lsb(DPtr[i] + 0x0) : 0;
   {
    /* Directions: identical for all layouts */
    DataIn[i] ^= ((tmp & 0xA0) >> 1) | ((tmp & 0x50) << 1);

    if(ControlScheme == STV_CONTROL_RSG)
    {
     DataIn[i] ^= ((tmp >> 10) & 0x01) | ((tmp >> 7) & 0x06);
     if(tmp & 0x1) DataIn[i] &= ~0x3;
     if(tmp & 0x2) DataIn[i] &= ~0x5;
     if(tmp & 0x4) DataIn[i] &= ~0x6;
     if(tmp & 0x8) DataIn[i] &= ~0x7;
    }
    else if(ControlScheme == STV_CONTROL_3B && HasRax)
    {
     /* Batman Forever: PORTA bit0=unused, bit1=Jump, bit2=Punch, bit3=Kick */
     DataIn[i] ^= ((tmp >> 9) & 0x02) |  /* RETRO B → bit1 = Jump  */
                  ((tmp >> 6) & 0x04) |  /* RETRO A → bit2 = Punch */
                  ((tmp & 0x04) << 1);   /* RETRO Y → bit3 = Kick  */
    }
    else
    {
     /* 3B / 6B: SW1←RETRO B, SW2←RETRO A, SW3←RETRO Y */
     DataIn[i] ^= ((tmp >> 10) & 0x01) |  /* RETRO B → bit0 = SW1 */
                  ((tmp >>  7) & 0x02) |  /* RETRO A → bit1 = SW2 */
                  (tmp         & 0x04);   /* RETRO Y → bit2 = SW3 */

     if(ControlScheme == STV_CONTROL_6B)
     {
      /* 6B: SW4←RETRO X, SW5←RETRO L, SW6←RETRO R */
      DataIn[0x5] ^= (
       ((tmp & 0x02) >> 1)        |  /* RETRO X → bit0 = SW4 */
       ((tmp & 0x01) << 1)        |  /* RETRO L → bit1 = SW5 */
       (((tmp >> 9) & 0x01) << 2)    /* RETRO R → bit2 = SW6 */
      ) << (i << 2);
     }
    }
   }
   //
   if(i < 2)
   {
    // Start:
    DataIn[0x2] ^= (tmp & 0x0800) >> (7 - i);
   }
  }
 }

 // Test, Service:
 DataIn[0x2] ^= DPtr[12][0] & 0xC;

 // Pause
 DataIn[0x2] ^= (DPtr[12][0] & 0x10) << 3;

 CoinActiveCounter = std::max<int32>(-75000, CoinActiveCounter - elapsed_time);

 if(CoinPending && CoinActiveCounter == -75000)
 {
  CoinActiveCounter = 75000;
  CoinPending--;
 }

 // Coin(1P)
 DataIn[0x2] ^= (CoinActiveCounter > 0);

 // ?
 DataIn[0x3] = 0x00;
}

void STVIO_Reset(bool powering_up)
{
 if(powering_up)
 {
  eep.Power();
  gun.Power();
 }
 //
 if(powering_up)
 {
  CoinPending = 0;
  CoinActiveCounter = 0;
 }

 DataDir = 0xFF;
 memset(DataOut, 0xFF, sizeof(DataOut));

 if(powering_up)
 {
  IogaMode = 0;
  IogaPortG = 0;
  memset(TrackCounter, 0, sizeof(TrackCounter));
  memset(TrackBaseline, 0, sizeof(TrackBaseline));
  HopperMotor = false;
  HopperHold = 0;
  HopperLine = false;
  HopperCounter = 0;
 }
}

/*
 EEPROM Notes:

 Offs,  Size:
  0x00, 4 bytes: 'SEGA'

  0x08, 2 bytes: CRC-16(poly 0x1021, MSB-first, initial=0x5A81 or prepend data with
		 "SEGA JIM!!!" for silliness), 0x0C ... 0x41, XOR CRC
		 value after calc with 16-bits at 0x42...0x43

  0x0F, 1 byte: EEPROM programming count? initially at 0x01

  0x1A, 2 byte: Settings
		 Bits 0...1: Cabinet type;
			1P=0x0
			2P=0x1 (Default)
			3P=0x2
			4P=0x3

		 Bit 5: Alone/Multi
			Multi=0	(Enables more fields in EEPROM, TODO)
			Alone=1 (Default)

		 Bit 6: Advertise sound
			Off=0
			On=1 (Default)

		 Bit 12: V/H switch
			Normal=0 (Default)
			Vertical=1

 0x1C: 2 byte: Game-ID?  Copied from 0xF40 in cart ROM space(*2 offset for 8-bit)

 0x1E, 8 byte: Game-specific settings?  Copied from 0xF48 in cart ROM space?
*/
static void InitEEPROM(const STVGameInfo* sgi)
{
 std::unique_ptr<uint8[]> rom_data(new uint8[0x1000]);
 unsigned cab_players = 2;
 uint16 crc16, settings;
 uint8 tmp[0x80];

 for(int i = 1; i >= 0; i--)
 {
  for(uint32 offs = 0; offs < 0x1000; offs++)
   rom_data[offs] = CART_STV_PeekROM((offs << i) | i | (!i << 21));

  if(!memcmp(rom_data.get(), "SEGA ST-V(TITAN)", 16))
   break;
  else if(!i)
  {
#ifdef MDFN_ENABLE_DEV_BUILD
   assert(0);
#endif
   return;
  }
 }

 const sha256_digest d = sha256(rom_data.get() + 0x100, 0xD00);
 if(d != "b4e6a81ce0979aed0f017c682bf142681e8d0a5e6a7d10932326ddc26073924d"_sha256)
 {
#ifdef MDFN_ENABLE_DEV_BUILD
  assert(0);
#endif
  return; 
 }

 // 0x01: 1P
 // 0x02: 1P or 2P
 // 0x03: 1P
 // 0x04: 2P
 // 0x05: 2P
 // 0x0C: 2P
 // 0x0F: 1P or 2P
 // 0x10: 3P
 // 0xFF: any
 switch(rom_data[0xF46])
 {
  case 0x01:
  case 0x03:
	cab_players = 1;
	break;

  case 0x10:
	cab_players = 3;
	break;
 }

 memset(tmp, 0xFF, sizeof(tmp));
 memcpy(tmp + 0x00, "SEGA", 4);

 assert(cab_players >= 1 && cab_players <= 4);
 settings = (sgi->rotate << 12) | (cab_players - 1) | (1U << 5) | (1U << 6) | 0x089C;

 tmp[0x0C] = 0x00; // ?
 tmp[0x0D] = 0x00; // ?
 tmp[0x0E] = 0x00; // ?
 tmp[0x0F] = 0x01 + (settings != 0x08FD);
 tmp[0x10] = 0x01; // ?
 tmp[0x11] = 0x00; // ?
 tmp[0x12] = 0x01; // ?
 tmp[0x13] = 0x01; // ?
 tmp[0x14] = 0x00; // ?
 tmp[0x15] = 0x00; // ?
 tmp[0x16] = 0x00; // ?
 tmp[0x17] = 0x00; // ?
 tmp[0x18] = 0x00; // ?
 tmp[0x19] = 0x08; // ?

 MDFN_en16msb(tmp + 0x1A, settings);

 memcpy(tmp + 0x1C, rom_data.get() + 0xF40, 0x2);
 memcpy(tmp + 0x1E, rom_data.get() + 0xF48, 0x8);
 for(unsigned i = 0; i < 8; i++)
  tmp[0x1E + i] |= sgi->eeprom_settings[i];

 crc16 = crc16_ccitt(0x5A81, tmp + 0x0C, 0x38 - 0x02);
 crc16 ^= MDFN_de16msb(tmp + 0x42);
 MDFN_en16msb(tmp + 0x8, crc16);

 memcpy(tmp + 0x44, tmp + 0x08, 0x3C);
 //
 for(unsigned addr = 0; addr < 0x40; addr++)
  eep.PokeMem(addr, MDFN_de16msb(tmp + (addr << 1)));
}

void STVIO_Init(const STVGameInfo* sgi)
{
 ControlScheme = sgi->control;
 HasRax        = sgi->has_rax;
 HasPrinter    = sgi->has_printer;
 memset(MahjongRows, 0xFF, sizeof(MahjongRows));

 eep.Init();

 InitEEPROM(sgi);
 //
 prev_sctrl = 0xFF;	// Don't change
 prev_ectrl = 0x1C;
}

void STVIO_LoadNV(Stream* s)
{
 uint8 tmp[0x80];

 // On short read, leave the EEPROM at the virgin all-FF state set by
 // AK93C45::Init(); writing stack garbage would corrupt cabinet config.
 if(s->read(tmp, sizeof(tmp), false) != sizeof(tmp))
  return;

 for(unsigned addr = 0; addr < 0x40; addr++)
  eep.PokeMem(addr, MDFN_de16msb(tmp + (addr << 1)));
}

void STVIO_SaveNV(Stream* s)
{
 uint8 tmp[0x80];

 for(unsigned addr = 0; addr < 0x40; addr++)
  MDFN_en16msb(tmp + (addr << 1), eep.PeekMem(addr));

 s->write(tmp, sizeof(tmp));
}

void STVIO_WriteIOGA(const sscpu_timestamp_t timestamp, uint8 A, uint8 V)
{
 //printf("[IOGA] Write: %02x %02x\n", A, V);

 if(STVIO_IsMedalCabinet())
 {
  if(A == 0x03)        // PORT-D bit7 → hopper motor (MAME hop_ioga_w); also falls through to DataOut
  {
   HopperMotor = (V & 0x80);
   if(V & 0x80)        // game PWM-strobes the motor; refresh the energized hold
    HopperHold = STV_HOPPER_HOLD_US;
  }

  if(A == 0x0E)        // MODE register
  {
   IogaMode = V;
   return;
  }
  else if(A == 0x06)   // PORT-G select; bit7=0 latches counter baselines
  {
   if(!(V & 0x80))
    for(unsigned i = 0; i < 4; i++)
     TrackBaseline[i] = TrackCounter[i];
   IogaPortG = V;
   return;
  }
 }

 if(A < 0x8)
 {
  DataOut[A & 0x7] = V;
 }
 else if(A == 0x8)
  DataDir = V;

 // 0x03: outputs, D0->D7: 1p coin counter, 2p coin counter, 1p coin lock, 2p coin lock, reserved 1, reserved 2, reserved 3, reserved 4
 // 0x04: port E
 // 0x05: port F

 // 0x08: port input/output control?
 //	Port E output, Port F input: 0xEF
 //	Port E output, Port G input: 0xEF
 //	Port F output, Port E input: 0xDF
}

uint8 STVIO_ReadIOGA(const sscpu_timestamp_t timestamp, uint8 A)
{
 uint8 ret = 0xFF;

 //printf("[IOGA] Read: %02x\n", A);
 //assert(A <= 0x8);

 if(STVIO_IsMedalCabinet())
 {
  if(A == 0x0E)        // MODE register
   return IogaMode;
  else if(A == 0x06 && (IogaMode & 0x80))  // PORT-G counter mode
  {
   const unsigned sel   = (IogaPortG >> 1) & 0x03;
   const uint16   delta = (uint16)(TrackCounter[sel] - TrackBaseline[sel]);
   ret = (delta >> ((~IogaPortG & 1) * 8)) & 0xFF;
   IogaPortG = (IogaPortG & 0xF8) | ((IogaPortG + 1) & 0x07); // selector auto-increments per read
   return ret;
  }
 }

 if(ControlScheme == STV_CONTROL_MAHJONG && A < 0x2 && !(DataDir & 0x10))
 {
  for(unsigned row = 0; row < 5; row++)
   if(!(DataOut[0x4] & (1U << row)))
    ret &= MahjongRows[A][row];
  return ret;
 }

 /* Stress Busters reads its printer's status on PORT-G: bit1 busy, bit2 paper
  * out, bit3 no fault, bit4 selected. All ones means no printer and stops the
  * game on ERROR CODE 2, so report one that is idle and ready. */
 if(HasPrinter && A == 0x6)
  return 0xF9;

 if(A == 0x8)
  ret = DataDir;
 else
 {
  const size_t offs = A & 0x7;

  ret = DataIn[offs];

  if(!(DataDir & (1U << (offs))))
   ret &= DataOut[offs];
 }

 return ret;
}

void STVIO_InsertCoin(void)
{
 CoinPending++;
}

void STVIO_StateAction(StateMem* sm, const unsigned load, const bool data_only)
{
 SFORMAT StateRegs[] =
 {
  SFVAR(DataDir),
  SFVAR(DataOut),
  SFVAR(DataIn),
  SFVAR(CoinPending),
  SFVAR(CoinActiveCounter),
  //
  SFVAR(HammerX),
  SFVAR(HammerY),
  //
  SFVAR(IogaMode),
  SFVAR(IogaPortG),
  SFVAR(TrackCounter),
  SFVAR(TrackBaseline),
  SFVAR(HopperMotor),
  SFVAR(HopperLine),
  SFVAR(HopperCounter),
  //
  SFVAR(prev_sctrl),
  SFVAR(prev_ectrl),
  //
  SFEND
 };

 MDFNSS_StateAction(sm, load, data_only, StateRegs, "STV_IO");

 eep.StateAction(sm, load, data_only, "STV_EEPROM");
}


template<bool sport>
class IODevice_STVSMPC final : public IODevice
{
 public:

 virtual void TransformInput(uint8* const data, float gun_x_scale, float gun_x_offs) const override;
 virtual void SetTSFreq(const int32 rate) override;

 virtual void ResetTS(void) override;

 virtual uint8 UpdateBus(const sscpu_timestamp_t timestamp, const uint8 smpc_out, const uint8 smpc_out_asserted) override;
 virtual void Draw(MDFN_Surface* surface, const MDFN_Rect& drect, const int32* lw, int ifield, float gun_x_scale, float gun_x_offs) const override;
};

template<bool sport>
void IODevice_STVSMPC<sport>::SetTSFreq(const int32 rate)
{
 if(!sport)
  eep.SetTSFreq(rate);
}

template<bool sport>
void IODevice_STVSMPC<sport>::ResetTS(void)
{
 if(!sport)
  eep.ResetTS();
}

template<bool sport>
void IODevice_STVSMPC<sport>::TransformInput(uint8* const data, float gun_x_scale, float gun_x_offs) const
{
 if((ControlScheme == STV_CONTROL_HAMMER) && !sport && DPtr[0])
  gun.TransformInput(DPtr[0], gun_x_scale, gun_x_offs);
}

template<bool sport>
void IODevice_STVSMPC<sport>::Draw(MDFN_Surface* surface, const MDFN_Rect& drect, const int32* lw, int ifield, float gun_x_scale, float gun_x_offs) const
{
 if((ControlScheme == STV_CONTROL_HAMMER) && !sport && DPtr[0])
 {
  gun.Draw(surface, drect, lw, ifield, gun_x_scale, gun_x_offs);
 }
}

template<bool sport>
uint8 IODevice_STVSMPC<sport>::UpdateBus(const sscpu_timestamp_t timestamp, const uint8 smpc_out, const uint8 smpc_out_asserted)
{
 uint8 tmp = 0x7F;

 if(!sport)
 {
  const uint8 cur_ectrl = smpc_out & 0x1C;

  eep.UpdateBus(timestamp, (bool)(cur_ectrl & 0x04), (bool)(cur_ectrl & 0x08), (bool)(cur_ectrl & 0x10));

  prev_ectrl = cur_ectrl;

  tmp &= ~0x23;
 }
 else
 {
  const uint8 cur_sctrl = smpc_out & 0x18;

  tmp = (tmp &~ 1) | eep.UpdateBus(timestamp, (bool)(prev_ectrl & 0x04), (bool)(prev_ectrl & 0x08), (bool)(prev_ectrl & 0x10));

  if(prev_sctrl != cur_sctrl)	// Be careful with prev_sctrl init value if changing this code.
  {
   if((prev_sctrl ^ cur_sctrl) & 0x10)
    SOUND_Reset68K();

   if((prev_sctrl ^ cur_sctrl) & 0x08)
    SOUND_ResetSCSP();

   // 68K is held active only by the reset bit (0x10), matching MAME stv.cpp
   // pdr2_output_w: m_en_68k = ((data & 0x10) >> 4) ^ 1. The SCSP-reset bit
   // (0x08) must NOT halt the 68K, so a lone SCSP reset leaves it running.
   SOUND_Set68KActive(!(cur_sctrl & 0x10));
  }

  prev_sctrl = cur_sctrl;
 }

 if((ControlScheme == STV_CONTROL_HAMMER) && !sport)
 {
  tmp &= gun.UpdateBus(timestamp, smpc_out, smpc_out_asserted) | ~0x40;
 }

 return (smpc_out & smpc_out_asserted) | (tmp &~ smpc_out_asserted);
}


IODevice* STVIO_GetSMPCDevice(bool sport)
{
 static IODevice_STVSMPC<0> p0;
 static IODevice_STVSMPC<1> p1;

 return sport ? (IODevice*)&p1 : (IODevice*)&p0;
}

}
