// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/UX.h"

#include <chrono>
#include <cstdlib>
#include <utility>
#include <vector>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/Orca/Engine/Module.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Generic/GenericModule.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Sandbox.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/LoadCover.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/Rumble.h"
#include "Core/Rollback/InputGate.h"

namespace Orca::UX
{
namespace
{
constexpr int QUEUED_COVER_LIMIT_FRAMES = 60 * 120;
}

void SetGameDisc(std::string path)
{
  Kit::SetGameDisc(std::move(path));
}

void Init()
{
  StartControllerStreamFromEnvironment();
  Orca::Events::SetLocalPadSource([](int ordinal, bool for_frame) { return LocalPad(ordinal, for_frame); });
  Orca::Events::SetInputAgeSource([] { return GetInputAge(); });
  InitOverlay();
  if (const std::string replay = Orca::GetEnv("ORCA_REPLAY_PLAY"); !replay.empty())
  {
    std::string error;
    if (!ReplayPlayback::SetPending(replay, &error))
    {
      // A room's feed socket (ReplayPlayback.cpp). Its URL holds the watch ticket, which is never
      // written to a log: nothing past the '?' is shown.
      const bool socket = replay.starts_with("ws://") || replay.starts_with("wss://") ||
                          replay.starts_with("watch:");
      const std::string shown = socket ? replay.substr(0, replay.find('?')) : replay;
      ERROR_LOG_FMT(ROLLBACK, "Replay playback: {} can't be played: {}", shown, error);
      if (socket)
      {
        // Without its feed this process has nothing to show: it must not go on as an ordinary
        // game. Init can't return a failure, so the error is reported (exit code 1 from
        // Status::Finish) and a stop is queued, which the main loop runs as soon as it starts
        // (the way a lost graphics device ends a run, GpuLost.cpp). A replay file that can't be
        // read keeps its old behaviour.
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: WATCH FAILED: the feed of {} did not start "
                                 "({}); this process stops as soon as its main loop runs and "
                                 "exits with code 1; it does not run the game",
                       shown, error);
        Orca::Status::Error("internal", "Subspace couldn't open that game to watch.");
        Core::QueueHostJob([](Core::System& system) {
          NOTICE_LOG_FMT(ROLLBACK, "Replay playback: WATCH FAILED: the stop request is running");
          Core::Stop(system);
        });
      }
    }
  }
  else if (Orca::GetEnv("ORCA_FRIENDS_HOST") == "1")
  {
    LoadCover::Begin("Host session opened.", 0,
                     std::string(LoadCover::SPINNER) + "Waiting on response...!");
  }
  else if (Orca::GetEnv("ORCA_QUEUED_MATCH") == "1")
  {
    LoadCover::Begin("Queued match found.", QUEUED_COVER_LIMIT_FRAMES,
                     std::string(LoadCover::SPINNER) +
                         (Orca::GetEnv("ORCA_JOIN") == "1" ? "Loading...!" :
                                                             "Waiting on response...!"));
  }
  Rollback::InputGate::SetSource([](const Core::CPUThreadGuard& guard) {
    Orca::Mod::RefreshGuards(guard);
    Orca::Engine::Module* module = Orca::Engine::ActiveModule();
    return module ? module->Masks(guard) : Rollback::InputGate::Masks{};
  });
  Rollback::InputGate::SetLatch(
      [](const Core::CPUThreadGuard& guard,
         const std::array<std::optional<GCPadStatus>, Rollback::InputGate::PORTS>& raw) {
        Orca::Mod::RefreshGuards(guard);
        if (Orca::Engine::Module* module = Orca::Engine::ActiveModule())
          module->Latch(guard, raw);
      });
  Orca::Events::SetUXCompatVersion(kCompatVersion);
  Orca::Events::SetFrameCallback([](const Core::CPUThreadGuard& guard, int frame, bool resimulating,
                                    const std::vector<Orca::Events::PortInfo>& ports, bool alone) {
    static bool s_logged = false;
    if (!std::exchange(s_logged, true))
      NOTICE_LOG_FMT(ROLLBACK, "Orca UX: frame hook live at frame {}", frame);
    Orca::Mod::RefreshGuards(guard, frame);
    ApplyGamePatches(guard);
    if (Orca::Engine::Module* module = Orca::Engine::ActiveModule())
      module->OnBoundary(guard, frame, resimulating, ports, alone);
    ApplyToggledGamePatches(guard);
  });
  Orca::Events::SetStallCallback([](int stalled_ms) {
    RepresentDuringStall(stalled_ms);
    Rumble::Stall(stalled_ms);
  });
  Orca::Events::SetBoundaryCallback([](bool shown, double game_held_ms, int game_held_frames) {
    FrameBoundary(shown, game_held_ms, game_held_frames);
  });
  Orca::Events::SetPlugInCallback([](int frame, const std::vector<Orca::Events::PortInfo>& ports) {
    const double now = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    Overlay().OnPorts(frame, ports, now);
  });
}

void SelectModule(const Profile* profile)
{
#ifdef ORCA_BUNDLE_TRUST_TEST_KEY
  constexpr bool test_build = true;
#else
  constexpr bool test_build = false;
#endif
  if (!profile)
    Orca::Engine::SetModule(nullptr);
  else if (GenericModuleEligible(profile, Mod::ResolvedKind().value_or(Mod::BundleKind::None),
                                 Sandbox::Jailed(), test_build))
    Orca::Engine::SetModule(&Generic());
  else
    Orca::Engine::SetModule(&Builtin());
}

Orca::Engine::Module& Game()
{
  if (Orca::Engine::Module* module = Orca::Engine::ActiveModule())
    return *module;
  return Builtin();
}

void Shutdown()
{
  Rumble::Halt();
  Rollback::InputGate::SetSource({});
  Rollback::InputGate::SetLatch({});
  Orca::Events::SetStallCallback({});
  Orca::Events::SetBoundaryCallback({});
  Orca::Events::SetFrameCallback({});
  Orca::Events::SetPlugInCallback({});
  Orca::Events::SetLocalPadSource({});
  Orca::Events::SetInputAgeSource({});
  if (Orca::Engine::Module* module = Orca::Engine::ActiveModule())
  {
    const Orca::Engine::WriteCounts writes = Orca::Engine::Writes();
    NOTICE_LOG_FMT(ROLLBACK, "Orca: module {} made {} guest writes, {} outside its regions",
                   module->Id(), writes.writes, writes.outside);
  }
  SelectModule(nullptr);
  ShutdownOverlay();
  StopControllerStream();
}
}
