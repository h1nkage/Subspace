// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HLE/HLE_Misc.h"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <unordered_map>

#include "Core/HLE/HLE.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/HitboxView.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Rollback.h"

#include "Common/CommonTypes.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/GeckoCode.h"
#include "Core/HW/CPU.h"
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
  Rollback::NoteLogicStep();
  Orca::UX::ReplayPlayback::LogicStep(guard);
  OrcaTraceMark(guard);
}
}  // namespace HLE_Misc
