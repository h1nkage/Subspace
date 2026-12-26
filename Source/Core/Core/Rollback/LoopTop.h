// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Gameplay-only rollback (port guide G1.2-G1.4): the frame boundary is a Replace hook at the top
// of Brawl's main loop, gfApplication::mainLoop (rev 2). The hook emulates the instruction it
// replaces and picks where the guest goes next, so it can run the pass, skip it, or call a game
// function that returns into the hook.

#pragma once

#include <array>
#include <initializer_list>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/PowerPC.h"

namespace Rollback::LoopTop
{
// Loop top: li r25,1. Every save and load of a gameplay-only session happens here.
constexpr u32 LOOP_TOP = 0x800171B4;
constexpr u32 LOOP_TOP_WORD = 0x3B200001;
// Loop end: b LOOP_TOP.
constexpr u32 LOOP_END = 0x80017508;
// Pacing (G1.4): r20 = VI fields since the last pass, then gameProc runs 0-3 times by an
// accumulator at gfApplication+0xFC (rate u16 at +0xF8). Both are Start hooks.
constexpr u32 PACING_ELAPSED = 0x800172D0;  // mr r3,r26
constexpr u32 PACING_ELAPSED_WORD = 0x7F43D378;
constexpr u32 PACING_STEPS = 0x8001730C;  // lhz r3,0xF8(r23)
constexpr u32 PACING_STEPS_WORD = 0xA07700F8;
constexpr u32 APP_RATE = 0xF8;
constexpr u32 APP_ACCUMULATOR = 0xFC;

// Run the pass: the replaced li r25,1, then continue after it.
inline void ContinueFrame(PowerPC::PowerPCState& ppc)
{
  ppc.gpr[25] = 1;
  ppc.npc = LOOP_TOP + 4;
}

// No game logic this pass: the loop comes straight round to the hook.
inline void SkipFrame(PowerPC::PowerPCState& ppc)
{
  ppc.gpr[25] = 1;
  ppc.npc = LOOP_END;
}

inline void BackToLoopTop(PowerPC::PowerPCState& ppc)
{
  ppc.npc = LOOP_TOP;
}

// Call a game function; its blr returns into the loop-top hook, which runs again. Save the
// registers around a sequence of calls (GuestRegs) when the pass must start from them.
inline void CallFromLoopTop(PowerPC::PowerPCState& ppc, u32 function,
                            std::initializer_list<u32> args)
{
  int r = 3;
  for (const u32 arg : args)
    ppc.gpr[r++] = arg;
  ppc.spr[SPR_LR] = LOOP_TOP;
  ppc.npc = function;
}

// The main thread's registers at the loop top: what a gameplay-only snapshot keeps (G2.5) and
// what a guest call sequence restores. pc, npc, MSR and BATs are left out: the hook resumes at
// its own address.
struct GuestRegs
{
  std::array<u32, 32> gpr{};
  std::array<std::array<u64, 2>, 32> ps{};
  std::array<u64, 8> cr{};
  u32 fpscr = 0;
  u8 xer_ca = 0;
  u8 xer_so_ov = 0;
  u16 xer_stringctrl = 0;
  u32 lr = 0;
  u32 ctr = 0;
};

inline GuestRegs SaveGuestRegs(const PowerPC::PowerPCState& ppc)
{
  GuestRegs out;
  for (std::size_t i = 0; i < out.gpr.size(); ++i)
    out.gpr[i] = ppc.gpr[i];
  for (std::size_t i = 0; i < out.ps.size(); ++i)
    out.ps[i] = {ppc.ps[i].PS0AsU64(), ppc.ps[i].PS1AsU64()};
  for (std::size_t i = 0; i < out.cr.size(); ++i)
    out.cr[i] = ppc.cr.fields[i];
  out.fpscr = ppc.fpscr.Hex;
  out.xer_ca = ppc.xer_ca;
  out.xer_so_ov = ppc.xer_so_ov;
  out.xer_stringctrl = ppc.xer_stringctrl;
  out.lr = ppc.spr[SPR_LR];
  out.ctr = ppc.spr[SPR_CTR];
  return out;
}

inline void RestoreGuestRegs(PowerPC::PowerPCState& ppc, const GuestRegs& in)
{
  for (std::size_t i = 0; i < in.gpr.size(); ++i)
    ppc.gpr[i] = in.gpr[i];
  for (std::size_t i = 0; i < in.ps.size(); ++i)
    ppc.ps[i].SetBoth(in.ps[i][0], in.ps[i][1]);
  for (std::size_t i = 0; i < in.cr.size(); ++i)
    ppc.cr.fields[i] = in.cr[i];
  // The host rounding mode follows FPSCR: reapply it when a restore changes FPSCR.
  const bool fpscr_changed = ppc.fpscr.Hex != in.fpscr;
  ppc.fpscr.Hex = in.fpscr;
  if (fpscr_changed)
    PowerPC::RoundingModeUpdated(ppc);
  ppc.xer_ca = in.xer_ca;
  ppc.xer_so_ov = in.xer_so_ov;
  ppc.xer_stringctrl = in.xer_stringctrl;
  ppc.spr[SPR_LR] = in.lr;
  ppc.spr[SPR_CTR] = in.ctr;
}

// Set by HLE when the loop-top and pacing hooks are installed (gameplay mode on, rev 2 code
// found). Read by the frame boundary code.
bool Installed();
void SetInstalled(bool installed);

// While true, every pass of the main loop runs exactly one game-logic step (G1.4). Depends only
// on state both peers share.
bool DrivesLoop();
}  // namespace Rollback::LoopTop
