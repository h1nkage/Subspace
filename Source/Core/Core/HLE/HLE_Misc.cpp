// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HLE/HLE_Misc.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>

#include "Core/HLE/HLE.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/HitboxView.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/HostMusic.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Rollback/BenchRollback.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/LoopTop.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/Step5Log.h"

#include "Common/CommonTypes.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/GeckoCode.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/Host.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "VideoCommon/VideoState.h"

namespace HLE_Misc
{
// If you just want to kill a function, one of the three following are usually appropriate.
// According to the PPC ABI, the return value is always in r3.
void UnimplementedFunction(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc_state = system.GetPPCState();
  ppc_state.npc = LR(ppc_state);
}

void HBReload(const Core::CPUThreadGuard& guard)
{
  // There isn't much we can do. Just stop cleanly.
  auto& system = guard.GetSystem();
  system.GetCPU().Break();
  Host_Message(HostMessageID::WMUserStop);
}

void GeckoCodeHandlerICacheFlush(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc_state = system.GetPPCState();
  auto& jit_interface = system.GetJitInterface();

  // Work around the codehandler not properly invalidating the icache, but
  // only the first few frames.
  // (Project M uses a conditional to only apply patches after something has
  // been read into memory, or such, so we do the first 5 frames.  More
  // robust alternative would be to actually detect memory writes, but that
  // would be even uglier.)
  u32 gch_gameid = PowerPC::MMU::HostRead<u32>(guard, Gecko::INSTALLER_BASE_ADDRESS);
  if (gch_gameid - Gecko::MAGIC_GAMEID == 5)
  {
    return;
  }
  else if (gch_gameid - Gecko::MAGIC_GAMEID > 5)
  {
    gch_gameid = Gecko::MAGIC_GAMEID;
  }
  PowerPC::MMU::HostWrite<u32>(guard, gch_gameid + 1, Gecko::INSTALLER_BASE_ADDRESS);

  if (Rollback::Diag::g_jit_code_log)
    Rollback::Diag::JitCodeNote("Gecko code handler: icache reset");
  ppc_state.iCache.Reset(jit_interface);
}

// Because Dolphin messes around with the CPU state instead of patching the game binary, we
// need a way to branch into the GCH from an arbitrary PC address. Branching is easy, returning
// back is the hard part. This HLE function acts as a trampoline that restores the original LR, SP,
// and PC before the magic, invisible BL instruction happened.
void GeckoReturnTrampoline(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc_state = system.GetPPCState();

  // Stack frame is built in GeckoCode.cpp, Gecko::RunCodeHandler.
  const u32 SP = ppc_state.gpr[1];
  ppc_state.gpr[1] = PowerPC::MMU::HostRead<u32>(guard, SP + 8);
  ppc_state.npc = PowerPC::MMU::HostRead<u32>(guard, SP + 12);
  LR(ppc_state) = PowerPC::MMU::HostRead<u32>(guard, SP + 16);
  ppc_state.cr.Set(PowerPC::MMU::HostRead<u32>(guard, SP + 20));
  for (int i = 0; i < 14; ++i)
  {
    ppc_state.ps[i].SetBoth(
        PowerPC::MMU::HostRead<u64>(guard, SP + 24 + 2 * i * sizeof(u64)),
        PowerPC::MMU::HostRead<u64>(guard, SP + 24 + (2 * i + 1) * sizeof(u64)));
  }
}
// Start hook: runs before the instruction at the profile's frame boundary, which then executes
// normally. Snapshots are saved and loaded here.
void OrcaHitboxFrame(const Core::CPUThreadGuard& guard)
{
  Orca::UX::ApplyOfflinePatches(guard);
  Orca::Brawl::HitboxView::Capture(Orca::UX::GuardMemory(guard), true);
}

void OrcaFrameBoundary(const Core::CPUThreadGuard& guard)
{
  if (Rollback::Diag::FrameSplit())
    Rollback::Diag::FrameMark(Rollback::Diag::FRAME_SPLIT_BOUNDARY);
  Rollback::OnFrameBoundary(guard);
  if (Rollback::Diag::FrameSplit())
    Rollback::Diag::FrameMark(Rollback::Diag::FRAME_SPLIT_BOUNDARY_DONE);
}

void OrcaFrameMark(const Core::CPUThreadGuard&)
{
  Rollback::Diag::FrameMark(HLE::CurrentHookAddress());
}

void OrcaOneOffCopy(const Core::CPUThreadGuard&)
{
  constexpr u32 RESULTS_COLUMN_DRAW = 0x800E8F1C;
  static const bool off = [] {
    const char* env = std::getenv("ORCA_TEST_NO_COPY_DRAW");
    return env && *env == '1';
  }();
  if (HLE::CurrentHookAddress() == RESULTS_COLUMN_DRAW)
    VideoCommon_SyncGpu();
  if (off || !Rollback::DrawingSkipped())
    return;
  static u64 s_forced = 0;
  if (++s_forced <= 20 || s_forced % 100 == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "One-off texture copy at {:08x} on a frame drawn skipped: drawing "
                             "the rest of this frame ({} so far)",
                   HLE::CurrentHookAddress(), s_forced);
  }
  VideoCommon_DrawRestOfFrame();
}

void OrcaLoopTop(const Core::CPUThreadGuard& guard)
{
  Rollback::AnchorPads(guard);
}

void OrcaPadPass(const Core::CPUThreadGuard& guard)
{
  Rollback::CheckAnchoredPads(guard);
}

void OrcaPendingCopy(const Core::CPUThreadGuard& guard)
{
  if (!Rollback::DrawingSkipped() && !Orca::UX::ReplayPlayback::DrawSkipped())
    return;
  const u32 flags_address = guard.GetSystem().GetPPCState().gpr[3];
  const u8 flags = PowerPC::MMU::HostRead<u8>(guard, flags_address);
  if ((flags & 0xC0) != 0xC0)
    return;
  static u64 s_pending = 0;
  if (++s_pending <= 20 || s_pending % 100 == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Pending screen copy on a frame drawn skipped ({} so far): its "
                             "picture comes from the previous frame, which was not drawn",
                   s_pending);
  }
}

// Host memcpy / __fill_mem for Brawl (Orca::HostMemOn; humboldt123 decomp
// Runtime.PPCEABI.H/__mem.c, rev 2 code checked in main.dol).
namespace
{
// A guest range that is plain MEM1 or MEM2 through Brawl's BATs (0x8/0xC MEM1, 0x9/0xD MEM2), as
// a pointer into the RAM copy-on-write protects (Memmap's m_ram / m_exram views); else null.
u8* PlainRam(Core::System& system, u32 address, u32 size, bool write)
{
  auto& memory = system.GetMemory();
  const u32 segment = address >> 28;
  const u32 offset = address & 0x0FFFFFFF;
  u64 limit = 0;
  if (segment == 0x8 || segment == 0xC)
    limit = memory.GetRamSizeReal();
  else if ((segment == 0x9 || segment == 0xD) && memory.GetEXRAM())
    limit = memory.GetExRamSizeReal();
  if (u64{offset} + size > limit)
    return nullptr;
  return write ? memory.GetPointerForRange(address, size) :
                 const_cast<u8*>(memory.GetPointerForRangeReadOnly(address, size));
}

// The hook replaced the function's first instruction, a compare into cr0: do it here and go on
// with the guest code at the second instruction.
void RunGuestFromSecond(PowerPC::PowerPCState& ppc_state, u32 a, u32 b)
{
  u32 field = a < b ? PowerPC::CR_LT : a > b ? PowerPC::CR_GT : PowerPC::CR_EQ;
  if (ppc_state.GetXER_SO())
    field |= PowerPC::CR_SO;
  ppc_state.cr.SetField(0, field);
  ppc_state.npc = HLE::CurrentHookAddress() + 4;
}
}  // namespace

// memcpy(dst r3, src r4, n r5) returns dst. Brawl's copies byte by byte, forward when src >= dst
// and backward otherwise (cmplw r4,r3), which is memmove's result for any overlap. First
// instruction: cmplw r4,r3.
void OrcaMemcpy(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc_state = system.GetPPCState();
  const u32 dst = ppc_state.gpr[3], src = ppc_state.gpr[4], n = ppc_state.gpr[5];
  if (n != 0)
  {
    const u8* from = PlainRam(system, src, n, false);
    u8* to = from ? PlainRam(system, dst, n, true) : nullptr;
    if (!to)
    {
      Rollback::Diag::NoteHostMem(false, n, true);
      RunGuestFromSecond(ppc_state, src, dst);
      return;
    }
    std::memmove(to, from, n);
  }
  Rollback::Diag::NoteHostMem(false, n, false);
  ppc_state.npc = LR(ppc_state);
}

// __fill_mem(dst r3, val r4, n r5): n bytes of (u8)val; returns nothing (memset returns r3
// itself). First instruction: cmplwi r5,32.
void OrcaFillMem(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc_state = system.GetPPCState();
  const u32 dst = ppc_state.gpr[3], n = ppc_state.gpr[5];
  const u8 value = static_cast<u8>(ppc_state.gpr[4]);
  if (n != 0)
  {
    u8* to = PlainRam(system, dst, n, true);
    if (!to)
    {
      Rollback::Diag::NoteHostMem(true, n, true);
      RunGuestFromSecond(ppc_state, n, 32);
      return;
    }
    std::memset(to, value, n);
  }
  Rollback::Diag::NoteHostMem(true, n, false);
  ppc_state.npc = LR(ppc_state);
}

void OrcaGameDraw(const Core::CPUThreadGuard& guard)
{
  Orca::UX::ReplayPlayback::TraceAfterEnd(Orca::UX::ReplayPlayback::AfterEnd::DrawCall);
  auto& ppc_state = guard.GetSystem().GetPPCState();
  static bool s_skip_this_draw = false;
  if (HLE::CurrentHookAddress() == Rollback::Diag::GAME_DRAW_CALLS.front())
    s_skip_this_draw = Orca::UX::ReplayPlayback::DrawSkipped();
  Rollback::Diag::Crumb(s_skip_this_draw ? "running the game (a draw call was skipped)" :
                                           "running the game (inside a draw call)");
  if (s_skip_this_draw)
  {
    ppc_state.npc = LR(ppc_state);
    return;
  }
  const u32 caller_stack = ppc_state.gpr[1];
  const u32 stack = caller_stack - Rollback::Diag::GAME_DRAW_STACK_BYTES;
  PowerPC::MMU::HostWrite<u32>(guard, caller_stack, stack);
  ppc_state.gpr[1] = stack;
  ppc_state.npc = HLE::CurrentHookAddress() + 4;
}

void OrcaLogicPhase(const Core::CPUThreadGuard& guard)
{
  if (HLE::CurrentHookAddress() != Rollback::Diag::LOGIC_PHASE_START)
  {
    Rollback::Diag::PhaseMark(-1);
    return;
  }
  Rollback::Diag::PhaseMark(static_cast<int>(
      guard.GetSystem().GetPPCState().gpr[Rollback::Diag::LOGIC_PHASE_REGISTER]));
}

void OrcaShadowMark(const Core::CPUThreadGuard&)
{
  Rollback::Diag::ShadowMark(HLE::CurrentHookAddress() == Rollback::Diag::SHADOW_PASS_START);
}

void OrcaPadQueue(const Core::CPUThreadGuard& guard)
{
  const u32 pad_system = guard.GetSystem().GetPPCState().gpr[3];
  const u32 queue =
      PowerPC::MMU::HostRead<u32>(guard, pad_system + Rollback::Diag::PAD_SYSTEM_QUEUE);
  if (queue < 0x80000000u)
    return;
  const int oldest =
      PowerPC::MMU::HostRead<u16>(guard, queue + Rollback::Diag::PAD_QUEUE_OLDEST);
  const int newest =
      PowerPC::MMU::HostRead<u16>(guard, queue + Rollback::Diag::PAD_QUEUE_NEWEST);
  int readings = newest - oldest;
  if (readings < 0)
    readings += Rollback::Diag::PAD_QUEUE_SLOTS;
  Rollback::Diag::PadQueueMark(readings);
}

void OrcaDrawMark(const Core::CPUThreadGuard& guard)
{
  static constexpr u32 TASK_NAME_CHARS = 40;
  static std::unordered_map<u32, std::string> s_task_names;
  static const std::string s_unknown = "(unknown task)";
  const u32 address = HLE::CurrentHookAddress();
  const auto& sites = Rollback::Diag::DrawHookSites();
  const auto site = std::ranges::find(sites, address, &Rollback::Diag::DrawHookSite::address);
  if (site == sites.end() || !site->reads_task)
  {
    Rollback::Diag::DrawMark(address, s_unknown);
    return;
  }
  const u32 task = guard.GetSystem().GetPPCState().gpr[3];
  if (!PowerPC::MMU::HostIsRAMAddress(guard, task))
  {
    Rollback::Diag::DrawMark(address, s_unknown);
    return;
  }
  const u32 name_address = PowerPC::MMU::HostRead<u32>(guard, task);
  auto it = s_task_names.find(name_address);
  if (it == s_task_names.end())
  {
    std::string name;
    for (u32 i = 0; i < TASK_NAME_CHARS && PowerPC::MMU::HostIsRAMAddress(guard, name_address + i);
         ++i)
    {
      const u8 c = PowerPC::MMU::HostRead<u8>(guard, name_address + i);
      if (c < 0x20 || c > 0x7E)
        break;
      name += static_cast<char>(c);
    }
    it = s_task_names.emplace(name_address, name.empty() ? s_unknown : name).first;
  }
  Rollback::Diag::DrawMark(address, it->second);
}

// Start hook on Brawl's module linker (Link, OSUnlink, Relocate, Undo): logging only, reads the
// arguments and guest memory, writes nothing.
// Brawl's music functions on g_sndSystem in a match (Orca/HostMusic.h). A Replace hook: it either
// does the function itself and returns, or does the first instruction and lets the guest go on.
void OrcaHostMusic(const Core::CPUThreadGuard& guard)
{
  Orca::HostMusic::Hook(guard, HLE::CurrentHookAddress());
}

// Replace hook on the results screen's "was the game short enough to save" call: the prompt is
// always on (Orca/Games/Brawl/ResultsSave.h).
void OrcaResultsPrompt(const Core::CPUThreadGuard& guard)
{
  guard.GetSystem().GetPPCState().npc = Orca::UX::ResultsSave::PROMPT_NEXT;
}

// Replace hook on Brawl's own "save to Wii memory" block, which never runs: whatever Press found.
void OrcaResultsSaveKey(const Core::CPUThreadGuard& guard)
{
  Orca::UX::ResultsSave::Press(guard);
  guard.GetSystem().GetPPCState().npc = Orca::UX::ResultsSave::PRESS_NEXT;
}

void OrcaModuleEvent(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  const auto& ppc_state = system.GetPPCState();
  Rollback::Diag::NoteModuleEvent(system, HLE::CurrentHookAddress(), ppc_state.gpr[3],
                                  ppc_state.gpr[4]);
}

void OrcaResimHide(const Core::CPUThreadGuard& guard)
{
  if (!Rollback::SceneHidden())
    return;
  u32& value = guard.GetSystem().GetPPCState().gpr[0];
  switch (HLE::CurrentHookAddress())
  {
  case Rollback::Diag::HIDE_LAYER_TEST:
    if ((value & Rollback::Diag::HIDE_LAYER_BIT) != 0)
    {
      value &= ~Rollback::Diag::HIDE_LAYER_BIT;
      Rollback::Diag::NoteHiddenDraw(Rollback::Diag::HiddenDraw::Layer);
    }
    break;
  case Rollback::Diag::HIDE_SHADOW_TEST:
    if ((value & Rollback::Diag::HIDE_SHADOW_BIT) != 0)
    {
      value &= ~Rollback::Diag::HIDE_SHADOW_BIT;
      Rollback::Diag::NoteHiddenDraw(Rollback::Diag::HiddenDraw::Shadow);
    }
    break;
  case Rollback::Diag::HIDE_COPY_SLOT:
    if ((value & Rollback::Diag::HIDE_SLOT_SIGN_BIT) == 0)
    {
      value = Rollback::Diag::HIDE_NO_COPY_SLOT;
      Rollback::Diag::NoteHiddenDraw(Rollback::Diag::HiddenDraw::Copy);
    }
    break;
  default:
    break;
  }
}

void OrcaTraceMark(const Core::CPUThreadGuard& guard)
{
  Core::System& system = guard.GetSystem();
  const auto& sites = Rollback::Diag::TraceSites();
  const auto site =
      std::ranges::find(sites, HLE::CurrentHookAddress(), &Rollback::Diag::TraceSite::address);
  if (site == sites.end())
    return;
  const u32 arg = site->reads_r3 ? system.GetPPCState().gpr[3] : 0;
  Rollback::Diag::TraceEvent(Rollback::IsResimulating() ? static_cast<char>(site->kind + 32) :
                                                          site->kind,
                             system.GetCoreTiming().GetTicks(), arg);
}

void OrcaLogicStep(const Core::CPUThreadGuard& guard)
{
  // Step 5 measurement logging (log only): this hook's own time, so it is not counted as the
  // game's. Two clock reads, in an S5 fight only.
  const bool s5 = Rollback::Step5::FightOpen();
  const auto s5_from =
      s5 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  Rollback::NoteLogicStep();
  // Off unless ORCA_READ_HOLD=1: releases held disc reads before the game's own update call.
  Rollback::ReadHoldLogicStep(guard);
  Rollback::NoteLogicStepPads(guard);
  Orca::UX::ReplayPlayback::LogicStep(guard);
  OrcaTraceMark(guard);
  if (s5)
  {
    Rollback::Step5::LogicHook(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - s5_from)
                                   .count());
  }
}

// Replace hook on li r25,1 at the top of Brawl's main loop (gameplay mode): the frame boundary.
// Rollback::OnGameplayLoopTop emulates the instruction and sets npc.
void OrcaGameplayLoopTop(const Core::CPUThreadGuard& guard)
{
  if (Rollback::Diag::FrameSplit())
    Rollback::Diag::FrameMark(Rollback::Diag::FRAME_SPLIT_BOUNDARY);
  Rollback::OnGameplayLoopTop(guard);
  if (Rollback::Diag::FrameSplit())
    Rollback::Diag::FrameMark(Rollback::Diag::FRAME_SPLIT_BOUNDARY_DONE);
}

// Start hooks in the main loop's pacing (port guide G1.4). Brawl runs gameProc 0-3 times per pass
// by the VI fields elapsed (r20) and an accumulator; a session that does not rewind emulated time
// can't replay that, so while it drives the loop every pass runs exactly one step (lag slows the
// game instead).
// The one-copy rollback benchmark (TEST ONLY, ORCA_TEST_BENCH_ROLLBACK; Rollback/BenchRollback.h)
// asks for the same while it has a run open: its region loads do not rewind emulated time either.
// Bench::OneStepPerPass() is one read of a bool, false unless that switch began a run.
// 0x800172D0 mr r3,r26: before consumeFrameCounter(r20).
void OrcaPacingElapsed(const Core::CPUThreadGuard& guard)
{
  if (Rollback::LoopTop::DrivesLoop() || Rollback::Bench::OneStepPerPass())
    guard.GetSystem().GetPPCState().gpr[20] = 1;
}

// 0x8001730C lhz r3,0xF8(r23): before the accumulator update. accumulator - rate * 1 == 0, so
// exactly one gameProc call, and the accumulator is back to the rate after it.
void OrcaPacingSteps(const Core::CPUThreadGuard& guard)
{
  if (!Rollback::LoopTop::DrivesLoop() && !Rollback::Bench::OneStepPerPass())
    return;
  auto& ppc = guard.GetSystem().GetPPCState();
  ppc.gpr[20] = 1;
  const u32 app = ppc.gpr[23];
  const u16 rate = PowerPC::MMU::HostRead<u16>(guard, app + Rollback::LoopTop::APP_RATE);
  PowerPC::MMU::HostWrite<u32>(guard, rate, app + Rollback::LoopTop::APP_ACCUMULATOR);
}
}  // namespace HLE_Misc
