// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HLE/HLE_Misc.h"

#include <cstdlib>

#include "Core/HLE/HLE.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Rollback.h"

#include "Common/CommonTypes.h"
#include "Core/Core.h"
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
  static const bool off = [] {
    const char* env = std::getenv("ORCA_TEST_NO_COPY_DRAW");
    return env && *env == '1';
  }();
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

void OrcaPendingCopy(const Core::CPUThreadGuard& guard)
{
  if (!Rollback::DrawingSkipped())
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
}  // namespace HLE_Misc
