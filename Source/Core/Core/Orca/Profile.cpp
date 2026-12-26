// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Profile.h"

#include "Core/Orca/HostMusic.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/Probe.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <sstream>

#include <cctype>

#include <fmt/format.h>
#include <xxh3.h>

#include "Common/CPUDetect.h"
#include "Common/CommonFuncs.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#ifdef USE_RETRO_ACHIEVEMENTS
#include "Core/Config/AchievementSettings.h"
#endif
#include "Core/Config/FreeLookSettings.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SYSCONFSettings.h"
#include "Core/Config/SessionSettings.h"
#include "Core/Config/WiimoteSettings.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/HW/HSP/HSP_Device.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/HW/Sram.h"
#include "Core/HW/Wiimote.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/BootPhase.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Disc.h"
#include "Core/Orca/Session/Session.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "DiscIO/Volume.h"
#include "DiscIO/VolumeDisc.h"
#include "VideoCommon/VideoConfig.h"

namespace Orca
{
namespace
{
bool EnvIs(const char* name, const char* value)
{
  return GetEnv(name) == value;
}

bool ParseNumber(const std::string& text, u32* out)
{
  if (text.starts_with("0x") || text.starts_with("0X"))
    return TryParse(text, out, 16);
  return TryParse(text, out, 10);
}

template <typename F>
void ForEachUniversalSetting(F&& f)
{
  f(Config::MAIN_CPU_THREAD, !TestSingleCore());
  f(Config::MAIN_GPU_DETERMINISM_MODE, std::string("fake-completion"));
  f(Config::MAIN_CPU_CORE, TestCpuCore().value_or(PowerPC::DefaultCPUCore()));
  f(Config::MAIN_OVERCLOCK_ENABLE, false);
  f(Config::MAIN_OVERCLOCK, 1.0f);
  f(Config::MAIN_VI_OVERCLOCK_ENABLE, false);
  f(Config::MAIN_MMU, false);
  f(Config::MAIN_FASTMEM, Config::MAIN_FASTMEM.GetDefaultValue());
  f(Config::MAIN_ACCURATE_NANS, !TestNoAccurateNans());
  f(Config::MAIN_ACCURATE_FMADDS, Config::MAIN_ACCURATE_FMADDS.GetDefaultValue());
  f(Config::MAIN_FPRF, false);
  f(Config::MAIN_FLOAT_EXCEPTIONS, false);
  f(Config::MAIN_DIVIDE_BY_ZERO_EXCEPTIONS, false);
  f(Config::MAIN_DISABLE_ICACHE, false);
  f(Config::MAIN_ACCURATE_CPU_CACHE, false);
  f(Config::MAIN_JIT_FOLLOW_BRANCH, Config::MAIN_JIT_FOLLOW_BRANCH.GetDefaultValue());
  f(Config::MAIN_SYNC_ON_SKIP_IDLE, Config::MAIN_SYNC_ON_SKIP_IDLE.GetDefaultValue());
  f(Config::SESSION_USE_FMA, cpu_info.bFMA);
  f(Config::MAIN_RAM_OVERRIDE_ENABLE, false);
  f(Config::MAIN_PAUSE_ON_FOCUS_LOST, false);
  f(Config::MAIN_ANALYTICS_ENABLED, false);
  f(Config::MAIN_CUSTOM_RTC_ENABLE, true);
  f(Config::MAIN_CUSTOM_RTC_VALUE, 1735689600u);
  f(Config::MAIN_DSP_HLE, true);
  f(Config::MAIN_FAST_DISC_SPEED, true);
  f(Config::MAIN_SKIP_IPL, true);
  f(Config::SESSION_LOAD_IPL_DUMP, false);
  f(Config::MAIN_ENABLE_CHEATS, false);
  f(Config::MAIN_WII_SD_CARD, false);
  f(Config::MAIN_ALLOW_SD_WRITES, false);
  f(Config::MAIN_WII_SD_CARD_ENABLE_FOLDER_SYNC, false);
  f(Config::MAIN_BLUETOOTH_PASSTHROUGH_ENABLED, false);
  f(Config::MAIN_WII_KEYBOARD, false);
  f(Config::MAIN_USB_PASSTHROUGH_DEVICES, std::string());
  f(Config::MAIN_OVERRIDE_REGION_SETTINGS, true);
  f(Config::MAIN_FALLBACK_REGION, DiscIO::Region::NTSC_U);
  f(Config::MAIN_GC_LANGUAGE, 0);
  f(Config::MAIN_WII_WIILINK_ENABLE, false);
  f(Config::MAIN_EMULATE_SKYLANDER_PORTAL, false);
  f(Config::MAIN_EMULATE_INFINITY_BASE, false);
  f(Config::MAIN_EMULATE_WII_SPEAK, false);
  for (const auto& mic : Config::MAIN_EMULATE_LOGITECH_MIC)
    f(mic, false);
  for (const auto slot : {ExpansionInterface::Slot::A, ExpansionInterface::Slot::B,
                          ExpansionInterface::Slot::SP1})
  {
    f(Config::GetInfoForEXIDevice(slot), ExpansionInterface::EXIDeviceType::None);
  }
#ifdef USE_RETRO_ACHIEVEMENTS
  f(Config::RA_HARDCORE_ENABLED, false);
#endif

  f(Config::SYSCONF_LANGUAGE, 1u);
  f(Config::SYSCONF_COUNTRY, 49u);
  f(Config::SYSCONF_WIDESCREEN, true);
  f(Config::SYSCONF_PROGRESSIVE_SCAN, true);
  f(Config::SYSCONF_PAL60, false);
  f(Config::SYSCONF_SOUND_MODE, 1u);

  const bool four = TestPads() == 4 || Online::Enabled();
  f(Config::GetInfoForSIDevice(0), SerialInterface::SIDEVICE_GC_CONTROLLER);
  f(Config::GetInfoForSIDevice(1), SerialInterface::SIDEVICE_GC_CONTROLLER);
  f(Config::GetInfoForSIDevice(2),
    four ? SerialInterface::SIDEVICE_GC_CONTROLLER : SerialInterface::SIDEVICE_NONE);
  f(Config::GetInfoForSIDevice(3),
    four ? SerialInterface::SIDEVICE_GC_CONTROLLER : SerialInterface::SIDEVICE_NONE);
  for (int i = 0; i < 5; ++i)
    f(Config::GetInfoForWiimoteSource(i), WiimoteSource::None);

  f(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM, true);
  f(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM, true);
  f(Config::GFX_HACK_DISABLE_COPY_TO_VRAM, false);
  f(Config::GFX_HACK_DEFER_EFB_COPIES, true);
  f(Config::GFX_HACK_IMMEDIATE_XFB, true);
  f(Config::MAIN_SMOOTH_EARLY_PRESENTATION, !EnvIs("ORCA_TEST_NO_PRESENT_HOLD", "1"));
  f(Config::MAIN_PRECISION_FRAME_TIMING, true);
  f(Config::GFX_VSYNC, false);
  f(Config::GFX_VERTEX_LOADER_TYPE, VertexLoaderType::Native);
  f(Config::GFX_HACK_EFB_ACCESS_ENABLE, false);
  f(Config::GFX_HACK_BBOX_ENABLE, false);
  f(Config::GFX_HACK_EFB_EMULATE_FORMAT_CHANGES, false);
  f(Config::GFX_PERF_QUERIES_ENABLE, false);
  f(Config::GFX_MODS_ENABLE, false);
  f(Config::GFX_HIRES_TEXTURES, true);
  f(Config::GFX_WAIT_FOR_SHADERS_BEFORE_STARTING, true);

  f(Config::MAIN_GDB_PORT, -1);
  f(Config::MAIN_GDB_SOCKET, std::string());
  f(Config::MAIN_ENABLE_DEBUGGING, false);
  for (const Config::Info<bool>* jit_off :
       {&Config::MAIN_DEBUG_JIT_OFF, &Config::MAIN_DEBUG_JIT_LOAD_STORE_OFF,
        &Config::MAIN_DEBUG_JIT_LOAD_STORE_LXZ_OFF, &Config::MAIN_DEBUG_JIT_LOAD_STORE_LWZ_OFF,
        &Config::MAIN_DEBUG_JIT_LOAD_STORE_LBZX_OFF,
        &Config::MAIN_DEBUG_JIT_LOAD_STORE_FLOATING_OFF,
        &Config::MAIN_DEBUG_JIT_LOAD_STORE_PAIRED_OFF, &Config::MAIN_DEBUG_JIT_FLOATING_POINT_OFF,
        &Config::MAIN_DEBUG_JIT_INTEGER_OFF, &Config::MAIN_DEBUG_JIT_PAIRED_OFF,
        &Config::MAIN_DEBUG_JIT_SYSTEM_REGISTERS_OFF, &Config::MAIN_DEBUG_JIT_BRANCH_OFF,
        &Config::MAIN_DEBUG_JIT_REGISTER_CACHE_OFF, &Config::MAIN_DEBUG_JIT_ENABLE_PROFILING})
  {
    f(*jit_off, false);
  }
  f(Config::MAIN_PAUSE_ON_PANIC, false);
  f(Config::MAIN_LOW_DCBZ_HACK, false);
  f(Config::MAIN_PAGE_TABLE_FASTMEM, Config::MAIN_PAGE_TABLE_FASTMEM.GetDefaultValue());
  f(Config::MAIN_FASTMEM_ARENA, Config::MAIN_FASTMEM_ARENA.GetDefaultValue());
  f(Config::MAIN_LARGE_ENTRY_POINTS_MAP, Config::MAIN_LARGE_ENTRY_POINTS_MAP.GetDefaultValue());
  f(Config::MAIN_OVERRIDE_BOOT_IOS, -1);
  f(Config::MAIN_HSP_DEVICE, HSP::HSPDeviceType::None);
  f(Config::MAIN_EMULATION_SPEED, 1.0f);
  f(Config::MAIN_RUSH_FRAME_PRESENTATION, Config::MAIN_RUSH_FRAME_PRESENTATION.GetDefaultValue());
  f(Config::MAIN_MAX_FALLBACK, Config::MAIN_MAX_FALLBACK.GetDefaultValue());
  f(Config::MAIN_TIMING_VARIANCE, Config::MAIN_TIMING_VARIANCE.GetDefaultValue());
  f(Config::MAIN_CORRECT_TIME_DRIFT, Config::MAIN_CORRECT_TIME_DRIFT.GetDefaultValue());
  f(Config::GFX_HACK_CAP_IMMEDIATE_XFB, false);
  f(Config::MAIN_AUDIO_BUFFER_SIZE, Config::MAIN_AUDIO_BUFFER_SIZE.GetDefaultValue());
  f(Config::GFX_HACK_VERTEX_ROUNDING, false);
  f(Config::GFX_WIDESCREEN_HACK, false);
  f(Config::GFX_ASPECT_RATIO, AspectMode::Auto);
  f(Config::GFX_DISABLE_FOG, false);
  f(Config::GFX_ENABLE_WIREFRAME, false);
  f(Config::GFX_TEXFMT_OVERLAY_ENABLE, false);
  f(Config::FREE_LOOK_ENABLED, false);
}

template <typename T>
std::optional<T> BelowForced(const Config::Info<T>& info)
{
  for (const Config::LayerType type :
       {Config::LayerType::Movie, Config::LayerType::LocalGame, Config::LayerType::GlobalGame,
        Config::LayerType::CommandLine, Config::LayerType::Base})
  {
    const std::shared_ptr<Config::Layer> layer = Config::GetLayer(type);
    if (!layer)
      continue;
    if (const std::optional<std::string> text = layer->Get<std::string>(info.GetLocation()))
      return Config::detail::TryParse<T>(*text).value_or(info.GetDefaultValue());
  }
  return std::nullopt;
}

class ForcedConfigLoader final : public Config::ConfigLayerLoader
{
public:
  explicit ForcedConfigLoader(Profile profile)
      : ConfigLayerLoader(Config::LayerType::Netplay), m_profile(std::move(profile))
  {
    const std::optional<ShaderCompilationMode> mode =
        BelowForced(Config::GFX_SHADER_COMPILATION_MODE);
    m_shader_mode = mode && SessionShaderModeAllowed(*mode) ?
                        *mode :
                        ShaderCompilationMode::AsynchronousUberShaders;
    const std::optional<int> threads = BelowForced(Config::GFX_SHADER_COMPILER_THREADS);
    m_shader_threads = threads && SessionShaderThreadsAllowed(*threads) ? *threads : -1;
  }

  void Load(Config::Layer* layer) override
  {
    ForEachUniversalSetting([layer](const auto& info, auto value) { layer->Set(info, value); });
    layer->Set(Config::GFX_SHADER_COMPILATION_MODE, m_shader_mode);
    layer->Set(Config::GFX_SHADER_COMPILER_THREADS, m_shader_threads);
    for (const auto& [location, value] : m_profile.forced)
      layer->Set(location, value);
    if (!m_profile.sd_image_path.empty())
      layer->Set(Config::MAIN_WII_SD_CARD_IMAGE_PATH, m_profile.sd_image_path);
  }

  void Save(Config::Layer*) override {}

private:
  Profile m_profile;
  ShaderCompilationMode m_shader_mode = ShaderCompilationMode::AsynchronousUberShaders;
  int m_shader_threads = -1;
};
}

std::string GetEnv(const char* name)
{
  const std::string_view key = name;
  const bool test_switch =
      (key.starts_with("ORCA_TEST_") && key != "ORCA_TEST_DEV_GAME" && key != "ORCA_TEST_PLAYER") ||
      key == "ORCA_INPUT" || key == "ORCA_FIGHT_SNAP" || key == "ORCA_LATE_INPUT";
  if (test_switch && UX::TestSwitchesBlocked())
    return {};
#ifdef _WIN32
  const wchar_t* value = _wgetenv(UTF8ToWString(name).c_str());
  return value ? WStringToUTF8(value) : std::string();
#else
  const char* value = std::getenv(name);
  return value ? value : std::string();
#endif
}

bool SessionActive()
{
  return Mod::LocalPackRequested() || EnvIs("ORCA_SESSION", "1");
}

bool HarnessInputActive()
{
  return !GetEnv("ORCA_INPUT").empty() || EnvIs("ORCA_TEST_COMMANDS", "1");
}

std::string HarnessReport(std::string json)
{
  if (HarnessInputActive() && !json.empty() && json.back() == '}')
    json.insert(json.size() - 1, ",\"harness\":true");
  return json;
}

int TestPads()
{
  return SessionActive() && EnvIs("ORCA_TEST_PADS", "4") ? 4 : 0;
}

bool TestSkipRender()
{
  return SessionActive() && EnvIs("ORCA_TEST_SKIP_RENDER", "1");
}

bool TestSingleCore()
{
  return SessionActive() && EnvIs("ORCA_TEST_SINGLE_CORE", "1");
}

bool TestNoAccurateNans()
{
  return SessionActive() && EnvIs("ORCA_TEST_ACCURATE_NANS", "0");
}

bool TestResimHide()
{
  return SessionActive() && EnvIs("ORCA_TEST_RESIM_HIDE", "1");
}

bool ResimHideOn()
{
  return SessionActive() && GameplayRollback() && !EnvIs("ORCA_RESIM_HIDE", "0");
}

// Read once: the JIT asks on every guest invalidation.
bool KeepUnchangedCodeOn()
{
  static const bool on = SessionActive() && GameplayRollback() && !EnvIs("ORCA_KEEP_CODE", "0");
  return on;
}

bool HostMemOn()
{
  static const bool on = SessionActive() && GameplayRollback() && !EnvIs("ORCA_HOST_MEMCPY", "0");
  return on;
}

bool SoundRollbackOn()
{
  return SessionActive() && GameplayRollback() && !EnvIs("ORCA_SOUND_ROLLBACK", "0") &&
         HostMusic::GetMode() == HostMusic::Mode::Host;
}

// The read hold (2026-12-23; on by default since 2026-12-26, ORCA_READ_HOLD=0 turns it off) and the
// console-speed pre-fight load (off unless its switch is set). On, each is also in the
// compatibility key (Online.cpp UniversalKeyParts). Read once. Not tied to
// SessionActive(): the key is built before a session exists.
//
// ReadHoldOnFor: the rule of ReadHoldOn below from plain values, in one place: ReadHoldOn and
// ReadHoldSwitchNote both call it, and so do the unit tests. `switch_text` is the value of
// ORCA_READ_HOLD ("" when not set): only "0" turns it off, as with ORCA_MENU_IO_WAIT.
// `idle_rollback`: whether ORCA_TEST_IDLE_ROLLBACK is 1.
bool ReadHoldOnFor(bool gameplay_rollback, const std::string& switch_text, bool idle_rollback)
{
  if (!gameplay_rollback || switch_text == "0")
    return false;
  // The idle-rollback test switch can load a snapshot while a file IO wait is open; the hold
  // is not built for that.
  if (idle_rollback)
    return false;
  return true;
}

bool ReadHoldOn()
{
  static const bool on = [] {
    // Read in the order and under the conditions of before: GameplayRollback() first, the
    // idle-rollback test switch only when the hold is not off already.
    const bool gameplay_rollback = GameplayRollback();
    const std::string switch_text = GetEnv("ORCA_READ_HOLD");
    const bool asked = ReadHoldOnFor(gameplay_rollback, switch_text, false);
    const bool idle_rollback = asked && EnvIs("ORCA_TEST_IDLE_ROLLBACK", "1");
    const bool hold_on = ReadHoldOnFor(gameplay_rollback, switch_text, idle_rollback);
    // Turned off by the idle-rollback switch alone.
    if (asked && !hold_on)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Read hold: FAIL-SAFE: off for this run: the read hold is not "
                               "supported with ORCA_TEST_IDLE_ROLLBACK=1");
    }
    return hold_on;
  }();
  return on;
}

// READ_HOLD_FRAMES_DEFAULT (Profile.h) is 86 since 2026-12-26 (108 before).
//
// What a value of ORCA_READ_HOLD_FRAMES means, from the text alone (2026-12-24: the rule of
// ReadHoldFrames and ReadHoldFramesBad below, unchanged, in one place the unit tests can call).
// The owner's choice (2026-12-26, "full swap lowered to 92"): one length for every held load, 86
// frames, so a Zelda/Sheik change takes 92 frames from start to end (the game's own 6 follow the
// hold) and a Pokemon Trainer switch 93. One fixed value: no range, no size rule by default. The
// size rule stays reachable for tests with ORCA_READ_HOLD_FRAMES=size.
//
// An event above the size rule's 86: the rule (GameplayRegion.cpp ReadHoldSizeFrames,
// 10 + 9 per MiB rounded up) gives more than 86 only when the files of one event (the reads of
// one request frame, added up) hold more than 76/9 MiB = 8,854,641 bytes (8.44 MiB); the
// largest event seen so far is 4.5 MiB. Such an event is still held 86 frames, like any other:
// the fixed value replaces the size rule (ReadHoldFramesFor), nothing is lengthened. What
// ReadHoldAfterWait does besides is count it in the fight's totals ("event(s) with a set N below
// the size rule") and log one NOTICE line a fight ("the set value N 86 is below the size
// rule's ..."). Live play does not depend on it (RunIoWait has physically finished the read
// before the hold starts counting). The recording does: its replay note comes 86 records after
// the request, which a console-speed player may reach before it has read the file; this build's
// playback reads the file to the end first (RunReplayIoWait), older builds play such a
// recording one frame early there.
ReadHoldFramesSetting ParseReadHoldFrames(const std::string& value)
{
  if (value.empty())
    return {READ_HOLD_FRAMES_DEFAULT, false};
  if (value == "size")
    return {0, false};
  char* end = nullptr;
  const long parsed = std::strtol(value.c_str(), &end, 10);
  if (end == value.c_str() || *end != '\0' || parsed < 1 || parsed > 600)
    return {READ_HOLD_FRAMES_DEFAULT, true};
  return {static_cast<int>(parsed), false};
}

// True when ORCA_READ_HOLD_FRAMES is set to something that is neither "size" nor 1..600.
static bool ReadHoldFramesBad(const std::string& value)
{
  return ParseReadHoldFrames(value).bad;
}

int ReadHoldFrames()
{
  static const int frames = [] {
    if (!ReadHoldOn())
      return 0;
    const std::string value = GetEnv("ORCA_READ_HOLD_FRAMES");
    const ReadHoldFramesSetting setting = ParseReadHoldFrames(value);
    if (setting.bad)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Read hold: ORCA_READ_HOLD_FRAMES=\"{}\" is not a number from 1 to "
                               "600 or \"size\": ignored, N is {}",
                     value, READ_HOLD_FRAMES_DEFAULT);
    }
    return setting.frames;
  }();
  return frames;
}

bool PrefightConsoleOn()
{
  static const bool on = GameplayRollback() && EnvIs("ORCA_PREFIGHT_LOAD", "console");
  return on;
}

// ReadHoldSwitchNote below from plain values (2026-12-24, unchanged; for the unit tests).
// `frames_text` is the value of ORCA_READ_HOLD_FRAMES.
std::string ReadHoldSwitchNoteFor(bool gameplay_rollback, const std::string& switch_text,
                                  bool idle_rollback, const std::string& frames_text)
{
  // Off anyway (the idle-rollback switch aside): nothing to say.
  if (!ReadHoldOnFor(gameplay_rollback, switch_text, false))
    return "";
  if (idle_rollback)
  {
    return "off for this run: the read hold is not supported with "
           "ORCA_TEST_IDLE_ROLLBACK=1";
  }
  if (ReadHoldFramesBad(frames_text))
  {
    return fmt::format("ORCA_READ_HOLD_FRAMES=\"{}\" is not a number from 1 to 600 or \"size\": "
                       "ignored, N is {}",
                       frames_text, READ_HOLD_FRAMES_DEFAULT);
  }
  return "";
}

std::string ReadHoldSwitchNote()
{
  // The same tests as ReadHoldOn and ReadHoldFrames above, whose own lines are logged where the
  // switches are first read: that may be before the ROLLBACK log is enabled.
  // Read in the order and under the conditions of before.
  const bool gameplay_rollback = GameplayRollback();
  const std::string switch_text = GetEnv("ORCA_READ_HOLD");
  if (!ReadHoldOnFor(gameplay_rollback, switch_text, false))
    return "";
  const bool idle_rollback = EnvIs("ORCA_TEST_IDLE_ROLLBACK", "1");
  return ReadHoldSwitchNoteFor(gameplay_rollback, switch_text, idle_rollback,
                               idle_rollback ? std::string() : GetEnv("ORCA_READ_HOLD_FRAMES"));
}

std::string ReadHoldKeyTagFor(bool on, int frames)
{
  if (!on)
    return "";
  // "rec.": the hold counts records (a pause moves the release on). The first hold build's tags
  // were "size" and "<frames>", so it is refused.
  return frames > 0 ? fmt::format("rec.{}", frames) : "rec.size";
}

std::string ReadHoldKeyTag()
{
  if (!ReadHoldOn())
    return "";
  return ReadHoldKeyTagFor(true, ReadHoldFrames());
}

std::string ReadHoldSettingsExtra(bool hold_on, const std::string& hold_tag, bool prefight_console)
{
  std::string extra;
  if (hold_on)
    extra += fmt::format(" rdhold={}", hold_tag);
  if (prefight_console)
    extra += " prefight=console";
  return extra;
}

std::string AppendHoldKeyParts(std::string key, bool hold_on, const std::string& hold_tag,
                               bool prefight_console)
{
  // One bar between parts: only put in front when the text does not already end in one (it does
  // after "|iowait=held|", not with ORCA_IO_WAIT=throttled). No byte is added with both off.
  const auto part = [&key](const std::string& text) {
    if (key.empty() || key.back() != '|')
      key += '|';
    key += text;
    key += '|';
  };
  if (hold_on)
    part(fmt::format("rdhold={}", hold_tag));
  if (prefight_console)
    part("prefight=console");
  return key;
}

bool MenuIoWaitOnFor(bool gameplay_rollback, const std::string& switch_text)
{
  return gameplay_rollback && switch_text != "0";
}

bool MenuIoWaitOn()
{
  static const bool on = MenuIoWaitOnFor(GameplayRollback(), GetEnv("ORCA_MENU_IO_WAIT"));
  return on;
}

std::string AppendMenuIoKeyPart(std::string key, bool gameplay_rollback, bool on)
{
  if (!gameplay_rollback)
    return key;
  // One bar between parts, as AppendHoldKeyParts.
  if (key.empty() || key.back() != '|')
    key += '|';
  key += on ? "menuio=held|" : "menuio=off|";
  return key;
}

std::string MenuIoSettingsExtra(bool gameplay_rollback, bool on)
{
  if (!gameplay_rollback)
    return "";
  return on ? " menuio=held" : " menuio=off";
}

int StagePickHoldFramesFor(bool gameplay_rollback, const std::string& switch_text)
{
  if (!gameplay_rollback)
    return 0;
  int frames = 0;
  const char* const end = switch_text.data() + switch_text.size();
  const auto [at, error] = std::from_chars(switch_text.data(), end, frames);
  if (switch_text.empty() || error != std::errc{} || at != end || frames < 0 || frames > 600)
    return STAGE_PICK_HOLD_DEFAULT;
  return frames;
}

int StagePickHoldFrames()
{
  static const int frames =
      StagePickHoldFramesFor(GameplayRollback(), GetEnv("ORCA_STAGE_PICK_HOLD"));
  return frames;
}

bool FightReseedOnFor(bool gameplay_rollback, const std::string& switch_text)
{
  return gameplay_rollback && switch_text != "0";
}

bool FightReseedOn()
{
  static const bool on = FightReseedOnFor(GameplayRollback(), GetEnv("ORCA_FIGHT_RESEED"));
  return on;
}

std::string AppendStagePickKeyParts(std::string key, bool gameplay_rollback, int hold, bool reseed)
{
  if (!gameplay_rollback)
    return key;
  // One bar between parts, as AppendHoldKeyParts.
  if (key.empty() || key.back() != '|')
    key += '|';
  key += fmt::format("stagehold={}|fightseed={}|", hold, reseed ? "shared" : "own");
  return key;
}

std::string StagePickSettingsExtra(bool gameplay_rollback, int hold, bool reseed)
{
  if (!gameplay_rollback)
    return "";
  return fmt::format(" stagehold={} fightseed={}", hold, reseed ? "shared" : "own");
}

std::string SettingsText()
{
  // lm stays the last field: the room's hello is compared on it.
  // iowait: the same test as the compatibility key's "|iowait=held|" part (Online.cpp
  // UniversalKeyParts), so a room refused over it shows which side differs.
  // rdhold and prefight (same tests as the key's parts) appear only when their switch is on, so
  // the text is what it was when they are off.
  const bool hold_on = ReadHoldOn();
  const std::string hold_tag = hold_on ? ReadHoldKeyTag() : std::string();
  const bool prefight_console = PrefightConsoleOn();
  // menuio (same test as the key's part) shows whenever gameplay rollback is on.
  const std::string extra = ReadHoldSettingsExtra(hold_on, hold_tag, prefight_console) +
                            MenuIoSettingsExtra(GameplayRollback(), MenuIoWaitOn()) +
                            StagePickSettingsExtra(GameplayRollback(), StagePickHoldFrames(),
                                                   FightReseedOn());
  return fmt::format(
      "gprb={} hide={} keepcode={} hostmem={} hostmusic={} soundrb={} iowait={}{} lm={}",
      GameplayRollback() ? 1 : 0, ResimHideOn() || TestResimHide() ? 1 : 0,
      KeepUnchangedCodeOn() ? 1 : 0, HostMemOn() ? 1 : 0, HostMusic::ModeText(),
      SoundRollbackOn() ? 1 : 0,
      !GameplayRollback() ? "off" : EnvIs("ORCA_IO_WAIT", "throttled") ? "throttled" : "held",
      extra, LocalMenus() ? 1 : 0);
}

std::optional<int> TestPadSampleAfterPoll()
{
  const std::string value = GetEnv("ORCA_TEST_PAD_SAMPLE_AFTER_POLL");
  if (value.empty())
    return std::nullopt;
  return std::clamp(std::atoi(value.c_str()), 0, 5000);
}

int PadSampleAfterPollUs()
{
  constexpr int DEFAULT_PAD_SAMPLE_AFTER_POLL_US = 0;
  return TestPadSampleAfterPoll().value_or(DEFAULT_PAD_SAMPLE_AFTER_POLL_US);
}

bool TestNoPadAnchor()
{
  return SessionActive() && EnvIs("ORCA_TEST_NO_PAD_ANCHOR", "1");
}

bool TestRumbleEveryFrame()
{
  return SessionActive() && !GetEnv("ORCA_TEST_RUMBLE_EVERY_FRAME").empty();
}

bool TestOldHostFaults()
{
  return SessionActive() && EnvIs("ORCA_TEST_RUMBLE_EVERY_FRAME", "old");
}

bool GameplayRollback()
{
  static const bool on = [] {
    const std::string value = GetEnv("ORCA_GAMEPLAY_ROLLBACK");
    if (value == "1" || value == "0")
      return value == "1";
    // The default: on in an online game of unmodified Brawl. Replay playback and spectating keep
    // it off (they install their own loop-top hook), and so do offline play and mods.
    const bool by_default = SessionActive() && GetEnv("ORCA_REPLAY_PLAY").empty() &&
                            GetEnv("SUBSPACE_GAME").empty() && !Mod::Requested();
    if (SessionActive())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: {} by default (ORCA_GAMEPLAY_ROLLBACK is "
                               "not set)",
                     by_default ? "on" : "off");
    }
    return by_default;
  }();
  return on;
}

namespace
{
struct MenuMode
{
  bool local = false;
  bool forced = false;
};

// Read once (a function-local static: any thread may ask first). The environment is what the
// launcher gave this process, so the mode does not follow a room change inside one process.
const MenuMode& TheMenuMode()
{
  static const MenuMode mode = [] {
    const std::string forced = GetEnv("ORCA_LOCAL_MENUS");
    const std::string kind = GetEnv("ORCA_REPLAY_KIND");
    MenuMode m;
    m.forced = forced == "1" || forced == "0";
    // A ranked room runs local menus only with gameplay-only rollback: the fight gate of local
    // menus runs from that hook alone, so without it each PC would play its fights unsynced.
    const bool gameplay = GameplayRollback();
    m.local = m.forced ? forced == "1" : kind == "ranked" && gameplay;
    NOTICE_LOG_FMT(ROLLBACK, "Menus: {} (ORCA_LOCAL_MENUS={}, ORCA_REPLAY_KIND={}): chosen by {}",
                   m.local ? "local" : "shared", forced.empty() ? "(unset)" : forced,
                   kind.empty() ? "(unset)" : kind,
                   m.forced ? "ORCA_LOCAL_MENUS" :
                   kind == "ranked" && !gameplay ?
                   "the room kind, but ranked stays shared: ORCA_GAMEPLAY_ROLLBACK is off" :
                   kind == "ranked" ? "the room kind (ranked rooms run local menus)" :
                                      "the room kind (only ranked rooms run local menus)");
    return m;
  }();
  return mode;
}
}  // namespace

bool LocalMenus()
{
  return TheMenuMode().local;
}

bool LocalMenusForced()
{
  return TheMenuMode().forced;
}

bool PadAnchorOn()
{
  return SessionActive() && !EnvIs("ORCA_TEST_NO_PAD_ANCHOR", "1");
}

std::optional<int> TestNetDelayMs()
{
  const std::string value = GetEnv("ORCA_TEST_NET_DELAY_MS");
  if (!SessionActive())
    return std::nullopt;
  if (value.empty())
  {
    return TestNetSpikesConfig() || TestNetUplinkConfig() ? std::optional<int>(0) :
                                                            std::nullopt;
  }
  return std::clamp(std::atoi(value.c_str()), 0, 1000);
}

std::optional<TestBlackout> TestBlackoutConfig()
{
  if (!SessionActive())
    return std::nullopt;
  const std::string value = GetEnv("ORCA_TEST_BLACKOUT");
  const auto dash = value.find('-');
  if (dash == std::string::npos)
    return std::nullopt;
  const auto number = [](std::string_view text, int* out) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), *out);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && *out >= 0;
  };
  TestBlackout blackout;
  if (!number(std::string_view(value).substr(0, dash), &blackout.from_s) ||
      !number(std::string_view(value).substr(dash + 1), &blackout.to_s) ||
      blackout.to_s <= blackout.from_s)
    return std::nullopt;
  const std::string before = GetEnv("ORCA_TEST_BLACKOUT_ROOM_AFTER");
  if (!before.empty() && (!number(before, &blackout.room_before_s) ||
                          blackout.room_before_s > blackout.to_s - blackout.from_s))
    return std::nullopt;
  return blackout;
}

std::optional<TestNetSpikes> TestNetSpikesConfig()
{
  const std::string value = GetEnv("ORCA_TEST_NET_SPIKES");
  if (!SessionActive() || value.empty())
    return std::nullopt;
  TestNetSpikes spikes;
  int fields;
  if (value[0] == '~')
  {
    fields = 1 + std::sscanf(value.c_str(), "~%d/%d-%d/%d-%d", &spikes.gap_min_ms,
                             &spikes.length_min_ms, &spikes.length_max_ms, &spikes.from_s,
                             &spikes.to_s);
    spikes.gap_max_ms = spikes.gap_min_ms;
    spikes.poisson = true;
  }
  else
  {
    fields = std::sscanf(value.c_str(), "%d-%d/%d-%d/%d-%d", &spikes.gap_min_ms,
                         &spikes.gap_max_ms, &spikes.length_min_ms, &spikes.length_max_ms,
                         &spikes.from_s, &spikes.to_s);
  }
  if ((fields != 4 && fields != 6) || spikes.gap_min_ms < 1 ||
      spikes.gap_max_ms < spikes.gap_min_ms || spikes.length_min_ms < 0 ||
      spikes.length_max_ms < spikes.length_min_ms || spikes.length_max_ms > 5000 ||
      spikes.to_s < spikes.from_s)
  {
    return std::nullopt;
  }
  return spikes;
}

std::optional<TestNetUplink> TestNetUplinkConfig()
{
  const std::string value = GetEnv("ORCA_TEST_NET_UPLINK");
  if (!SessionActive() || value.empty())
    return std::nullopt;
  TestNetUplink uplink;
  const int fields = std::sscanf(value.c_str(), "%d+%d/%d-%d", &uplink.delay_ms, &uplink.jitter_ms,
                                 &uplink.from_s, &uplink.to_s);
  if ((fields != 2 && fields != 4) || uplink.delay_ms < 0 || uplink.delay_ms > 1000 ||
      uplink.jitter_ms < 0 || uplink.jitter_ms > 1000 || uplink.to_s < uplink.from_s)
  {
    return std::nullopt;
  }
  return uplink;
}

int TestNetJitterMs()
{
  const std::string value = GetEnv("ORCA_TEST_NET_JITTER_MS");
  return TestNetDelayMs() && !value.empty() ? std::clamp(std::atoi(value.c_str()), 0, 1000) : 0;
}

int TestSnapshotEvery()
{
  const std::string value = GetEnv("ORCA_TEST_SNAPSHOT_EVERY");
  if (!SessionActive() || value.empty())
    return 0;
  return std::clamp(std::atoi(value.c_str()), 1, Net::MAX_SNAPSHOT_EVERY);
}

bool TestFullSnapshots()
{
  return SessionActive() && EnvIs("ORCA_TEST_FULL_SNAPSHOTS", "1");
}

std::optional<PowerPC::CPUCore> TestCpuCore()
{
  const std::string value = GetEnv("ORCA_TEST_CPUCORE");
  if (!SessionActive() || value.empty())
    return std::nullopt;
  switch (std::atoi(value.c_str()))
  {
  case static_cast<int>(PowerPC::CPUCore::Interpreter):
    return PowerPC::CPUCore::Interpreter;
  case static_cast<int>(PowerPC::CPUCore::CachedInterpreter):
    return PowerPC::CPUCore::CachedInterpreter;
  default:
    return std::nullopt;
  }
}

bool TestNoAfp()
{
  return EnvIs("ORCA_TEST_NO_AFP", "1");
}

std::optional<int> TestShaderWaitMs()
{
  const std::string value = GetEnv("ORCA_TEST_SHADER_WAIT_MS");
  if (!SessionActive() || value.empty())
    return std::nullopt;
  return std::clamp(std::atoi(value.c_str()), 0, 600'000);
}

std::string TestGateSpec()
{
  return SessionActive() ? GetEnv("ORCA_TEST_GATE") : std::string();
}

std::string TestQueueSpec()
{
  return SessionActive() ? GetEnv("ORCA_TEST_QUEUE") : std::string();
}

std::string TestQueuePickSpec()
{
  return SessionActive() ? GetEnv("ORCA_TEST_QUEUE_PICK") : std::string();
}

std::string TestCharOrderSpec()
{
  return SessionActive() ? GetEnv("ORCA_TEST_CHAR_ORDER") : std::string();
}

std::optional<int> ShaderWaitLimitS()
{
  const std::string value = GetEnv("ORCA_SHADER_WAIT_S");
  if (!SessionActive() || value.empty())
    return std::nullopt;
  return std::clamp(std::atoi(value.c_str()), 60, 900);
}

std::optional<u32> TestFxcFlags()
{
  const std::string value = GetEnv("ORCA_TEST_FXC_FLAGS");
  if (!SessionActive() || value.empty())
    return std::nullopt;
  return static_cast<u32>(std::strtoul(value.c_str(), nullptr, 16));
}

// The one-copy rollback benchmark (2026-12-24, Rollback/BenchLog.h): the two switches' text, ""
// when not set. Test only, playback only; read by Rollback::BenchLog::On().
std::string TestBenchRollback()
{
  return SessionActive() ? GetEnv("ORCA_TEST_BENCH_ROLLBACK") : std::string();
}

std::string TestBenchRecords()
{
  return SessionActive() ? GetEnv("ORCA_TEST_BENCH_RECORDS") : std::string();
}

bool TestBenchHostMusic()
{
  static const bool s_on =
      !TestBenchRollback().empty() && GetEnv("ORCA_TEST_BENCH_HOST_MUSIC") == "1";
  return s_on;
}

bool TestOverridesActive()
{
  // ORCA_TEST_MARK_SHIFT (TEST ONLY, Rollback/WriteMarks.h): any text counts, as for the benchmark.
  // ORCA_TEST_BENCH_HOST_MUSIC (TEST ONLY): any text counts too.
  return !TestBenchRollback().empty() || (SessionActive() && !GetEnv("ORCA_TEST_MARK_SHIFT").empty()) ||
         (SessionActive() && !GetEnv("ORCA_TEST_BENCH_HOST_MUSIC").empty()) ||
         // The two of the 2026-12-26 desync fixes (Rollback/GameplayRegion.h): any text too.
         (SessionActive() && !GetEnv("ORCA_TEST_OLD_FIGHT_START").empty()) ||
         (SessionActive() && !GetEnv("ORCA_TEST_SLOW_NAND").empty()) ||
         (SessionActive() && !GetEnv("ORCA_TEST_RNG_SKEW").empty()) ||
         (SessionActive() && !GetEnv("ORCA_TEST_STUCK_LOADER").empty()) ||
         TestPads() != 0 || TestSkipRender() || TestSingleCore() || TestNoAccurateNans() ||
         TestResimHide() || TestPadSampleAfterPoll().has_value() || TestNoPadAnchor() ||
         TestRumbleEveryFrame() ||
         TestNetDelayMs().has_value() ||
         TestBlackoutConfig().has_value() ||
         TestSnapshotEvery() != 0 || TestFullSnapshots() || TestNoAfp() ||
         TestCpuCore().has_value() || !TestGateSpec().empty() || !TestQueueSpec().empty() ||
         !TestCharOrderSpec().empty() || !TestQueuePickSpec().empty();
}

const Sram* SessionSram()
{
  static const Sram sram = [] {
    Sram s;
    InitSRAM(&s, "");
    return s;
  }();
  return &sram;
}

namespace
{
u64 s_seed_save_hash = 0;
bool s_seed_session_save = true;
std::optional<Profile> s_active_profile;
u32 s_boot_frames = 0;
std::vector<Profile::KeptCode> s_kept_code;
}

void SetActiveProfile(std::optional<Profile> profile)
{
  if (s_active_profile && s_active_profile->boot_audit &&
      (!profile || profile->boot_audit != s_active_profile->boot_audit))
    s_active_profile->boot_audit->Cancel();
  s_active_profile = std::move(profile);
  s_boot_frames = 0;
  Mod::ResetGuards();
  Status::ResetOnline();
  s_kept_code.clear();
  if (s_active_profile)
  {
    for (Profile::KeptCode kept : s_active_profile->kept_code)
    {
      kept.address &= 0x1FFFFFFF;
      s_kept_code.push_back(kept);
    }
  }
}

u32 KeptInstruction(u32 physical_address, u32 hex)
{
  for (const Profile::KeptCode& kept : s_kept_code)
  {
    if (kept.address == physical_address && kept.loader == hex)
      return kept.game;
  }
  return hex;
}

bool JitClearDue()
{
  if (!s_active_profile || !s_active_profile->jit_clear_frame ||
      s_boot_frames > *s_active_profile->jit_clear_frame)
  {
    return false;
  }
  return s_boot_frames++ == *s_active_profile->jit_clear_frame;
}

const Profile* ActiveProfile()
{
  return s_active_profile ? &*s_active_profile : nullptr;
}

u64 HashSessionSave(u64 title_id)
{
  const std::string dir = File::GetUserPath(D_SESSION_WIIROOT_IDX) +
                          fmt::format("/title/{:08x}/{:08x}/data/", static_cast<u32>(title_id >> 32),
                                      static_cast<u32>(title_id));
  if (!File::IsDirectory(dir))
    return 0;
  File::FSTEntry tree = File::ScanDirectoryTree(dir, true);
  std::string root = tree.physicalName;
  if (!root.ends_with('/'))
    root += '/';
  std::vector<std::string> paths;
  const std::function<void(const File::FSTEntry&)> collect = [&](const File::FSTEntry& e) {
    if (!e.isDirectory)
      paths.push_back(e.physicalName);
    for (const auto& child : e.children)
      collect(child);
  };
  collect(tree);
  if (paths.empty())
    return 0;
  std::sort(paths.begin(), paths.end());
  u64 hash = 0xcbf29ce484222325ull;
  for (const std::string& path : paths)
  {
    std::string data;
    File::ReadFileToString(path, data);
    const std::string name = path.starts_with(root) ? path.substr(root.size()) : path;
    hash = (hash ^ Common::GetHash64(reinterpret_cast<const u8*>(name.data()),
                                     static_cast<u32>(name.size()), 0)) *
           0x100000001b3ull;
    hash = (hash ^ Common::GetHash64(reinterpret_cast<const u8*>(data.data()),
                                     static_cast<u32>(data.size()), 0)) *
           0x100000001b3ull;
  }
  return hash == 0 ? 1 : hash;
}

void SetSeedSaveHash(u64 hash)
{
  s_seed_save_hash = hash;
}

u64 GetSeedSaveHash()
{
  return s_seed_save_hash;
}

void SetSeedSessionSave(bool seed)
{
  s_seed_session_save = seed;
}

bool SeedSessionSave()
{
  return s_seed_session_save &&
         !(SessionActive() && (Mod::Requested() || Mod::ActiveMod()));
}

std::optional<Profile> LoadProfile(const std::string& game_id, std::optional<u16> revision,
                                   std::string* error)
{
  return LoadProfileFrom(File::GetSysDirectory(), game_id, revision, error);
}

std::optional<Profile> LoadProfileFrom(const std::string& sys_directory, const std::string& game_id,
                                       std::optional<u16> revision, std::string* error)
{
  const std::string path = sys_directory + "Subspace/" + game_id + ".ini";
  std::ifstream in;
  File::OpenFStream(in, path, std::ios_base::in);
  if (!in)
  {
    *error = fmt::format("Subspace has no profile for {} ({})", game_id, path);
    return std::nullopt;
  }

  Profile profile;
  profile.game_id = game_id;
  std::optional<u16> profile_revision;
  std::string section, line;
  int line_number = 0;
  const auto fail = [&](std::string_view why) {
    *error = fmt::format("Orca profile {} line {}: {}", path, line_number, why);
    return std::nullopt;
  };
  while (std::getline(in, line))
  {
    ++line_number;
    if (const size_t hash = line.find('#');
        hash == 0 || (hash != std::string::npos && (line[hash - 1] == ' ' || line[hash - 1] == '\t')))
    {
      line.resize(hash);
    }
    line = std::string(StripWhitespace(line));
    if (line.empty())
      continue;
    if (line.front() == '[' && line.back() == ']')
    {
      section = line.substr(1, line.size() - 2);
      if (section != "Profile" && section != "Forced")
        return fail(fmt::format("unknown section [{}]", section));
      continue;
    }
    const size_t eq = line.find('=');
    if (eq == std::string::npos)
      return fail("expected <key> = <value>");
    const std::string key(StripWhitespace(line.substr(0, eq)));
    const std::string value(StripWhitespace(line.substr(eq + 1)));
    if (key.empty() || value.empty())
      return fail("empty key or value");

    if (section == "Profile" && (key == "Launcher" || key == "SDImageHash"))
    {
      if (value.size() != 32 ||
          !std::ranges::all_of(value, [](unsigned char c) {
            return std::isxdigit(c) && !std::isupper(c);
          }))
      {
        return fail(fmt::format("{} must be 32 lowercase hex digits (XXH3-128)", key));
      }
      (key == "Launcher" ? profile.launcher_hash : profile.sd_image_hash) = value;
    }
    else if (section == "Profile" && (key == "LauncherSize" || key == "SDImageSize"))
    {
      u64 size = 0;
      const auto [end, code] = std::from_chars(value.data(), value.data() + value.size(), size);
      if (code != std::errc{} || end != value.data() + value.size())
        return fail("file size must be an unsigned byte count");
      (key == "LauncherSize" ? profile.launcher_size : profile.sd_image_size) = size;
    }
    else if (section == "Profile" && (key == "Disc" || key == "SDImage"))
    {
      if (key == "SDImage" && (value.find_first_of("/\\") != std::string::npos || value == ".."))
        return fail("SDImage must be a file name");
      (key == "Disc" ? profile.disc : profile.sd_image) = value;
    }
    else if (section == "Profile" && key == "Title")
    {
      if (value.size() > 48 ||
          !std::ranges::all_of(value, [](unsigned char c) { return c >= 0x20 && c < 0x7f; }))
      {
        return fail("Title must be at most 48 printable ASCII characters");
      }
      profile.title = value;
    }
    else if (section == "Profile" && key == "SaveTitle")
    {
      u64 title = 0;
      if (!value.starts_with("0x") || !TryParse(value.substr(2), &title, 16))
        return fail("SaveTitle must be a hex title ID (0x...)");
      profile.save_title = title;
    }
    else if (section == "Profile" && key == "KeepGameCode")
    {
      std::istringstream words(value);
      std::string address, game, loader, extra;
      Profile::KeptCode kept;
      if (!(words >> address >> game >> loader) || (words >> extra) ||
          !ParseNumber(address, &kept.address) || !ParseNumber(game, &kept.game) ||
          !ParseNumber(loader, &kept.loader))
      {
        return fail("KeepGameCode must be <address> <game's word> <loader's word>");
      }
      if (kept.address < 0x80000000 || kept.address > 0x817FFFFC || kept.address % 4 != 0)
        return fail("KeepGameCode's address must be a word in MEM1 (0x80000000-0x817FFFFC)");
      if (kept.game == kept.loader)
        return fail("KeepGameCode's two words are the same");
      if (std::ranges::any_of(profile.kept_code, [&](const Profile::KeptCode& k) {
            return k.address == kept.address;
          }))
      {
        return fail(fmt::format("KeepGameCode {:#010x} twice", kept.address));
      }
      profile.kept_code.push_back(kept);
    }
    else if (section == "Profile")
    {
      u32 number = 0;
      if (!ParseNumber(value, &number))
        return fail(fmt::format("{} is not a number", value));
      if (key == "Revision")
        profile_revision = static_cast<u16>(number);
      else if (key == "FrameHook")
        profile.frame_hook = number;
      else if (key == "FrameHookWord")
        profile.frame_hook_word = number;
      else if (key == "BootNandFrame")
        profile.boot_nand_frame = number;
      else if (key == "JitClearFrame")
        profile.jit_clear_frame = number;
      else
        return fail(fmt::format("unknown key {}", key));
    }
    else if (section == "Forced")
    {
      const size_t dot1 = key.find('.');
      const size_t dot2 = dot1 == std::string::npos ? dot1 : key.find('.', dot1 + 1);
      if (dot2 == std::string::npos)
        return fail(fmt::format("{} is not <System>.<Section>.<Key>", key));
      const std::optional<Config::System> system = Config::GetSystemFromName(key.substr(0, dot1));
      if (!system)
        return fail(fmt::format("unknown system in {}", key));
      profile.forced.emplace_back(Config::Location{*system, key.substr(dot1 + 1, dot2 - dot1 - 1),
                                                   key.substr(dot2 + 1)},
                                  value);
    }
    else
    {
      return fail("setting outside a section");
    }
  }

  if (!profile_revision)
  {
    *error = fmt::format("Orca profile {} has no Revision", path);
    return std::nullopt;
  }
  if (revision && *profile_revision != *revision)
  {
    if (game_id == "RSBE01" && *revision == 1)
      *error = "That Brawl disc is Rev 1 but not an unmodified copy of it. Subspace plays "
               "unmodified USA Rev 1 and Rev 2 discs, so both players have the same game.";
    else if (game_id == "RSBE01")
      *error = "Rev 0 not supported.";
    else
      *error = fmt::format("This disc is {} revision {}; Subspace's profile is for revision {}",
                           game_id, *revision, *profile_revision);
    return std::nullopt;
  }
  profile.revision = *profile_revision;
  const bool any_launcher = !profile.launcher_hash.empty() || !profile.disc.empty() ||
                            !profile.sd_image.empty() || !profile.sd_image_hash.empty();
  if (any_launcher && (profile.launcher_hash.empty() || profile.disc.empty() ||
                       profile.sd_image.empty() != profile.sd_image_hash.empty() ||
                       !profile.frame_hook || !profile.frame_hook_word))
  {
    *error = fmt::format("Orca profile {}: a launcher profile needs Launcher, Disc, FrameHook and "
                         "FrameHookWord, and SDImage with SDImageHash",
                         path);
    return std::nullopt;
  }
  return profile;
}

std::string LauncherProfileName()
{
  const char* name = std::getenv("ORCA_PROFILE");
  if (!name)
    return {};
  const std::string value(name);
  if (value.empty() || value.size() > 32 ||
      !std::ranges::all_of(value,
                           [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; }))
  {
    return {};
  }
  return value;
}

static std::string LastFileError()
{
#ifdef _WIN32
  const unsigned long code = _doserrno;
  if (code != 0)
    return fmt::format("{} (error {})", StripWhitespace(Common::GetWin32ErrorString(code)), code);
#endif
  return Common::LastStrerrorString();
}

std::string HashFile(const std::string& path, const std::atomic<bool>* stop, std::string* reason)
{
  if (reason)
    reason->clear();
  const auto fail = [reason](std::string why) {
    if (reason)
      *reason = std::move(why);
    return std::string{};
  };
#ifdef _WIN32
  _doserrno = 0;
#endif
  File::IOFile file(path, "rb");
  if (!file)
    return fail("open failed: " + LastFileError());
  XXH3_state_t* state = XXH3_createState();
  if (!state)
    return fail("hash failed: could not allocate state");
  XXH3_128bits_reset(state);
  std::vector<u8> buffer(8 << 20);
  u64 remaining = file.GetSize();
  bool ok = true;
  while (remaining > 0)
  {
    if (stop && stop->load(std::memory_order_relaxed))
    {
      ok = false;
      break;
    }
    const size_t n = static_cast<size_t>(std::min<u64>(remaining, buffer.size()));
    if (!file.ReadBytes(buffer.data(), n))
    {
      fail(std::feof(file.GetHandle()) ? "read failed: unexpected end of file" :
                                       "read failed: " + LastFileError());
      ok = false;
      break;
    }
    XXH3_128bits_update(state, buffer.data(), n);
    remaining -= n;
  }
  const XXH128_hash_t hash = XXH3_128bits_digest(state);
  XXH3_freeState(state);
  return ok && (!stop || !stop->load(std::memory_order_relaxed)) ?
             fmt::format("{:016x}{:016x}", hash.high64, hash.low64) :
             std::string{};
}

std::string DiscOpenProblem(const std::string& disc_path)
{
  if (disc_path.empty())
    return "no disc is set";
#ifdef _WIN32
  _doserrno = 0;
#endif
  File::IOFile file(disc_path, "rb", File::SharedAccess::ReadWrite);
  if (!file.IsOpen())
    return fmt::format("its disc won't open: {}", LastFileError());
  u8 head[4];
#ifdef _WIN32
  _doserrno = 0;
#endif
  if (!file.ReadBytes(head, sizeof(head)))
  {
    if (std::feof(file.GetHandle()))
      return "its disc file is cut short";
    return fmt::format("its disc won't read: {}", LastFileError());
  }
  std::string path = disc_path;
  UnifyPathSeparators(path);
  std::string extension;
  SplitPath(path, nullptr, nullptr, &extension);
  const bool plain = extension.size() >= 2 && extension.size() <= 6 &&
                     std::all_of(extension.begin() + 1, extension.end(),
                                 [](unsigned char c) { return std::isalnum(c) != 0; });
  return fmt::format("its disc file ({}, {} bytes) isn't a disc image Orca reads",
                     plain ? extension : "no plain extension", file.GetSize());
}

bool PrepareLauncherBoot(Profile* profile, const std::string& executable_path,
                         const std::string& disc_path, std::string* error)
{
  const std::unique_ptr<DiscIO::VolumeDisc> disc =
      disc_path.empty() ? nullptr : DiscIO::CreateDisc(disc_path);
  if (!disc)
  {
    *error = fmt::format("Orca: profile {} boots {} from the drive, and {}", profile->game_id,
                         profile->disc, DiscOpenProblem(disc_path));
    return false;
  }
  std::string alias_reason;
  AliasRevision(*disc, &alias_reason);
  const u16 disc_revision = disc->GetRevision().value_or(0);
  if (disc->GetGameID() != profile->disc || disc_revision != profile->revision)
  {
    *error = fmt::format("Orca: profile {} needs {} revision {}; the disc is {} revision {}",
                         profile->game_id, profile->disc, profile->revision, disc->GetGameID(),
                         disc_revision);
    if (disc->GetGameID() == "RSBE01" && disc_revision == 1)
      *error = DiscRevisionRefusal(std::move(*error), alias_reason);
    return false;
  }

  BootPhase::Mark(BootPhase::Phase::Disc);
  std::vector<BootAudit::FileToVerify> files{{
      executable_path, profile->launcher_hash,
      fmt::format("Orca: {} is not the loader profile {} names", executable_path, profile->game_id),
      profile->launcher_size}};
  if (!profile->sd_image.empty())
  {
    std::string folder;
    SplitPath(executable_path, &folder, nullptr, nullptr);
    const std::string image = folder + profile->sd_image;
    files.push_back({image, profile->sd_image_hash,
                     fmt::format("Orca: {} is missing or is not the SD card profile {} names", image,
                                 profile->game_id), profile->sd_image_size});
    profile->sd_image_path = image;
  }
  profile->boot_audit = BootAudit::Audit::Start(std::move(files),
                                              File::GetUserPath(D_CACHE_IDX) + "OrcaBoot");
  if (!profile->boot_audit->CacheHit() && !profile->boot_audit->Wait())
  {
    *error = profile->boot_audit->Error();
    return false;
  }
  BootPhase::Mark(profile->boot_audit->CacheHit() ? BootPhase::Phase::HashCached :
                                                 BootPhase::Phase::HashFull);
  return true;
}

bool FrameHookLive(const Core::CPUThreadGuard& guard, const Profile& profile)
{
  if (!profile.IsLauncher() || !profile.frame_hook || !profile.frame_hook_word)
    return true;
  return PowerPC::MMU::HostRead<u32>(guard, *profile.frame_hook) == *profile.frame_hook_word;
}

std::unique_ptr<Config::ConfigLayerLoader> GenerateConfigLoader(const Profile& profile)
{
  return std::make_unique<ForcedConfigLoader>(profile);
}

bool SessionShaderModeAllowed(ShaderCompilationMode mode)
{
  return mode == ShaderCompilationMode::AsynchronousUberShaders ||
         mode == ShaderCompilationMode::AsynchronousSkipRendering;
}

bool SessionShaderThreadsAllowed(int threads)
{
  return threads == -1 || (threads >= 1 && threads <= 4);
}

std::vector<Config::Location> UniversalForcedLocations()
{
  std::vector<Config::Location> locations;
  ForEachUniversalSetting(
      [&locations](const auto& info, auto) { locations.push_back(info.GetLocation()); });
  return locations;
}

std::optional<std::string> VerifyForcedSettings(const Profile& profile)
{
  if (const ShaderCompilationMode mode = Config::Get(Config::GFX_SHADER_COMPILATION_MODE);
      !SessionShaderModeAllowed(mode))
  {
    return fmt::format("Orca: shader compilation mode {} is not allowed in a session",
                       static_cast<int>(mode));
  }
  if (const int threads = Config::Get(Config::GFX_SHADER_COMPILER_THREADS);
      !SessionShaderThreadsAllowed(threads))
  {
    return fmt::format("Orca: {} shader compiler threads is not allowed in a session", threads);
  }

  std::vector<Config::Location> locations = UniversalForcedLocations();
  for (const auto& [location, value] : profile.forced)
    locations.push_back(location);
  if (!profile.sd_image_path.empty())
    locations.push_back(Config::MAIN_WII_SD_CARD_IMAGE_PATH.GetLocation());

  for (const Config::Location& location : locations)
  {
    const Config::LayerType active = Config::GetActiveLayerForConfig(location);
    if (active != Config::LayerType::Netplay)
    {
      return fmt::format("Orca: {}.{}.{} is overridden by another config layer ({})",
                         Config::GetSystemName(location.system), location.section, location.key,
                         static_cast<int>(active));
    }
  }
  return std::nullopt;
}

std::string DescribeForcedSettings(const Profile& profile)
{
  return fmt::format("Orca: profile {} rev {}{}: CPUThread={} CPUCore={} FMA={} RTC={}:{} "
                     "SI={},{},{},{} EFBToTexture={} XFBToTexture={} EFBAccess={} BBox={} "
                     "ImmediateXFB={} VSync={} SmoothEarlyPresentation={} AudioBufferSize={} "
                     "ShaderCompilationMode={} WaitForShaders={} ShaderCompilerThreads={} "
                     "GFXBackend={}",
                     profile.game_id, profile.revision,
                     TestOverridesActive() ? " (TEST overrides active, not for real sessions)" : "",
                     Config::Get(Config::MAIN_CPU_THREAD),
                     static_cast<int>(Config::Get(Config::MAIN_CPU_CORE)),
                     Config::Get(Config::SESSION_USE_FMA), Config::Get(Config::MAIN_CUSTOM_RTC_ENABLE),
                     Config::Get(Config::MAIN_CUSTOM_RTC_VALUE),
                     static_cast<int>(Config::Get(Config::GetInfoForSIDevice(0))),
                     static_cast<int>(Config::Get(Config::GetInfoForSIDevice(1))),
                     static_cast<int>(Config::Get(Config::GetInfoForSIDevice(2))),
                     static_cast<int>(Config::Get(Config::GetInfoForSIDevice(3))),
                     Config::Get(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM),
                     Config::Get(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM),
                     Config::Get(Config::GFX_HACK_EFB_ACCESS_ENABLE),
                     Config::Get(Config::GFX_HACK_BBOX_ENABLE),
                     Config::Get(Config::GFX_HACK_IMMEDIATE_XFB), Config::Get(Config::GFX_VSYNC),
                     Config::Get(Config::MAIN_SMOOTH_EARLY_PRESENTATION),
                     Config::Get(Config::MAIN_AUDIO_BUFFER_SIZE),
                     static_cast<int>(Config::Get(Config::GFX_SHADER_COMPILATION_MODE)),
                     Config::Get(Config::GFX_WAIT_FOR_SHADERS_BEFORE_STARTING),
                     Config::Get(Config::GFX_SHADER_COMPILER_THREADS),
                     Config::Get(Config::MAIN_GFX_BACKEND));
}

std::string DescribeGraphics()
{
  const int resolution = Config::Get(Config::GFX_EFB_SCALE);
  return fmt::format(
      "Orca: graphics: GFXBackend={} Adapter={} InternalResolution={} MaxInternalResolution={} "
      "MSAA={} SSAA={} MaxAnisotropy={} ForceTextureFiltering={} OutputResampling={} "
      "EFBScaledCopy={} ShaderCompilationMode={} ShaderCompilerThreads={} GPUTextureDecoding={} "
      "CPUCull={} BackendMultithreading={} PostProcessingShader=\"{}\"",
      Config::Get(Config::MAIN_GFX_BACKEND), Config::Get(Config::GFX_ADAPTER),
      resolution == 0 ? std::string("auto") : fmt::format("{}x", resolution),
      Config::Get(Config::GFX_MAX_EFB_SCALE), Config::Get(Config::GFX_MSAA),
      Config::Get(Config::GFX_SSAA),
      static_cast<int>(Config::Get(Config::GFX_ENHANCE_MAX_ANISOTROPY)),
      static_cast<int>(Config::Get(Config::GFX_ENHANCE_FORCE_TEXTURE_FILTERING)),
      static_cast<int>(Config::Get(Config::GFX_ENHANCE_OUTPUT_RESAMPLING)),
      Config::Get(Config::GFX_HACK_COPY_EFB_SCALED),
      static_cast<int>(Config::Get(Config::GFX_SHADER_COMPILATION_MODE)),
      Config::Get(Config::GFX_SHADER_COMPILER_THREADS),
      Config::Get(Config::GFX_ENABLE_GPU_TEXTURE_DECODING), Config::Get(Config::GFX_CPU_CULL),
      Config::Get(Config::GFX_BACKEND_MULTITHREADING),
      Config::Get(Config::GFX_ENHANCE_POST_SHADER));
}
}
