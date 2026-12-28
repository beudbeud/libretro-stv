/* stvio_test: ST-V EEPROM commands, mahjong panel matrix, medal cabinet sensors
** and printer status.
** Needs no ROM. Exit status 0 when everything matches.
**
** Includes stvio.cpp so that the cartridge read of STVIO_Init() can be stubbed.
*/
#define CART_STV_PeekROM test_peek_rom
#include <mednafen/ss/stvio.cpp>
#undef CART_STV_PeekROM
#include <mednafen/state-driver.h>
#include <mednafen/netplay-driver.h>

namespace Mednafen
{
 void MDFND_OutputNotice(MDFN_NoticeType, const char* s) noexcept { fprintf(stderr, "%s\n", s); }
 void MDFND_OutputInfo(const char* s) noexcept { fputs(s, stderr); }
 void MDFND_MidSync(EmulateSpecStruct*, const unsigned) {}
 bool MDFND_CheckNeedExit(void) { return false; }
 void MDFND_MediaSetNotification(uint32, uint32, uint32, uint32) {}
 void MDFND_SetStateStatus(StateStatusStruct*) noexcept {}
 void MDFND_SetMovieStatus(StateStatusStruct*) noexcept {}
 void MDFND_NetplayText(const char*, bool) {}
 void MDFND_NetplaySetHints(bool, bool, uint32) {}
 void MDFND_DispMessage(char*) {}
 void MDFN_RunCheapTests(void) {}
}
namespace MDFN_IEN_SS { uint8 test_peek_rom(uint32) { return 0; } }

using namespace MDFN_IEN_SS;

static int failures;
static void check(const char* what, unsigned got, unsigned expect)
{
 if(got != expect)
 {
  printf("FAIL %s: %04x, expected %04x\n", what, got, expect);
  failures++;
 }
}

static AK93C45 ee;
static int32 ts;
static void clk(bool di) { ee.UpdateBus(ts += 100, 1, 0, di); ee.UpdateBus(ts += 100, 1, 1, di); }
static void bits(unsigned v, int n) { while(n--) clk((v >> n) & 1); }
static void command(unsigned op, unsigned addr, int data = -1)
{
 ee.UpdateBus(ts += 100, 0, 0, 0);
 clk(0); clk(1);
 bits(op, 2); bits(addr, 6);
 if(data >= 0) bits(data, 16);
 ee.UpdateBus(ts += 100, 0, 0, 0);
 ee.UpdateBus(ts += 1000000, 0, 0, 0);	/* > 10 ms programming time */
}

static void test_eeprom(void)
{
 ee.Init();
 ee.SetTSFreq(28636360);
 command(1, 5, 0x1234);    check("WRITE while locked", ee.PeekMem(5), 0xFFFF);
 command(0, 0x30);         /* EWEN */
 command(1, 5, 0x1234);    check("WRITE", ee.PeekMem(5), 0x1234);
 command(1, 6, 0x5678);
 command(3, 5);            check("ERASE", ee.PeekMem(5), 0xFFFF);
                           check("ERASE neighbour", ee.PeekMem(6), 0x5678);
 command(0, 0x10, 0xABCD); check("WRAL first", ee.PeekMem(0), 0xABCD);
                           check("WRAL last", ee.PeekMem(63), 0xABCD);
 command(0, 0x20);         check("ERAL", ee.PeekMem(0), 0xFFFF);
 command(1, 7, 0x4321);
 command(0, 0x00);         /* EWDS */
 command(3, 7);            check("ERASE while locked", ee.PeekMem(7), 0x4321);
 command(0, 0x20);         check("ERAL while locked", ee.PeekMem(7), 0x4321);
 command(0, 0x10, 0);      check("WRAL while locked", ee.PeekMem(7), 0x4321);
}

/* One row at a time, the way a game scans it. */
static uint8 scan(unsigned player, unsigned row)
{
 STVIO_WriteIOGA(0, 0x4, ~(1U << row));
 return STVIO_ReadIOGA(0, player);
}

static void test_panel(void)
{
 /* MAME stvmp KEY0..KEY4, bit 0 first */
 static const int8 expect[5][8] =
 {
  { STV_MJ_KAN,   STV_MJ_START, -1, -1, STV_MJ_E, STV_MJ_A, STV_MJ_M, STV_MJ_I },
  { STV_MJ_REACH, STV_MJ_BET,   -1, -1, STV_MJ_F, STV_MJ_B, STV_MJ_N, STV_MJ_J },
  { STV_MJ_RON,   -1,           -1, -1, STV_MJ_G, STV_MJ_C, STV_MJ_CHI, STV_MJ_K },
  { -1,           -1,           -1, -1, STV_MJ_H, STV_MJ_D, STV_MJ_PON, STV_MJ_L },
  { -1,           -1,           -1, -1, -1,       -1,       STV_MJ_FLIPFLOP, -1 },
 };
 STVGameInfo gi = STVGameInfo();
 static uint8 builtin, pad[2][2];

 gi.control = STV_CONTROL_MAHJONG;
 STVIO_Init(&gi);
 STVIO_Reset(true);
 STVIO_SetInput(0, "gamepad", pad[0]);
 STVIO_SetInput(1, "gamepad", pad[1]);
 STVIO_SetInput(12, "builtin", &builtin);
 pad[0][1] = 0x04;	/* SW1 */
 STVIO_UpdateInput(0);

 STVIO_SetMahjong(0, 1U << STV_MJ_A);
 check("joystick while PORT-E is an input", STVIO_ReadIOGA(0, 0), 0xFE);
 STVIO_WriteIOGA(0, 0x8, 0xEF);	/* PORT-E output */

 for(unsigned player = 0; player < 2; player++)
  for(unsigned key = 0; key < STV_MJ__COUNT; key++)
  {
   STVIO_SetMahjong(player, 1U << key);
   STVIO_SetMahjong(player ^ 1, 0);
   for(unsigned row = 0; row < 5; row++)
   {
    uint8 want = 0xFF;
    for(unsigned b = 0; b < 8; b++)
     if(expect[row][b] == (int)key) want &= ~(1U << b);
    check("panel key", scan(player, row), want);
    check("other player", scan(player ^ 1, row), 0xFF);
   }
   STVIO_WriteIOGA(0, 0x4, 0xFF);
   check("no row selected", STVIO_ReadIOGA(0, player), 0xFF);
   STVIO_WriteIOGA(0, 0x4, 0x00);
   check("all rows selected", STVIO_ReadIOGA(0, player) != 0xFF, 1);
  }
}

static void test_printer(void)
{
 STVGameInfo gi = STVGameInfo();
 static uint8 builtin;
 for(int on = 0; on < 2; on++)
 {
  gi.has_printer = on;
  STVIO_Init(&gi);
  STVIO_Reset(true);
  STVIO_SetInput(12, "builtin", &builtin);
  STVIO_UpdateInput(0);
  check(on ? "printer ready" : "no printer", STVIO_ReadIOGA(0, 0x6), on ? 0xF9 : 0xFF);
 }
}

static void test_medal(void)
{
 STVGameInfo gi = STVGameInfo();
 static uint8 builtin, pad[2];
 for(unsigned control : { STV_CONTROL_TRACKBALL, STV_CONTROL_MEDAL })
 {
  gi.control = control;
  STVIO_Init(&gi);
  STVIO_Reset(true);
  STVIO_SetInput(0, "gamepad", pad);
  STVIO_SetInput(12, "builtin", &builtin);
  pad[0] = pad[1] = 0;
  STVIO_UpdateInput(0);
  check("medal PORT-A idle", STVIO_ReadIOGA(0, 0), 0xFC);
  check("medal PORT-B idle", STVIO_ReadIOGA(0, 1), 0xFD);
  pad[0] = 0x06; pad[1] = 0x01;	/* X, Y, A */
  STVIO_UpdateInput(0);
  check("Power on PORT-A", STVIO_ReadIOGA(0, 0), control == STV_CONTROL_MEDAL ? 0xDC : 0xFC);
  check("medal slot and sensor", STVIO_ReadIOGA(0, 1), 0xD1);
  check("Power on PORT-C", STVIO_ReadIOGA(0, 2), control == STV_CONTROL_MEDAL ? 0xFF : 0xDF);
  STVIO_WriteIOGA(0, 0x3, 0x80);	/* hopper motor */
  STVIO_UpdateInput(STV_HOPPER_PERIOD_US);
  check("hopper pulse", STVIO_ReadIOGA(0, 0) & 0x02, 0x02);
 }
}

int main(void)
{
 test_eeprom();
 test_panel();
 test_medal();
 test_printer();
 printf("%s\n", failures ? "stvio_test FAILED" : "stvio_test OK");
 return failures != 0;
}
