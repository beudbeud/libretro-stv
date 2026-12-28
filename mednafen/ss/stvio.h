/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* stvio.h:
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

#ifndef __MDFN_SS_STVIO_H
#define __MDFN_SS_STVIO_H

#include "smpc_iodevice.h"
#include "db.h"

namespace MDFN_IEN_SS
{

void STVIO_Init(const STVGameInfo* sgi) MDFN_COLD;
void STVIO_Reset(bool powering_up) MDFN_COLD;
void STVIO_StateAction(StateMem* sm, const unsigned load, const bool data_only) MDFN_COLD;

void STVIO_LoadNV(Stream* s) MDFN_COLD;
void STVIO_SaveNV(Stream* s) MDFN_COLD;

void STVIO_WriteIOGA(const sscpu_timestamp_t timestamp, uint8 A, uint8 V) MDFN_HOT;
uint8 STVIO_ReadIOGA(const sscpu_timestamp_t timestamp, uint8 A) MDFN_HOT;

void STVIO_TransformInput(void);
void STVIO_UpdateInput(int32 elapsed_time);
void STVIO_SetInput(unsigned port, const char* type, uint8* ptr) MDFN_COLD;

void STVIO_SetCrosshairsColor(unsigned port, uint32 color) MDFN_COLD;

/* Trackball (IOGA PORT-G counter mode). Accumulate per-frame relative motion
 * into the free-running 16-bit X/Y counters read by trackball games. */
bool STVIO_IsTrackball(void);
bool STVIO_IsMedalCabinet(void);	/* with or without a trackball */
void STVIO_SetTrackball(int dx, int dy);

/* Mahjong/hanafuda panel. keys is a bitmask of (1 << STV_MJ_*), 1 = pressed. */
enum
{
 STV_MJ_A = 0, STV_MJ_B, STV_MJ_C, STV_MJ_D, STV_MJ_E, STV_MJ_F, STV_MJ_G,
 STV_MJ_H, STV_MJ_I, STV_MJ_J, STV_MJ_K, STV_MJ_L, STV_MJ_M, STV_MJ_N,
 STV_MJ_KAN, STV_MJ_PON, STV_MJ_CHI, STV_MJ_REACH, STV_MJ_RON,
 STV_MJ_BET, STV_MJ_FLIPFLOP, STV_MJ_START,
 STV_MJ__COUNT
};
bool STVIO_IsMahjong(void);
void STVIO_SetMahjong(unsigned player, uint32 keys);

void STVIO_InsertCoin(void);

IODevice* STVIO_GetSMPCDevice(bool sport) MDFN_COLD;

}
#endif
