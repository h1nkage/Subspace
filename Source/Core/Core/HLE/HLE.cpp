// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HLE/HLE.h"

#include <algorithm>
#include <array>
#include <map>
#include <string_view>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"

#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/GeckoCode.h"
#include "Core/HLE/HLE_Misc.h"
#include "Core/HLE/HLE_OS.h"
#include "Core/HW/Memmap.h"
#include "Core/Host.h"
#include "Core/Orca/Games/Brawl/HitboxView.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/HostMusic.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/PPCSymbolDB.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/LoopTop.h"
#include "Core/System.h"

namespace HLE
{
// Map addresses to the HLE hook index
static std::map<u32, u32> s_hooked_addresses;
static u32 s_current_hook_address = 0;

// clang-format off
constexpr std::array<Hook, 47> os_patches{{
    // Placeholder, os_patches[0] is the "non-existent function" index
    {"FAKE_TO_SKIP_0",               HLE_Misc::UnimplementedFunction,       HookType::Replace, HookFlag::Generic},

    // Name doesn't matter, installed in CBoot::BootUp()
    {"HBReload",                     HLE_Misc::HBReload,                    HookType::Replace, HookFlag::Fixed},

    // Debug/OS Support
    {"OSPanic",                      HLE_OS::HLE_OSPanic,                   HookType::Replace, HookFlag::Debug},

    // This needs to be put before vprintf (because vprintf is called indirectly by this)
    {"JUTWarningConsole_f",          HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},

    {"OSReport",                     HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"DEBUGPrint",                   HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"WUD_DEBUGPrint",               HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"__DSP_debug_printf",           HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"vprintf",                      HLE_OS::HLE_GeneralDebugVPrint,        HookType::Start,   HookFlag::Debug},
    {"printf",                       HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"vdprintf",                     HLE_OS::HLE_LogVDPrint,                HookType::Start,   HookFlag::Debug},
    {"dprintf",                      HLE_OS::HLE_LogDPrint,                 HookType::Start,   HookFlag::Debug},
    {"vfprintf",                     HLE_OS::HLE_LogVFPrint,                HookType::Start,   HookFlag::Debug},
    {"fprintf",                      HLE_OS::HLE_LogFPrint,                 HookType::Start,   HookFlag::Debug},
    {"nlPrintf",                     HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"DWC_Printf",                   HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"RANK_Printf",                  HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug},
    {"puts",                         HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug}, // gcc-optimized printf?
    {"___blank",                     HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Debug}, // used for early init things (normally)
    {"__write_console",              HLE_OS::HLE_write_console,             HookType::Start,   HookFlag::Debug}, // used by sysmenu (+more?)

    {"GeckoCodehandler",             HLE_Misc::GeckoCodeHandlerICacheFlush, HookType::Start,   HookFlag::Fixed},
    {"GeckoHandlerReturnTrampoline", HLE_Misc::GeckoReturnTrampoline,       HookType::Replace, HookFlag::Fixed},
    {"AppLoaderReport",              HLE_OS::HLE_GeneralDebugPrint,         HookType::Start,   HookFlag::Fixed}, // apploader needs OSReport-like function

    {"OrcaFrameBoundary",            HLE_Misc::OrcaFrameBoundary,           HookType::Start,   HookFlag::Fixed},
    {"OrcaFrameMark",                HLE_Misc::OrcaFrameMark,               HookType::Start,   HookFlag::Fixed},
    {"OrcaOneOffCopy",               HLE_Misc::OrcaOneOffCopy,              HookType::Start,   HookFlag::Fixed},
    {"OrcaPendingCopy",              HLE_Misc::OrcaPendingCopy,             HookType::Start,   HookFlag::Fixed},
    {"OrcaLogicPhase",               HLE_Misc::OrcaLogicPhase,              HookType::Start,   HookFlag::Fixed},
    {"OrcaShadowMark",               HLE_Misc::OrcaShadowMark,              HookType::Start,   HookFlag::Fixed},
    {"OrcaPadQueue",                 HLE_Misc::OrcaPadQueue,                HookType::Start,   HookFlag::Fixed},
    {"OrcaDrawMark",                 HLE_Misc::OrcaDrawMark,                HookType::Start,   HookFlag::Fixed},
    {"OrcaResimHide",                HLE_Misc::OrcaResimHide,               HookType::Start,   HookFlag::Fixed},
    {"OrcaGameDraw",                 HLE_Misc::OrcaGameDraw,                HookType::Replace, HookFlag::Fixed},
    {"OrcaTraceMark",                HLE_Misc::OrcaTraceMark,               HookType::Start,   HookFlag::Fixed},
    {"OrcaLoopTop",                  HLE_Misc::OrcaLoopTop,                 HookType::Start,   HookFlag::Fixed},
    {"OrcaPadPass",                  HLE_Misc::OrcaPadPass,                 HookType::Start,   HookFlag::Fixed},
    {"OrcaLogicStep",                HLE_Misc::OrcaLogicStep,               HookType::Start,   HookFlag::Fixed},
    {"OrcaHitboxFrame",              HLE_Misc::OrcaHitboxFrame,             HookType::Start,   HookFlag::Fixed},
    // Gameplay-only rollback (ORCA_GAMEPLAY_ROLLBACK=1): the frame boundary at the main loop's top,
    // and one game-logic step per pass.
    {"OrcaGameplayLoopTop",          HLE_Misc::OrcaGameplayLoopTop,         HookType::Replace, HookFlag::Fixed},
    {"OrcaPacingElapsed",            HLE_Misc::OrcaPacingElapsed,           HookType::Start,   HookFlag::Fixed},
    {"OrcaPacingSteps",              HLE_Misc::OrcaPacingSteps,             HookType::Start,   HookFlag::Fixed},
    // Brawl's memcpy and __fill_mem as host code (Orca::HostMemOn).
    {"OrcaMemcpy",                   HLE_Misc::OrcaMemcpy,                  HookType::Replace, HookFlag::Fixed},
    {"OrcaFillMem",                  HLE_Misc::OrcaFillMem,                 HookType::Replace, HookFlag::Fixed},
    {"OrcaModuleEvent",              HLE_Misc::OrcaModuleEvent,             HookType::Start,   HookFlag::Fixed},
    // Brawl's music functions in a match (Orca::HostMusic, ORCA_HOST_MUSIC).
    {"OrcaHostMusic",                HLE_Misc::OrcaHostMusic,               HookType::Replace, HookFlag::Fixed},
    // "Z to save" on Brawl's results screen (Orca::UX::ResultsSave, ORCA_RESULTS_SAVE).
    {"OrcaResultsPrompt",            HLE_Misc::OrcaResultsPrompt,           HookType::Replace, HookFlag::Fixed},
    {"OrcaResultsSaveKey",           HLE_Misc::OrcaResultsSaveKey,          HookType::Replace, HookFlag::Fixed},
}};
// clang-format on

void Patch(Core::System& system, u32 addr, std::string_view func_name)
{
  auto& ppc_state = system.GetPPCState();
  auto& memory = system.GetMemory();
  auto& jit_interface = system.GetJitInterface();
  for (u32 i = 1; i < os_patches.size(); ++i)
  {
    if (os_patches[i].name == func_name)
    {
      s_hooked_addresses[addr] = i;
      ppc_state.iCache.Invalidate(memory, jit_interface, addr);
      Host_JitCacheInvalidation();
      return;
    }
  }
}

void PatchFixedFunctions(Core::System& system)
{
  // MIOS puts patch data in low MEM1 (0x1800-0x3000) for its own use.
  // Overwriting data in this range can cause the IPL to crash when launching games
  // that get patched by MIOS. See https://bugs.dolphin-emu.org/issues/11952 for more info.
  // Not applying the Gecko HLE patches means that Gecko codes will not work under MIOS,
  // but this is better than the alternative of having specific games crash.
  if (system.IsMIOS())
    return;

  // HLE jump to loader (homebrew).  Disabled when Gecko is active as it interferes with the code
  // handler
  if (!Config::AreCheatsEnabled())
  {
    Patch(system, 0x80001800, "HBReload");
    auto& memory = system.GetMemory();
    memory.CopyToEmu(0x00001804, "STUBHAXX", 8);
  }

  // Not part of the binary itself, but either we or Gecko OS might insert
  // this, and it doesn't clear the icache properly.
  Patch(system, Gecko::ENTRY_POINT, "GeckoCodehandler");
  // This has to always be installed even if cheats are not enabled because of the possibility of
  // loading a savestate where PC is inside the code handler while cheats are disabled.
  Patch(system, Gecko::HLE_TRAMPOLINE_ADDRESS, "GeckoHandlerReturnTrampoline");

  Orca::Brawl::HitboxView::Reset();
  if (!Orca::ActiveProfile() && !Orca::SessionActive() &&
      SConfig::GetInstance().GetGameID() == "RSBE01" && SConfig::GetInstance().GetRevision() == 2 &&
      system.GetMemory().Read_U32(Orca::Brawl::HitboxView::OFFLINE_FRAME_HOOK & 0x1FFFFFFF) ==
          Orca::Brawl::HitboxView::OFFLINE_FRAME_HOOK_WORD)
  {
    Patch(system, Orca::Brawl::HitboxView::OFFLINE_FRAME_HOOK, "OrcaHitboxFrame");
    NOTICE_LOG_FMT(ROLLBACK, "RSBE01: hitbox display hook at {:08x}",
                   Orca::Brawl::HitboxView::OFFLINE_FRAME_HOOK);
  }
  Rollback::LoopTop::SetInstalled(false);
  Rollback::Region::ResetReplayIoWait();
  Rollback::Region::ResetMenuIoWait();
  if (const Orca::Profile* profile = Orca::ActiveProfile(); profile && profile->frame_hook)
  {
    const u32 hook = *profile->frame_hook;
    const u32 word = system.GetMemory().Read_U32(hook & 0x1FFFFFFF);
    // Gameplay-only rollback (port guide G1.2, G1.4): one Replace hook at the main loop's top is
    // the frame boundary, in place of the profile's frame hook and OrcaLoopTop (one hook per
    // address: the later Patch would win without a word). Rev 2 code only.
    const auto code_is = [&system](u32 address, u32 expected) {
      return system.GetMemory().Read_U32(address & 0x1FFFFFFF) == expected;
    };
    // Replay playback installs the same hooks with the mode off (2026-12-21): its disc read
    // wait (Region::RunReplayIoWait) runs from the loop top. Offline the pacing hooks stay idle
    // (LoopTop::DrivesLoop needs an online session).
    const bool for_replay = Orca::UX::ReplayPlayback::Requested() && !Orca::GameplayRollback();
    const bool gameplay_loop =
        (Orca::GameplayRollback() || for_replay) && profile->game_id == "RSBE01" &&
        code_is(Rollback::LoopTop::LOOP_TOP, Rollback::LoopTop::LOOP_TOP_WORD) &&
        code_is(Rollback::LoopTop::PACING_ELAPSED, Rollback::LoopTop::PACING_ELAPSED_WORD) &&
        code_is(Rollback::LoopTop::PACING_STEPS, Rollback::LoopTop::PACING_STEPS_WORD);
    if (for_replay && !gameplay_loop)
    {
      ERROR_LOG_FMT(ROLLBACK, "{}: replay playback: the main loop's code is not rev 2's; no loop-"
                              "top hook, so no disc read wait (replays recorded in gameplay-only "
                              "rollback will drift)",
                    profile->game_id);
    }
    if (Orca::GameplayRollback() && !gameplay_loop)
    {
      ERROR_LOG_FMT(ROLLBACK, "{}: gameplay-only rollback is on, but the main loop's code is not "
                              "rev 2's; frame boundary stays at {:08x}",
                    profile->game_id, hook);
    }
    if (gameplay_loop)
    {
      Patch(system, Rollback::LoopTop::LOOP_TOP, "OrcaGameplayLoopTop");
      Patch(system, Rollback::LoopTop::PACING_ELAPSED, "OrcaPacingElapsed");
      Patch(system, Rollback::LoopTop::PACING_STEPS, "OrcaPacingSteps");
      Rollback::LoopTop::SetInstalled(true);
      NOTICE_LOG_FMT(ROLLBACK,
                     "{}: {}: frame boundary OrcaGameplayLoopTop at {:08x}, "
                     "pacing hooks at {:08x} and {:08x}; no OrcaFrameBoundary or OrcaLoopTop",
                     profile->game_id,
                     for_replay ? "replay playback (gameplay-only rollback is off)" :
                                  "gameplay-only rollback",
                     Rollback::LoopTop::LOOP_TOP,
                     Rollback::LoopTop::PACING_ELAPSED, Rollback::LoopTop::PACING_STEPS);
    }
    // A launcher profile's game isn't in RAM yet when its loader boots: install the hook now, and
    // the boundary ignores every pass until the expected instruction is there (FrameHookLive).
    else if (!profile->frame_hook_word || word == *profile->frame_hook_word ||
             profile->IsLauncher())
    {
      Patch(system, hook, "OrcaFrameBoundary");
      NOTICE_LOG_FMT(ROLLBACK, "{}: frame boundary hook at {:08x}{}", profile->game_id, hook,
                     word == profile->frame_hook_word ? "" : " (live once the game is loaded)");
      if (Rollback::Diag::FrameSplit() && hook == Rollback::Diag::FRAME_SPLIT_BOUNDARY)
      {
        for (const u32 mark : Rollback::Diag::FrameSplitMarks())
          Patch(system, mark, "OrcaFrameMark");
        NOTICE_LOG_FMT(ROLLBACK, "{}: frame split marks at {} addresses", profile->game_id,
                       Rollback::Diag::FrameSplitMarks().size());
      }
    }
    else
    {
      ERROR_LOG_FMT(ROLLBACK, "{}: expected {:08x} at {:08x}, found {:08x}; no frame boundary hook",
                    profile->game_id, *profile->frame_hook_word, hook, word);
    }
    if (profile->game_id == "RSBE01")
    {
      struct CopyHook
      {
        u32 address;
        u32 word;
        const char* hook;
      };
      static constexpr std::array<CopyHook, 3> copy_hooks{{
          {0x800E10B0, 0x9421FCA0, "OrcaOneOffCopy"},
          {0x800E8F1C, 0x9421FB30, "OrcaOneOffCopy"},
          {0x80024D6C, 0x9421FFF0, "OrcaPendingCopy"},
      }};
      int installed = 0;
      for (const CopyHook& copy_hook : copy_hooks)
      {
        if (system.GetMemory().Read_U32(copy_hook.address & 0x1FFFFFFF) != copy_hook.word)
          continue;
        Patch(system, copy_hook.address, copy_hook.hook);
        ++installed;
      }
      NOTICE_LOG_FMT(ROLLBACK, "{}: {} of {} texture copy hooks installed", profile->game_id,
                     installed, copy_hooks.size());
      if (Rollback::Diag::FrameTraceOn())
      {
        int trace_hooks = 0;
        for (const Rollback::Diag::TraceSite& trace_site : Rollback::Diag::TraceSites())
        {
          if (system.GetMemory().Read_U32(trace_site.address & 0x1FFFFFFF) != trace_site.word)
            continue;
          Patch(system, trace_site.address, "OrcaTraceMark");
          ++trace_hooks;
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: frame trace: {} of {} hooks installed", profile->game_id,
                       trace_hooks, Rollback::Diag::TraceSites().size());
      }
      static constexpr std::array<CopyHook, 3> pad_hooks{{
          {0x800171B4, 0x3B200001, "OrcaLoopTop"},
          {0x8002BA84, 0x881F0340, "OrcaPadPass"},
          {0x80017618, 0x9421FFE0, "OrcaLogicStep"},
      }};
      int pad_hooks_installed = 0;
      for (const CopyHook& pad_hook : pad_hooks)
      {
        if (system.GetMemory().Read_U32(pad_hook.address & 0x1FFFFFFF) != pad_hook.word)
          continue;
        // In gameplay mode OrcaGameplayLoopTop owns the loop top and anchors the pads itself.
        if (pad_hook.address == Rollback::LoopTop::LOOP_TOP && Rollback::LoopTop::Installed())
          continue;
        Patch(system, pad_hook.address, pad_hook.hook);
        ++pad_hooks_installed;
      }
      NOTICE_LOG_FMT(ROLLBACK, "{}: {} of {} controller and logic step hooks installed",
                     profile->game_id, pad_hooks_installed, pad_hooks.size());
      // Installed in every gameplay-rollback session: a Start hook changes no emulated timing
      // (Jit64::HLEFunction settles cycles only for exact-time hooks), and it does nothing unless
      // Rollback::SceneHidden().
      if (Orca::TestResimHide() || Orca::ResimHideOn())
      {
        static constexpr std::array<std::pair<u32, u32>, 3> hide_sites{{
            {Rollback::Diag::HIDE_SHADOW_TEST, Rollback::Diag::HIDE_SHADOW_TEST_WORD},
            {Rollback::Diag::HIDE_LAYER_TEST, Rollback::Diag::HIDE_LAYER_TEST_WORD},
            {Rollback::Diag::HIDE_COPY_SLOT, Rollback::Diag::HIDE_COPY_SLOT_WORD},
        }};
        int hide_hooks = 0;
        for (const auto& [site_address, site_word] : hide_sites)
        {
          if (system.GetMemory().Read_U32(site_address & 0x1FFFFFFF) != site_word)
            continue;
          Patch(system, site_address, "OrcaResimHide");
          ++hide_hooks;
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: scene hiding in re-run frames: {} of {} hooks installed",
                       profile->game_id, hide_hooks, hide_sites.size());
      }
      // Brawl's memcpy and __fill_mem as host code (Orca::HostMemOn). Replace hooks change
      // emulated timing: every peer needs the same setting. memset (0x8000443C) calls
      // __fill_mem, so it is covered too. Words: rev 2 main.dol.
      if (Orca::HostMemOn())
      {
        static constexpr std::array<CopyHook, 2> mem_hooks{{
            {0x80004338, 0x7C041840, "OrcaMemcpy"},   // memcpy: cmplw r4,r3
            {0x80004388, 0x28050020, "OrcaFillMem"},  // __fill_mem: cmplwi r5,32
        }};
        int mem_installed = 0;
        for (const CopyHook& mem_hook : mem_hooks)
        {
          if (system.GetMemory().Read_U32(mem_hook.address & 0x1FFFFFFF) != mem_hook.word)
            continue;
          Patch(system, mem_hook.address, mem_hook.hook);
          ++mem_installed;
        }
        NOTICE_LOG_FMT(ROLLBACK,
                       "{}: host memory functions (memcpy, __fill_mem): {} of {} hooks installed "
                       "(ORCA_HOST_MEMCPY=0 turns them off; every peer needs the same setting)",
                       profile->game_id, mem_installed, mem_hooks.size());
      }
      else if (Orca::SessionActive() && Orca::GameplayRollback())
      {
        NOTICE_LOG_FMT(ROLLBACK, "{}: host memory functions off (ORCA_HOST_MEMCPY=0)",
                       profile->game_id);
      }
      // Host-side match music (Orca/HostMusic.h): Replace hooks on sndSystem's six music
      // functions. They change emulated timing: every peer needs the same ORCA_HOST_MUSIC (it is
      // in the room's compatibility key). Words: rev 2 main.dol.
      if (Orca::HostMusic::On())
      {
        namespace HM = Orca::HostMusic;
        static constexpr std::array<std::pair<u32, u32>, 6> music_sites{{
            {HM::PLAY_BGM, HM::PLAY_BGM_WORD},
            {HM::STOP_BGM, HM::STOP_BGM_WORD},
            {HM::GET_BGM_ID, HM::GET_BGM_ID_WORD},
            {HM::PREPARE_BGM, HM::PREPARE_BGM_WORD},
            {HM::IS_PREPARED_BGM, HM::IS_PREPARED_BGM_WORD},
            {HM::START_BGM, HM::START_BGM_WORD},
        }};
        int music_hooks = 0;
        for (const auto& [site_address, site_word] : music_sites)
        {
          if (system.GetMemory().Read_U32(site_address & 0x1FFFFFFF) != site_word)
            continue;
          Patch(system, site_address, "OrcaHostMusic");
          ++music_hooks;
        }
        NOTICE_LOG_FMT(ROLLBACK,
                       "{}: host music (ORCA_HOST_MUSIC={}): {} of {} music function hooks "
                       "installed{}",
                       profile->game_id, HM::ModeText(), music_hooks, music_sites.size(),
                       music_hooks == static_cast<int>(music_sites.size()) ?
                           "" :
                           "; not all of them, so the match music stays the game's own");
        if (music_hooks != static_cast<int>(music_sites.size()))
        {
          for (const auto& [site_address, site_word] : music_sites)
            s_hooked_addresses.erase(site_address);
        }
      }
      // "Z to save" on the results screen (Orca/Games/Brawl/ResultsSave.h): both hooks or neither.
      // They skip code of the game: every peer needs them (in the room's compatibility key).
      {
        namespace RS = Orca::UX::ResultsSave;
        const u32 prompt_word = system.GetMemory().Read_U32(RS::PROMPT & 0x1FFFFFFF);
        const u32 press_word = system.GetMemory().Read_U32(RS::PRESS & 0x1FFFFFFF);
        if (RS::Decide(prompt_word, press_word))
        {
          Patch(system, RS::PROMPT, "OrcaResultsPrompt");
          Patch(system, RS::PRESS, "OrcaResultsSaveKey");
        }
      }
      // Module linking log (cost profile): Start hooks, which change no emulated timing.
      if (Rollback::Diag::CostProfile())
      {
        static constexpr std::array<std::pair<u32, u32>, 4> module_sites{{
            {Rollback::Diag::MODULE_LINK, Rollback::Diag::MODULE_LINK_WORD},
            {Rollback::Diag::MODULE_UNLINK, Rollback::Diag::MODULE_UNLINK_WORD},
            {Rollback::Diag::MODULE_RELOCATE, Rollback::Diag::MODULE_RELOCATE_WORD},
            {Rollback::Diag::MODULE_UNDO, Rollback::Diag::MODULE_UNDO_WORD},
        }};
        int module_hooks = 0;
        for (const auto& [site_address, site_word] : module_sites)
        {
          if (system.GetMemory().Read_U32(site_address & 0x1FFFFFFF) != site_word)
            continue;
          Patch(system, site_address, "OrcaModuleEvent");
          ++module_hooks;
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: module linking log: {} of {} hooks installed",
                       profile->game_id, module_hooks, module_sites.size());
      }
      NOTICE_LOG_FMT(ROLLBACK, "{}: compiled code kept across guest cache invalidations when "
                               "unchanged: {}",
                     profile->game_id,
                     Orca::KeepUnchangedCodeOn() ? "on (ORCA_KEEP_CODE=0 turns it off)" : "off");
      const int skip_test = Orca::UX::ReplayPlayback::SkipDrawTest();
      if (skip_test == 1 || (skip_test < 0 && Orca::UX::ReplayPlayback::Requested()))
      {
        int draw_hooks = 0;
        for (const u32 draw_call : Rollback::Diag::GAME_DRAW_CALLS)
        {
          if (system.GetMemory().Read_U32(draw_call & 0x1FFFFFFF) !=
              Rollback::Diag::GAME_DRAW_FIRST_WORD)
          {
            continue;
          }
          Patch(system, draw_call, "OrcaGameDraw");
          ++draw_hooks;
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: replay draw skipping: {} of {} game draw calls hooked",
                       profile->game_id, draw_hooks, Rollback::Diag::GAME_DRAW_CALLS.size());
      }
      if (Rollback::Diag::PhaseTimes() || Orca::TestNoAccurateNans())
      {
        NOTICE_LOG_FMT(ROLLBACK, "{}: accurate NaNs {}", profile->game_id,
                       Config::Get(Config::MAIN_ACCURATE_NANS) ? "on" : "off");
      }
      if (Rollback::Diag::PhaseTimes())
      {
        const bool found =
            system.GetMemory().Read_U32(Rollback::Diag::LOGIC_PHASE_START & 0x1FFFFFFF) ==
                Rollback::Diag::LOGIC_PHASE_START_WORD &&
            system.GetMemory().Read_U32(Rollback::Diag::LOGIC_PHASES_DONE & 0x1FFFFFFF) ==
                Rollback::Diag::LOGIC_PHASES_DONE_WORD;
        if (found)
        {
          Patch(system, Rollback::Diag::LOGIC_PHASE_START, "OrcaLogicPhase");
          Patch(system, Rollback::Diag::LOGIC_PHASES_DONE, "OrcaLogicPhase");
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: logic phase timers {}", profile->game_id,
                       found ? "installed" : "not installed (unexpected code)");
        const bool shadow_found =
            system.GetMemory().Read_U32(Rollback::Diag::SHADOW_PASS_START & 0x1FFFFFFF) ==
                Rollback::Diag::SHADOW_PASS_START_WORD &&
            system.GetMemory().Read_U32(Rollback::Diag::SHADOW_PASS_DONE & 0x1FFFFFFF) ==
                Rollback::Diag::SHADOW_PASS_DONE_WORD;
        if (shadow_found)
        {
          Patch(system, Rollback::Diag::SHADOW_PASS_START, "OrcaShadowMark");
          Patch(system, Rollback::Diag::SHADOW_PASS_DONE, "OrcaShadowMark");
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: shadow pass timer {}", profile->game_id,
                       shadow_found ? "installed" : "not installed (unexpected code)");
        const bool pad_queue_found =
            system.GetMemory().Read_U32(Rollback::Diag::PAD_QUEUE_READ & 0x1FFFFFFF) ==
            Rollback::Diag::PAD_QUEUE_READ_WORD;
        if (pad_queue_found)
          Patch(system, Rollback::Diag::PAD_QUEUE_READ, "OrcaPadQueue");
        NOTICE_LOG_FMT(ROLLBACK, "{}: pad queue counter {}", profile->game_id,
                       pad_queue_found ? "installed" : "not installed (unexpected code)");
        int draw_hooks = 0;
        for (const Rollback::Diag::DrawHookSite& site : Rollback::Diag::DrawHookSites())
        {
          if (system.GetMemory().Read_U32(site.address & 0x1FFFFFFF) != site.word)
            continue;
          Patch(system, site.address, "OrcaDrawMark");
          ++draw_hooks;
        }
        NOTICE_LOG_FMT(ROLLBACK, "{}: draw timers: {} of {} installed", profile->game_id,
                       draw_hooks, Rollback::Diag::DrawHookSites().size());
      }
    }
  }
}

void PatchFunctions(Core::System& system)
{
  auto& power_pc = system.GetPowerPC();
  auto& ppc_state = power_pc.GetPPCState();
  auto& memory = system.GetMemory();
  auto& jit_interface = system.GetJitInterface();
  auto& ppc_symbol_db = power_pc.GetSymbolDB();

  // Remove all hooks that aren't fixed address hooks
  for (auto i = s_hooked_addresses.begin(); i != s_hooked_addresses.end();)
  {
    if (os_patches[i->second].flags != HookFlag::Fixed)
    {
      ppc_state.iCache.Invalidate(memory, jit_interface, i->first);
      i = s_hooked_addresses.erase(i);
    }
    else
    {
      ++i;
    }
  }

  for (u32 i = 1; i < os_patches.size(); ++i)
  {
    // Fixed hooks don't map to symbols
    if (os_patches[i].flags == HookFlag::Fixed)
      continue;

    for (const auto& symbol : ppc_symbol_db.GetSymbolsFromName(os_patches[i].name))
    {
      for (u32 addr = symbol->address; addr < symbol->address + symbol->size; addr += 4)
      {
        s_hooked_addresses[addr] = i;
        ppc_state.iCache.Invalidate(memory, jit_interface, addr);
      }
      INFO_LOG_FMT(OSHLE, "Patching {} {:08x}", os_patches[i].name, symbol->address);
    }
  }

  Host_JitCacheInvalidation();
}

void Clear()
{
  s_hooked_addresses.clear();
}

void Reload(Core::System& system)
{
  Clear();
  PatchFixedFunctions(system);
  PatchFunctions(system);
}

void Execute(const Core::CPUThreadGuard& guard, u32 current_pc, u32 hook_index)
{
  hook_index &= 0xFFFFF;
  if (hook_index > 0 && hook_index < os_patches.size())
  {
    s_current_hook_address = current_pc;
    os_patches[hook_index].function(guard);
  }
  else
  {
    PanicAlertFmt("HLE system tried to call an undefined HLE function {}.", hook_index);
  }
}

void ExecuteFromJIT(u32 current_pc, u32 hook_index, Core::System& system)
{
  ASSERT(Core::IsCPUThread());
  Core::CPUThreadGuard guard(system);
  Execute(guard, current_pc, hook_index);
}

u32 CurrentHookAddress()
{
  return s_current_hook_address;
}

u32 GetHookByAddress(u32 address)
{
  auto iter = s_hooked_addresses.find(address);
  return (iter != s_hooked_addresses.end()) ? iter->second : 0;
}

u32 GetHookByFunctionAddress(PPCSymbolDB& ppc_symbol_db, u32 address)
{
  const u32 index = GetHookByAddress(address);
  // Fixed hooks use a fixed address and don't patch the whole function
  if (index == 0 || os_patches[index].flags == HookFlag::Fixed)
    return index;

  const Common::Symbol* const symbol = ppc_symbol_db.GetSymbolFromAddr(address);
  return (symbol && symbol->address == address) ? index : 0;
}

const char* GetHookNameByIndex(u32 index)
{
  return os_patches[index].name;
}

HookType GetHookTypeByIndex(u32 index)
{
  return os_patches[index].type;
}

HookFlag GetHookFlagsByIndex(u32 index)
{
  return os_patches[index].flags;
}

TryReplaceFunctionResult TryReplaceFunction(PPCSymbolDB& ppc_symbol_db, u32 address,
                                            PowerPC::CoreMode mode)
{
  const u32 hook_index = GetHookByFunctionAddress(ppc_symbol_db, address);
  if (hook_index == 0)
    return {};

  const HookType type = GetHookTypeByIndex(hook_index);
  if (type != HookType::Start && type != HookType::Replace)
    return {};

  const HookFlag flags = GetHookFlagsByIndex(hook_index);
  if (!IsEnabled(flags, mode))
    return {};

  return {type, hook_index};
}

bool IsEnabled(HookFlag flag, PowerPC::CoreMode mode)
{
  return flag != HLE::HookFlag::Debug || Config::IsDebuggingEnabled() ||
         mode == PowerPC::CoreMode::Interpreter;
}

u32 UnPatch(Core::System& system, std::string_view patch_name)
{
  const auto patch = std::ranges::find(os_patches, patch_name, &Hook::name);
  if (patch == std::end(os_patches))
    return 0;

  auto& power_pc = system.GetPowerPC();
  auto& ppc_state = power_pc.GetPPCState();
  auto& memory = system.GetMemory();
  auto& jit_interface = system.GetJitInterface();

  if (patch->flags == HookFlag::Fixed)
  {
    const u32 patch_idx = static_cast<u32>(std::distance(os_patches.begin(), patch));
    u32 addr = 0;
    // Reverse search by OSPatch key instead of address
    for (auto i = s_hooked_addresses.begin(); i != s_hooked_addresses.end();)
    {
      if (i->second == patch_idx)
      {
        addr = i->first;
        ppc_state.iCache.Invalidate(memory, jit_interface, i->first);
        i = s_hooked_addresses.erase(i);
      }
      else
      {
        ++i;
      }
    }
    Host_JitCacheInvalidation();
    return addr;
  }

  const auto symbols = power_pc.GetSymbolDB().GetSymbolsFromName(patch_name);
  if (!symbols.empty())
  {
    const Common::Symbol* const symbol = symbols.front();
    for (u32 addr = symbol->address; addr < symbol->address + symbol->size; addr += 4)
    {
      s_hooked_addresses.erase(addr);
      ppc_state.iCache.Invalidate(memory, jit_interface, addr);
    }
    Host_JitCacheInvalidation();
    return symbol->address;
  }

  return 0;
}

u32 UnpatchRange(Core::System& system, u32 start_addr, u32 end_addr)
{
  auto& ppc_state = system.GetPPCState();
  auto& memory = system.GetMemory();
  auto& jit_interface = system.GetJitInterface();

  u32 count = 0;

  auto i = s_hooked_addresses.lower_bound(start_addr);
  while (i != s_hooked_addresses.end() && i->first < end_addr)
  {
    INFO_LOG_FMT(OSHLE, "Unpatch HLE hooks [{:08x};{:08x}): {} at {:08x}", start_addr, end_addr,
                 os_patches[i->second].name, i->first);
    ppc_state.iCache.Invalidate(memory, jit_interface, i->first);
    i = s_hooked_addresses.erase(i);
    count += 1;
  }
  Host_JitCacheInvalidation();

  return count;
}

bool NeedsExactTime(u32 hook_index)
{
  if (hook_index >= os_patches.size())
    return false;
  const std::string_view name = os_patches[hook_index].name;
  return name == "OrcaFrameBoundary" || name == "OrcaGameplayLoopTop";
}
}  // namespace HLE
