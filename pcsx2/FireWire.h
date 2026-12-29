// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Defs.h"

class StateWrapper;

// Our main memory storage, and defines for accessing it.
extern s8* fwregs;
#define fwRs32(mem) (*(s32*)&fwregs[(mem)&0xffff])
#define fwRu32(mem) (*(u32*)&fwregs[(mem)&0xffff])

s32 FWopen();
void FWclose();
void FWreset();
u32 FWread32(u32 addr);
void FWwrite32(u32 addr, u32 value);
void FWinterrupt();
void FWdmaChcrWrite(int channel); // 0..2 = IOP DMA 13..15
bool FWDoState(StateWrapper& sw);

// Rewrites the console i.LINK ID (sceCdReadILinkId result, 8 bytes) so every linked instance has its own EUI-64.
void FWAdjustILinkID(u8* id);
