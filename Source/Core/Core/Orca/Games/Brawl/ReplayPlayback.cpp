// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayPlayback.h"

#include "Core/Orca/Games/Brawl/HitboxView.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/ReplayClip.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/Games/Brawl/ReplaySeekStats.h"
#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"

#include <algorithm>
#include <array>
#include <random>
#include <set>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <string_view>
#include <system_error>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <picojson.h>

#include "AudioCommon/AudioCommon.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Network.h"
#include "Common/StringUtil.h"
#include "Common/WebSocket.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/System.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"
#include "VideoCommon/FramebufferManager.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/LoadCover.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/SaveName.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/CPU.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/Rollback/BenchRollback.h"
#include "Core/Rollback/Diag.h"
#include "Core/PowerPC/MMU.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Orca::UX::ReplayPlayback
{
namespace
{
constexpr u32 SCENE_MANAGER = 0x805A0060;
constexpr u32 MANAGER_SCENE = 0x04;
constexpr u32 MANAGER_SEQUENCE = 0x10;
constexpr u32 MANAGER_STEP = 0x288;
constexpr u32 MANAGER_SEQUENCE_STEP = 0x28C;
constexpr u32 MANAGER_SEQUENCE_ARG = 0x31C;
constexpr u32 STEP_IDLE = 1;
constexpr u32 STEP_EXIT = 2;
constexpr int START_PRESS_FRAMES = 6;
constexpr u32 MENU_TO_REPLAY = 14;
constexpr int BOOT_FRAMES = 1540;
constexpr u32 MENU_BUILT = 0xAC8;
constexpr u32 MANAGER_EXIT_CODE = 0x284;
constexpr u32 SEQ_STATE = 0x08;
constexpr u32 SEQ_NEXT = 0x0C;
constexpr u32 REPLAY_WAIT_MEMORY = 2;
constexpr u32 REPLAY_SHOW_INFO = 3;
constexpr u32 REPLAY_MEMORY = 1;
constexpr u32 REPLAY_FIGHT = 5;
constexpr u32 SEQ_MEMORY_MODE = 0x10;
constexpr u32 MANAGER_SCENE_ARG = 0x280;
constexpr u32 SETTINGS_MODE = 0x08;
constexpr u32 SETTINGS_FLAGS = 0x0C;
constexpr u8 SETTINGS_REPLAY = 0x80;
constexpr u32 GAME_GLOBAL = 0x805A00E0;
constexpr u32 GLOBAL_SETTINGS = 0x08;
constexpr u32 GLOBAL_EXTRA = 0x40;
constexpr u32 PAD_SYSTEM = 0x805A00D0;
constexpr u32 PAD_RECORDER = 0x18;
constexpr u32 PAD_FLAGS = 0x24;
constexpr u8 PAD_PLAY_REPLAY = 0x80;
constexpr u32 REC_STATE = 0x00;
constexpr u32 REC_BUFFER = 0x24;
constexpr u32 REC_CURSOR = 0x28;
constexpr u32 REC_CAPACITY = 0x34;
constexpr u32 REC_SECTION = 0x38;
constexpr u32 STATE_IDLE = 0;
constexpr u32 STATE_PLAYING = 1;
constexpr int UNMUTE_LIMIT_FRAMES = 600;
constexpr u32 MAGIC = 0x50523035;
constexpr u32 HEADER_SIZE = 0x388;
constexpr u32 HEADER_SETTINGS = 0x18;
constexpr u32 SETTINGS_HEAD = 3;
constexpr u32 SETTINGS_FROM = 8;
constexpr u32 SETTINGS_TO = 0x31C;
constexpr u32 HEADER_LENGTH = 0x10;
constexpr u32 HEADER_BLOB_A = 0x33A;
constexpr u32 HEADER_EXTRA_AT = 0x33C;
constexpr u32 HEADER_BLOB_B = 0x33E;
constexpr u32 HEADER_SECTIONS = 0x340;
constexpr u32 EXTRA_SIZE = 0x470;
constexpr u32 FILE_HEADER = 0x20;
constexpr u32 PAYLOAD_PAD = 0x34;
constexpr u32 REFILL_ROOM = 0x8000;
constexpr int SETTLE_FRAMES = 30;
constexpr int COVER_LIMIT_FRAMES = 60 * 120;
constexpr std::array<const char*, 4> COVER_LINES{"\"You ALMOST made it!\"", "\"I got skills.\"",
                                                 "\"Totally controlled.\"",
                                                 "\"Got 'em coach!\""};

enum class Phase
{
  None,
  // Following (a room's socket, or the ORCA_TEST_REPLAY_NEXT chain): booting to the main menu,
  // where the menu image is taken; then Idle between games (held in Hold()).
  Menu,
  Idle,
  Waiting,
  Steering,
  ToFight,
  Playing,
  Done,
};

std::mutex s_mutex;
std::vector<u8> s_body;
std::string s_name;
std::array<std::string, 4> s_port_names;
std::atomic<bool> s_pending{false};
std::atomic<int> s_press_until{-1};
std::atomic<int> s_frame{0};
Phase s_phase = Phase::None;
int s_settled = 0;
int s_lifted_at = -1;
int s_unmute_at = -1;
int s_covered_frames = 0;
u32 s_memory_mode = 0;
bool s_rushing = false;
bool s_fight_seen = false;
u32 s_stream_offset = 0;
u32 s_stream_length = 0;
u32 s_chunk_base = 0;
u32 s_chunk_length = 0;

constexpr int KEYFRAME_EVERY = 60;
constexpr int REWIND_FRAMES = 600;
constexpr std::size_t KEYFRAME_SLOTS = REWIND_FRAMES / KEYFRAME_EVERY + 2;

struct Keyframe
{
  u32 chunk_base = 0;
  u32 chunk_length = 0;
  int unmute_at = -1;
  bool fight_seen = false;
};

std::atomic<bool> s_controls{false};
std::atomic<bool> s_paused{false};
std::atomic<int> s_steps{0};
std::atomic<int> s_backs{0};
std::atomic<bool> s_fast{false};
int s_clock = 0;
int s_target = -1;
bool s_rewinding = false;
bool s_throttle_off = false;
// Watching a room with ORCA_WATCH_CATCHUP=1: the picture runs ahead to the live game, muted, with
// one frame in CATCHUP_DRAW_EVERY drawn (WatchPace).
std::atomic<bool> s_catching{false};
std::atomic<bool> s_catch_skip{false};
std::map<int, Keyframe> s_keyframes;

constexpr int GAMEPLAY_LOG_STEPS = 300;
int s_test_steps = -1;
std::chrono::steady_clock::time_point s_test_started;

constexpr int JUMP_FRAMES = 600;
constexpr int DRAWN_TAIL_FRAMES = 30;
constexpr int STOP_DRAWN_BOUNDARIES = 2;
constexpr int STOP_WAIT_MS = 300;
constexpr int END_MARGIN_FRAMES = 120;
constexpr int LONG_RUN_FRAMES = 90;
constexpr int RUN_SHOWN_EVERY = 20;
constexpr double BAR_SHOWN_MS = 2000;
constexpr float BAR_FULL_WIDTH = 1000.0f;
constexpr float BAR_STACKED_WIDTH = 660.0f;
constexpr float BAR_READABLE = 0.7f;
constexpr float BAR_SECOND_ROW = 40.0f;
constexpr double BAR_FADE_MS = 300;
constexpr float BAR_MOVE = 0.002f;
constexpr double HOVER_SPENT_MS = -1e12;

std::atomic<bool> s_ended{false};
std::atomic<bool> s_skip_draws{false};
std::atomic<bool> s_stop_coming{false};
std::atomic<int> s_boundaries{0};
std::atomic<int> s_seek{-1};
std::atomic<int> s_jump{0};
std::atomic<int> s_ui_start{-1};
std::atomic<int> s_ui_position{0};
std::atomic<int> s_ui_total{0};
std::atomic<bool> s_ui_seeking{false};
std::atomic<int> s_ui_seek_percent{0};
bool s_end_held = false;
int s_start = -1;
int s_end = -1;
int s_total = 0;
int s_run_from = 0;
int s_run_drawn = 0;
double s_run_load_ms = 0;
const char* s_run_source = "";
std::chrono::steady_clock::time_point s_run_started;
Keyframe s_start_keyframe;
Rollback::MachineImage s_start_image;

struct PointerState
{
  float x = -1;
  float y = -1;
  bool over_panel = false;
  BarItem hover = BarItem::None;
  BarItem pressed = BarItem::None;
  bool dragging = false;
  float drag = 0;
  double woke_ms = -1e12;
  double hover_since_ms = 0;
  bool clip_menu = false;
  bool overlay_menu = false;
  bool render_menu = false;
};

std::mutex s_bar_mutex;
PointerState s_pointer;

constexpr int CLIP_MIN_FRAMES = 60;
constexpr int CLIP_TRIES = 3;
constexpr int CLIP_SOUND_KBPS = 128;
constexpr int CLIP_MIN_KBPS = 300;
constexpr u64 CLIP_SMALL_LIMIT = 10'000'000;
constexpr double CLIP_SMALL_BUDGET = 9'300'000.0;
constexpr double CLIP_SMALL_SHARE = 0.96;
constexpr double CLIP_RETRY_SHARE = 0.97;
constexpr double CLIP_SMALLER_BELOW = 0.25;
constexpr double CLIP_SIZE_POWER = 1.5;
constexpr std::array<int, 3> CLIP_HEIGHTS{720, 480, 360};
constexpr int CLIP_LAST_WAIT_MS = 1500;
constexpr int CLIP_QUIET_MS = 200;
constexpr int CLIP_FLUSH_EVERY_MS = 16;
constexpr double CLIP_NOTE_MS = 6000;
constexpr const char* CLIP_SETTING = "ReplayClip.txt";
constexpr const char* CLIP_PART_NOTE = "ClipPart.txt";
constexpr std::string_view CLIP_PART_ENDING = ".mp4.part";
constexpr const char* OVERLAY_SETTING = "ReplayOverlays.txt";
constexpr int HUD_NAMES_HIDDEN = 4;
constexpr std::array<BarItem, 9> CLIP_MENU_ITEMS{
    BarItem::Clip10,   BarItem::Clip20,   BarItem::Clip30,
    BarItem::ClipQ360, BarItem::ClipQ480, BarItem::ClipQ720,
    BarItem::ClipQ1080, BarItem::ClipSmall, BarItem::ClipRenderAs};
constexpr std::array<BarItem, 5> RENDER_MENU_ITEMS{
    BarItem::RenderQ360, BarItem::RenderQ480, BarItem::RenderQ720, BarItem::RenderQ1080,
    BarItem::RenderAs};
constexpr int CLIP_REQUEST_CLIP = 1;
constexpr int CLIP_REQUEST_RENDER = 2;
constexpr u64 RENDER_FREE_BYTES = 1'000'000'000;
constexpr std::array<int, 3> CLIP_LENGTHS{10, 20, 30};
constexpr std::array<int, 4> CLIP_RESOLUTIONS{360, 480, 720, 1080};
constexpr int CLIP_USUAL_LENGTH = 10;
constexpr int CLIP_USUAL_RESOLUTION = 720;
constexpr int MENU_SONG_HOLD_FRAMES = 900;
constexpr u32 MUSIC_SONG_LIST = 0x174;
constexpr u32 MUSIC_DIRECT_SONG_LIST = 0x2D;
constexpr int CLIP_NATIVE_HEIGHT = 528;
constexpr int CLIP_SCALE_UNCHANGED = -1;
constexpr std::array<BarItem, 5> OVERLAY_MENU_ITEMS{BarItem::Hitboxes, BarItem::Angles,
                                                    BarItem::Hurtboxes, BarItem::Ecb,
                                                    BarItem::Names};

enum class ClipStage
{
  Idle,
  Rewind,
  Record,
  Save,
  Again,
  Name,
  Named,
};

std::atomic<int> s_clip_request{0};
std::atomic<bool> s_clip_cancel{false};
std::atomic<bool> s_clip_small{false};
std::atomic<bool> s_clip_naming{false};
std::atomic<int> s_clip_length{CLIP_USUAL_LENGTH};
std::atomic<int> s_clip_resolution{CLIP_USUAL_RESOLUTION};
std::atomic<int> s_render_resolution{CLIP_USUAL_RESOLUTION};
std::atomic<bool> s_clip_render{false};
std::atomic<bool> s_clip_busy{false};
// A live source whose end has not arrived (SyncRenderLock): clips only, no whole-replay render.
std::atomic<bool> s_render_locked{false};
constexpr const char* RENDER_LOCKED_NOTE =
    "The full replay can be rendered after the game has finished";
std::atomic<int> s_clip_percent{0};
ClipStage s_clip_stage = ClipStage::Idle;
int s_clip_from = 0;
int s_clip_to = 0;
int s_clip_try = 0;
int s_clip_kbps = 0;
int s_clip_frames = 0;
int s_clip_height = 0;
bool s_clip_stepped = false;
bool s_clip_was_paused = false;
int s_clip_return = 0;
int s_clip_scale_before = CLIP_SCALE_UNCHANGED;
std::string s_clip_folder;
ReplayVideoInfo::VideoInfo s_video_info;
std::string s_clip_stem;
std::string s_clip_path;
std::string s_clip_file;
std::string s_clip_note;
double s_clip_note_ms = -1e12;

double BarClockMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::string ClipSettingPath()
{
  return File::GetUserPath(D_CONFIG_IDX) + CLIP_SETTING;
}

std::string ClipPartNotePath()
{
  return File::GetUserPath(D_CONFIG_IDX) + CLIP_PART_NOTE;
}

void NoteClipPart(const std::string& video_path)
{
  File::WriteStringToFile(ClipPartNotePath(), video_path + ".part");
}

void ForgetClipPart()
{
  std::error_code ec;
  std::filesystem::remove(StringToPath(ClipPartNotePath()), ec);
}

void RemoveLeftoverClipPart()
{
  std::string part;
  if (!File::ReadFileToString(ClipPartNotePath(), part))
    return;
  while (!part.empty() && (part.back() == '\n' || part.back() == '\r'))
    part.pop_back();
  std::error_code ec;
  if (part.ends_with(CLIP_PART_ENDING) && std::filesystem::remove(StringToPath(part), ec))
    NOTICE_LOG_FMT(ROLLBACK, "Replay clip: removed an unfinished file left by an earlier run");
  ForgetClipPart();
}

void LoadClipSetting()
{
  std::string text;
  File::ReadFileToString(ClipSettingPath(), text);
  const auto number = [&text](std::string_view name) {
    const std::string key = fmt::format("{}=", name);
    const std::size_t at = text.find(key);
    return at == std::string::npos ? -1 : std::atoi(text.c_str() + at + key.size());
  };
  s_clip_small = number("small") == 1;
  const int length = number("length");
  const int saved = number("resolution");
  const int resolution = saved > 0 ? saved : number("quality");
  s_clip_length = std::ranges::find(CLIP_LENGTHS, length) != CLIP_LENGTHS.end() ?
                      length :
                      CLIP_USUAL_LENGTH;
  const bool known = std::ranges::find(CLIP_RESOLUTIONS, resolution) != CLIP_RESOLUTIONS.end();
  s_clip_resolution = known ? resolution : CLIP_USUAL_RESOLUTION;
  const int render = number("render");
  const bool render_known = std::ranges::find(CLIP_RESOLUTIONS, render) != CLIP_RESOLUTIONS.end();
  s_render_resolution = render_known ? render : CLIP_USUAL_RESOLUTION;
}

int OverlayChoices()
{
  return (Online::ShowHitboxes() ? 1 : 0) | (Online::ShowHurtboxes() ? 2 : 0) |
         (Online::ShowEcb() ? 4 : 0) | (Online::HudNames() != HUD_NAMES_HIDDEN ? 8 : 0) |
         (Online::ShowHitboxAngles() ? 16 : 0);
}

std::atomic<int> s_overlay_saved{-1};

void LoadOverlaySetting()
{
  std::string text;
  File::ReadFileToString(File::GetUserPath(D_CONFIG_IDX) + OVERLAY_SETTING, text);
  const auto on = [&text](std::string_view name, bool usual) {
    if (text.find(fmt::format("{}=1", name)) != std::string::npos)
      return true;
    if (text.find(fmt::format("{}=0", name)) != std::string::npos)
      return false;
    return usual;
  };
  Online::SetTrainingShape("hitboxes", on("hitboxes", false));
  Online::SetTrainingShape("hurtboxes", on("hurtboxes", false));
  Online::SetTrainingShape("ecb", on("ecb", false));
  Online::SetHudNamesShown(on("names", true));
  Online::SetTrainingShape("angles", on("angles", false));
  s_overlay_saved = OverlayChoices();
}

void SaveOverlaySettingIfChanged()
{
  const int now = OverlayChoices();
  if (s_overlay_saved.exchange(now) == now)
    return;
  File::WriteStringToFile(File::GetUserPath(D_CONFIG_IDX) + OVERLAY_SETTING,
                          fmt::format("hitboxes={}\nhurtboxes={}\necb={}\nnames={}\nangles={}\n",
                                      now & 1, (now >> 1) & 1, (now >> 2) & 1, (now >> 3) & 1,
                                      (now >> 4) & 1));
}

void SaveClipSetting()
{
  File::WriteStringToFile(ClipSettingPath(),
                          fmt::format("small={}\nlength={}\nresolution={}\nrender={}\n",
                                      s_clip_small ? 1 : 0, s_clip_length.load(),
                                      s_clip_resolution.load(), s_render_resolution.load()));
}

void WakeBar()
{
  std::lock_guard lock(s_bar_mutex);
  s_pointer.woke_ms = BarClockMs();
}

Rollback::SnapshotRing& Ring()
{
  static Rollback::SnapshotRing ring(KEYFRAME_SLOTS);
  return ring;
}

bool s_quiet = false;
bool s_quiet_was_muted = false;

void SyncQuiet(Core::System& system, bool quiet)
{
  if (quiet == s_quiet || (quiet && LoadCover::Muting()))
    return;
  s_quiet = quiet;
  if (quiet)
  {
    s_quiet_was_muted = Config::Get(Config::MAIN_AUDIO_MUTED);
    Config::SetCurrent(Config::MAIN_AUDIO_MUTED, true);
  }
  else
  {
    Config::SetCurrent(Config::MAIN_AUDIO_MUTED, s_quiet_was_muted);
  }
  AudioCommon::UpdateSoundStream(system);
}

void SyncThrottle()
{
  const bool off = s_rushing || s_rewinding || s_catching || s_clip_stage == ClipStage::Record ||
                   ((s_fast || SkipDrawTest() >= 0) && s_controls);
  if (off == s_throttle_off)
    return;
  s_throttle_off = off;
  Core::SetIsThrottlerTempDisabled(off);
}

u32 ChunkLimit(u32 capacity)
{
  static const long s_limit = [] {
    const char* v = std::getenv("ORCA_TEST_REPLAY_CHUNK");
    return v ? std::strtol(v, nullptr, 0) : 0L;
  }();
  return s_limit > long(REFILL_ROOM) ? std::min(capacity, u32(s_limit)) : capacity;
}

u32 Get32(const std::vector<u8>& b, size_t at)
{
  return u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
}

u16 Get16(const std::vector<u8>& b, size_t at)
{
  return static_cast<u16>(b[at] << 8 | b[at + 1]);
}

bool Pointer(const GuestMemory& m, u32 p)
{
  return p % 4 == 0 && m.Valid(p);
}

std::string NameAt(const GuestMemory& m, u32 object)
{
  if (!Pointer(m, object))
    return {};
  const u32 name = m.Read32(object);
  if (!m.Valid(name))
    return {};
  std::string out;
  for (u32 i = 0; i < 32; ++i)
  {
    const char c = static_cast<char>(m.Read8(name + i));
    if (c == '\0')
      return out;
    out.push_back(c);
  }
  return {};
}

std::optional<std::vector<u8>> Lz11Decompress(const std::vector<u8>& src, size_t at,
                                              size_t expected)
{
  if (at + 4 > src.size() || src[at] != 0x11)
    return std::nullopt;
  size_t size = src[at + 1] | src[at + 2] << 8 | size_t(src[at + 3]) << 16;
  size_t p = at + 4;
  if (size == 0)
  {
    if (p + 4 > src.size())
      return std::nullopt;
    size = src[p] | src[p + 1] << 8 | size_t(src[p + 2]) << 16 | size_t(src[p + 3]) << 24;
    p += 4;
  }
  if (size != expected)
    return std::nullopt;
  std::vector<u8> out;
  out.reserve(size);
  while (out.size() < size)
  {
    if (p >= src.size())
      return std::nullopt;
    const u8 flags = src[p++];
    for (int bit = 0; bit < 8 && out.size() < size; ++bit)
    {
      if (!(flags & (0x80 >> bit)))
      {
        if (p >= src.size())
          return std::nullopt;
        out.push_back(src[p++]);
        continue;
      }
      if (p + 2 > src.size())
        return std::nullopt;
      const u8 b = src[p];
      size_t len = 0, disp = 0;
      switch (b >> 4)
      {
      case 0:
        if (p + 3 > src.size())
          return std::nullopt;
        len = ((b & 0xF) << 4 | src[p + 1] >> 4) + 0x11;
        disp = ((src[p + 1] & 0xF) << 8 | src[p + 2]) + 1;
        p += 3;
        break;
      case 1:
        if (p + 4 > src.size())
          return std::nullopt;
        len = ((b & 0xF) << 12 | src[p + 1] << 4 | src[p + 2] >> 4) + 0x111;
        disp = ((src[p + 2] & 0xF) << 8 | src[p + 3]) + 1;
        p += 4;
        break;
      default:
        len = (b >> 4) + 1;
        disp = ((b & 0xF) << 8 | src[p + 1]) + 1;
        p += 2;
        break;
      }
      if (disp > out.size())
        return std::nullopt;
      for (size_t k = 0; k < len && out.size() < size; ++k)
        out.push_back(out[out.size() - disp]);
    }
  }
  return out;
}

void WriteBytes(GuestMemory& m, u32 address, const u8* data, size_t size)
{
  for (size_t i = 0; i < size; ++i)
    m.Write8(address + static_cast<u32>(i), data[i]);
}

constexpr int CHECK_WINDOW = 2;
constexpr int CHECKS_LOGGED = 5;
std::map<int, u64> s_checks;
std::map<int, u64> s_check_window;
std::vector<u32> s_record_ends;
int s_check_played = -1;
int s_checks_matched = 0;
int s_checks_differed = 0;
// Checks that match playback one record later: the recorder holds one record fewer than playback has
// consumed after the same game step (ip_switch.cpp update(): record() writes the pads of the update
// before, play() consumes this update's). A diagnostic count only.
int s_checks_next = 0;
int s_checks_either = 0;
bool s_checks_reported = false;
int s_seeds_record = 0;
std::array<u32, 3> s_seeds{};
bool s_seeds_written = false;
// Trace items 5, 8, 10, 11 (2026-12-21).
bool s_have_result = false;
std::array<u8, RESULT_BYTES> s_result{};
// Partial replays (2026-12-22): the file's result trailer carries the unfinished mark (kind 2,
// byte 1 bit ReplayCapture::RESULT_UNFINISHED), or the live feed ended with FEED_END_CUT. Only
// then does playback end at the last record (Brawl's player stops there and the fight would go
// on under live pads); a full replay keeps its own end, untouched.
bool s_cut = false;
int s_cut_played = 0;   // the most records seen behind the game's cursor
int s_cut_grace = -1;   // frames since the last record was reached; -1 before
constexpr int CUT_GRACE_FRAMES = 30;
// A finished file that stops at game set (kind 0 or 1 with ReplayCapture::RESULT_STOPS_AT_GAME_SET).
// The game ends by itself from there (neutral pads, PadOverride), so playback goes on past the last
// record until the scene is left, and stops before a sudden death or after a limit.
bool s_stops_at_set = false;
int s_set_played = 0;     // records behind the game's cursor
int s_set_after = -1;     // frames since the last record; -1 before
bool s_set_seen = false;  // the game stood at game set after the last record
constexpr int SET_LIMIT_FRAMES = 600;
std::string s_last_line;
int s_last_played = 0;
u64 s_odd_steps = 0;
u64 s_feed_differs = 0;

// Live source (spectating, slice 1, 2026-12-21): the pad stream is still arriving.
// s_stream_length is what has arrived (always a whole number of records); the game's own count
// of records (section entry +8 in the header in its buffer) is kept at 0xFFFF until the stream
// is final, because Brawl's player stops for good at that count and plays whatever bytes stand
// past the data otherwise (decomp ip_replay.cpp play()). The game is held at the loop top while
// fewer than LIVE_MARGIN whole records stand ahead of its cursor: play() looks ahead over the
// records of one pass and the next record's flag byte.
// Test feeder: ORCA_TEST_REPLAY_LIVE="<records per burst>:<ms between bursts>[:<records at
// start>]" plays a finished .sse as if it arrived that way.
constexpr int LIVE_MARGIN = 8;
constexpr int LIVE_START_RECORDS = 60;
// A seek never goes closer than this to the newest record that has arrived.
constexpr int LIVE_EDGE_RECORDS = 180;
constexpr u32 SECTION_FRAMES = HEADER_SECTIONS + 8;
bool s_live = false;
bool s_live_final = true;
u32 s_live_full = 0;
int s_live_burst = 0;
int s_live_ms = 0;
int s_live_first = 0;
bool s_live_started = false;
std::chrono::steady_clock::time_point s_live_from;
bool s_live_holding = false;
u64 s_live_holds = 0;
u64 s_live_hold_tops = 0;
u64 s_live_appends = 0;
u64 s_live_no_room = 0;
double s_live_hold_ms = 0;
std::chrono::steady_clock::time_point s_live_hold_from;

// A feed file (ReplayCapture.h, "SSLF") as the live source: read again as it grows. The record
// table, the stream and the header's counts are built from what has arrived.
bool s_feed = false;
std::string s_feed_path;
u64 s_feed_pos = 0;
u64 s_feed_blocks = 0;
bool s_feed_bad = false;
u32 s_feed_reason = 0;
std::chrono::steady_clock::time_point s_feed_polled;
std::chrono::steady_clock::time_point s_feed_last_block;
u64 s_feed_size = 0;
constexpr auto FEED_STALL_LIMIT = std::chrono::seconds(30);
// End reasons the reader makes up itself (the writer's are ReplayCapture::FEED_END_*).
constexpr u32 FEED_END_DAMAGED = 100;
constexpr u32 FEED_END_STALLED = 101;
// Once a wait for data has begun it lasts until this many records are ahead, so playing at the
// live edge does not stop and start (and mute and unmute) every frame.
constexpr int LIVE_REBUFFER = 30;
// Socket sources (watching a room): a game starts, and a wait for data ends, with WATCH_LOW records
// ahead; WatchPace keeps the distance to the newest record between WATCH_LOW and WATCH_HIGH around
// WATCH_TARGET with a 2% change of speed. Further behind than WATCH_FAR (joined late, paused) it
// stays at normal speed, or catches up when ORCA_WATCH_CATCHUP=1.
constexpr int WATCH_TARGET = 180;
constexpr int WATCH_LOW = 120;
constexpr int WATCH_HIGH = 240;
constexpr int WATCH_FAR = 600;
constexpr float WATCH_SLOWER = 0.98f;
constexpr float WATCH_FASTER = 1.02f;
constexpr int CATCHUP_DRAW_EVERY = 15;
u64 s_live_bar_waits = 0;
double s_live_bar_ms = 0;

struct FeedBlock
{
  u32 tag = 0;
  std::vector<u8> payload;
};

u32 FeedBe32(const std::vector<u8>& b, std::size_t at)
{
  return u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
}

// A room's feed over a socket (2026-12-22): the feed file's blocks, one per text message
// {"t":"fd","b":"<base64 of the block>"}, from the room server's /watch/<room> socket.
// ORCA_REPLAY_PLAY is then "ws://...", "wss://..." (the whole watch URL, ticket included) or
// "watch:<room code>" (the ticket is asked for at ORCA_SITE). The socket thread owns the
// connection and fills a queue; the game thread only empties it (LivePump) and never waits on
// the network. The thread never takes s_mutex; s_mutex may be held while s_socket.mutex is
// taken, never the other way round.
bool s_feed_socket = false;
// The reader's own end reasons for a socket feed: a different game took its place; the server
// (or the socket) said it is over without the feed's own end block.
constexpr u32 FEED_END_REPLACED = 102;
constexpr u32 FEED_END_LOST = 103;
constexpr int SOCKET_FIRST_TRIES = 60;
constexpr int SOCKET_RETRIES = 15;
// The first connect's overall limit, whatever each try costs (a try can take a 10 s ticket
// timeout, a 10 s connect timeout and a 2 s pause): startup waits on it.
constexpr auto SOCKET_FIRST_WAIT = std::chrono::seconds(120);
constexpr std::size_t SOCKET_QUEUE_MAX = 16u << 20;

// What the socket thread hands to the game thread (WatchPump), in arrival order.
enum class WatchKind
{
  Block,   // {"t":"fd","b":...}: a feed block (HEAD, RECS, ENDF), already checked
  State,   // {"t":"fd-state"}
  Game,    // {"t":"fd-game"}
  Over,    // {"t":"fd-over"}
  End,     // {"t":"fd-end"}, or a block that could not be used (`why` empty)
  Info,    // {"t":"fd-info"}
  Replay,  // {"t":"replay"}
};

struct WatchItem
{
  WatchKind kind = WatchKind::Block;
  FeedBlock block;
  std::string state, id, link, mode, why, text, last_id, last_link;
  std::string what;  // fd-info
  // fd-state's "players": the names, in the server's order (at most 8, each cut to 64).
  std::vector<std::string> names;
  // fd-state's "ports": the GameCube port (0-3) of each of `names`; empty when not told.
  std::vector<int> ports;
  int game = 0;
  int players = 0;
  int last_game = 0;
  u32 reason = 0;
  u32 total = 0;
  u32 last_reason = 0;
  u32 last_total = 0;
  bool has_total = false;
  bool has_last = false;
  bool disputed = false;
  bool last_disputed = false;
  bool tournament = false;
  int compat = -1;  // -1: the message has none
  int watching = 0;
  int record = 0;
};

struct FeedSocketStats
{
  u64 connects = 0;
  u64 reconnects = 0;
  u64 texts = 0;
  u64 blocks = 0;
  u64 bad_blocks = 0;
  u64 resets = 0;
  u64 dropped = 0;
  u64 bytes = 0;
  s64 longest_gap_ms = 0;
};

struct FeedSocket
{
  ~FeedSocket()
  {
    stop = true;
    if (thread.joinable())
      thread.join();
  }

  std::mutex control;
  std::thread thread;
  std::atomic<bool> stop{false};
  std::atomic<bool> done{true};
  // Under mutex.
  std::mutex mutex;
  std::deque<WatchItem> queue;
  std::size_t queued_bytes = 0;
  bool connected = false;
  // Any text at all arrived on some connection.
  bool heard = false;
  // The thread has left for good; end_text reads on after "the feed ".
  bool ended = false;
  std::string end_text;
  // The sentence for the viewer, when there is a better one than "The room has closed".
  std::string end_shown;
  // Items were dropped because the queue was full (taken and cleared by WatchPump).
  bool overflow = false;
  std::chrono::steady_clock::time_point connected_at;
  std::chrono::steady_clock::time_point last_data;
  FeedSocketStats stats;
};
FeedSocket s_socket;

// Watching a room (2026-12-22, build A): the socket thread stays in the room for the life of
// the process and the game thread follows game after game. All of this is the game thread's
// (under s_mutex where s_body is touched), except s_watch_log (its own mutex).
struct WatchGame
{
  int number = 0;
  std::string id, link;
  std::vector<u8> head;
  // A game that is not the one being played: its blocks after the HEAD, and the records in them.
  std::deque<FeedBlock> waiting;
  u32 held = 0;
  bool ended = false;
  u32 reason = 0;
  u32 total = 0;
  s64 ended_unix = 0;
  // Who said it is over: "feed" (the players' end block), "server" (fd-over, or a state that does
  // not call it live), "feed-lost" (fd-end: the game may still go on), "watcher" (made up here),
  // "" not over as far as this PC knows.
  std::string ended_by;
  bool end_said = false;    // the "end" event of this game was given
  int compat = 0;           // playback compatibility number (ReplayCapture.h); 0 unknown
  int compat_logged = -1;
  bool disputed = false;    // the server says so
  bool own_wrong = false;   // this watcher's own check says so (WatchCheck)
  bool noted = false;       // the one note of this game was shown
  // The room's mode and names (seat order) when the game began, for a clip's info.
  std::string mode;
  std::vector<std::string> names;
  std::vector<int> ports;
  bool named = false;  // from the server's state of this very game (it follows the HEAD)
};

struct WatchRoom
{
  bool seen = false;
  bool closed = false;
  std::string state, id, link, mode, closed_why, closed_shown;
  std::vector<std::string> names;
  std::vector<int> ports;
  int game = 0;
  int players = 0;
  int compat = 0;
};

struct WatchNext
{
  bool valid = false;
  int number = 0;
  std::string id, link;
  int compat = 0;
  bool disputed = false;
};

constexpr std::size_t WATCH_GAMES_WAITING_MAX = 4;
constexpr auto WATCH_LEGACY_AFTER = std::chrono::seconds(10);
constexpr auto WATCH_AFTER_GAME = std::chrono::seconds(8);
constexpr auto WATCH_AFTER_GAME_NEXT_READY = std::chrono::seconds(3);

// Following: after a game the process goes back to the main menu image and plays the next one
// (a room's socket, or the files of ORCA_TEST_REPLAY_NEXT).
bool s_follow = false;
bool s_watching = false;
// Front = the game being played (s_watch_playing) or the next one.
std::deque<WatchGame> s_watch_games;
bool s_watch_playing = false;
// 0 not known yet, 1 legacy (no fd-state in 10 s), 2 v2.
int s_watch_mode = 0;
WatchRoom s_watch_room;
WatchNext s_watch_next;
int s_watch_number = 0;  // the highest game number seen
int s_watch_done = 0;    // the highest game number played, skipped or failed

// The names and ports of the game being played, for the picture and for clips.
void WatchUseNames(const WatchGame& game);
std::vector<u8> s_watch_last_head;
bool s_watch_drop = false;  // blocks belong to a HEAD that was not taken
u64 s_watch_dropped = 0;
std::string s_watch_note_id, s_watch_note_link;
std::mutex s_watch_log_mutex;
std::vector<WatchLogEntry> s_watch_log;
std::chrono::steady_clock::time_point s_watch_started;
std::chrono::steady_clock::time_point s_watch_polled;
std::chrono::steady_clock::time_point s_watch_last_new;
// After a game's end: when the process goes back to the menu image.
bool s_after_set = false;
std::chrono::steady_clock::time_point s_after_until;
int s_watch_begun = 0;
int s_watch_fails = 0;
std::string s_watch_fail_why;
// Set where s_mutex is held (ReachEnd, Fail); Hold() acts on it at the same boundary.
bool s_to_idle = false;
Rollback::MachineImage s_menu_image;
bool s_menu_settled = false;
// Experiment E1, step 0: Hold() and Frame() calls on the way to the main menu.
int s_menu_holds = 0;
int s_menu_frames = 0;
// The machine still stands at the frame the menu image was taken at.
bool s_machine_fresh = true;
// The fallback restart between games (the main menu image is missing or could not be loaded):
// the console is reset and the game boots to its main menu again under the cover, in the same
// window and with the room's socket kept. s_restart_title: the title screen was seen since the
// reset (a main menu seen before it is the old one, about to go away).
bool s_restart_wait = false;
bool s_restart_title = false;
int s_restarts = 0;
std::chrono::steady_clock::time_point s_restart_from;
constexpr auto RESTART_LIMIT = std::chrono::seconds(120);
// The wait after a game's end ran out while a clip of that game was still being named, recorded
// or saved: the game is not left until the clip is done.
bool s_after_clip = false;
u64 s_overlap_same = 0;
u64 s_overlap_differ = 0;
s64 s_overlap_first = -1;
int s_overlap_logs = 0;
// The feed ended by another reason than "saved" or "cut" (socket sources only).
bool s_early = false;
// ORCA_TEST_REPLAY_NEXT=<file>[,<file>]: the files played after the first, in one process.
std::deque<std::string> s_next_files;
bool s_chain_first = false;
bool s_chain_loading = false;
int s_chain_number = 0;

bool SocketFeedPath(std::string_view path)
{
  return path.starts_with("ws://") || path.starts_with("wss://") || path.starts_with("watch:");
}

// The room code (or watch id) a socket source names: "watch:<room>", "watch:@<watch id>", or the
// last piece of the URL's path.
std::string SocketRoom(std::string_view source)
{
  if (source.starts_with("watch:"))
    return std::string(source.substr(source.starts_with("watch:@") ? 7 : 6));
  source = source.substr(0, source.find('?'));
  while (source.ends_with('/'))
    source.remove_suffix(1);
  const std::size_t slash = source.rfind('/');
  return std::string(slash == std::string_view::npos ? source : source.substr(slash + 1));
}

// For the log: the ticket's value is never written.
std::string HideTicket(std::string text)
{
  std::size_t at = 0;
  while ((at = text.find("ticket=", at)) != std::string::npos)
  {
    at += 7;
    std::size_t end = at;
    while (end < text.size() && text[end] != '&' && text[end] != ' ' && text[end] != '"' &&
           text[end] != '\'' && text[end] != ')')
    {
      ++end;
    }
    text.replace(at, end - at, "...");
    at += 3;
  }
  return text;
}

// The rule of ReplayStream's WatchSourceAllowed, with the URL's own origin as the rooms origin:
// wss to any host, ws only to localhost or 127.0.0.1, and none of the characters it refuses.
bool SocketUrlAllowed(const std::string& url, std::string* error)
{
  const std::size_t scheme = url.find("://");
  if (scheme == std::string::npos)
  {
    *error = "the watch URL has no scheme";
    return false;
  }
  const std::string origin = url.substr(0, url.find_first_of("/?", scheme + 3));
  return Rollback::ReplayStream::WatchSourceAllowed(url, origin, true, error);
}

// Standard base64 with padding. (Orca::Net::DecodeInlineKeyframe stops at 32 KiB; a feed text
// may hold up to 60000 characters.)
std::optional<std::vector<u8>> FeedBase64(std::string_view text)
{
  if (text.empty() || text.size() % 4 != 0)
    return std::nullopt;
  std::size_t pad = 0;
  while (pad < 2 && text[text.size() - 1 - pad] == '=')
    ++pad;
  const auto value = [](char c) -> int {
    if (c >= 'A' && c <= 'Z')
      return c - 'A';
    if (c >= 'a' && c <= 'z')
      return c - 'a' + 26;
    if (c >= '0' && c <= '9')
      return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
  };
  std::vector<u8> out;
  out.reserve(text.size() / 4 * 3);
  for (std::size_t i = 0; i < text.size(); i += 4)
  {
    const bool last = i + 4 == text.size();
    u32 n = 0;
    for (std::size_t k = 0; k < 4; ++k)
    {
      const int v = last && k >= 4 - pad ? 0 : value(text[i + k]);
      if (v < 0)
        return std::nullopt;
      n = n << 6 | static_cast<u32>(v);
    }
    out.push_back(static_cast<u8>(n >> 16));
    if (!last || pad < 2)
      out.push_back(static_cast<u8>(n >> 8));
    if (!last || pad < 1)
      out.push_back(static_cast<u8>(n));
  }
  return out;
}

std::string SocketStatsText()
{
  if (!s_feed_socket)
    return {};
  std::lock_guard lock(s_socket.mutex);
  const FeedSocketStats& s = s_socket.stats;
  return fmt::format("; socket: {} connect(s), {} reconnect(s), {} texts, {} blocks, {} bad "
                     "blocks, {} bytes, longest gap between data {} ms; {} reset note(s), {} "
                     "item(s) dropped with the queue full; now {}{}",
                     s.connects, s.reconnects, s.texts, s.blocks, s.bad_blocks, s.bytes,
                     s.longest_gap_ms, s.resets, s.dropped,
                     s_socket.connected ? "connected" : "not connected",
                     s_socket.ended ? fmt::format(", over (the feed {})", s_socket.end_text) :
                                      std::string());
}

// False when the stop was asked for during the wait.
bool SocketSleep(std::chrono::milliseconds time)
{
  const auto until = std::chrono::steady_clock::now() + time;
  while (!s_socket.stop && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  return !s_socket.stop;
}

// The socket thread leaves for good. `why` reads on after "the feed "; `shown` is the sentence for
// the viewer.
void SocketOver(const std::string& why, const std::string& shown = {})
{
  {
    std::lock_guard lock(s_socket.mutex);
    s_socket.connected = false;
    if (s_socket.ended)
      return;
    s_socket.ended = true;
    s_socket.end_text = why;
    s_socket.end_shown = shown;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: over: the feed {}", why);
}

// A server's text is cut to this before it is kept or logged.
std::string JsonText(const picojson::object& o, const char* key, std::size_t limit = 300)
{
  const auto it = o.find(key);
  if (it == o.end() || !it->second.is<std::string>())
    return {};
  std::string text = it->second.get<std::string>();
  if (text.size() > limit)
    text.resize(limit);
  for (char& c : text)
  {
    if (static_cast<unsigned char>(c) < 0x20)
      c = ' ';
  }
  return text;
}

std::optional<double> JsonNumber(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  if (it == o.end() || !it->second.is<double>())
    return std::nullopt;
  return it->second.get<double>();
}

u32 JsonU32(const picojson::object& o, const char* key)
{
  const std::optional<double> v = JsonNumber(o, key);
  return v && *v >= 0 && *v <= 4294967295.0 ? static_cast<u32>(*v) : 0;
}

int JsonInt(const picojson::object& o, const char* key)
{
  const std::optional<double> v = JsonNumber(o, key);
  return v && *v >= 0 && *v <= 2000000000.0 ? static_cast<int>(*v) : 0;
}

// Missing (or another type): false.
bool JsonBool(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<bool>() && it->second.get<bool>();
}

// The playback compatibility number of a message; -1 when it has none.
int JsonCompat(const picojson::object& o)
{
  const std::optional<double> v = JsonNumber(o, "compat");
  return v && *v >= 0 && *v <= 1000000.0 && *v == std::floor(*v) ? static_cast<int>(*v) : -1;
}

void SocketPush(WatchItem item)
{
  std::lock_guard lock(s_socket.mutex);
  const std::size_t size = item.block.payload.size() + 256;
  if (s_socket.queued_bytes + size > SOCKET_QUEUE_MAX)
  {
    ++s_socket.stats.dropped;
    s_socket.overflow = true;
    return;
  }
  s_socket.queued_bytes += size;
  s_socket.queue.push_back(std::move(item));
}

// One {"t":"fd"} text: the checks ReadFeedBlocks makes on a block in the file, then the queue.
// The thread never decides what a block means (a repeated HEAD, a new game, an end): the game
// thread does (WatchPump).
void SocketBlock(const picojson::object& message, std::size_t text_size)
{
  const auto b = message.find("b");
  std::optional<std::vector<u8>> bytes;
  if (b != message.end() && b->second.is<std::string>())
    bytes = FeedBase64(b->second.get<std::string>());
  std::string bad;
  u32 tag = 0;
  u32 length = 0;
  if (!bytes)
    bad = "its base64 does not decode";
  else if (bytes->size() < 12)
    bad = "it is shorter than a block's 12 bytes";
  else
  {
    tag = FeedBe32(*bytes, 0);
    length = FeedBe32(*bytes, 4);
    if (length > 0x400000)
      bad = "its length field is over 4 MiB";
    else if (bytes->size() != 12 + std::size_t{length})
      bad = "its length field does not match its size";
    else if (FeedBe32(*bytes, 8 + std::size_t{length}) !=
             static_cast<u32>(Rollback::Harness::HashBytes(bytes->data() + 8, length)))
      bad = "its hash does not match";
  }
  if (!bad.empty())
  {
    {
      std::lock_guard lock(s_socket.mutex);
      ++s_socket.stats.bad_blocks;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: WARNING: a block arrived and {} (text "
                             "{} characters, {} bytes decoded, tag {:08x}, length field {}); the "
                             "game it belongs to ends here as damaged (reason 100)",
                   bad, text_size, bytes ? bytes->size() : 0, tag, length);
    WatchItem end;
    end.kind = WatchKind::End;
    end.text = bad;
    SocketPush(std::move(end));
    return;
  }
  WatchItem item;
  item.kind = WatchKind::Block;
  item.block.tag = tag;
  item.block.payload.assign(bytes->begin() + 8, bytes->begin() + 8 + length);
  const auto now = std::chrono::steady_clock::now();
  u64 blocks = 0;
  {
    std::lock_guard lock(s_socket.mutex);
    FeedSocketStats& s = s_socket.stats;
    if (s_socket.last_data != std::chrono::steady_clock::time_point{})
    {
      s.longest_gap_ms = std::max<s64>(
          s.longest_gap_ms,
          std::chrono::duration_cast<std::chrono::milliseconds>(now - s_socket.last_data).count());
    }
    s_socket.last_data = now;
    blocks = ++s.blocks;
    s.bytes += bytes->size();
  }
  if (tag == ReplayCapture::FEED_HEAD)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: HEAD received: block {} bytes, "
                             "payload {} bytes (text {} characters); block {} on this socket",
                   bytes->size(), length, text_size, blocks);
  }
  else if (tag == ReplayCapture::FEED_ENDF)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: the feed's end block arrived ({} "
                             "bytes, the writer's reason {}); block {} on this socket; staying "
                             "in the room for the next game",
                   length, length >= 8 ? FeedBe32(*bytes, 12) : 0xFFFFFFFF, blocks);
  }
  SocketPush(std::move(item));
}

// Stays in the room for the life of the process. It ends on a stop, when the server says the
// room has closed, when a watch ticket is refused with HTTP 403 (first connect or reconnect), or
// after SOCKET_RETRIES failed reconnects (SOCKET_FIRST_TRIES when the server answers "full";
// SOCKET_FIRST_WAIT of failed first connects).
void FeedSocketThread(const std::string& source)
{
  using Steady = std::chrono::steady_clock;
  int connections = 0;
  int full_answers = 0;
  constexpr int FULL_TRIES = 5;
  bool v2 = false;
  while (!s_socket.stop)
  {
    Common::WebSocket socket;
    std::string error;
    bool connected = false;
    int tries = connections == 0 ? SOCKET_FIRST_TRIES : SOCKET_RETRIES;
    const char* const what = connections == 0 ? "connect" : "reconnect";
    int attempt = 0;
    const auto tries_from = Steady::now();
    for (; attempt < tries && !s_socket.stop && !connected; ++attempt)
    {
      if (attempt > 0)
      {
        if (connections == 0 && Steady::now() - tries_from > SOCKET_FIRST_WAIT)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: the first connect's limit of "
                                   "{} s is over after {} of {} tries; giving up",
                         SOCKET_FIRST_WAIT.count(), attempt, tries);
          break;
        }
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: {} try {} of {} failed ({}); "
                                 "trying again in 2 s",
                       what, attempt, tries, HideTicket(error));
        if (!SocketSleep(std::chrono::seconds(2)))
          break;
      }
      error.clear();
      // A "watch:<room>" source asks for a new ticket on every try.
      int status = 0;
      bool full = false;
      std::string url = Rollback::ReplayStream::WatchTarget(source, &error, &status, &full);
      if (url.empty())
      {
        if (error.empty())
          error = "no watch URL";
        // HTTP 403 is the service's "this room is over or was never made" (its body is a JSON
        // error sentence, so the status is the only sure sign): no retry will change it, at the
        // first connect or at a reconnect.
        if (status == 403)
        {
          SocketOver(fmt::format("ended: the room has closed or was never made (the watch ticket "
                                 "was refused with HTTP 403 at {} try {}: {})",
                                 what, attempt + 1, HideTicket(error)),
                     connections == 0 ? error : std::string());
          return;
        }
        // HTTP 503 with "full": too many people are watching. A few tries, then the server's own
        // sentence is the reason shown.
        // Someone who was already watching goes on trying: the place may be held by this viewer's
        // own dead socket, which the server drops only after 90 s of silence.
        full_answers = full ? full_answers + 1 : 0;
        if (full && connections > 0)
          tries = SOCKET_FIRST_TRIES;
        if (connections == 0 && full_answers >= FULL_TRIES)
        {
          SocketOver(fmt::format("could not be opened: too many are watching (HTTP 503 {} times, "
                                 "{} try {}: {})",
                                 full_answers, what, attempt + 1, HideTicket(error)),
                     error);
          return;
        }
        continue;
      }
      // Asks the server for its v2 messages (fd-state, fd-game, fd-over); an older server
      // ignores the field.
      if (url.find("?v=2") == std::string::npos && url.find("&v=2") == std::string::npos)
        url += url.find('?') == std::string::npos ? "?v=2" : "&v=2";
      if (!SocketUrlAllowed(url, &error))
      {
        SocketOver(fmt::format("could not be opened: the watch URL {} is refused: {}",
                               HideTicket(url), error));
        return;
      }
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: connecting to {} ({} try {} of {})",
                     HideTicket(url), what, attempt + 1, tries);
      connected = socket.Connect(url, std::chrono::seconds(10), &error,
                                 [] { return s_socket.stop.load(); });
    }
    if (s_socket.stop)
      break;
    if (!connected)
    {
      SocketOver(fmt::format("could not be reached: no {} in {} tries: {}", what, attempt,
                             HideTicket(error)));
      return;
    }
    u64 blocks_before = 0;
    {
      std::lock_guard lock(s_socket.mutex);
      s_socket.connected = true;
      s_socket.connected_at = Steady::now();
      ++s_socket.stats.connects;
      if (connections > 0)
        ++s_socket.stats.reconnects;
      blocks_before = s_socket.stats.blocks;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: connected (connection {}, {} blocks "
                             "received before it){}",
                   connections + 1, blocks_before,
                   connections > 0 ? "; the server sends the live game again from its start" : "");
    ++connections;
    full_answers = 0;
    const auto connected_at = Steady::now();
    auto last_ping = connected_at;
    auto last_heard = connected_at;
    std::string lost;
    while (!s_socket.stop)
    {
      if (Steady::now() - last_ping > std::chrono::seconds(15))
      {
        socket.SendText(R"({"t":"ping"})", std::chrono::seconds(2));
        last_ping = Steady::now();
      }
      const std::optional<std::string> text = socket.ReceiveText(std::chrono::milliseconds(100));
      if (!text)
      {
        if (!socket.IsOpen())
        {
          lost = fmt::format("{}, close code {}",
                             socket.Error().empty() ? "closed" : HideTicket(socket.Error()),
                             socket.CloseCode());
          break;
        }
        // v2 has no stall rule; the last resort is a socket on which nothing is heard, not even
        // the answer to a ping.
        if (v2 && Steady::now() - last_heard > std::chrono::seconds(60))
        {
          lost = "nothing heard for 60 s, not even a pong";
          socket.Close();
          break;
        }
        continue;
      }
      last_heard = Steady::now();
      {
        std::lock_guard lock(s_socket.mutex);
        ++s_socket.stats.texts;
        s_socket.heard = true;
      }
      picojson::value value;
      if (!Orca::Json::ParseJson(*text, &value) || !value.is<picojson::object>())
        continue;
      const picojson::object& message = value.get<picojson::object>();
      const auto type = message.find("t");
      if (type == message.end() || !type->second.is<std::string>())
        continue;
      const std::string& t = type->second.get<std::string>();
      if (t == "fd")
      {
        SocketBlock(message, text->size());
      }
      else if (t == "fd-reset")
      {
        // The server sends the live game from its start; the HEAD that follows says which game.
        u64 resets = 0;
        {
          std::lock_guard lock(s_socket.mutex);
          resets = ++s_socket.stats.resets;
        }
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: the server sends a game from its "
                                 "start (reset note {}); waiting for the HEAD that follows",
                       resets);
      }
      else if (t == "fd-state")
      {
        v2 = true;
        WatchItem item;
        item.kind = WatchKind::State;
        item.state = JsonText(message, "state", 16);
        item.game = JsonInt(message, "game");
        item.id = JsonText(message, "id");
        item.link = JsonText(message, "link");
        item.mode = JsonText(message, "mode", 32);
        item.disputed = JsonBool(message, "disputed");
        item.tournament = JsonBool(message, "tournament");
        item.compat = JsonCompat(message);
        item.watching = JsonInt(message, "watching");
        // "players" is a list of names (a bare count is taken too).
        if (const auto players = message.find("players");
            players != message.end() && players->second.is<picojson::array>())
        {
          for (const picojson::value& name : players->second.get<picojson::array>())
          {
            if (item.names.size() >= 8)
              break;
            std::string player = name.is<std::string>() ? name.get<std::string>() : std::string();
            if (player.size() > 64)
              player.resize(64);
            for (char& c : player)
            {
              if (static_cast<unsigned char>(c) < 0x20)
                c = ' ';
            }
            item.names.push_back(std::move(player));
          }
          item.players = static_cast<int>(item.names.size());
          // One port for each name, or none is used.
          if (const auto ports = message.find("ports");
              ports != message.end() && ports->second.is<picojson::array>() &&
              ports->second.get<picojson::array>().size() == item.names.size())
          {
            for (const picojson::value& port : ports->second.get<picojson::array>())
            {
              const double at = port.is<double>() ? port.get<double>() : -1.0;
              const bool good = at == 0.0 || at == 1.0 || at == 2.0 || at == 3.0;
              if (!good || std::ranges::find(item.ports, static_cast<int>(at)) != item.ports.end())
              {
                item.ports.clear();
                break;
              }
              item.ports.push_back(static_cast<int>(at));
            }
          }
        }
        else
        {
          item.players = JsonInt(message, "players");
        }
        if (const auto last = message.find("last");
            last != message.end() && last->second.is<picojson::object>())
        {
          const picojson::object& l = last->second.get<picojson::object>();
          item.has_last = true;
          item.last_game = JsonInt(l, "game");
          item.last_reason = JsonU32(l, "reason");
          item.last_total = JsonU32(l, "total");
          item.last_id = JsonText(l, "id");
          item.last_link = JsonText(l, "link");
          item.last_disputed = JsonBool(l, "disputed");
        }
        const bool closed = item.state == "closed";
        SocketPush(std::move(item));
        if (closed)
        {
          socket.SendText(R"({"t":"leave"})", std::chrono::seconds(1));
          socket.Close();
          SocketOver("ended: the server says the room has closed");
          return;
        }
      }
      else if (t == "fd-game" || t == "fd-over" || t == "fd-end" || t == "replay")
      {
        WatchItem item;
        item.kind = t == "fd-game" ? WatchKind::Game :
                    t == "fd-over" ? WatchKind::Over :
                    t == "fd-end"  ? WatchKind::End :
                                     WatchKind::Replay;
        item.game = JsonInt(message, "game");
        item.id = JsonText(message, "id");
        item.link = JsonText(message, "link");
        item.reason = JsonU32(message, "reason");
        item.has_total = JsonNumber(message, "total").has_value();
        item.total = JsonU32(message, "total");
        item.why = JsonText(message, "why", 32);
        item.disputed = JsonBool(message, "disputed");
        item.compat = JsonCompat(message);
        // An fd-end of a server that gives no reason (the 1.2.0 one) is told apart from a
        // damaged block by this text.
        if (item.kind == WatchKind::End)
          item.text = "the server dropped the feed (fd-end)";
        SocketPush(std::move(item));
      }
      else if (t == "fd-info")
      {
        WatchItem item;
        item.kind = WatchKind::Info;
        item.text = text->substr(0, 400);
        item.what = JsonText(message, "what", 32);
        item.why = JsonText(message, "why", 32);
        item.game = JsonInt(message, "game");
        item.record = JsonInt(message, "record");
        SocketPush(std::move(item));
      }
    }
    const double open_ms =
        std::chrono::duration<double, std::milli>(Steady::now() - connected_at).count();
    if (s_socket.stop)
    {
      socket.SendText(R"({"t":"leave"})", std::chrono::seconds(1));
      socket.Close();
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: closed on a stop request after "
                               "{:.0f} ms",
                     open_ms);
      break;
    }
    {
      std::lock_guard lock(s_socket.mutex);
      s_socket.connected = false;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: disconnected after {:.0f} ms ({}); "
                             "reconnecting in 2 s, up to {} tries 2 s apart",
                   open_ms, lost, SOCKET_RETRIES);
    if (!SocketSleep(std::chrono::seconds(2)))
      break;
  }
}

// Asks the socket thread to stop and waits that long for it. A thread still inside a network
// call past the wait finishes on its own (it holds nothing of the game's) and is joined at exit.
void StopFeedSocket(std::chrono::milliseconds wait)
{
  std::lock_guard control(s_socket.control);
  if (!s_socket.thread.joinable())
    return;
  s_socket.stop = true;
  const auto from = std::chrono::steady_clock::now();
  while (!s_socket.done && std::chrono::steady_clock::now() - from < wait)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
  if (s_socket.done)
  {
    s_socket.thread.join();
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: thread stopped and joined in {:.0f} "
                             "ms",
                   ms);
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: WARNING: the thread is still in a "
                             "network call after {:.0f} ms; it is joined at exit",
                   ms);
  }
}

void StartFeedSocket(const std::string& source)
{
  StopFeedSocket(std::chrono::seconds(15));
  std::lock_guard control(s_socket.control);
  if (s_socket.thread.joinable())
    s_socket.thread.join();
  {
    std::lock_guard lock(s_socket.mutex);
    s_socket.queue.clear();
    s_socket.queued_bytes = 0;
    s_socket.connected = false;
    s_socket.heard = false;
    s_socket.ended = false;
    s_socket.end_text.clear();
    s_socket.end_shown.clear();
    s_socket.overflow = false;
    s_socket.connected_at = {};
    s_socket.last_data = {};
    s_socket.stats = {};
  }
  s_socket.stop = false;
  s_socket.done = false;
  s_socket.thread = std::thread([source] {
    FeedSocketThread(source);
    s_socket.done = true;
  });
}

// Every whole block past what was read before; a block still being written is left for later.
std::vector<FeedBlock> ReadFeedBlocks()
{
  std::vector<FeedBlock> out;
  std::ifstream file(StringToPath(s_feed_path), std::ios::binary);
  if (!file)
    return out;
  file.seekg(0, std::ios::end);
  const u64 size = static_cast<u64>(file.tellg());
  // The stall limit counts bytes, not whole blocks: a long block still arriving is not a stall.
  if (size != s_feed_size)
  {
    s_feed_size = size;
    s_feed_last_block = std::chrono::steady_clock::now();
  }
  if (size <= s_feed_pos)
    return out;
  std::vector<u8> data(static_cast<std::size_t>(size - s_feed_pos));
  file.seekg(static_cast<std::streamoff>(s_feed_pos));
  file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
  data.resize(static_cast<std::size_t>(file.gcount()));
  std::size_t at = 0;
  if (s_feed_pos == 0)
  {
    if (data.size() < 8)
      return out;
    if (FeedBe32(data, 0) != ReplayCapture::FEED_MAGIC ||
        FeedBe32(data, 4) != ReplayCapture::FEED_VERSION)
    {
      s_feed_bad = true;
      return out;
    }
    at = 8;
  }
  while (data.size() - at >= 12)
  {
    const u32 length = FeedBe32(data, at + 4);
    if (length > 0x400000)
    {
      s_feed_bad = true;
      break;
    }
    if (data.size() - at < 12 + std::size_t{length})
      break;
    FeedBlock block;
    block.tag = FeedBe32(data, at);
    block.payload.assign(data.begin() + at + 8, data.begin() + at + 8 + length);
    if (FeedBe32(data, at + 8 + length) !=
        static_cast<u32>(Rollback::Harness::HashBytes(block.payload.data(), block.payload.size())))
    {
      s_feed_bad = true;
      break;
    }
    out.push_back(std::move(block));
    at += 12 + std::size_t{length};
  }
  s_feed_pos += at;
  if (s_feed_bad)
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: WARNING: the feed is damaged at byte "
                             "{}; nothing more is read from it",
                   s_feed_pos);
  return out;
}

void WatchEvent(picojson::object event);

// The watcher's own check (plan 2, 2.9): the players' game sends its gameplay checksum every 15
// records (CHKS blocks). State recorded at count r with game frame G is compared with playback at
// consumed record r + 1 AND game frame G (the recorder writes the pads of the update before, the
// player consumes this update's); another game frame there (a disc wait delayed the step) is not
// comparable. Log only until CHECK_NOTICE_DEFAULT is set true or ORCA_WATCH_CHECK_NOTICE=1.
constexpr bool CHECK_NOTICE_DEFAULT = false;
constexpr int CHECK_WRONG_AFTER = 3;
constexpr int CHECK_SKIPPED_RUN = 20;
constexpr int CHECK_SAID = 5;

struct WatchSample
{
  u32 game_frame = 0;
  u32 sum = 0;
  std::string line;
};

struct WatchCheckState
{
  std::map<int, WatchSample> theirs;
  std::map<int, std::vector<WatchSample>> mine;
  std::set<int> judged;
  int at = 0;  // the record playback has consumed, now
  int blocks = 0;
  int bad_blocks = 0;
  int matched = 0;
  int differed = 0;
  int skipped = 0;
  int late = 0;
  int wrong_run = 0;
  int wrong_from = 0;
  int skipped_run = 0;
  int matched_from = 0;
  bool wrong = false;
  bool long_skip_said = false;
};
WatchCheckState s_watch_check;

bool CheckNoticeOn()
{
  static const bool s_on = [] {
    const std::string v = Orca::GetEnv("ORCA_WATCH_CHECK_NOTICE");
    return v.empty() ? CHECK_NOTICE_DEFAULT : v == "1";
  }();
  return s_on;
}

int WatchGameNumber()
{
  return s_watch_playing && !s_watch_games.empty() ? s_watch_games.front().number : 0;
}

void WatchCheckEvent(const char* what, int record)
{
  picojson::object o;
  o["e"] = picojson::value(std::string("check"));
  o["what"] = picojson::value(std::string(what));
  o["game"] = picojson::value(static_cast<double>(WatchGameNumber()));
  o["record"] = picojson::value(static_cast<double>(record));
  o["matched"] = picojson::value(static_cast<double>(s_watch_check.matched));
  o["differed"] = picojson::value(static_cast<double>(s_watch_check.differed));
  o["skipped"] = picojson::value(static_cast<double>(s_watch_check.skipped));
  o["notice"] = picojson::value(CheckNoticeOn());
  WatchEvent(std::move(o));
}

// Judges the sample at count r once, when both sides are there, whichever came first.
void JudgeWatch(int r)
{
  WatchCheckState& c = s_watch_check;
  const auto theirs = c.theirs.find(r);
  if (theirs == c.theirs.end() || c.judged.contains(r))
    return;
  const auto mine = c.mine.find(r);
  const WatchSample* same_frame = nullptr;
  if (mine != c.mine.end())
  {
    for (const WatchSample& sample : mine->second)
    {
      if (sample.game_frame == theirs->second.game_frame)
        same_frame = &sample;
    }
  }
  if (!same_frame)
  {
    // Playback may still come to it, or the game frame may still move on at this record.
    if (c.at <= r + 1)
      return;
    ++c.skipped;
    if (c.skipped <= CHECK_SAID)
    {
      std::string frames;
      if (mine != c.mine.end())
      {
        for (const WatchSample& sample : mine->second)
          frames += fmt::format("{}{}", frames.empty() ? "" : "/", sample.game_frame);
      }
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: not comparable at record {} (game "
                               "frame {} in the players' game, {} here); {} so far",
                     r, theirs->second.game_frame, frames.empty() ? "not seen" : frames, c.skipped);
    }
    if (++c.skipped_run == CHECK_SKIPPED_RUN && !std::exchange(c.long_skip_said, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: a long run not comparable: {} "
                               "samples in a row up to record {}; no verdict",
                     c.skipped_run, r);
    }
  }
  else if (same_frame->sum == theirs->second.sum)
  {
    c.wrong_run = 0;
    c.skipped_run = 0;
    if (c.matched_from == 0)
      c.matched_from = r;
    if (++c.matched % 20 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: matched {}, records {}-{}",
                     c.matched, c.matched_from, r);
      c.matched_from = 0;
    }
  }
  else
  {
    c.skipped_run = 0;
    if (++c.wrong_run == 1)
      c.wrong_from = r;
    if (++c.differed <= CHECK_SAID)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: differs at record {} (game frame "
                               "{}): the players' game {:08x}, here {:08x}; here: {}",
                     r, same_frame->game_frame, theirs->second.sum, same_frame->sum,
                     same_frame->line);
    }
    if (c.wrong_run >= CHECK_WRONG_AFTER && !std::exchange(c.wrong, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: PICTURE WRONG from record {} ({}): "
                               "{} samples in a row differ, up to record {}",
                     c.wrong_from, CheckNoticeOn() ? "shown" : "log only", c.wrong_run, r);
      if (s_watch_playing && !s_watch_games.empty())
        s_watch_games.front().own_wrong = true;
      WatchCheckEvent("wrong", c.wrong_from);
    }
  }
  c.judged.insert(r);
  if (mine != c.mine.end())
    c.mine.erase(mine);
  c.theirs.erase(theirs);
}

// Playback stands behind record `played` at game frame `game_frame` (called at every boundary of
// the pad stream, also when only the game frame moved on).
void WatchCheckFrame(Core::System& system, int played)
{
  WatchCheckState& c = s_watch_check;
  const int before = std::exchange(c.at, played);
  // The samples playback has just gone past without a comparable game frame.
  if (played > before)
  {
    constexpr int EVERY = ReplayCapture::CHKS_EVERY;
    for (int r = std::max((before - 1) / EVERY, 1) * EVERY; r + 1 < played; r += EVERY)
      JudgeWatch(r);
  }
  const int r = played - 1;
  if (r <= 0 || r % ReplayCapture::CHKS_EVERY != 0 || c.judged.contains(r))
    return;
  const u32 game_frame = Rollback::Region::ReadMatchEnd(system.GetMemory()).game_frame;
  std::vector<WatchSample>& mine = c.mine[r];
  if (std::ranges::find(mine, game_frame, &WatchSample::game_frame) == mine.end())
  {
    // ORCA_TEST_WATCH_BREAK=<record>: this side's sum is altered from there on.
    static const int s_break = std::atoi(Orca::GetEnv("ORCA_TEST_WATCH_BREAK").c_str());
    WatchSample sample;
    sample.game_frame = game_frame;
    sample.sum = static_cast<u32>(Rollback::Harness::ReplayCheckSum(system));
    if (s_break > 0 && r >= s_break)
      sample.sum ^= 1;
    sample.line = s_last_line;
    mine.push_back(std::move(sample));
  }
  JudgeWatch(r);
}

// A CHKS block (ReplayCapture.h) of the game being played. The first copy of a sample is kept. A
// block that does not fit its layout is dropped, never the game.
void ApplyChecks(const std::vector<u8>& p)
{
  WatchCheckState& c = s_watch_check;
  constexpr u32 STEP = ReplayCapture::HASH_STEP;
  constexpr u32 EVERY = ReplayCapture::CHKS_EVERY;
  const u32 version = p.size() >= 16 ? FeedBe32(p, 0) : 0;
  const u32 from = p.size() >= 16 ? FeedBe32(p, 4) : 0;
  const u32 to = p.size() >= 16 ? FeedBe32(p, 8) : 0;
  const u32 count = p.size() >= 16 ? FeedBe32(p, 12) : 0;
  bool good = version == ReplayCapture::CHKS_VERSION && from % STEP == 0 && to % STEP == 0 &&
              to > from && (to - from) / STEP <= u32{ReplayCapture::CHKS_MAX_STEPS} &&
              to <= 0x1000000 && count <= (to - from) / EVERY &&
              p.size() == 16 + std::size_t{count} * 12;
  for (u32 i = 0, last = from; good && i < count; ++i)
  {
    const u32 record = FeedBe32(p, 16 + std::size_t{i} * 12);
    good = record > last && record <= to && record % EVERY == 0;
    last = record;
  }
  if (!good)
  {
    if (++c.bad_blocks <= CHECK_SAID)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: a block was dropped: {} bytes, "
                               "version {}, records {}-{}, {} samples",
                     p.size(), version, from + 1, to, count);
    }
    return;
  }
  if (++c.blocks == 1)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: first block of game {}: records "
                             "{}-{}, {} samples; the result is {}",
                   WatchGameNumber(), from + 1, to, count,
                   CheckNoticeOn() ? "shown to the viewer" : "log only");
  }
  int late = 0;
  for (u32 i = 0; i < count; ++i)
  {
    const std::size_t at = 16 + std::size_t{i} * 12;
    const int record = static_cast<int>(FeedBe32(p, at));
    if (c.judged.contains(record))
      continue;
    WatchSample sample;
    sample.game_frame = FeedBe32(p, at + 4);
    sample.sum = FeedBe32(p, at + 8);
    if (!c.theirs.emplace(record, std::move(sample)).second)
      continue;
    if (c.at > record)
      ++late;
    JudgeWatch(record);
  }
  if (late > 0 && ((c.late += late) == late || c.late % 100 < late))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: arrived after it was played: {} "
                             "sample(s) of records {}-{}, playback at {}; {} so far (judged all "
                             "the same)",
                   late, from + 1, to, c.at, c.late);
  }
}

void ApplyFeedBlock(const FeedBlock& block)
{
  ++s_feed_blocks;
  const std::vector<u8>& p = block.payload;
  if (block.tag == ReplayCapture::FEED_CHKS)
  {
    if (s_feed_socket)
      ApplyChecks(p);
    return;
  }
  if (block.tag == ReplayCapture::FEED_RECS && p.size() >= 8 && !s_live_final)
  {
    const u32 first = FeedBe32(p, 0);
    const u32 count = FeedBe32(p, 4);
    if (first > s_record_ends.size())
    {
      s_feed_bad = true;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: WARNING: records {}-{} arrived "
                               "after record {}; a piece is missing, nothing more is read",
                     first + 1, first + count, s_record_ends.size());
      return;
    }
    std::size_t at = 8;
    u32 compared = 0;
    u32 different = 0;
    for (u32 i = 0; i < count; ++i)
    {
      const u32 size = at < p.size() ? ReplayCapture::RecordSize(p[at]) : 0;
      if (size == 0 || at + size > p.size())
      {
        s_feed_bad = true;
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: WARNING: a record block does "
                                 "not hold whole records; nothing more is read");
        return;
      }
      // A record that already arrived (a block sent twice) is skipped.
      if (first + i == s_record_ends.size())
      {
        s_body.insert(s_body.end(), p.begin() + at, p.begin() + at + size);
        s_stream_length += size;
        s_record_ends.push_back(s_stream_length);
        s_total = static_cast<int>(s_record_ends.size());
      }
      else if (s_feed_socket)
      {
        // Socket sources: the record held is kept, and compared with the one arriving (after
        // a change of sender the new one sends the last records again).
        const u32 index = first + i;
        const u32 from = index == 0 ? 0 : s_record_ends[index - 1];
        const u32 held = s_record_ends[index] - from;
        const bool same = held == size &&
                          std::equal(p.begin() + at, p.begin() + at + size,
                                     s_body.begin() + s_stream_offset + from);
        ++compared;
        if (same)
        {
          ++s_overlap_same;
        }
        else
        {
          ++different;
          ++s_overlap_differ;
          if (s_overlap_first < 0)
            s_overlap_first = index;
        }
      }
      at += size;
    }
    if (compared > 0 && (different > 0 || ++s_overlap_logs <= 8))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: overlap after a sender change "
                               "or a resend: {} records compared, {} different{} (block of "
                               "records {}-{}; {} compared and {} different in this game so "
                               "far); the records held are kept",
                     s_watch_playing && !s_watch_games.empty() ? s_watch_games.front().number : 0,
                     compared, different,
                     s_overlap_first >= 0 ? fmt::format(" (first at record {})", s_overlap_first) :
                                            std::string(),
                     first + 1, first + count, s_overlap_same + s_overlap_differ,
                     s_overlap_differ);
    }
  }
  else if (block.tag == ReplayCapture::FEED_ENDF && p.size() >= 8 && !s_live_final)
  {
    u32 total = FeedBe32(p, 0);
    s_feed_reason = FeedBe32(p, 4);
    if (total > s_record_ends.size())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: WARNING: the feed ends at record "
                               "{} but only {} arrived",
                     total, s_record_ends.size());
      // A socket's game that "saved" at more records than arrived is not the saved game: Brawl's
      // player would stop at the last record held and the fight go on under neutral pads with
      // no end. It ends as lost (cut short at the last record), and its result bytes, which
      // belong to the full game, are not taken.
      if (s_feed_socket && s_feed_reason == ReplayCapture::FEED_END_SAVED)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: the end block says saved (reason "
                                 "0) at {} records but only {} are held: taken as lost (reason "
                                 "{}), playback ends at the last record held",
                       total, s_record_ends.size(), FEED_END_LOST);
        s_feed_reason = FEED_END_LOST;
      }
      total = static_cast<u32>(s_record_ends.size());
    }
    s_record_ends.resize(total);
    s_stream_length = total == 0 ? 0 : s_record_ends[total - 1];
    s_body.resize(std::size_t{s_stream_offset} + s_stream_length);
    // The four fields the save fills in (ReplayCapture::GameEnded).
    const auto put16 = [](u32 at, u32 v) {
      s_body[at] = u8(v >> 8);
      s_body[at + 1] = u8(v);
    };
    const auto put32 = [](u32 at, u32 v) {
      s_body[at] = u8(v >> 24);
      s_body[at + 1] = u8(v >> 16);
      s_body[at + 2] = u8(v >> 8);
      s_body[at + 3] = u8(v);
    };
    put16(0x06, total);
    put32(HEADER_LENGTH, s_stream_length);
    put32(HEADER_SECTIONS + 4, s_stream_length);
    put16(SECTION_FRAMES, total);
    if (p.size() >= 8 + s_result.size() && (s_feed_reason == ReplayCapture::FEED_END_SAVED ||
                                            s_feed_reason == ReplayCapture::FEED_END_CUT))
    {
      std::copy_n(p.begin() + 8, s_result.size(), s_result.begin());
      s_have_result = true;
    }
    if (s_feed_reason == ReplayCapture::FEED_END_CUT)
    {
      s_cut = true;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: cut short: the feed ended with reason {} (the "
                               "game was cut short) at {} records, result bytes {}; playback "
                               "ends at the last record after {} frames of grace",
                     s_feed_reason, total,
                     s_have_result ? ReplayCapture::TraceHex(s_result.data(), s_result.size()) :
                                     std::string("none"),
                     CUT_GRACE_FRAMES);
    }
    else if (s_feed_socket && s_feed_reason != ReplayCapture::FEED_END_SAVED)
    {
      // Socket sources only (a feed file keeps its behaviour): any other end than "saved" also
      // ends playback at the last record, as a cut does. The game's player would otherwise
      // stop there and the fight go on under live pads.
      s_cut = true;
      s_early = true;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: cut short: the feed ended early with reason {} "
                               "(1 abandoned, 2 restarted, 3 not saved, 100 damaged or dropped, "
                               "101 stalled, 102 a newer game, 103 lost) at {} records; playback "
                               "ends at the last record after {} frames of grace",
                     s_feed_reason, total, CUT_GRACE_FRAMES);
    }
    s_total = static_cast<int>(total);
    s_live_final = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: live source: final (reason {}): {} records, pad stream {} "
                   "bytes, hash {:016x}; file's first 0x388 bytes hash {:016x}; the game's "
                   "replay buffer (not compared: live){}",
                   s_feed_reason, total, s_stream_length,
                   s_stream_length ?
                       Rollback::Harness::HashBytes(s_body.data() + s_stream_offset,
                                                    s_stream_length) :
                       0,
                   Rollback::Harness::HashBytes(s_body.data(), HEADER_SIZE), SocketStatsText());
  }
}

int RecordsIn(u32 stream_bytes)
{
  return static_cast<int>(std::ranges::upper_bound(s_record_ends, stream_bytes) -
                          s_record_ends.begin());
}

// ---------------------------------------------------------------------------------------------
// Watching a room: the game thread's side (plan 3.3). Called with s_mutex held.

int s_ui_events = 0;       // given to the launcher
int s_ui_events_kept = 0;  // pace and catchup: the launcher has no use for them

// One event: to the launcher that listens ("watch" messages, Status.h), and one JSON line in
// ORCA_WATCH_EVENTS=<file>, for the harness.
void WatchEvent(picojson::object event)
{
  static const std::string s_path = Orca::GetEnv("ORCA_WATCH_EVENTS");
  static const bool s_listening = [] {
    const bool listening = Orca::Status::UiListening();
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: events: a launcher is {}listening",
                   listening ? "" : "not ");
    return listening;
  }();
  if (s_path.empty() && !s_listening)
    return;
  event["at"] = picojson::value(static_cast<double>(std::time(nullptr)));
  if (s_listening)
  {
    const std::string name = event["e"].to_str();
    if (name == "pace" || name == "catchup")
      ++s_ui_events_kept;
    else if (Orca::Status::Ui("watch", picojson::value(event).serialize()))
      ++s_ui_events;
  }
  if (s_path.empty())
    return;
  std::ofstream file(StringToPath(s_path), std::ios::binary | std::ios::app);
  if (file)
    file << picojson::value(event).serialize() << '\n';
}

picojson::object GameEvent(const char* e, const WatchGame& g)
{
  picojson::object o;
  o["e"] = picojson::value(std::string(e));
  o["game"] = picojson::value(static_cast<double>(g.number));
  o["id"] = picojson::value(g.id);
  o["link"] = picojson::value(g.link);
  o["ended"] = picojson::value(g.ended);
  o["reason"] = picojson::value(static_cast<double>(g.reason));
  o["total"] = picojson::value(static_cast<double>(g.total));
  o["ended_at"] = picojson::value(static_cast<double>(g.ended_unix));
  o["disputed"] = picojson::value(g.disputed);
  o["compat"] = picojson::value(static_cast<double>(g.compat));
  const std::string_view name = e;
  if (name == "over" || name == "end" || name == "played" || name == "failed")
    o["ended_by"] = picojson::value(g.ended_by);
  return o;
}

// The game's end is on the viewer's screen: once for each game.
void WatchEndShown()
{
  if (!s_watching || !s_watch_playing || s_watch_games.empty())
    return;
  WatchGame& g = s_watch_games.front();
  if (std::exchange(g.end_said, true))
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: end shown: game {}, ended by '{}', reason {}{}",
                 g.number, g.ended_by, g.reason,
                 g.ended_by == "feed" || g.ended_by == "server" ?
                     "" :
                     "; the game itself is NOT known to be over");
  WatchEvent(GameEvent("end", g));
}

// The server says a game is over that had ended here for a reason of this watcher's own.
void WatchEndConfirmed(WatchGame& g)
{
  if (!g.ended || g.ended_by == "feed" || g.ended_by == "server")
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: the server confirms its end (it had "
                           "ended here by '{}')",
                 g.number, g.ended_by);
  g.ended_by = "server";
}

// The game's row in s_watch_log (made if missing); `outcome` empty keeps the row's.
void NoteLog(const WatchGame& g, std::string_view outcome)
{
  std::lock_guard lock(s_watch_log_mutex);
  auto it = std::ranges::find(s_watch_log, g.number, &WatchLogEntry::game);
  if (it == s_watch_log.end())
  {
    WatchLogEntry row;
    row.game = g.number;
    row.outcome = "waiting";
    s_watch_log.push_back(std::move(row));
    it = s_watch_log.end() - 1;
  }
  it->id = g.id;
  it->link = g.link;
  it->reason = g.reason;
  it->total = g.total;
  it->ended_unix = g.ended_unix;
  it->disputed = g.disputed;
  if (!outcome.empty())
    it->outcome = std::string(outcome);
}

int WatchFind(int number)
{
  for (std::size_t i = 0; i < s_watch_games.size(); ++i)
  {
    if (s_watch_games[i].number == number)
      return static_cast<int>(i);
  }
  return -1;
}

u32 WatchHeld(std::size_t index)
{
  return s_watch_playing && index == 0 ? static_cast<u32>(s_record_ends.size()) :
                                         s_watch_games[index].held;
}

// The replay id and link of a game (known from the game's creation; it can change when the
// upload is stored late). Also for a game that already left the queue: its row keeps up.
void WatchSetId(int number, const std::string& id, const std::string& link)
{
  if (number <= 0 || (id.empty() && link.empty()))
    return;
  if (const int index = WatchFind(number); index >= 0)
  {
    WatchGame& g = s_watch_games[index];
    if (g.id == id && g.link == link)
      return;
    if (!g.id.empty() && g.id != id)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: id changed from {} to {} (link "
                               "{})",
                     number, g.id, id, link);
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: replay id {}, link {}", number,
                     id, link);
    }
    g.id = id;
    g.link = link;
    NoteLog(g, {});
    WatchEvent(GameEvent("game", g));
    return;
  }
  std::string old;
  bool changed = false;
  {
    std::lock_guard lock(s_watch_log_mutex);
    const auto it = std::ranges::find(s_watch_log, number, &WatchLogEntry::game);
    if (it != s_watch_log.end() && (it->id != id || it->link != link))
    {
      old = it->id;
      it->id = id;
      it->link = link;
      changed = true;
    }
  }
  if (!changed)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: id changed from {} to {} (link {}); "
                           "the game already left the queue",
                 number, old.empty() ? "none" : old, id, link);
  picojson::object o;
  o["e"] = picojson::value(std::string("game"));
  o["game"] = picojson::value(static_cast<double>(number));
  o["id"] = picojson::value(id);
  o["link"] = picojson::value(link);
  WatchEvent(std::move(o));
}

// The server says the players' games did not match. The viewer's note is WatchNote's.
void WatchDispute(int number, std::string_view why, int record, std::string_view source)
{
  if (number <= 0)
    return;
  const int index = WatchFind(number);
  if (index >= 0 ? s_watch_games[index].disputed :
                   s_watch_next.number == number && s_watch_next.disputed)
  {
    return;
  }
  if (s_watch_next.number == number)
    s_watch_next.disputed = true;
  if (index >= 0)
  {
    s_watch_games[index].disputed = true;
    NoteLog(s_watch_games[index], {});
  }
  else
  {
    std::lock_guard lock(s_watch_log_mutex);
    const auto row = std::ranges::find(s_watch_log, number, &WatchLogEntry::game);
    if (row != s_watch_log.end())
    {
      if (row->disputed)
        return;
      row->disputed = true;
    }
    else if (s_watch_next.number != number)
    {
      return;  // a game from before this watcher came
    }
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the server says disputed: game {} (why {}, "
                           "record {}, from {}){}",
                 number, why.empty() ? "not said" : why, record, source,
                 index < 0 ? "; the game is not in the queue" : "");
  picojson::object o;
  o["e"] = picojson::value(std::string("disputed"));
  o["game"] = picojson::value(static_cast<double>(number));
  o["why"] = picojson::value(std::string(why));
  o["record"] = picojson::value(static_cast<double>(record));
  o["from"] = picojson::value(std::string(source));
  WatchEvent(std::move(o));
}

void WatchMarkEnded(WatchGame& g, u32 reason, u32 total, std::string_view by)
{
  g.ended = true;
  g.reason = reason;
  g.total = total;
  g.ended_unix = static_cast<s64>(std::time(nullptr));
  g.ended_by = std::string(by);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: over: game {}, ended by '{}', reason {}, {} "
                           "records",
                 g.number, by, reason, total);
  NoteLog(g, {});
  WatchEvent(GameEvent("over", g));
}

// Ends a game without the feed's own end block: a made-up ENDF at no more than what is held.
void WatchEnd(std::size_t index, u32 reason, u32 total, std::string_view why,
              std::string_view by)
{
  WatchGame& g = s_watch_games[index];
  if (g.ended)
    return;
  const bool playing = s_watch_playing && index == 0;
  const u32 held = WatchHeld(index);
  // "Saved" at more records than are held is not the saved game (blocks were lost on the way):
  // it ends as lost, which ends playback at the last record held.
  if (total > held && reason == ReplayCapture::FEED_END_SAVED)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: the end says saved (reason 0) at "
                             "{} records but only {} are held: taken as lost (reason {})",
                   g.number, total, held, FEED_END_LOST);
    reason = FEED_END_LOST;
  }
  total = std::min(total, held);
  FeedBlock end;
  end.tag = ReplayCapture::FEED_ENDF;
  for (const u32 v : {total, reason})
  {
    for (int shift = 24; shift >= 0; shift -= 8)
      end.payload.push_back(static_cast<u8>(v >> shift));
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} ended by the watcher: reason {} at "
                           "record {} of {} held ({}): {} (100 damaged or dropped, 101 stalled, "
                           "102 a newer game, 103 lost)",
                 g.number, reason, total, held, playing ? "being played" : "waiting", why);
  if (playing)
  {
    ApplyFeedBlock(end);
  }
  else
  {
    g.waiting.push_back(std::move(end));
    g.held = total;
  }
  WatchMarkEnded(g, reason, total, by);
}

// Every game that has not ended, except number `keep`.
void WatchEndOthers(int keep, u32 reason, std::string_view why)
{
  for (std::size_t i = 0; i < s_watch_games.size(); ++i)
  {
    if (!s_watch_games[i].ended && s_watch_games[i].number != keep)
      WatchEnd(i, reason, WatchHeld(i), why, "watcher");
  }
}

// A game leaves the queue without being played.
void WatchSkip(std::size_t index, std::string_view why)
{
  const WatchGame& g = s_watch_games[index];
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} skipped: {} records ({}); games "
                           "waiting {}",
                 g.number, WatchHeld(index), why, s_watch_games.size() - 1);
  NoteLog(g, "skipped");
  WatchEvent(GameEvent("skipped", g));
  s_watch_done = std::max(s_watch_done, g.number);
  s_watch_games.erase(s_watch_games.begin() + static_cast<std::ptrdiff_t>(index));
}

void WatchTakeBlock(WatchItem& item, std::chrono::steady_clock::time_point now)
{
  FeedBlock& block = item.block;
  if (block.tag == ReplayCapture::FEED_HEAD)
  {
    if (block.payload.size() < 8)
      return;
    int number = s_watch_next.valid ? s_watch_next.number : 0;
    const char* repeat = nullptr;
    if (number > 0)
    {
      if (const int index = WatchFind(number); index >= 0)
      {
        repeat = "the HEAD of a game already held (the server sends it again from its start)";
        s_watch_drop = static_cast<std::size_t>(index) + 1 != s_watch_games.size();
      }
      else if (number <= s_watch_done)
      {
        repeat = "the HEAD of a game that already left the queue";
        s_watch_drop = true;
      }
    }
    else if (!s_watch_games.empty() && s_watch_games.back().head == block.payload)
    {
      repeat = "the same HEAD again (the server sends the feed again from its start)";
      s_watch_drop = false;
    }
    else if (s_watch_games.empty() && !s_watch_last_head.empty() &&
             s_watch_last_head == block.payload)
    {
      repeat = "the HEAD of the game that just left the queue";
      s_watch_drop = true;
    }
    if (repeat)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: HEAD ignored (game {}): {}; its blocks "
                               "are {}",
                     number, repeat,
                     s_watch_drop ? "dropped" : "compared with the records already held");
      return;
    }
    if (number <= 0)
      number = s_watch_number + 1;
    s_watch_number = std::max(s_watch_number, number);
    WatchEndOthers(number, FEED_END_REPLACED, "a newer game's HEAD arrived");
    WatchGame g;
    g.number = number;
    g.id = s_watch_next.valid ? s_watch_next.id : s_watch_note_id;
    g.link = s_watch_next.valid ? s_watch_next.link : s_watch_note_link;
    if (s_watch_next.valid)
    {
      g.compat = s_watch_next.compat;
      g.disputed = s_watch_next.disputed;
    }
    g.head = block.payload;
    g.mode = s_watch_room.mode;
    g.names = s_watch_room.names;
    g.ports = s_watch_room.ports;
    g.named = s_watch_room.state == "live" && s_watch_room.game == number;
    s_watch_last_head = block.payload;
    s_watch_drop = false;
    s_watch_last_new = now;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: HEAD taken ({} bytes, hash "
                             "{:016x}); replay id {}, link {}; {} game(s) in the queue before it{}",
                   number, g.head.size(),
                   Rollback::Harness::HashBytes(g.head.data(), g.head.size()),
                   g.id.empty() ? "not known yet" : g.id, g.link.empty() ? "none" : g.link,
                   s_watch_games.size(), s_watch_playing ? " (the first is being played)" : "");
    NoteLog(g, "waiting");
    WatchEvent(GameEvent("game", g));
    s_watch_games.push_back(std::move(g));
    // The viewer never falls further behind than this many unplayed games.
    const std::size_t first = s_watch_playing ? 1 : 0;
    while (s_watch_games.size() > first + WATCH_GAMES_WAITING_MAX)
      WatchSkip(first, "more than 4 games were waiting: the oldest is dropped");
    return;
  }
  if (s_watch_drop || s_watch_games.empty() || s_watch_games.back().ended)
  {
    if (++s_watch_dropped <= 5)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: block {:08x} ({} bytes) dropped: {} "
                               "({} so far)",
                     block.tag, block.payload.size(),
                     s_watch_drop            ? "it follows a HEAD that was not taken" :
                     s_watch_games.empty()   ? "no game is held" :
                                               "the newest game has ended",
                     s_watch_dropped);
    }
    return;
  }
  const std::size_t index = s_watch_games.size() - 1;
  WatchGame& g = s_watch_games[index];
  const bool playing = s_watch_playing && index == 0;
  if (block.tag == ReplayCapture::FEED_RECS && block.payload.size() >= 8)
  {
    const u32 first = FeedBe32(block.payload, 0);
    const u32 count = FeedBe32(block.payload, 4);
    const u32 before = WatchHeld(index);
    if (!playing && first <= g.held && count <= 0x100000)
      g.held = std::max(g.held, first + count);
    if (playing)
      ApplyFeedBlock(block);
    else
      g.waiting.push_back(std::move(block));
    if (WatchHeld(index) != before)
      s_watch_last_new = now;
  }
  else if (block.tag == ReplayCapture::FEED_CHKS)
  {
    // With its game, like the records: applied when the game plays.
    if (playing)
      ApplyFeedBlock(block);
    else
      g.waiting.push_back(std::move(block));
  }
  else if (block.tag == ReplayCapture::FEED_ENDF && block.payload.size() >= 8)
  {
    const u32 held = WatchHeld(index);
    const u32 total = FeedBe32(block.payload, 0);
    // The same rule ApplyFeedBlock applies to the block: saved at more than is held is lost.
    const u32 reason = total > held && FeedBe32(block.payload, 4) == ReplayCapture::FEED_END_SAVED ?
                           FEED_END_LOST :
                           FeedBe32(block.payload, 4);
    if (total < held)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: the end block's count {} is "
                               "below the {} records held (a standby's cut after a takeover): "
                               "the game is cut back to it",
                     g.number, total, held);
    }
    if (playing)
    {
      ApplyFeedBlock(block);
    }
    else
    {
      g.waiting.push_back(std::move(block));
      g.held = std::min(g.held, total);
    }
    WatchMarkEnded(g, reason, std::min(total, held), "feed");
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} ended: the feed's end block, "
                             "reason {}, {} records ({} held); replay id {}",
                   g.number, reason, total, held, g.id.empty() ? "not known" : g.id);
  }
}

void WatchTake(WatchItem& item, std::chrono::steady_clock::time_point now)
{
  switch (item.kind)
  {
  case WatchKind::Block:
    WatchTakeBlock(item, now);
    break;
  case WatchKind::State:
  {
    const bool first = !s_watch_room.seen;
    s_watch_mode = 2;
    s_watch_room.seen = true;
    s_watch_room.state = item.state;
    s_watch_room.game = item.game;
    s_watch_room.id = item.id;
    s_watch_room.link = item.link;
    s_watch_room.mode = item.mode;
    s_watch_room.players = item.players;
    s_watch_room.names = item.names;
    s_watch_room.ports = item.ports;
    if (item.compat >= 0)
      s_watch_room.compat = item.compat;
    const bool live = item.state == "live";
    const bool closed = item.state == "closed";
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: room state {}: game {}, replay id {}, link "
                             "{}, mode {}, {} player(s){}, {} watching, compat {}{}{}; last "
                             "game: {}{}",
                   item.state, item.game, item.id.empty() ? "none" : item.id,
                   item.link.empty() ? "none" : item.link, item.mode, item.players,
                   item.names.empty() ? std::string() :
                                        fmt::format(" ({})", fmt::join(item.names, ", ")),
                   item.watching, item.compat, item.tournament ? ", tournament" : "",
                   item.disputed ? ", DISPUTED" : "",
                   item.has_last ? fmt::format("{} (reason {}, {} records, id {}, link {})",
                                               item.last_game, item.last_reason, item.last_total,
                                               item.last_id, item.last_link) :
                                   std::string("none"),
                   !first  ? "" :
                   live    ? "; attached: game in progress (v2)" :
                   closed  ? "; attached: the room has closed (v2)" :
                             "; attached: between games (v2)");
    {
      picojson::object o;
      o["e"] = picojson::value(std::string("state"));
      o["state"] = picojson::value(item.state);
      o["game"] = picojson::value(static_cast<double>(item.game));
      o["id"] = picojson::value(item.id);
      o["link"] = picojson::value(item.link);
      o["mode"] = picojson::value(item.mode);
      o["players"] = picojson::value(static_cast<double>(item.players));
      o["watching"] = picojson::value(static_cast<double>(item.watching));
      o["compat"] = picojson::value(static_cast<double>(item.compat));
      o["disputed"] = picojson::value(item.disputed);
      {
        picojson::array names;
        for (const std::string& name : item.names)
          names.emplace_back(name);
        o["names"] = picojson::value(names);
      }
      if (item.has_last)
      {
        o["last_game"] = picojson::value(static_cast<double>(item.last_game));
        o["last_reason"] = picojson::value(static_cast<double>(item.last_reason));
        o["last_total"] = picojson::value(static_cast<double>(item.last_total));
        o["last_id"] = picojson::value(item.last_id);
        o["last_link"] = picojson::value(item.last_link);
      }
      WatchEvent(std::move(o));
    }
    // Every state message ends the games it does not call live (a missed end must not leave
    // the viewer waiting for ever).
    const int live_number = live ? item.game : -1;
    for (std::size_t i = 0; i < s_watch_games.size(); ++i)
    {
      WatchGame& g = s_watch_games[i];
      if (g.number == live_number)
        continue;
      WatchEndConfirmed(g);
      if (g.ended)
        continue;
      const u32 held = WatchHeld(i);
      if (item.has_last && item.last_game == g.number && item.last_total <= held)
        WatchEnd(i, item.last_reason, item.last_total, "the server's \"last\" names it", "server");
      else
        WatchEnd(i, FEED_END_LOST, held, "the server's state does not call it live", "server");
    }
    if (item.has_last)
    {
      WatchSetId(item.last_game, item.last_id, item.last_link);
      if (item.last_disputed)
        WatchDispute(item.last_game, {}, 0, "the state's last game");
    }
    if (live)
    {
      // A state without the number (or a repeat for the same game) keeps the one known.
      const bool same_game = s_watch_next.valid && s_watch_next.number == item.game;
      const int compat = item.compat >= 0 ? item.compat :
                         same_game        ? s_watch_next.compat :
                                            s_watch_room.compat;
      s_watch_next = {true, item.game, item.id, item.link, compat,
                      same_game && s_watch_next.disputed};
      if (const int held = WatchFind(item.game); held >= 0 && s_watch_games[held].compat == 0)
        s_watch_games[held].compat = compat;
      // The first state of a game says who plays it; a later one can lack a player who left.
      if (const int held = WatchFind(item.game); held >= 0 && !s_watch_games[held].named)
      {
        WatchGame& g = s_watch_games[held];
        g.named = true;
        g.mode = item.mode;
        g.names = item.names;
        g.ports = item.ports;
        if (s_watch_playing && held == 0)
          WatchUseNames(g);
      }
      if (item.disputed)
      {
        WatchDispute(item.game, {}, 0,
                     first ? "the state at the join: disputed, late join" : "the room's state");
      }
      s_watch_number = std::max(s_watch_number, item.game);
      WatchSetId(item.game, item.id, item.link);
    }
    else if (closed && !s_watch_room.closed)
    {
      s_watch_room.closed = true;
      s_watch_room.closed_why = "the server says the room has closed";
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: room closed: {}; {} game(s) still in "
                               "the queue",
                     s_watch_room.closed_why, s_watch_games.size());
      picojson::object o;
      o["e"] = picojson::value(std::string("closed"));
      o["why"] = picojson::value(s_watch_room.closed_why);
      WatchEvent(std::move(o));
    }
    break;
  }
  case WatchKind::Game:
  {
    if (item.game <= 0)
      break;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} announced: replay id {}, link {}",
                   item.game, item.id.empty() ? "none" : item.id,
                   item.link.empty() ? "none" : item.link);
    if (WatchFind(item.game) < 0 && item.game <= s_watch_done)
    {
      // A game that already left the queue: only its id can still change.
      WatchSetId(item.game, item.id, item.link);
      break;
    }
    if (WatchFind(item.game) < 0)
      WatchEndOthers(item.game, FEED_END_REPLACED, "a newer game was announced");
    s_watch_number = std::max(s_watch_number, item.game);
    {
      const bool same_game = s_watch_next.valid && s_watch_next.number == item.game;
      const int compat = item.compat >= 0 ? item.compat :
                         same_game        ? s_watch_next.compat :
                                            s_watch_room.compat;
      s_watch_next = {true, item.game, item.id, item.link, compat,
                      same_game && s_watch_next.disputed};
      if (const int held = WatchFind(item.game); held >= 0 && s_watch_games[held].compat == 0)
        s_watch_games[held].compat = compat;
    }
    WatchSetId(item.game, item.id, item.link);
    break;
  }
  case WatchKind::Over:
  {
    int index = WatchFind(item.game);
    if (index < 0 && item.game <= 0 && !s_watch_games.empty())
      index = static_cast<int>(s_watch_games.size()) - 1;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} over (the server's note): reason "
                             "{}, {} records, replay id {}, link {}{}",
                   item.game, item.reason, item.total, item.id.empty() ? "none" : item.id,
                   item.link.empty() ? "none" : item.link,
                   index < 0 ? "; the game is not in the queue" : "");
    if (item.disputed)
      WatchDispute(index >= 0 ? s_watch_games[index].number : item.game, {}, 0, "the game's end");
    if (index >= 0)
    {
      const std::size_t at = static_cast<std::size_t>(index);
      const int number = s_watch_games[at].number;
      WatchEndConfirmed(s_watch_games[at]);
      WatchEnd(at, item.reason, item.has_total ? item.total : WatchHeld(at),
               "the server's fd-over came without the feed's end block", "server");
      WatchSetId(number, item.id, item.link);
    }
    else
    {
      WatchSetId(item.game, item.id, item.link);
    }
    break;
  }
  case WatchKind::End:
  {
    int index = item.game > 0 ? WatchFind(item.game) : -1;
    if (index < 0 && item.game <= 0 && !s_watch_games.empty())
      index = static_cast<int>(s_watch_games.size()) - 1;
    const u32 reason = item.why.empty() ? FEED_END_DAMAGED : FEED_END_LOST;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: feed end note: why {}, game {}, total {}: "
                             "{}{}",
                   item.why.empty() ? "none" : item.why, item.game,
                   item.has_total ? fmt::to_string(item.total) : std::string("not given"),
                   item.text.empty() ? "the server ended the game's feed" : item.text,
                   index < 0 ? "; no such game in the queue" : "");
    if (index >= 0)
    {
      const std::size_t at = static_cast<std::size_t>(index);
      WatchEnd(at, reason, item.has_total ? item.total : WatchHeld(at),
               fmt::format("fd-end ({})", item.why.empty() ? item.text : item.why),
               "feed-lost");
    }
    break;
  }
  case WatchKind::Info:
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: info from the server: {}", item.text);
    if (item.what == "disputed")
      WatchDispute(item.game, item.why, item.record, "fd-info");
    break;
  case WatchKind::Replay:
    s_watch_note_id = item.id;
    s_watch_note_link = item.link;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: replay note: id {}, link {}", item.id,
                   item.link);
    // Legacy mode: the note is the id of the game whose HEAD comes next; a game already held
    // without an id takes it.
    if (s_watch_mode != 2 && !s_watch_games.empty() && s_watch_games.back().id.empty())
      WatchSetId(s_watch_games.back().number, item.id, item.link);
    break;
  }
}

// ORCA_TEST_WATCH_SLOW=<record>:<seconds>: once this many records of the game being played are here,
// nothing more is taken from the socket's queue for that long (runs the buffer down), once.
bool WatchHeldBack(std::chrono::steady_clock::time_point now)
{
  static const std::pair<int, int> s_slow = [] {
    int record = 0, seconds = 0;
    const std::string text = Orca::GetEnv("ORCA_TEST_WATCH_SLOW");
    if (std::sscanf(text.c_str(), "%d:%d", &record, &seconds) != 2 || record <= 0 || seconds <= 0)
      return std::pair{0, 0};
    return std::pair{record, seconds};
  }();
  static bool s_fired = false;
  static std::chrono::steady_clock::time_point s_until;
  if (s_slow.first == 0)
    return false;
  if (!s_fired && s_watch_playing && s_record_ends.size() >= static_cast<u32>(s_slow.first))
  {
    s_fired = true;
    s_until = now + std::chrono::seconds(s_slow.second);
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: TEST switch ORCA_TEST_WATCH_SLOW: blocks are "
                             "held back for {} s from record {}",
                   s_slow.second, s_record_ends.size());
  }
  return s_fired && now < s_until;
}

void WatchPump()
{
  const auto now = std::chrono::steady_clock::now();
  if (!s_watching || now - s_watch_polled < std::chrono::milliseconds(30))
    return;
  s_watch_polled = now;
  if (WatchHeldBack(now))
    return;
  std::deque<WatchItem> items;
  bool over = false;
  bool overflow = false;
  std::string over_why;
  std::string over_shown;
  {
    std::lock_guard lock(s_socket.mutex);
    items.swap(s_socket.queue);
    s_socket.queued_bytes = 0;
    over = s_socket.ended;
    over_why = s_socket.end_text;
    over_shown = s_socket.end_shown;
    overflow = std::exchange(s_socket.overflow, false);
  }
  for (WatchItem& item : items)
    WatchTake(item, now);
  // The game being played met a block it could not use (records missing before it).
  if (s_watch_playing && s_feed_bad && !s_watch_games.empty() && !s_watch_games.front().ended)
    WatchEnd(0, FEED_END_DAMAGED, WatchHeld(0), "a block could not be used", "watcher");
  if (overflow && !s_watch_games.empty())
  {
    const std::size_t last = s_watch_games.size() - 1;
    WatchEnd(last, FEED_END_DAMAGED, WatchHeld(last),
             "the socket's queue was full and blocks were dropped", "watcher");
  }
  if (s_watch_mode == 0 && now - s_watch_started > WATCH_LEGACY_AFTER)
  {
    s_watch_mode = 1;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: no fd-state in {} s: legacy mode (an older "
                             "server): games are told apart by their HEAD, the replay id is the "
                             "latest \"replay\" note, the 30 s stall rule stays",
                   WATCH_LEGACY_AFTER.count());
    picojson::object o;
    o["e"] = picojson::value(std::string("legacy"));
    WatchEvent(std::move(o));
  }
  if (s_watch_mode == 1 && !s_watch_games.empty() && !s_watch_games.back().ended &&
      now - s_watch_last_new > FEED_STALL_LIMIT)
  {
    const std::size_t last = s_watch_games.size() - 1;
    WatchEnd(last, FEED_END_STALLED, WatchHeld(last), "nothing new for 30 s (legacy mode)",
             "watcher");
  }
  if (over && !s_watch_room.closed)
  {
    s_watch_room.closed = true;
    s_watch_room.closed_why = "the feed " + over_why;
    s_watch_room.closed_shown = over_shown;
    WatchEndOthers(-1, FEED_END_LOST, "the watch socket is over");
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: room closed: {}; {} game(s) still in the "
                             "queue",
                   s_watch_room.closed_why, s_watch_games.size());
    picojson::object o;
    o["e"] = picojson::value(std::string("closed"));
    o["why"] = picojson::value(s_watch_room.closed_why);
    WatchEvent(std::move(o));
  }
}

// ORCA_WATCH_DUMP=<dir>: what the watcher holds of the game being played, for a byte compare
// with the players' saved .sse: <dir>/watch-game-<N>.stream (the pad stream) and .header (the
// bytes before it).
void WatchDump(const WatchGame& g)
{
  static const std::string s_dir = Orca::GetEnv("ORCA_WATCH_DUMP");
  if (s_dir.empty() || s_body.size() < std::size_t{s_stream_offset} + s_stream_length)
    return;
  const std::string base = fmt::format("{}/watch-game-{}", s_dir, g.number);
  File::CreateFullPath(base);
  {
    std::ofstream file(StringToPath(base + ".stream"), std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(s_body.data()) + s_stream_offset, s_stream_length);
  }
  {
    std::ofstream file(StringToPath(base + ".header"), std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(s_body.data()), s_stream_offset);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} dumped to {}.stream ({} bytes, {} "
                           "records, hash {:016x}) and .header ({} bytes)",
                 g.number, base, s_stream_length, s_record_ends.size(),
                 s_stream_length ? Rollback::Harness::HashBytes(s_body.data() + s_stream_offset,
                                                                s_stream_length) :
                                   0,
                 s_stream_offset);
}

void WatchTotals();

// The game being played leaves the queue (`outcome`: "played" or "failed").
void WatchPopPlayed(std::string_view outcome, std::string_view why)
{
  if (!s_watch_playing || s_watch_games.empty())
    return;
  WatchTotals();
  WatchGame& g = s_watch_games.front();
  WatchDump(g);
  if (s_overlap_same + s_overlap_differ > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {}: overlap in all: {} records "
                             "compared, {} different{}",
                   g.number, s_overlap_same + s_overlap_differ, s_overlap_differ,
                   s_overlap_first >= 0 ? fmt::format(" (first at record {})", s_overlap_first) :
                                          std::string());
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} {}: {}; ended {} (reason {}, {} "
                           "records, at unix time {}); replay id {}, link {}; games waiting {}",
                 g.number, outcome, why, g.ended ? "yes" : "NO", g.reason, g.total, g.ended_unix,
                 g.id.empty() ? "not known" : g.id, g.link.empty() ? "none" : g.link,
                 s_watch_games.size() - 1);
  NoteLog(g, outcome);
  WatchEvent(GameEvent(outcome == "failed" ? "failed" : "played", g));
  s_watch_done = std::max(s_watch_done, g.number);
  s_watch_games.pop_front();
  s_watch_playing = false;
}

// Enough of a game is here to begin it: WATCH_LOW records, or an ended game's all (at least
// LIVE_START_RECORDS).
bool EnoughToStart(const WatchGame& g)
{
  return g.held >= static_cast<u32>(g.ended ? LIVE_START_RECORDS : WATCH_LOW);
}

// Whether this build plays the game's records as the players' build did (ReplayCapture.h,
// PLAYBACK_COMPAT). Empty when it does (or when the number is not known), else the sentence for
// the viewer. ORCA_TEST_PLAYBACK_COMPAT=<n> stands in for this build's number.
std::string CompatRefusal(WatchGame& g)
{
  static const int s_mine = [] {
    const std::string text = Orca::GetEnv("ORCA_TEST_PLAYBACK_COMPAT");
    if (text.empty())
      return ReplayCapture::PLAYBACK_COMPAT;
    const int number = std::atoi(text.c_str());
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: compat: test override: this build counts as "
                             "{} (it is {})",
                   number, ReplayCapture::PLAYBACK_COMPAT);
    return number;
  }();
  const bool newer = g.compat > s_mine;
  const bool older = g.compat != 0 && g.compat < ReplayCapture::PLAYBACK_COMPAT_MIN;
  if (std::exchange(g.compat_logged, g.compat) != g.compat)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: compat: game {} has {}, here {} (oldest played "
                             "{}): {}",
                   g.number, g.compat, s_mine, ReplayCapture::PLAYBACK_COMPAT_MIN,
                   g.compat == 0 ? "unknown, playing" :
                   newer         ? "UPDATE NEEDED" :
                   older         ? "too old" :
                                   "playing");
  }
  return newer ? "Update to watch this game" :
         older ? "This game was played on an older version and can't be shown" :
                 "";
}

// 1: the front game can begin. 2: nothing will come (the room has closed and the queue is
// empty). 3: the front game needs another version of this program, `note` says so. 0: wait, with
// `note` for the cover. Games that ended too short to show are skipped.
int WatchReady(std::string* note)
{
  while (!s_watch_playing && !s_watch_games.empty())
  {
    WatchGame& g = s_watch_games.front();
    if (std::string refusal = CompatRefusal(g); !refusal.empty())
    {
      *note = std::move(refusal);
      return 3;
    }
    if (EnoughToStart(g))
      return 1;
    if (!g.ended)
    {
      *note = "Waiting for the game's first seconds...";
      return 0;
    }
    WatchSkip(0, "it ended before its first 60 records");
  }
  if (s_watch_room.closed)
    return 2;
  *note = "Waiting for the next game...";
  return 0;
}

void LivePump()
{
  // A room's socket: pumped whatever the state of the game being played (the next game's
  // blocks arrive while this one's tail plays, and between games).
  if (s_watching)
  {
    WatchPump();
    return;
  }
  if (!s_live || s_live_final)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (s_feed)
  {
    if (now - s_feed_polled < std::chrono::milliseconds(30))
      return;
    s_feed_polled = now;
    bool got = false;
    if (!s_feed_bad)
    {
      for (const FeedBlock& block : ReadFeedBlocks())
      {
        ApplyFeedBlock(block);
        got = true;
      }
    }
    if (got || s_feed_last_block == std::chrono::steady_clock::time_point{})
      s_feed_last_block = now;
    // A damaged feed, or one that stopped for good (the recording game closed or crashed), ends
    // with what arrived, so the viewer is not left waiting for ever.
    if (!s_live_final && (s_feed_bad || now - s_feed_last_block > FEED_STALL_LIMIT))
    {
      FeedBlock end;
      end.tag = ReplayCapture::FEED_ENDF;
      const u32 total = static_cast<u32>(s_record_ends.size());
      const u32 reason = s_feed_bad ? FEED_END_DAMAGED : FEED_END_STALLED;
      for (const u32 v : {total, reason})
      {
        for (int shift = 24; shift >= 0; shift -= 8)
          end.payload.push_back(static_cast<u8>(v >> shift));
      }
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: WARNING: the feed {}; it ends "
                               "here with the {} records that arrived (end reason {}: 100 "
                               "damaged, 101 stalled; {:.0f} ms since the last data)",
                     s_feed_bad ? "is damaged" : "has not grown for 30 s", total, reason,
                     std::chrono::duration<double, std::milli>(now - s_feed_last_block).count());
      ApplyFeedBlock(end);
    }
    return;
  }
  if (!s_live_started)
  {
    s_live_started = true;
    s_live_from = now;
  }
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - s_live_from).count();
  const u64 records = static_cast<u64>(s_live_first) +
                      static_cast<u64>(ms / std::max(s_live_ms, 1)) * static_cast<u64>(s_live_burst);
  if (records >= s_record_ends.size())
  {
    s_stream_length = s_live_full;
    s_live_final = true;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: final, {} records, {} stream bytes",
                   s_record_ends.size(), s_stream_length);
  }
  else
  {
    s_stream_length = records == 0 ? 0 : s_record_ends[records - 1];
  }
}

// Writes newly arrived bytes after the ones already in the game's buffer (the cursor stays), and
// keeps the game's record count right.
void LiveAppend(GuestMemory& m, u32 rec)
{
  const u32 buffer = m.Read32(rec + REC_BUFFER);
  const u32 limit = ChunkLimit(m.Read32(rec + REC_CAPACITY)) - s_stream_offset;
  const u32 have = s_chunk_base + s_chunk_length;
  if (have < s_stream_length && s_chunk_length < limit)
  {
    const u32 add = std::min(s_stream_length - have, limit - s_chunk_length);
    WriteBytes(m, buffer + s_stream_offset + s_chunk_length,
               s_body.data() + s_stream_offset + have, add);
    s_chunk_length += add;
    ++s_live_appends;
  }
  m.Write16(buffer + SECTION_FRAMES, s_live_final ? Get16(s_body, SECTION_FRAMES) : 0xFFFF);
  if (s_live_final && s_feed)
  {
    // The other fields the save fills in, now that they are known.
    m.Write16(buffer + 0x06, Get16(s_body, 0x06));
    m.Write32(buffer + HEADER_LENGTH, Get32(s_body, HEADER_LENGTH));
    m.Write32(buffer + HEADER_SECTIONS + 4, Get32(s_body, HEADER_SECTIONS + 4));
  }
}

// True when the coming pass has no record to play yet. Brings in what has arrived first.
bool LiveStarving(const Core::CPUThreadGuard& guard, int margin)
{
  if (!s_live)
    return false;
  GuardMemory w(guard);
  const u32 pad = Pending() && w.Valid(PAD_SYSTEM) ? w.Read32(PAD_SYSTEM) : 0;
  const u32 rec = Pointer(w, pad) ? w.Read32(pad + PAD_RECORDER) : 0;
  if (!Pointer(w, rec) || w.Read32(rec + REC_STATE) != STATE_PLAYING ||
      w.Read16(rec + REC_SECTION) != 0)
  {
    return false;
  }
  {
    std::lock_guard lock(s_mutex);
    LivePump();
  }
  LiveAppend(w, rec);
  const u32 start = w.Read32(rec + REC_BUFFER) + s_stream_offset;
  const u32 cursor = w.Read32(rec + REC_CURSOR);
  const int played = cursor >= start ? RecordsIn(s_chunk_base + (cursor - start)) : 0;
  const int in_game = RecordsIn(s_chunk_base + s_chunk_length);
  if (s_live_final)
    return false;
  bool starving = in_game - played < margin;
  // One pass plays every following record with the same phase bit and reads the flag byte of
  // the record after them (decomp play()): all of those must be in the game's buffer.
  if (!starving)
  {
    const auto flag_of = [](int record) {
      const u32 at = record == 0 ? 0 : s_record_ends[record - 1];
      return static_cast<u8>(s_body[s_stream_offset + at]);
    };
    int next = played + 1;
    while (next < in_game && ((flag_of(next) ^ flag_of(played)) & 0x80) == 0)
      ++next;
    starving = next >= in_game;
  }
  // Arrived but no room left in the game's buffer: Refill moves the window at the boundary,
  // which a hold would never reach.
  if (starving && s_chunk_base + s_chunk_length < s_stream_length)
  {
    starving = false;
    if (++s_live_no_room <= 5)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: live source: WARNING: records arrived but the "
                               "game's buffer has no room; not holding (record {})",
                     played);
    }
  }
  return starving;
}

// Watching a room: how far playback is behind the newest record, and the speed that keeps it there
// (plan 2, 2.14). The players' game never notices: only this process's own clock is touched.
struct WatchPaceState
{
  int mode = 0;            // -1 slower, 0 normal, 1 faster
  bool from_wait = true;   // a game's start or a wait: slower until WATCH_TARGET
  bool far_said = false;
  bool totals_said = false;
  int waits = 0;
  int least = -1;
  int most = -1;
  u64 counted = 0;         // boundaries after the first 60 s of the game, and those in 120-240
  u64 in_range = 0;
  double slower_s = 0;
  double normal_s = 0;
  double faster_s = 0;
  double catching_s = 0;
  int catch_ups = 0;
  int catch_drawn = 0;
  int catch_skipped = 0;
  bool catch_off = false;  // the viewer went back in this game: no catch-up until a jump ahead
  std::chrono::steady_clock::time_point catch_from;
  std::chrono::steady_clock::time_point last;
};
WatchPaceState s_pace;
float s_pace_speed = 1.0f;

bool CatchUpOn()
{
  static const bool s_on = Orca::GetEnv("ORCA_WATCH_CATCHUP") == "1";
  return s_on;
}

// Records played of the game's pad stream, while the game's player plays it.
std::optional<int> RecordsPlayed(const Core::CPUThreadGuard& guard)
{
  const GuardMemory m(guard);
  const u32 pad = Pending() && m.Valid(PAD_SYSTEM) ? m.Read32(PAD_SYSTEM) : 0;
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  if (!Pointer(m, rec) || m.Read32(rec + REC_STATE) != STATE_PLAYING ||
      m.Read16(rec + REC_SECTION) != 0)
  {
    return std::nullopt;
  }
  const u32 start = m.Read32(rec + REC_BUFFER) + s_stream_offset;
  const u32 cursor = m.Read32(rec + REC_CURSOR);
  return cursor >= start ? RecordsIn(s_chunk_base + (cursor - start)) : 0;
}

int WatchAhead(const Core::CPUThreadGuard& guard)
{
  return static_cast<int>(s_record_ends.size()) - RecordsPlayed(guard).value_or(0);
}

// CPU thread only (CoreTiming).
void PaceSpeed(Core::System& system, float speed, int ahead, std::string_view why)
{
  if (speed == s_pace_speed)
    return;
  s_pace_speed = speed;
  system.GetCoreTiming().SetTimesyncScale(speed);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: pace: {:.2f}, ahead {} ({})", speed, ahead, why);
  picojson::object o;
  o["e"] = picojson::value(std::string("pace"));
  o["game"] = picojson::value(static_cast<double>(WatchGameNumber()));
  o["speed"] = picojson::value(std::round(static_cast<double>(speed) * 100.0) / 100.0);
  o["ahead"] = picojson::value(static_cast<double>(ahead));
  WatchEvent(std::move(o));
}

void CatchUpEvent(const char* what, int ahead)
{
  picojson::object o;
  o["e"] = picojson::value(std::string("catchup"));
  o["what"] = picojson::value(std::string(what));
  o["game"] = picojson::value(static_cast<double>(WatchGameNumber()));
  o["ahead"] = picojson::value(static_cast<double>(ahead));
  WatchEvent(std::move(o));
}

// Back to normal speed at once (a pause, a wait, a seek, the cover, a game's end, a stop), and out of
// a catch-up. Nothing when it is there already, so also nothing for a source that is no room.
void PaceStop(Core::System& system, std::string_view why)
{
  s_pace.mode = 0;
  s_pace.last = {};
  PaceSpeed(system, 1.0f, -1, why);
  if (!s_catching.exchange(false))
    return;
  s_catch_skip = false;
  SyncThrottle();
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: catch-up stopped by {} after {:.1f} s", why,
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - s_pace.catch_from)
                     .count());
  CatchUpEvent("stopped", -1);
}

// Once per boundary while a room's game is shown, on the CPU thread (Hold).
void WatchPace(const Core::CPUThreadGuard& guard)
{
  if (!s_feed_socket || !s_live)
    return;
  Core::System& system = guard.GetSystem();
  const auto now = std::chrono::steady_clock::now();
  const char* const stop = s_live_final                        ? "the game's end is here" :
                           s_ended                             ? "the game's end" :
                           s_stop_coming                       ? "a stop" :
                           s_paused || s_backs > 0             ? "a pause or a step" :
                           s_target >= 0 || s_seek >= 0 || s_jump != 0 ? "a seek" :
                           s_clip_stage != ClipStage::Idle     ? "a clip" :
                           s_fast                              ? "the fast key" :
                                                                 nullptr;
  const std::optional<int> played = stop ? std::nullopt : RecordsPlayed(guard);
  if (!played)
  {
    PaceStop(system, stop ? stop : "no record is played");
    return;
  }
  const int ahead = static_cast<int>(s_record_ends.size()) - *played;
  WatchPaceState& p = s_pace;
  p.least = p.least < 0 ? ahead : std::min(p.least, ahead);
  p.most = std::max(p.most, ahead);
  if (*played > 3600)
  {
    ++p.counted;
    p.in_range += ahead >= WATCH_LOW && ahead <= WATCH_HIGH ? 1 : 0;
  }
  if (p.last != std::chrono::steady_clock::time_point{})
  {
    const double s = std::min(std::chrono::duration<double>(now - p.last).count(), 0.5);
    (s_catching ? p.catching_s : p.mode < 0 ? p.slower_s : p.mode > 0 ? p.faster_s : p.normal_s) +=
        s;
  }
  p.last = now;
  if (s_catching)
  {
    if (ahead > WATCH_TARGET)
    {
      const bool draw = (p.catch_drawn + p.catch_skipped) % CATCHUP_DRAW_EVERY == 0;
      ++(draw ? p.catch_drawn : p.catch_skipped);
      s_catch_skip = !draw;
      return;
    }
    s_catching = false;
    s_catch_skip = false;
    p.mode = 0;
    SyncThrottle();
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: catch-up over, {:.1f} s, frames drawn {} / "
                             "skipped {}, ahead {}",
                   std::chrono::duration<double>(now - p.catch_from).count(), p.catch_drawn,
                   p.catch_skipped, ahead);
    CatchUpEvent("over", ahead);
    return;
  }
  if (CatchUpOn() && !p.catch_off && ahead > WATCH_FAR)
  {
    PaceSpeed(system, 1.0f, ahead, "a catch-up begins");
    p.mode = 0;
    p.from_wait = false;
    p.catch_from = now;
    p.catch_drawn = p.catch_skipped = 0;
    ++p.catch_ups;
    s_catching = true;
    SyncThrottle();
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: catch-up begins, {} behind", ahead);
    CatchUpEvent("begins", ahead);
    return;
  }
  if (p.mode < 0 && ahead >= WATCH_TARGET)
    p.mode = 0;
  // Once faster it goes on a little past WATCH_FAR, so that blocks arriving there do not switch it
  // on and off.
  if (p.mode > 0 && (ahead <= WATCH_TARGET || ahead > WATCH_FAR + WATCH_LOW))
    p.mode = 0;
  if (p.mode == 0)
  {
    if (ahead < WATCH_LOW || (p.from_wait && ahead < WATCH_TARGET))
      p.mode = -1;
    else if (ahead > WATCH_HIGH && ahead <= WATCH_FAR)
      p.mode = 1;
  }
  p.from_wait = false;
  if (ahead > WATCH_FAR && p.mode == 0 && !std::exchange(p.far_said, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: pace: normal, {} behind on purpose (catch-up "
                             "{})",
                   ahead, CatchUpOn() ? "off since the viewer went back" : "is off");
  }
  PaceSpeed(system, p.mode < 0 ? WATCH_SLOWER : p.mode > 0 ? WATCH_FASTER : 1.0f, ahead,
            p.mode < 0 ? "too close to the live game" :
            p.mode > 0 ? "too far behind" :
                         "in range");
}

// The game's figures, once, when it ends or leaves the queue.
void WatchTotals()
{
  if (!s_watching || !s_watch_playing || std::exchange(s_pace.totals_said, true))
    return;
  const WatchPaceState& p = s_pace;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: pace total: game {}: {:.1f} s at 0.98, {:.1f} s "
                           "at 1.00, {:.1f} s at 1.02, {} catch-up(s) {:.1f} s; {} wait(s); ahead "
                           "{} to {}; {} of {} frames after the first 60 s between {} and {}",
                 WatchGameNumber(), p.slower_s, p.normal_s, p.faster_s, p.catch_ups, p.catching_s,
                 p.waits, p.least, p.most, p.in_range, p.counted, WATCH_LOW, WATCH_HIGH);
  // What playback went past and never judged.
  const WatchCheckState& c = s_watch_check;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: check: total: game {}: matched {}, differed {}, "
                           "skipped {}, never judged {} of theirs and {} of ours; {} block(s), {} "
                           "dropped, {} sample(s) late; picture {}",
                 WatchGameNumber(), c.matched, c.differed, c.skipped, c.theirs.size(),
                 c.mine.size(), c.blocks, c.bad_blocks, c.late,
                 c.wrong                      ? "WRONG" :
                 c.matched + c.differed == 0 ? "not checked" :
                                                "not found wrong");
  WatchCheckEvent("total", s_last_played);
}

// The one calm note of a game: the server says disputed, or (when switched on) this watcher's own
// check found the picture wrong. Shown once the game is on screen.
void WatchNote()
{
  if (!s_watching || !s_watch_playing || s_watch_games.empty())
    return;
  WatchGame& g = s_watch_games.front();
  static int s_said_again = 0;
  const bool own = g.own_wrong && CheckNoticeOn();
  if (!g.disputed && !own)
    return;
  if (g.noted)
  {
    if (g.disputed && own && s_said_again != g.number)
    {
      s_said_again = g.number;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: note not shown: one per game (game {})",
                     g.number);
    }
    return;
  }
  g.noted = true;
  // With a launcher listening the note is a line in its chat, and nothing is drawn on the picture.
  const bool in_chat = Orca::Status::UiListening();
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: note shown {}: game {}, {}",
                 in_chat ? "in the launcher's chat" : "on the picture", g.number,
                 g.disputed ? "the server says disputed" : "this watcher's own check");
  picojson::object o;
  o["e"] = picojson::value(std::string("note"));
  o["game"] = picojson::value(static_cast<double>(g.number));
  o["by"] = picojson::value(std::string(g.disputed ? "server" : "check"));
  o["shown"] = picojson::value(std::string(in_chat ? "chat" : "picture"));
  WatchEvent(std::move(o));
  if (in_chat)
    return;
  Core::DisplayMessage("The players' games did not match. What you see may differ from what they saw.",
                       8000);
}

// The records that must be ahead before a wait for data ends.
int LiveRebuffer()
{
  return s_feed_socket ? WATCH_LOW : LIVE_REBUFFER;
}

void LoadChecks(const std::string& path)
{
  // A new file: what the disc read wait learned from the one before (whether it was recorded
  // under the loop-top wait) does not hold for this one.
  Rollback::Region::ResetReplayIoNotes();
  s_checks.clear();
  s_check_window.clear();
  s_record_ends.clear();
  s_check_played = -1;
  s_checks_matched = 0;
  s_checks_differed = 0;
  s_checks_next = 0;
  s_checks_either = 0;
  s_checks_reported = false;
  s_seeds_record = 0;
  s_seeds_written = false;
  s_have_result = false;
  s_cut = false;
  s_cut_played = 0;
  s_cut_grace = -1;
  s_stops_at_set = false;
  s_set_played = 0;
  s_set_after = -1;
  s_set_seen = false;
  s_last_line.clear();
  s_last_played = 0;
  s_odd_steps = 0;
  s_feed_differs = 0;
  const std::size_t stream_end = std::size_t{s_stream_offset} + s_stream_length;
  for (std::size_t at = s_stream_offset; at < stream_end && at < s_body.size();)
  {
    at += ReplayCapture::RecordSize(s_body[at]);
    if (at > stream_end)
      break;
    s_record_ends.push_back(static_cast<u32>(at - s_stream_offset));
  }
  std::string bytes;
  if (path.ends_with(".sslf") || SocketFeedPath(path) || !File::ReadFileToString(path, bytes) ||
      bytes.size() < FILE_HEADER)
  {
    return;
  }
  const std::string_view file(bytes);
  const auto word = [&file](std::size_t at) {
    return u32{static_cast<u8>(file[at])} << 24 | u32{static_cast<u8>(file[at + 1])} << 16 |
           u32{static_cast<u8>(file[at + 2])} << 8 | u32{static_cast<u8>(file[at + 3])};
  };
  std::size_t at = (FILE_HEADER + std::size_t{word(0x1C)} + 0x1F) & ~std::size_t{0x1F};
  if (at >= file.size() || !file.substr(at).starts_with(NAMES_MAGIC))
    return;
  at += NAMES_MAGIC.size() + 1;
  for (int i = 0; i < 4; ++i)
  {
    if (at >= file.size())
      return;
    at += 1 + std::size_t{static_cast<u8>(file[at])};
  }
  if (at < file.size() && file.substr(at).starts_with(RESULT_MAGIC))
  {
    if (at + RESULT_MAGIC.size() + 1 + RESULT_BYTES <= file.size())
    {
      s_have_result = true;
      for (std::size_t i = 0; i < RESULT_BYTES; ++i)
        s_result[i] = static_cast<u8>(file[at + RESULT_MAGIC.size() + 1 + i]);
      s_cut = s_result[0] == 2 && (s_result[1] & ReplayCapture::RESULT_UNFINISHED) != 0;
      if (s_cut)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: cut short: mark seen in the file's result "
                                 "trailer (bytes {}: kind 2, byte 1 bit {:#x}); {} records; "
                                 "playback ends at the last record after {} frames of grace",
                       ReplayCapture::TraceHex(s_result.data(), s_result.size()),
                       ReplayCapture::RESULT_UNFINISHED, s_record_ends.size(), CUT_GRACE_FRAMES);
      }
      s_stops_at_set =
          s_result[0] < 2 && (s_result[1] & ReplayCapture::RESULT_STOPS_AT_GAME_SET) != 0;
      if (s_stops_at_set)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: finished; recording stops at game set (result "
                                 "bytes {}); {} records; the game ends by itself after them, at "
                                 "most {} frames",
                       ReplayCapture::TraceHex(s_result.data(), s_result.size()),
                       s_record_ends.size(), SET_LIMIT_FRAMES);
      }
    }
    at += RESULT_MAGIC.size() + 1 + RESULT_BYTES;
  }
  const std::size_t head = CHECKS_MAGIC.size() + 3;
  if (at + head <= file.size() && file.substr(at).starts_with(CHECKS_MAGIC) &&
      static_cast<u8>(file[at + CHECKS_MAGIC.size()]) == CHECKS_VERSION)
  {
    const std::size_t count = std::size_t{static_cast<u8>(file[at + head - 2])} << 8 |
                              std::size_t{static_cast<u8>(file[at + head - 1])};
    at += head;
    for (std::size_t i = 0; i < count && at + CHECK_BYTES <= file.size(); ++i, at += CHECK_BYTES)
      s_checks[static_cast<int>(word(at))] = u64{word(at + 4)} << 32 | word(at + 8);
  }
  const std::size_t seeds_head = SEEDS_MAGIC.size() + 1;
  if (at + seeds_head + SEEDS_BYTES <= file.size() && file.substr(at).starts_with(SEEDS_MAGIC) &&
      static_cast<u8>(file[at + SEEDS_MAGIC.size()]) == SEEDS_VERSION)
  {
    at += seeds_head;
    s_seeds_record = static_cast<int>(word(at));
    for (std::size_t i = 0; i < s_seeds.size(); ++i)
      s_seeds[i] = word(at + 4 + i * 4);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: {} gameplay checks in the file; random numbers {}",
                 s_checks.size(),
                 s_seeds_record > 0 ? fmt::format("for record {}: {:08x} {:08x} {:08x}",
                                                  s_seeds_record, s_seeds[0], s_seeds[1],
                                                  s_seeds[2]) :
                                      std::string("not in the file (an older replay): the game's "
                                                  "own are used"));
}

void JudgeCheck(int record, u64 recorded)
{
  for (const int at : {record, record + 1})
  {
    if (const auto it = s_check_window.find(at); it != s_check_window.end() && it->second == recorded)
    {
      ++s_checks_either;
      break;
    }
  }
  if (const auto next = s_check_window.find(record + 1);
      next != s_check_window.end() && next->second == recorded)
  {
    ++s_checks_next;
  }
  const auto same = s_check_window.find(record);
  if (same != s_check_window.end() && same->second == recorded)
  {
    if (++s_checks_matched == 1)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay check: record {} matches the recording (first of {})",
                     record, s_checks.size());
    }
    return;
  }
  if (++s_checks_differed > CHECKS_LOGGED)
    return;
  for (const auto& [played, sum] : s_check_window)
  {
    if (sum == recorded)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay check: record {} differs from the recording, which matches "
                     "playback {} record(s) {}",
                     record, std::abs(played - record), played > record ? "later" : "earlier");
      return;
    }
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay check: record {} differs from the recording", record);
}

void CheckFrame(const Core::CPUThreadGuard& guard, const GuestMemory& m)
{
  if (s_checks.empty() && s_seeds_record <= 0 && !s_live && !ReplayCapture::Tracing())
    return;
  const u32 pad = m.Read32(PAD_SYSTEM);
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  if (!Pointer(m, rec) || m.Read32(rec + REC_STATE) != STATE_PLAYING ||
      m.Read16(rec + REC_SECTION) != 0)
  {
    return;
  }
  const u32 start = m.Read32(rec + REC_BUFFER) + s_stream_offset;
  const u32 cursor = m.Read32(rec + REC_CURSOR);
  if (cursor < start)
    return;
  const u32 offset = s_chunk_base + (cursor - start);
  int played = 0;
  if (offset != 0)
  {
    const auto end = std::ranges::lower_bound(s_record_ends, offset);
    if (end == s_record_ends.end() || *end != offset)
      return;
    played = static_cast<int>(end - s_record_ends.begin()) + 1;
  }
  if (played == s_check_played)
  {
    // The game frame can move on at the same record: the watcher's check looks again.
    if (s_feed_socket && played > 0)
      WatchCheckFrame(guard.GetSystem(), played);
    return;
  }
  // Trace item 8: one record a frame is expected.
  if (s_check_played >= 0 && played != s_check_played + 1 && ++s_odd_steps <= 10)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: the record played went {} -> {} in one frame (one a frame is "
                   "expected)",
                   s_check_played, played);
  }
  s_check_played = played;
  if (played > 0)
  {
    s_last_played = played;
    s_last_line = Rollback::Harness::ReplayCheckLine(guard.GetSystem());
    // Trace item 5: the record as the file has it, and as the game's replay buffer held it just
    // behind the cursor.
    const std::size_t index = static_cast<std::size_t>(played) - 1;
    const u32 from = index == 0 ? 0 : s_record_ends[index - 1];
    const u32 to = s_record_ends[index];
    const std::size_t file_at = std::size_t{s_stream_offset} + from;
    const bool in_file = file_at + (to - from) <= s_body.size();
    bool same = in_file && cursor >= to - from;
    std::string fed;
    for (u32 i = 0; same && i < to - from; ++i)
    {
      const u8 byte = m.Read8(cursor - (to - from) + i);
      fed += fmt::format("{:02x}", byte);
      if (byte != static_cast<u8>(s_body[file_at + i]))
        same = false;
    }
    if (!same && ++s_feed_differs <= 10)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay playback: WARNING: record {} in the game's replay buffer is not the "
                     "file's bytes",
                     played);
    }
    if (ReplayCapture::Tracing())
    {
      const std::array<u32, 3> seeds = Rollback::Harness::GameSeeds(guard.GetSystem());
      ReplayCapture::Trace(fmt::format(
          "P rec={} gf={} seeds={:08x},{:08x},{:08x} pads={} fed={} | {}", played,
          Rollback::Region::ReadMatchEnd(guard.GetSystem().GetMemory()).game_frame, seeds[0],
          seeds[1], seeds[2],
          in_file ? ReplayCapture::TraceHex(reinterpret_cast<const u8*>(s_body.data()) + file_at,
                                            to - from) :
                    std::string("missing"),
          same ? "same" : fed.empty() ? "unread" : fed, s_last_line));
    }
    if (played == 1)
    {
      // Trace item 10: the header in the file and in the game's replay buffer at the first record.
      constexpr u32 HEADER_BYTES = 0x388;
      const u32 buffer = m.Read32(rec + REC_BUFFER);
      std::vector<u8> guest(HEADER_BYTES);
      for (u32 i = 0; i < HEADER_BYTES; ++i)
        guest[i] = m.Read8(buffer + i);
      const bool have = s_body.size() >= HEADER_BYTES;
      const u64 file_hash =
          have ? Rollback::Harness::HashBytes(reinterpret_cast<const u8*>(s_body.data()),
                                              HEADER_BYTES) :
                 0;
      const u64 guest_hash = Rollback::Harness::HashBytes(guest.data(), guest.size());
      u32 first_diff = HEADER_BYTES;
      for (u32 i = 0; have && i < HEADER_BYTES; ++i)
      {
        if (guest[i] != static_cast<u8>(s_body[i]))
        {
          first_diff = i;
          break;
        }
      }
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay playback: header at the first record: the file's first {:#x} bytes hash "
                     "{:016x}; the game's replay buffer {:016x}{}; {} records in the file",
                     HEADER_BYTES, file_hash, guest_hash,
                     file_hash == guest_hash ? " (same)" :
                                               fmt::format(" (DIFFERENT, first at {:#x})",
                                                           first_diff),
                     s_record_ends.size());
      if (ReplayCapture::Tracing())
      {
        ReplayCapture::Trace(fmt::format("PH header={}",
                                         ReplayCapture::TraceHex(guest.data(), guest.size())));
      }
    }
  }
  if (s_feed_socket)
    WatchCheckFrame(guard.GetSystem(), played);
  // The recording's random numbers go in at the record they were read at (and again after a
  // seek back past it).
  // OFF unless ORCA_REPLAY_WRITE_SEEDS=1 (2026-12-21, run 163127/163938: with the write on, 0-1
  // of 7-15 checks matched and two shared-menus fights ended hundreds of frames early; the
  // numbers read at record 1 are not the ones playback needs there). The file's numbers are
  // still read and logged beside the game's own.
  static const bool s_write_seeds = Orca::GetEnv("ORCA_REPLAY_WRITE_SEEDS") == "1";
  if (s_seeds_record > 0 && played == s_seeds_record && !s_write_seeds)
  {
    const std::array<u32, 3> now = Rollback::Harness::GameSeeds(guard.GetSystem());
    s_seeds_written = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: random numbers at record {}: the recording had {:08x} {:08x} "
                   "{:08x}, the game has {:08x} {:08x} {:08x}; not written "
                   "(ORCA_REPLAY_WRITE_SEEDS)",
                   played, s_seeds[0], s_seeds[1], s_seeds[2], now[0], now[1], now[2]);
  }
  else if (s_seeds_record > 0 && played == s_seeds_record)
  {
    const std::array<u32, 3> addresses = Rollback::Harness::GameSeedAddresses();
    const std::array<u32, 3> before = Rollback::Harness::GameSeeds(guard.GetSystem());
    for (std::size_t i = 0; i < addresses.size(); ++i)
      PowerPC::MMU::HostWrite<u32>(guard, s_seeds[i], addresses[i]);
    s_seeds_written = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: random numbers written at record {}: {:08x} {:08x} {:08x} "
                   "(the game had {:08x} {:08x} {:08x})",
                   played, s_seeds[0], s_seeds[1], s_seeds[2], before[0], before[1], before[2]);
  }
  else if (s_seeds_record > 0 && !s_seeds_written && played > s_seeds_record)
  {
    s_seeds_written = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: WARNING: record {} came without record {} being seen: the "
                   "recording's random numbers were not written",
                   played, s_seeds_record);
  }
  const auto around = s_checks.lower_bound(played - CHECK_WINDOW);
  if (around != s_checks.end() && around->first <= played + CHECK_WINDOW)
    s_check_window[played] = Rollback::Harness::ReplayCheckSum(guard.GetSystem());
  // The two records either side as well, so a one-record offset between "written" and "played"
  // shows in the log beside the recording's line.
  const auto near_check = s_checks.lower_bound(played - 2);
  if (near_check != s_checks.end() && near_check->first <= played + 2)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay check played: record {}{}: {}", played,
                   s_checks.contains(played) ? "" : " (beside a check)",
                   Rollback::Harness::ReplayCheckLine(guard.GetSystem()));
  }
  const auto due = s_checks.find(played - CHECK_WINDOW);
  if (due == s_checks.end())
    return;
  JudgeCheck(due->first, due->second);
  s_check_window.clear();
}

bool LoopTopIoWaitInner(const Core::CPUThreadGuard& guard)
{
  static const bool s_on = Orca::GetEnv("ORCA_REPLAY_IO_WAIT") != "0";
  const GuardMemory m(guard);
  std::vector<u16> releases;
  // The record at the cursor: its stream offset + 1 (0: none), and its number for log lines.
  u32 record_key = 0;
  int record = 0;
  bool playing = false;
  const u32 pad = Pending() && m.Valid(PAD_SYSTEM) ? m.Read32(PAD_SYSTEM) : 0;
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  if (Pointer(m, rec) && m.Read32(rec + REC_STATE) == STATE_PLAYING &&
      m.Read16(rec + REC_SECTION) == 0)
  {
    playing = true;
    const u32 start = m.Read32(rec + REC_BUFFER) + s_stream_offset;
    const u32 cursor = m.Read32(rec + REC_CURSOR);
    // The record the coming pass plays, when the cursor stands inside the pad stream.
    if (cursor >= start && s_chunk_base + (cursor - start) < s_stream_length && m.Valid(cursor))
    {
      const u32 offset = s_chunk_base + (cursor - start);
      record_key = offset + 1;
      // As CheckFrame counts: the records before the cursor have been played.
      if (offset == 0)
      {
        record = 1;
      }
      else
      {
        const auto end = std::ranges::lower_bound(s_record_ends, offset);
        if (end != s_record_ends.end() && *end == offset)
          record = static_cast<int>(end - s_record_ends.begin()) + 2;
      }
      const u8 flag = m.Read8(cursor);
      const u32 commands = (flag >> 4) & 7;
      u32 at = cursor + 1 + 4 * static_cast<u32>(std::popcount(static_cast<unsigned>(flag & 0xF)));
      for (u32 i = 0; i < commands && m.Valid(at + 3); ++i, at += 4)
      {
        if (m.Read8(at) == 0)
          releases.push_back(m.Read16(at + 2));
      }
    }
  }
  // One-copy rollback benchmark (TEST ONLY, ORCA_TEST_BENCH_ROLLBACK; Rollback/BenchRollback.h).
  // With the switch off: one test of a static. With it on: the loop top is told to the driver
  // (a pass's clock stops here). At a loop top of a re-run pass nothing else runs: the frame's
  // disc reads were finished when it first ran (the driver's guards keep reads out of a forced
  // rollback's frames), and the wait's notes must stand still.
  if (Rollback::Bench::SwitchOn())
  {
    Rollback::Bench::AtLoopTop(guard, !releases.empty());
    if (Rollback::Bench::Rerunning())
      return false;
  }
  if (!Rollback::Region::ReplayIoWaitActive())
  {
    bool starving =
        playing && LiveStarving(guard, s_live_holding ? LiveRebuffer() : LIVE_MARGIN);
    // With the bar live and no seek running, the wait is Hold's (WaitWhilePaused): the controls
    // keep working there. Under the load cover and in a seek run it is here.
    if (starving && s_controls && s_target < 0)
      starving = false;
    const auto now = std::chrono::steady_clock::now();
    if (starving && !s_live_holding)
    {
      s_live_holding = true;
      s_live_hold_from = now;
      ++s_live_holds;
      if (s_feed_socket)
      {
        s_pace.from_wait = true;
        PaceStop(guard.GetSystem(), "a wait for data");
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: wait begins, ahead {} (at the loop top)",
                       WatchAhead(guard));
      }
    }
    else if (!starving && s_live_holding)
    {
      s_live_holding = false;
      const double held_ms =
          std::chrono::duration<double, std::milli>(now - s_live_hold_from).count();
      s_live_hold_ms += held_ms;
      if (s_feed_socket)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: wait over at {} after {:.0f} ms (at the "
                                 "loop top)",
                       WatchAhead(guard), held_ms);
      }
    }
    if (Rollback::Region::RunReplayHold(guard, starving))
    {
      ++s_live_hold_tops;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return true;
    }
  }
  if (!s_on)
    return false;
  const bool waiting =
      Rollback::Region::RunReplayIoWait(guard, playing, releases, record_key, record);
  // Trace: W = a wait ended before this pass (calls = loop tops it held).
  static int s_wait_calls = 0;
  if (waiting)
    ++s_wait_calls;
  else if (s_wait_calls != 0)
  {
    if (ReplayCapture::Tracing())
      ReplayCapture::Trace(fmt::format("W calls={}", s_wait_calls));
    s_wait_calls = 0;
  }
  return waiting;
}

void ReportChecks()
{
  if (std::exchange(s_checks_reported, true))
    return;
  // Trace item 11: the end of playback beside what the file says happened.
  {
    const int records = static_cast<int>(s_record_ends.size());
    std::string saved = "no result in the file";
    if (s_have_result)
    {
      const int seconds = ((s_result[1] >> 4) & 3) << 8 | s_result[2];
      saved = fmt::format("{} (winning ports mask {:x}), {} s on the clock, stocks {},{},{},{}{}",
                          s_result[0] == 0 ? "a win" :
                          s_result[0] == 1 ? "a draw" :
                          (s_result[1] & ReplayCapture::RESULT_UNFINISHED) != 0 ?
                                             "cut short (the game did not finish)" :
                                             "no contest",
                          s_result[1] & 0xF, seconds, static_cast<s8>(s_result[4]),
                          static_cast<s8>(s_result[5]), static_cast<s8>(s_result[6]),
                          static_cast<s8>(s_result[7]),
                          s_stops_at_set ? "; finished; recording stops at game set" : "");
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback result: {}: last record played {} of {}; {} frames where the "
                   "record did not step by one; {} records fed differently from the file; the "
                   "game at the last record: {}; the file's result: {}",
                   // Playback ends one record before the count (the fight's last pass plays none).
                   s_last_played >= records - 1 && s_odd_steps == 0 && s_feed_differs == 0 ?
                       "ALL RECORDS PLAYED" :
                       "FAIL",
                   s_last_played, records, s_odd_steps, s_feed_differs,
                   s_last_line.empty() ? "none played" : s_last_line, saved);
    if (s_live)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay playback: live source: {} hold(s), {} loop tops held, {:.0f} ms held "
                     "in all; {} appends; {} times no room; final {}; fed {} records/{} ms, {} at "
                     "start; waits with the bar live {}, {:.0f} ms; {}",
                     s_live_holds, s_live_hold_tops, s_live_hold_ms, s_live_appends,
                     s_live_no_room, s_live_final ? "yes" : "NO", s_live_burst, s_live_ms,
                     s_live_first, s_live_bar_waits, s_live_bar_ms,
                     s_feed ? fmt::format("feed {}: {} blocks, {} bytes read, end reason {}{}{}",
                                          s_feed_socket ? "socket" : "file", s_feed_blocks,
                                          s_feed_pos, s_feed_reason,
                                          s_feed_bad ? ", DAMAGED" : "", SocketStatsText()) :
                              std::string("test feeder"));
    }
    const Rollback::Region::ReplayIoWaitStats io = Rollback::Region::TakeReplayIoWaitStats();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: disc read waits: {} wait(s), {} retraces in all; {} held "
                   "read(s) let go before their record; {} read notes with no held read at that "
                   "moment; {} timed out{}",
                   io.waits, io.retraces, io.released, io.notes_without_read, io.timeouts,
                   Rollback::GameplayLoopTop() ? "" :
                                                 " (the loop-top hook is not installed: no wait "
                                                 "can run; needs gameplay-only rollback on)");
    // How the read notes met their reads (Region::RunReplayIoWait): the two WARNING counts are
    // the cases in which playback gives a file at another point than the recording's game got it.
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: disc read notes: recording made under the loop-top wait: {}; "
                   "{} note(s) came before their read, {} met their own stored note first; {} "
                   "read(s) met their note while queued, {} of them not read yet; {} wait(s) read "
                   "{} of those to the end before the note's record ({} retraces), {} gave up; "
                   "given at the loop top: {} after a note played before the request, {} after a "
                   "note that met them (in-step recording); WARNING counts: {} given at the loop "
                   "top one step early, {} given in play with no note played; outside play, no "
                   "warning: {} given with no note played",
                   io.wait_style ?
                       fmt::format("yes, first seen before record {} (game frame {})",
                                   io.wait_style_record, io.wait_style_game_frame) :
                       std::string("no (nothing is read to the end first)"),
                   io.notes_early, io.notes_stored_first, io.notes_met, io.met_not_read,
                   io.finish_waits, io.finish_reads, io.finish_retraces, io.finish_timeouts,
                   io.top_after_stored, io.top_after_met, io.top_one_early, io.top_unheld,
                   io.top_unheld_out);
    ReplayCapture::TraceFlush();
  }
  WatchTotals();
  if (s_checks.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay check: this replay has no recorded gameplay checks");
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay check: {} recorded gameplay checks; in playback {} matched and {} "
                 "differed",
                 s_checks.size(), s_checks_matched, s_checks_differed);
  NOTICE_LOG_FMT(ROLLBACK, "Replay check: {} of them match playback one record later (the recorder "
                           "holds one record fewer than playback has consumed at the same game step)",
                 s_checks_next);
  // One plain line to read: a check counts as the same when it matches on its own record or one
  // record later (every check is judged both ways above).
  const int judged = s_checks_matched + s_checks_differed;
  const int same = s_checks_either;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay check verdict: {}: {} of {} judged checks are the same as the recording "
                 "(on the record or one later)",
                 judged > 0 && same >= judged ? "SAME AS THE RECORDING" :
                 judged == 0 ? "NOTHING JUDGED" : "DIFFERS FROM THE RECORDING",
                 same, judged);
}

void Rush(bool on)
{
  if (s_rushing == on)
    return;
  s_rushing = on;
  SyncThrottle();
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: loading {}", on ? "unthrottled" : "done, normal speed");
}

// ORCA_REPLAY_WATCH_RESTART=reset (test): the fallback restart is used between all games.
bool RestartSwitch()
{
  static const bool s_reset = Orca::GetEnv("ORCA_REPLAY_WATCH_RESTART") == "reset";
  return s_reset;
}

// Playback is over for good and LivePump no longer runs: nothing would empty the socket's queue,
// so its thread is told to leave the room's watch socket now. Only the flag is set (the thread
// logs its own "closed on a stop request"); the join stays in PrepareStop.
void LeaveFeedSocket(std::string_view why)
{
  if (!s_feed_socket || s_socket.done || s_socket.stop.exchange(true))
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: {}: its thread is told to leave the "
                           "watch socket",
                 why);
}

void CloseWindow(Core::System& system, int frame, std::string_view why)
{
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: finished ({}), closing at frame {}", why, frame);
  if (SkipDrawTest() >= 0 && s_test_steps > 0)
  {
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - s_test_started).count();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay skip-draw test: drawing {}, {} logic steps in {:.1f} s ({:.0f} per "
                   "second), at the end {}",
                   SkipDrawTest() == 1 ? "skipped" : "on", s_test_steps, seconds,
                   seconds > 0 ? s_test_steps / seconds : 0.0,
                   Rollback::Harness::GameplayLine(system));
  }
  Rollback::Diag::Crumb("closing the replay: ending the load cover");
  LoadCover::End(system, "the replay ended");
  Rush(false);
  s_phase = Phase::Done;
  s_pending = false;
  LeaveFeedSocket("playback is closing");
  if (s_watching)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: events: {} given to the launcher, {} kept back "
                             "(pace and catchup)",
                   s_ui_events, s_ui_events_kept);
  }
  s_controls = false;
  s_paused = false;
  PaceStop(system, "the window is closing");
  SyncThrottle();
  Rollback::Diag::Crumb("closing the replay: turning the sound back on");
  SyncQuiet(system, false);
  Rollback::Diag::Crumb("closing the replay: queueing the stop");
  Core::QueueHostJob([](Core::System& host_system) {
    if (SkipDrawTest() >= 0)
      NOTICE_LOG_FMT(ROLLBACK, "Replay skip-draw test: the stop request is running");
    Core::Stop(host_system);
  });
}

// Following: is there a game after the one being played, ready to begin?
bool NextGameReady()
{
  if (!s_watching)
    return !s_next_files.empty();
  return s_watch_games.size() > 1 && EnoughToStart(s_watch_games[1]);
}

// The records behind the game's player (`state`: the recorder's), -1 while it plays none. Read anew
// each frame: a seek back puts the cursor back.
int PlayedRecords(const GuardMemory& m, int* state)
{
  const u32 pad = m.Read32(PAD_SYSTEM);
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  *state = Pointer(m, rec) ? static_cast<int>(m.Read32(rec + REC_STATE)) : -1;
  if (*state != static_cast<int>(STATE_PLAYING) || m.Read16(rec + REC_SECTION) != 0)
    return -1;
  const u32 start = m.Read32(rec + REC_BUFFER) + s_stream_offset;
  const u32 cursor = m.Read32(rec + REC_CURSOR);
  return cursor >= start ? RecordsIn(s_chunk_base + (cursor - start)) : -1;
}

void ReachEnd(Core::System& system, int frame, std::string_view why)
{
  ReportChecks();
  // Following (a room's socket, or the test chain with a file left): the window is never
  // closed at a game's end, also under the skip-draw test. Hold() takes the process back to
  // the menu image: at once under the test switch, after a short while otherwise.
  if (s_follow && (s_watching || !s_next_files.empty()))
  {
    if (SkipDrawTest() >= 0)
    {
      ReplaySeekStats::Finish();
      if (s_to_idle)
        return;
      if (s_test_steps > 0)
      {
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - s_test_started)
                .count();
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay skip-draw test: drawing {}, {} logic steps in {:.1f} s ({:.0f} per "
                       "second), at the end {}",
                       SkipDrawTest() == 1 ? "skipped" : "on", s_test_steps, seconds,
                       seconds > 0 ? s_test_steps / seconds : 0.0,
                       Rollback::Harness::GameplayLine(system));
      }
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the end ({}) at frame {}: the next game "
                               "is waited for at once (test switch)",
                     why, frame);
      WatchEndShown();
      s_watch_fails = 0;
      s_to_idle = true;
      return;
    }
    if (!s_ended.exchange(true))
    {
      const bool next_ready = NextGameReady();
      const auto wait = next_ready ? WATCH_AFTER_GAME_NEXT_READY : WATCH_AFTER_GAME;
      s_after_set = true;
      s_after_until = std::chrono::steady_clock::now() + wait;
      s_watch_fails = 0;
      std::string link;
      if (s_watching && s_watch_playing && !s_watch_games.empty())
        link = s_watch_games.front().link;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the end ({}), holding at frame {} for "
                               "{} s ({}); replay link {}",
                     why, frame, wait.count(),
                     next_ready ? "the next game is ready" : "no next game yet",
                     link.empty() ? "none" : link);
      Core::DisplayMessage(link.empty() ? std::string("Game over") :
                                          fmt::format("Game over - replay: {}", link),
                           static_cast<int>(wait.count()) * 1000);
      WatchEndShown();
    }
    return;
  }
  if (SkipDrawTest() >= 0)
  {
    ReplaySeekStats::Finish();
    CloseWindow(system, frame, why);
    return;
  }
  if (!s_ended.exchange(true))
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: the end ({}), holding at frame {}", why, frame);
}

void Fail(std::string_view why)
{
  ERROR_LOG_FMT(ROLLBACK, "Replay playback: {}", why);
  // Watching a room, after the first game began: this game is given up, the socket stays and
  // the next game is waited for. Two failures in a row end the process as before.
  if (s_watching && s_watch_playing && s_watch_begun > 0 && ++s_watch_fails < 2)
  {
    s_watch_fail_why = std::string(why);
    s_to_idle = true;
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the game being played failed ({}); it is "
                             "left and the next game is waited for",
                   why);
    return;
  }
  Rush(false);
  PaceStop(Core::System::GetInstance(), "playback failed");
  LoadCover::End(Core::System::GetInstance(), "the replay couldn't start");
  s_phase = Phase::Done;
  s_pending = false;
  LeaveFeedSocket("playback failed");
}

int RecorderState(const GuestMemory& m)
{
  const u32 pad = m.Read32(PAD_SYSTEM);
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  return Pointer(m, rec) ? static_cast<int>(m.Read32(rec + REC_STATE)) : -1;
}

void ApplySettings(GuestMemory& m, u32 global, u32 settings)
{
  WriteBytes(m, settings, s_body.data() + HEADER_SETTINGS, SETTINGS_HEAD);
  WriteBytes(m, settings + SETTINGS_FROM, s_body.data() + HEADER_SETTINGS + SETTINGS_FROM,
             SETTINGS_TO - SETTINGS_FROM);
  if (Get16(s_body, HEADER_BLOB_B) != 0)
  {
    const u32 extra = m.Read32(global + GLOBAL_EXTRA);
    const u32 from = Get16(s_body, HEADER_EXTRA_AT);
    if (Pointer(m, extra) && m.Valid(extra + EXTRA_SIZE - 1) && from + EXTRA_SIZE <= s_body.size())
      WriteBytes(m, extra, s_body.data() + from, EXTRA_SIZE);
  }
}

bool Inject(GuestMemory& m, u32 manager)
{
  const u32 pad = m.Read32(PAD_SYSTEM);
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  const u32 global = m.Read32(GAME_GLOBAL);
  const u32 settings = Pointer(m, global) ? m.Read32(global + GLOBAL_SETTINGS) : 0;
  if (!Pointer(m, rec) || !Pointer(m, settings) || !m.Valid(settings + SETTINGS_TO))
  {
    Fail("the game's replay memory isn't ready");
    return false;
  }
  const u32 buffer = m.Read32(rec + REC_BUFFER);
  const u32 capacity = m.Read32(rec + REC_CAPACITY);
  if (!Pointer(m, buffer) || capacity <= s_stream_offset + REFILL_ROOM ||
      !m.Valid(buffer + capacity - 1))
  {
    Fail("the replay buffer is missing or too small");
    return false;
  }
  s_chunk_base = 0;
  s_chunk_length = std::min(s_stream_length, ChunkLimit(capacity) - s_stream_offset);
  WriteBytes(m, buffer, s_body.data(), s_stream_offset + s_chunk_length);
  if (s_live)
    m.Write16(buffer + SECTION_FRAMES, 0xFFFF);
  m.Write32(rec + REC_STATE, STATE_IDLE);
  m.Write8(pad + PAD_FLAGS, m.Read8(pad + PAD_FLAGS) | PAD_PLAY_REPLAY);
  m.Write32(manager + MANAGER_EXIT_CODE, MENU_TO_REPLAY);
  m.Write32(manager + MANAGER_STEP, STEP_EXIT);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: loaded {} ({} of {} stream bytes), starting", s_name,
                 s_chunk_length, s_stream_length);
  return true;
}

void Refill(GuestMemory& m)
{
  if (s_chunk_base + s_chunk_length >= s_stream_length)
    return;
  const u32 pad = m.Read32(PAD_SYSTEM);
  const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
  if (!Pointer(m, rec) || m.Read32(rec + REC_STATE) != STATE_PLAYING ||
      m.Read16(rec + REC_SECTION) != 0)
  {
    return;
  }
  const u32 buffer = m.Read32(rec + REC_BUFFER);
  const u32 start = buffer + s_stream_offset;
  const u32 cursor = m.Read32(rec + REC_CURSOR);
  if (cursor < start || cursor - start + REFILL_ROOM < s_chunk_length)
    return;
  // A live source is topped up in place (LiveAppend); move the window only when room runs low.
  if (s_live && s_chunk_length + REFILL_ROOM < ChunkLimit(m.Read32(rec + REC_CAPACITY)) - s_stream_offset)
    return;
  const u32 used = cursor - start;
  s_chunk_base += used;
  s_chunk_length = std::min(s_stream_length - s_chunk_base,
                            ChunkLimit(m.Read32(rec + REC_CAPACITY)) - s_stream_offset);
  WriteBytes(m, start, s_body.data() + s_stream_offset + s_chunk_base, s_chunk_length);
  m.Write32(rec + REC_CURSOR, start);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: refilled from stream byte {}", s_chunk_base);
}
}

std::optional<std::vector<u8>> ReadReplay(const std::string& path, std::string* error)
{
  std::vector<u8> file;
  std::string bytes;
  if (!File::ReadFileToString(path, bytes))
  {
    *error = "the file couldn't be read";
    return std::nullopt;
  }
  file.assign(bytes.begin(), bytes.end());
  if (file.size() < FILE_HEADER || file[0x15] != 0x02 || file[0x17] != 0xDB)
  {
    *error = "it isn't a Brawl replay";
    return std::nullopt;
  }
  const u32 raw_size = Get32(file, 0x18);
  const u32 comp_size = Get32(file, 0x1C);
  if (FILE_HEADER + size_t(comp_size) > file.size() || raw_size <= PAYLOAD_PAD + HEADER_SIZE)
  {
    *error = "the file is cut short";
    return std::nullopt;
  }
  std::vector<u8> check(file.begin(), file.begin() + FILE_HEADER + comp_size);
  check[0x10] = 0xDE;
  check[0x11] = 0xAD;
  check[0x12] = 0xBE;
  check[0x13] = 0xEF;
  if (Common::ComputeCRC32(check.data(), check.size()) != Get32(file, 0x10))
  {
    *error = "the file is damaged (checksum)";
    return std::nullopt;
  }
  std::optional<std::vector<u8>> raw;
  if (comp_size == raw_size)
    raw = std::vector<u8>(file.begin() + FILE_HEADER, file.begin() + FILE_HEADER + raw_size);
  else
    raw = Lz11Decompress(file, FILE_HEADER, raw_size);
  if (!raw)
  {
    *error = "the file is damaged (data)";
    return std::nullopt;
  }
  std::vector<u8> body(raw->begin() + PAYLOAD_PAD, raw->end());
  if (Get32(body, 0) != MAGIC)
  {
    *error = "the replay data is missing";
    return std::nullopt;
  }
  return body;
}

std::array<std::string, 4> ReadNames(const std::string& path)
{
  std::array<std::string, 4> names;
  std::string bytes;
  if (!File::ReadFileToString(path, bytes) || bytes.size() < FILE_HEADER)
    return names;
  const std::vector<u8> file(bytes.begin(), bytes.end());
  std::size_t at = (FILE_HEADER + std::size_t{Get32(file, 0x1C)} + 0x1F) & ~std::size_t{0x1F};
  const std::string_view rest = std::string_view(bytes).substr(std::min(at, bytes.size()));
  if (!rest.starts_with(NAMES_MAGIC) || rest.size() < NAMES_MAGIC.size() + 1 ||
      static_cast<u8>(rest[NAMES_MAGIC.size()]) != NAMES_VERSION)
  {
    return names;
  }
  at += NAMES_MAGIC.size() + 1;
  for (std::string& name : names)
  {
    if (at >= file.size())
      return {};
    const std::size_t n = file[at++];
    if (at + n > file.size())
      return {};
    name.assign(bytes, at, n);
    at += n;
  }
  return names;
}

namespace
{
// From a feed's first block (its header, already checked to be a HEAD of 8 bytes or more): the
// bytes before the pad stream. The blocks after it go to `rest`.
std::optional<std::vector<u8>> FeedHeadBody(std::vector<FeedBlock>* blocks,
                                            std::vector<FeedBlock>* rest, std::string* error)
{
  const std::vector<u8>& p = (*blocks)[0].payload;
  const u32 stream_offset = FeedBe32(p, 0);
  const u32 section = FeedBe32(p, 4);
  std::vector<u8> body(p.begin() + 8, p.end());
  if (section != 0 || body.size() < HEADER_SIZE || stream_offset < body.size() ||
      stream_offset > 0x100000)
  {
    *error = "the feed's header doesn't fit";
    return std::nullopt;
  }
  body.resize(stream_offset, 0);
  rest->assign(std::make_move_iterator(blocks->begin() + 1),
               std::make_move_iterator(blocks->end()));
  return body;
}

// Waits for the feed's first block (its header) and returns the bytes before the pad stream.
std::optional<std::vector<u8>> ReadFeedHead(const std::string& path, std::vector<FeedBlock>* rest,
                                            std::string* error)
{
  s_feed_path = path;
  s_feed_size = 0;
  s_feed_last_block = {};
  s_feed_pos = 0;
  s_feed_bad = false;
  std::vector<FeedBlock> blocks;
  for (int tries = 0; tries < 150 && blocks.empty() && !s_feed_bad; ++tries)
  {
    blocks = ReadFeedBlocks();
    if (blocks.empty())
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (blocks.empty() || blocks[0].tag != ReplayCapture::FEED_HEAD || blocks[0].payload.size() < 8)
  {
    *error = s_feed_bad ? "the feed is damaged" : "the feed has no header";
    return std::nullopt;
  }
  return FeedHeadBody(&blocks, rest, error);
}

// A room's socket: starts the socket thread and waits for the room to answer. Runs on the main
// thread before the core boots. No wait for a HEAD: the process boots to the main menu and
// waits there for a game (Phase::Menu, Phase::Idle). The wait ends when any message arrived,
// 10 s after the socket connected with nothing said (an older server between games), or when
// the thread gave up (bad ticket, room full, unreachable: the error path).
bool OpenWatchSocket(const std::string& source, const std::string& shown, std::string* error)
{
  s_feed_path = shown;
  s_feed_size = 0;
  s_feed_last_block = {};
  s_feed_pos = 0;
  s_feed_bad = false;
  if (Common::OfflineReplay())
  {
    *error = "the network is off in this process (ORCA_REPLAY_SOURCE names a file)";
    return false;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: source {} ({}); waiting for the room "
                           "to answer (at most 10 s once connected); the process then follows "
                           "the room game after game",
                 shown,
                 source.starts_with("watch:") ? "ticket asked for at ORCA_SITE" :
                                                HideTicket(source));
  if (const std::string restart = Orca::GetEnv("ORCA_REPLAY_WATCH_RESTART"); !restart.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: ORCA_REPLAY_WATCH_RESTART={}: {}", restart,
                   RestartSwitch() ?
                       "TEST: every game after the first begins with the fallback restart (a "
                       "console reset back to the main menu), the main menu image is not used" :
                       "not \"reset\", the switch changes nothing: the main menu image is used "
                       "and the fallback restart (a console reset) only when it fails");
  }
  StartFeedSocket(source);
  const auto from = std::chrono::steady_clock::now();
  auto next_note = from + std::chrono::seconds(10);
  bool ended = false;
  bool connected = false;
  bool heard = false;
  std::string why;
  std::string sentence;
  FeedSocketStats stats;
  std::chrono::steady_clock::time_point connected_at;
  for (;;)
  {
    {
      std::lock_guard lock(s_socket.mutex);
      ended = s_socket.ended;
      connected = s_socket.connected;
      heard = s_socket.heard;
      why = s_socket.end_text;
      sentence = s_socket.end_shown;
      stats = s_socket.stats;
      connected_at = s_socket.connected_at;
    }
    const auto now = std::chrono::steady_clock::now();
    if (heard || ended || (connected && now - connected_at > std::chrono::seconds(10)))
      break;
    // Startup waits here: never longer than the first connect's limit, whatever the socket
    // thread is doing (it may sit in a network call a little longer; it is told to stop).
    if (!connected && now - from > SOCKET_FIRST_WAIT + std::chrono::seconds(5))
    {
      *error = fmt::format("the feed could not be reached: no connection to the room in {} s "
                           "({} connect(s), {} texts)",
                           std::chrono::duration_cast<std::chrono::seconds>(now - from).count(),
                           stats.connects, stats.texts);
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: giving up on the room: {}", *error);
      StopFeedSocket(std::chrono::seconds(3));
      return false;
    }
    if (now >= next_note)
    {
      next_note += std::chrono::seconds(10);
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: still waiting for the room after "
                               "{} s: {}, {} connect(s), {} texts",
                     std::chrono::duration_cast<std::chrono::seconds>(now - from).count(),
                     connected ? "connected" : "not connected", stats.connects, stats.texts);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  const double waited_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
  if (ended && !heard)
  {
    *error = fmt::format("the feed {}", why);
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: the room did not answer after "
                             "{:.0f} ms: {}",
                   waited_ms, *error);
    if (!sentence.empty())
      *error = sentence;
    StopFeedSocket(std::chrono::seconds(3));
    return false;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: attached to {} after {:.0f} ms: {} ({} "
                           "texts so far)",
                 shown, waited_ms,
                 heard ? "the room answered" :
                         "connected, nothing said in 10 s (an older server with no game on)",
                 stats.texts);
  return true;
}
}  // namespace

bool SetPending(const std::string& path, std::string* error)
{
  // A feed file (".sslf", ReplayCapture.h) is a live source: its header first, records as they
  // arrive. So is a room's feed socket ("ws://", "wss://", "watch:<room>"): the same blocks.
  const bool socket = SocketFeedPath(path);
  const bool feed = socket || path.ends_with(".sslf");
  // A socket source is never shown as it is: the URL holds the ticket.
  const std::string room = socket ? SocketRoom(path) : std::string();
  const std::string shown = socket ? "live " + room : path;
  std::vector<FeedBlock> backlog;
  // A socket has no game yet: the body stays empty until a game begins (BeginGame).
  if (socket && !OpenWatchSocket(path, shown, error))
    return false;
  std::optional<std::vector<u8>> body = socket ? std::vector<u8>() :
                                        feed   ? ReadFeedHead(path, &backlog, error) :
                                                 ReadReplay(path, error);
  if (!body)
    return false;
  const u32 stream_offset = feed ? static_cast<u32>(body->size()) : Get32(*body, HEADER_SECTIONS);
  const u32 stream_length = feed ? 0 : Get32(*body, HEADER_LENGTH);
  if (!feed &&
      (stream_offset < HEADER_SIZE || size_t(stream_offset) + stream_length != body->size()))
  {
    *error = "the replay's sizes don't match";
    return false;
  }
  ReplayVideoInfo::VideoInfo video_info;
  // A feed file's header holds the stage and characters; a socket's games set it in BeginGame.
  video_info.match = feed ? ReplayInfo::FromBody(*body) : ReplayInfo::Read(path);
  video_info.mode = Orca::GetEnv("ORCA_REPLAY_MODE");
  std::lock_guard lock(s_mutex);
  s_body = std::move(*body);
  if (socket)
  {
    s_name = shown;
    s_clip_stem = "live_";
    for (const char c : room)
    {
      const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                         (c >= '0' && c <= '9') || c == '-' || c == '_';
      s_clip_stem.push_back(plain ? c : '_');
    }
  }
  else
  {
    s_name = std::filesystem::path(path).filename().string();
    s_clip_stem = PathToString(StringToPath(path).stem());
  }
  s_video_info = std::move(video_info);
  LoadClipSetting();
  RemoveLeftoverClipPart();
  LoadOverlaySetting();
  s_port_names = feed ? decltype(s_port_names){} : ReadNames(path);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: names [{}] [{}] [{}] [{}]", s_port_names[0],
                 s_port_names[1], s_port_names[2], s_port_names[3]);
  s_stream_offset = stream_offset;
  s_stream_length = stream_length;
  // For a feed this only clears the record table and the counters (no checks are read).
  LoadChecks(path);
  s_live = false;
  s_live_final = true;
  s_live_started = false;
  s_live_holding = false;
  s_live_holds = s_live_hold_tops = s_live_appends = s_live_no_room = 0;
  s_live_hold_ms = 0;
  if (const std::string live = Orca::GetEnv("ORCA_TEST_REPLAY_LIVE"); !socket && !live.empty())
  {
    int burst = 0, ms = 0, first = 0;
    if (std::sscanf(live.c_str(), "%d:%d:%d", &burst, &ms, &first) >= 2 && burst > 0 && ms > 0)
    {
      s_live = true;
      s_live_final = false;
      s_live_burst = burst;
      s_live_ms = ms;
      s_live_first = std::clamp(first, 0, static_cast<int>(s_record_ends.size()));
      s_live_full = s_stream_length;
      s_stream_length = s_live_first == 0 ? 0 : s_record_ends[s_live_first - 1];
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay playback: live source (test feeder): {} records every {} ms, {} at "
                     "the start, {} in all; the game is held while fewer than {} stand ahead",
                     burst, ms, s_live_first, s_record_ends.size(), LIVE_MARGIN);
    }
  }
  s_feed = feed;
  s_feed_socket = socket;
  s_feed_blocks = 0;
  s_feed_reason = 0;
  s_live_bar_waits = 0;
  s_live_bar_ms = 0;
  if (feed && !socket)
  {
    s_live = true;
    s_live_final = false;
    for (const FeedBlock& block : backlog)
      ApplyFeedBlock(block);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: live source (feed {} {}): header {} bytes, {} records "
                   "there already{}{}",
                   "file", shown, s_stream_offset, s_record_ends.size(),
                   s_live_final ? ", and its end" : "", SocketStatsText());
  }
  s_phase = Phase::Waiting;
  if (!s_chain_loading)
  {
    // Following: a room's socket always; files only under the test switch
    // ORCA_TEST_REPLAY_NEXT=<file>[,<file>] (experiment E1: the next file is played in the
    // same process from the main menu image).
    s_watching = socket;
    s_follow = socket;
    s_next_files.clear();
    s_chain_first = false;
    s_chain_number = 0;
    if (socket)
    {
      s_watch_games.clear();
      s_watch_playing = false;
      s_watch_mode = 0;
      s_watch_room = {};
      s_watch_next = {};
      s_watch_number = 0;
      s_watch_done = 0;
      s_watch_last_head.clear();
      s_watch_drop = false;
      s_watch_dropped = 0;
      s_watch_note_id.clear();
      s_watch_note_link.clear();
      s_watch_begun = 0;
      s_watch_fails = 0;
      s_watch_started = std::chrono::steady_clock::now();
      s_watch_polled = {};
      s_watch_last_new = s_watch_started;
      std::lock_guard log_lock(s_watch_log_mutex);
      s_watch_log.clear();
    }
    else if (const std::string next = Orca::GetEnv("ORCA_TEST_REPLAY_NEXT");
             !feed && !next.empty())
    {
      for (std::size_t from = 0; from <= next.size();)
      {
        const std::size_t comma = std::min(next.find(',', from), next.size());
        if (comma > from)
          s_next_files.push_back(next.substr(from, comma - from));
        from = comma + 1;
      }
      s_follow = !s_next_files.empty();
      s_chain_first = s_follow;
      s_chain_number = 1;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: TEST switch ORCA_TEST_REPLAY_NEXT: {} "
                               "more file(s) are played after this one in the same process, "
                               "each from the main menu image",
                     s_next_files.size());
    }
    s_to_idle = false;
    s_after_set = false;
    s_menu_settled = false;
    s_machine_fresh = true;
    s_menu_image = {};
    if (s_follow)
      s_phase = Phase::Menu;
  }
  s_fight_seen = false;
  s_settled = 0;
  s_lifted_at = -1;
  s_unmute_at = -1;
  s_covered_frames = 0;
  s_test_steps = -1;
  s_ended = false;
  s_end_held = false;
  s_start = -1;
  s_end = -1;
  s_total = feed ? static_cast<int>(s_record_ends.size()) : Get16(s_body, 0x06);
  s_seek = -1;
  s_jump = 0;
  s_ui_start = -1;
  s_start_image = {};
  s_pending = true;
  LoadCover::Begin(COVER_LINES[std::random_device{}() % COVER_LINES.size()], 0,
                   std::string(LoadCover::SPINNER) +
                       (socket ? "Connecting to the room..." : "Loading replay..."));
  if (socket)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: {} is followed: booting to the main menu, "
                             "then waiting there for a game",
                   s_name);
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: {} is ready ({} frames)", s_name,
                   Get16(s_body, 0x06));
  }
  return true;
}

std::optional<GCPadStatus> PadOverride(int port)
{
  if (!s_pending)
    return std::nullopt;
  GCPadStatus pad = Orca::Net::DecodePad(Orca::Net::Pad{});
  if (port == 0 && s_frame < s_press_until)
    pad.button |= PAD_BUTTON_START;
  return pad;
}

bool Pending()
{
  return s_pending;
}

bool Covering()
{
  return s_pending && LoadCover::Active();
}

bool LoopTopIoWait(const Core::CPUThreadGuard& guard)
{
  return LoopTopIoWaitInner(guard);
}

void Frame(const Core::CPUThreadGuard& guard, int frame)
{
  if (!s_pending)
    return;
  // One-copy rollback benchmark (TEST ONLY; one read of a bool, false unless
  // ORCA_TEST_BENCH_ROLLBACK began a run): a re-run pass. Nothing here runs: the host's counters
  // and the check judging stand still, and the guest writes below (the refill) do nothing in the
  // frames a forced rollback may re-run (the driver keeps a chunk change out of them).
  if (Rollback::Bench::Rerunning())
    return;
  s_frame = frame;
  std::lock_guard lock(s_mutex);
  if (s_phase == Phase::Menu)
    ++s_menu_frames;
  LivePump();
  GuardMemory m(guard);
  if (!Pointer(m, SCENE_MANAGER))
    return;
  const u32 manager = m.Read32(SCENE_MANAGER);
  if (!Pointer(m, manager) || !m.Valid(manager + MANAGER_SEQUENCE_ARG + 3))
    return;
  {
    bool menu_song_current = false;
    const bool early = s_start < 0 || frame < s_start + MENU_SONG_HOLD_FRAMES;
    if (early && m.Valid(FreshMove::MUSIC_MANAGER + 3))
    {
      const u32 music = m.Read32(FreshMove::MUSIC_MANAGER);
      if (Pointer(m, music) && m.Valid(music + FreshMove::MUSIC_MENU_SONG + 3))
      {
        const bool same_song = m.Read32(music + FreshMove::MUSIC_CURRENT_SONG) ==
                               m.Read32(music + FreshMove::MUSIC_MENU_SONG);
        menu_song_current =
            same_song && m.Read32(music + MUSIC_SONG_LIST) != MUSIC_DIRECT_SONG_LIST;
      }
    }
    Music::SetMenuSongHold(menu_song_current);
  }
  if (LoadCover::Active() && ++s_covered_frames > COVER_LIMIT_FRAMES)
  {
    if (s_restart_wait)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: FALLBACK RESTART {} FAILED: the main "
                               "menu was not reached within a minute of frames after the reset "
                               "(title seen: {}); the process stops",
                     s_restarts, s_restart_title ? "yes" : "no");
      s_restart_wait = false;
      CloseWindow(guard.GetSystem(), frame, "the fallback restart did not reach the main menu");
      return;
    }
    Fail("the fight didn't start within a minute");
    return;
  }
  Rush(LoadCover::Active());
  const u32 sequence = m.Read32(manager + MANAGER_SEQUENCE);
  const std::string sequence_name = NameAt(m, sequence);
  {
    static std::string s_seen;
    const std::string seen = fmt::format(
        "{} state {} next {} mem {} | scene {} step {} exit {} arg {} | seq step {} | rec {}",
        sequence_name, Pointer(m, sequence) ? m.Read32(sequence + SEQ_STATE) : 0,
        Pointer(m, sequence) ? m.Read32(sequence + SEQ_NEXT) : 0,
        Pointer(m, sequence) ? m.Read8(sequence + SEQ_MEMORY_MODE) : 0,
        NameAt(m, m.Read32(manager + MANAGER_SCENE)), m.Read32(manager + MANAGER_STEP),
        m.Read32(manager + MANAGER_EXIT_CODE), m.Read32(manager + MANAGER_SCENE_ARG),
        m.Read32(manager + MANAGER_SEQUENCE_STEP), RecorderState(m));
    if (seen != s_seen)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: frame {}: {}", frame, seen);
      s_seen = seen;
    }
  }
  Music::NoteScene(NameAt(m, m.Read32(manager + MANAGER_SCENE)));
  {
    int percent = 0;
    switch (s_phase)
    {
    case Phase::Menu:
    case Phase::Waiting:
      percent = sequence_name == "sqMenuMain" ? 60 :
                sequence_name == "sqTitle"    ? 50 :
                                                std::min(45, frame * 45 / BOOT_FRAMES);
      break;
    case Phase::Steering:
      percent = 70;
      break;
    case Phase::ToFight:
      percent = 85;
      break;
    default:
      percent = 95;
      break;
    }
    // A room's socket before its first game: the cover says what is waited for (Hold()).
    const bool before_game = s_watching && (s_phase == Phase::Menu || s_phase == Phase::Idle);
    if (LoadCover::Active() && !before_game)
      LoadCover::SetNote(fmt::format("{}Loading replay... {}%", LoadCover::SPINNER, percent));
  }
  switch (s_phase)
  {
  case Phase::Menu:
  case Phase::Waiting:
  {
    const std::string scene = NameAt(m, m.Read32(manager + MANAGER_SCENE));
    const bool idle = m.Read32(manager + MANAGER_STEP) == STEP_IDLE &&
                      m.Read32(manager + MANAGER_SEQUENCE_STEP) == STEP_IDLE;
    const u32 menu = m.Read32(manager + MANAGER_SCENE);
    const bool title = idle && sequence_name == "sqTitle" && scene == "scTitle";
    const bool main_menu = idle && sequence_name == "sqMenuMain" && scene == "muMenuMain" &&
                           m.Valid(menu + MENU_BUILT) && m.Read8(menu + MENU_BUILT) != 0;
    s_settled = title || main_menu ? s_settled + 1 : 0;
    if (s_settled < SETTLE_FRAMES)
      break;
    s_settled = 0;
    if (title)
    {
      s_press_until = frame + START_PRESS_FRAMES;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: pressing Start on the title at frame {}", frame);
      if (s_restart_wait && !std::exchange(s_restart_title, true))
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: fallback restart {}: the title is "
                                 "back at frame {}, {:.1f} s after the reset",
                       s_restarts, frame,
                       std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                     s_restart_from)
                           .count());
      }
    }
    else if (s_phase == Phase::Menu && s_restart_wait && !s_restart_title)
    {
      // A main menu seen before the title came back is the old one: the reset has not taken
      // effect yet. No image is taken of it.
    }
    else if (s_phase == Phase::Menu)
    {
      // Following: the main menu has settled. Hold() takes the menu image at this boundary
      // and holds the machine there until a game is ready.
      if (!s_menu_settled)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the main menu has settled at frame "
                                 "{}; the menu image is taken at this frame boundary",
                       frame);
      }
      s_menu_settled = true;
      s_settled = SETTLE_FRAMES;
    }
    else if (s_feed && s_live_final && s_record_ends.empty())
    {
      Fail("the feed ended with no records");
    }
    else if (s_live && !s_live_final &&
             RecordsIn(s_stream_length) < (s_feed_socket ? WATCH_LOW : LIVE_START_RECORDS))
    {
      // Live source: the fight is not started before its first records are here.
      s_settled = SETTLE_FRAMES;
    }
    else if (Inject(m, manager))
    {
      s_phase = Phase::Steering;
    }
    break;
  }
  case Phase::Steering:
    if (sequence_name == "sqReplay" && m.Read32(sequence + SEQ_STATE) == REPLAY_WAIT_MEMORY &&
        m.Read32(sequence + SEQ_NEXT) == REPLAY_SHOW_INFO)
    {
      const u32 global = m.Read32(GAME_GLOBAL);
      const u32 settings = Pointer(m, global) ? m.Read32(global + GLOBAL_SETTINGS) : 0;
      if (!Pointer(m, settings) || !m.Valid(settings + SETTINGS_TO))
      {
        Fail("the match settings went missing");
        break;
      }
      ApplySettings(m, global, settings);
      const u32 mode = (m.Read8(settings + SETTINGS_MODE) >> 2) & 0x3F;
      if (mode == 9 || mode == 0x12)
        s_memory_mode = 10;
      else if (mode == 0xA || mode == 0x10)
        s_memory_mode = 9;
      else
        s_memory_mode = 0;
      if (s_memory_mode == 0)
        m.Write8(settings + SETTINGS_FLAGS, m.Read8(settings + SETTINGS_FLAGS) | SETTINGS_REPLAY);
      else
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: mode {} isn't a plain versus match", mode);
      m.Write8(sequence + SEQ_MEMORY_MODE, static_cast<u8>(s_memory_mode));
      m.Write32(sequence + SEQ_NEXT, REPLAY_MEMORY);
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: skipping the replay screen at frame {} (mode {})",
                     frame, mode);
      s_phase = Phase::ToFight;
    }
    break;
  case Phase::ToFight:
    if (sequence_name == "sqReplay" && m.Read32(sequence + SEQ_STATE) == REPLAY_WAIT_MEMORY &&
        m.Read32(sequence + SEQ_NEXT) == REPLAY_MEMORY &&
        m.Read32(manager + MANAGER_SCENE_ARG) == s_memory_mode)
    {
      m.Write32(sequence + SEQ_NEXT, REPLAY_FIGHT);
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: going straight to the fight at frame {}",
                     frame);
      s_phase = Phase::Playing;
    }
    break;
  case Phase::Playing:
  {
    const bool in_fight = NameAt(m, m.Read32(manager + MANAGER_SCENE)) == "scMelee";
    if (in_fight && m.Read32(manager + MANAGER_STEP) == STEP_IDLE)
      s_fight_seen = true;
    const auto set_ended = [frame](std::string_view by) {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: finished file that stops at game set: last record {} "
                               "of {} at frame {}; ended by {} after {} frames",
                     s_set_played, s_record_ends.size(),
                     s_set_after >= 0 ? frame - s_set_after : frame, by, std::max(s_set_after, 0));
      s_last_played = std::max(s_last_played, s_set_played);
    };
    if (s_fight_seen && (!in_fight || m.Read32(manager + MANAGER_STEP) == STEP_EXIT))
    {
      if (s_stops_at_set && !s_ended)
        set_ended("scene left");
      ReachEnd(guard.GetSystem(), frame, in_fight ? "the fight is over" : "the fight left");
      break;
    }
    // Partial replays: ONLY for a file with the unfinished mark or a feed that ended cut (and,
    // live, only once the feed is final). The game's player stops at the last record and the
    // fight would go on under live pads, so playback ends there after a short grace. A full
    // replay never comes here and keeps the path above.
    if (s_cut && s_fight_seen && (!s_live || s_live_final) && !s_ended)
    {
      const int records = static_cast<int>(s_record_ends.size());
      const u32 pad = m.Read32(PAD_SYSTEM);
      const u32 rec = Pointer(m, pad) ? m.Read32(pad + PAD_RECORDER) : 0;
      const int state = Pointer(m, rec) ? static_cast<int>(m.Read32(rec + REC_STATE)) : -1;
      if (Pointer(m, rec) && state == static_cast<int>(STATE_PLAYING) &&
          m.Read16(rec + REC_SECTION) == 0)
      {
        const u32 start = m.Read32(rec + REC_BUFFER) + s_stream_offset;
        const u32 cursor = m.Read32(rec + REC_CURSOR);
        if (cursor >= start)
        {
          // Read anew each frame (not a maximum): a seek back puts the cursor back and the
          // end waits for the last record again.
          s_cut_played = RecordsIn(s_chunk_base + (cursor - start));
          if (s_cut_played < records - 1)
            s_cut_grace = -1;
        }
      }
      // The fight's last pass plays no record (a full file ends one before its count too).
      const bool stopped = s_cut_played > 0 && state != static_cast<int>(STATE_PLAYING);
      if (records > 0 && (s_cut_played >= records - 1 || stopped))
      {
        if (s_cut_grace < 0)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Replay playback: cut short: last record played {} of {} at "
                                   "frame {} (recorder state {}{}); ending after {} frames of "
                                   "grace",
                         s_cut_played, records, frame, state,
                         stopped ? ", the game's player has stopped" : "", CUT_GRACE_FRAMES);
          s_cut_grace = 0;
        }
        else if (++s_cut_grace >= CUT_GRACE_FRAMES)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Replay playback: cut short: end reason 'cut short' at frame "
                                   "{}: last record played {} of {}, grace {} frames, source {}",
                         frame, s_cut_played, records, s_cut_grace,
                         s_live ? fmt::format("a live feed (end reason {})", s_feed_reason) :
                                  std::string("a file with the mark"));
          s_last_played = std::max(s_last_played, s_cut_played);
          Core::DisplayMessage(!s_feed_socket ?
                                   "This replay was cut short: the game did not finish" :
                               s_early ? "The live feed ended early" :
                                         "This game was cut short",
                               6000);
          ReachEnd(guard.GetSystem(), frame, "cut short");
          break;
        }
      }
    }
    // Only after the last record: a game decided in sudden death clears its first game set inside them.
    if (s_stops_at_set && s_fight_seen && (!s_live || s_live_final) && !s_ended)
    {
      const int records = static_cast<int>(s_record_ends.size());
      int state = -1;
      if (const int played = PlayedRecords(m, &state); played >= 0)
      {
        s_set_played = played;
        if (played < records - 1)
        {
          s_set_after = -1;
          s_set_seen = false;
        }
      }
      const bool stopped = s_set_played > 0 && state != static_cast<int>(STATE_PLAYING);
      if (records > 0 && (s_set_played >= records - 1 || stopped))
      {
        const bool game_set =
            Rollback::Region::ReadMatchEnd(guard.GetSystem().GetMemory()).game_set;
        if (++s_set_after == 0)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Replay playback: finished file that stops at game set: the "
                                   "records end at {} of {}, frame {} (recorder state {}); the game "
                                   "stands at game set: {}",
                         s_set_played, records, frame, state,
                         game_set ? "yes" : "NO (WARNING: expected before the records end)");
        }
        const bool again = s_set_seen && !game_set;
        s_set_seen = s_set_seen || game_set;
        if (again || s_set_after >= SET_LIMIT_FRAMES)
        {
          const char* const by = again ? "sudden death would start" : "limit";
          set_ended(by);
          ReachEnd(guard.GetSystem(), frame, by);
          break;
        }
      }
    }
    if (LoadCover::Active() && in_fight)
    {
      LoadCover::Lift("the replay's fight is showing");
      Rush(false);
      s_lifted_at = frame;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: the fight is showing at frame {}", frame);
    }
    if (!LoadCover::Active() && LoadCover::Muting())
    {
      if (s_unmute_at < 0 && RecorderState(m) == static_cast<int>(STATE_PLAYING))
        s_unmute_at = frame + 2;
      if (s_unmute_at >= 0 && frame >= s_unmute_at)
        LoadCover::Unmute(guard.GetSystem(), "the replay's inputs are playing");
      else if (s_lifted_at >= 0 && frame - s_lifted_at > UNMUTE_LIMIT_FRAMES)
        LoadCover::Unmute(guard.GetSystem(), "the replay's inputs never started");
    }
    CheckFrame(guard, m);
    // One-copy rollback benchmark (TEST ONLY; with the switch off: one test of a static and the
    // two lines after it as before). The driver is told where playback stands; it says when
    // the stop record is reached. A chunk change is told too (no forced rollback across it).
    const bool bench = Rollback::Bench::SwitchOn();
    bool bench_stop = false;
    if (bench)
    {
      Rollback::Bench::PlaybackPass pass;
      pass.file_source = !s_live && !s_follow && !s_watching;
      pass.showing = !LoadCover::Active() && s_lifted_at >= 0;
      int bench_state = -1;
      pass.played = PlayedRecords(m, &bench_state);
      pass.records = static_cast<int>(s_record_ends.size());
      pass.check_record = pass.played > 0 && s_checks.contains(pass.played);
      const u32 bench_pad = m.Read32(PAD_SYSTEM);
      pass.recorder = Pointer(m, bench_pad) ? m.Read32(bench_pad + PAD_RECORDER) : 0;
      pass.same = s_checks_either;
      pass.judged = s_checks_matched + s_checks_differed;
      if (!Rollback::Bench::Active())
        pass.name = s_name;
      bench_stop = Rollback::Bench::PlaybackPassDone(guard, pass);
    }
    const u32 chunk_before = s_chunk_base;
    Refill(m);
    if (bench && s_chunk_base != chunk_before)
      Rollback::Bench::NoteChunkChange();
    if (bench_stop)
    {
      ReachEnd(guard.GetSystem(), frame, "the rollback benchmark's stop record or its end");
      break;
    }
    if (sequence_name == "sqReplay" && m.Read32(sequence + SEQ_STATE) == REPLAY_WAIT_MEMORY &&
        m.Read32(sequence + SEQ_NEXT) == REPLAY_SHOW_INFO)
    {
      ReachEnd(guard.GetSystem(), frame, "the replay sequence moved on");
    }
    break;
  }
  default:
    break;
  }
  // One-copy rollback benchmark (TEST ONLY; with the switch off: one test of a static). Playback
  // ended or closed in this pass: the run's end lines are printed with the checks' final counts,
  // and the window is closed (without the skip-draw test playback would hold at the end).
  if (Rollback::Bench::SwitchOn() && (s_ended || !s_pending))
  {
    Rollback::Bench::PlaybackEnded(guard, s_checks_either, s_checks_matched + s_checks_differed);
    if (s_pending)
      CloseWindow(guard.GetSystem(), frame, "the rollback benchmark is over");
  }
}

std::array<std::string, 4> PortNames()
{
  std::lock_guard lock(s_mutex);
  return s_port_names;
}

namespace
{
void SaveKeyframe(Core::System& system, int frame)
{
  Ring().Save(system, frame);
  if (!Ring().Has(frame))
    return;
  s_keyframes[frame] = Keyframe{s_chunk_base, s_chunk_length, s_unmute_at, s_fight_seen};
  std::erase_if(s_keyframes, [](const auto& entry) { return !Ring().Has(entry.first); });
}

void SaveStart(Core::System& system, int frame, bool testing)
{
  s_start = frame;
  s_ui_start = frame;
  s_start_keyframe = Keyframe{s_chunk_base, s_chunk_length, s_unmute_at, s_fight_seen};
  if (testing || !Rollback::SnapshotRing::Capture(system, &s_start_image, false))
    s_start_image = {};
}

void StopRun()
{
  s_skip_draws = false;
  s_target = -1;
  if (std::exchange(s_rewinding, false))
    Rollback::SetResimulating(false);
  s_ui_seeking = false;
}

void ShowRun(int now)
{
  const int span = s_target - s_run_from;
  if (span <= LONG_RUN_FRAMES)
    return;
  s_ui_seek_percent = (now - s_run_from) * 100 / span;
  s_ui_seeking = true;
  if (now % RUN_SHOWN_EVERY == 0)
    RepresentForReplay();
}

int TakeRequest(int now)
{
  int target = s_seek.exchange(-1);
  const int jump = s_jump.exchange(0);
  if (jump != 0)
    target = (target >= 0 ? target : s_target >= 0 ? s_target : now) + jump;
  else if (target < 0)
    return -1;
  return std::max(target, 0);
}

bool Seek(Core::System& system, int target, int now)
{
  const int first = s_start + 1;
  int last = s_end >= 0 ? s_end - 1 : s_start + std::max(s_total - END_MARGIN_FRAMES, 1);
  if (s_live && !s_live_final)
  {
    // Only requests ahead of the present position are held back from the live edge: one made
    // near the edge stays where it is instead of jumping back.
    // (`last` from s_total alone can be behind the present position while the feed grows.)
    last = std::max(now, std::min(last, s_start + std::max(RecordsIn(s_stream_length) -
                                                               LIVE_EDGE_RECORDS, 1)));
  }
  target = std::clamp(target, first, std::max(first, last));
  if (target == now)
    return false;
  PaceStop(system, "a seek");
  // A viewer who goes back wants to see it again: no catch-up in this game until a jump ahead.
  if (s_feed_socket && s_clip_stage == ClipStage::Idle)
    s_pace.catch_off = target < now;
  int best = -1;
  for (const auto& entry : s_keyframes)
  {
    if (entry.first <= target - 1 && Ring().Has(entry.first))
      best = std::max(best, entry.first);
  }
  s_run_started = std::chrono::steady_clock::now();
  s_run_drawn = 0;
  s_run_load_ms = 0;
  if (target > now && best <= now)
  {
    s_run_source = "where it was";
    s_target = target;
    s_run_from = now;
    s_rewinding = now + 1 < target;
    Rollback::SetResimulating(s_rewinding);
    ++s_clock;
    return true;
  }
  Keyframe keyframe;
  if (best >= 0)
  {
    if (!Ring().Load(system, best))
      return false;
    s_run_source = "a rewind keyframe";
    keyframe = s_keyframes[best];
  }
  else
  {
    if (s_start_image.state.empty())
      return false;
    Rollback::MachineImage image = s_start_image;
    if (!Ring().LoadMachineImage(system, std::move(image), s_start))
      return false;
    best = s_start;
    s_run_source = "the 0:00 image";
    keyframe = s_start_keyframe;
    s_keyframes[best] = keyframe;
  }
  s_run_load_ms = std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - s_run_started)
                      .count();
  // The records are played again from the loaded frame: the record check starts over there.
  s_check_played = -1;
  s_check_window.clear();
  if (ReplayCapture::Tracing())
    ReplayCapture::Trace(fmt::format("K loaded={} target={} from={}", best - s_start,
                                     target - s_start, now - s_start));
  s_chunk_base = keyframe.chunk_base;
  s_chunk_length = keyframe.chunk_length;
  s_unmute_at = keyframe.unmute_at;
  s_fight_seen = keyframe.fight_seen;
  s_ended = false;
  s_end_held = false;
  s_clock = best + 1;
  s_target = target;
  s_run_from = best;
  s_rewinding = best + 1 < target;
  Rollback::SetResimulating(s_rewinding);
  return true;
}

// Game thread, each boundary and while paused or waiting (the game's end can arrive then).
void SyncRenderLock()
{
  const bool locked = s_live && !s_live_final;
  if (s_render_locked.exchange(locked) != locked)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay clip: full replay render {} ({} records, end reason {})",
                   locked ? "locked: the game is still being played" :
                            "unlocked: the game's end is here",
                   s_record_ends.size(), s_feed_reason);
  }
}

// What a clip of a spectated game says about it: stage and characters from the game's header, and
// the names where the port of each is certain: the server says it ("ports"). Without that (an older
// server, or a With Friends host on an older version) a queue's rooms seat the players on ports
// 1, 2, ... in the order listed; in a With Friends room the host can be on any port, so those stay
// without names rather than risk the wrong one.
ReplayInfo::Info SpectatedInfo(const std::vector<u8>& body, const std::string& mode,
                               const std::vector<std::string>& names, const std::vector<int>& ports)
{
  ReplayInfo::Info info = ReplayInfo::FromBody(body);
  std::size_t humans = 0;
  bool in_order = true;
  for (std::size_t port = 0; port < info.players.size(); ++port)
  {
    if (!info.players[port].present || info.players[port].cpu)
      continue;
    in_order = in_order && port == humans;
    ++humans;
  }
  const bool told = info.readable && !names.empty() && ports.size() == names.size();
  const bool counted = !told && info.readable && (mode == "casual" || mode == "ranked") &&
                       in_order && humans > 0 && humans == names.size();
  for (std::size_t i = 0; told && i < names.size(); ++i)
  {
    ReplayInfo::Player& player = info.players[static_cast<std::size_t>(ports[i])];
    if (player.present && !player.cpu)
      player.name = names[i];
  }
  for (std::size_t port = 0; counted && port < humans; ++port)
    info.players[port].name = names[port];
  NOTICE_LOG_FMT(ROLLBACK, "Replay clip: info of the spectated game: readable {}, stage {}, {} "
                           "player(s), characters [{} {} {} {}], mode {}, {} name(s) known, names {}",
                 info.readable ? "yes" : "NO", info.stage, humans, info.players[0].character,
                 info.players[1].character, info.players[2].character, info.players[3].character,
                 mode.empty() ? "unknown" : mode, names.size(),
                 told    ? fmt::format("on the ports the server says [{}]", fmt::join(ports, " ")) :
                 counted ? std::string("in the queue's order") :
                           std::string("left out (their ports are not certain)"));
  return info;
}

void WatchUseNames(const WatchGame& game)
{
  s_video_info.match = SpectatedInfo(s_body, game.mode, game.names, game.ports);
  for (std::size_t port = 0; port < s_port_names.size(); ++port)
    s_port_names[port] = s_video_info.match.players[port].name;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: names [{}] [{}] [{}] [{}]", s_port_names[0],
                 s_port_names[1], s_port_names[2], s_port_names[3]);
}

void ClipNote(std::string text)
{
  NOTICE_LOG_FMT(ROLLBACK, "Replay clip: {}", text);
  std::lock_guard lock(s_bar_mutex);
  s_clip_note = std::move(text);
  s_clip_note_ms = BarClockMs();
  s_pointer.woke_ms = s_clip_note_ms;
}

void ClipRestoreScale()
{
  if (s_clip_scale_before == CLIP_SCALE_UNCHANGED)
    return;
  Config::SetCurrent(Config::GFX_EFB_SCALE, s_clip_scale_before);
  NOTICE_LOG_FMT(ROLLBACK, "Replay clip: internal resolution back to {}", s_clip_scale_before);
  s_clip_scale_before = CLIP_SCALE_UNCHANGED;
}

void ClipRaiseScale(int height)
{
  const int wanted = (height + CLIP_NATIVE_HEIGHT - 1) / CLIP_NATIVE_HEIGHT;
  const int setting = Config::Get(Config::GFX_EFB_SCALE);
  const int running =
      g_framebuffer_manager ? static_cast<int>(g_framebuffer_manager->GetEFBScale()) : setting;
  if (running >= wanted)
    return;
  s_clip_scale_before = setting;
  Config::SetCurrent(Config::GFX_EFB_SCALE, wanted);
  NOTICE_LOG_FMT(ROLLBACK, "Replay clip: internal resolution {}x for {}p (was {}x)", wanted,
                 height, running);
}

std::string RenderWording(std::string note)
{
  constexpr std::array<std::pair<std::string_view, std::string_view>, 3> words{
      {{"Clip failed", "Render failed"},
       {"Clipping canceled", "Rendering canceled"},
       {"Saved clip", "Saved render"}}};
  for (const auto& [clip_words, render_words] : words)
  {
    if (note.starts_with(clip_words))
      note.replace(0, clip_words.size(), render_words);
  }
  return note;
}

void ClipEnd(std::string note)
{
  if (s_clip_render.exchange(false))
    note = RenderWording(std::move(note));
  ForgetClipPart();
  ClipRestoreScale();
  s_clip_stage = ClipStage::Idle;
  s_clip_busy = false;
  s_clip_naming = false;
  s_clip_cancel = false;
  ClipNote(std::move(note));
}

void ClipAbort()
{
  if (s_clip_stage == ClipStage::Idle)
    return;
  ReplayClip::Drop();
  SaveName::Forget();
  ForgetClipPart();
  ClipRestoreScale();
  s_clip_render = false;
  s_clip_stage = ClipStage::Idle;
  s_clip_busy = false;
  s_clip_naming = false;
  s_clip_cancel = false;
  s_clip_request = 0;
}

bool ClipQuiet()
{
  return s_clip_stage == ClipStage::Rewind || s_clip_stage == ClipStage::Record;
}

std::string ClipTime(int frames)
{
  const int seconds = std::max(frames, 0) / 60;
  return fmt::format("{}{:02}", seconds / 60, seconds % 60);
}

void ClipFileIn(const char* folder, const std::string& base)
{
  const std::filesystem::path dir = StringToPath(File::GetExeDirectory()) / "Replays" / folder;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  std::string file = base + ".mp4";
  for (int n = 2; std::filesystem::exists(dir / StringToPath(file), ec) && n < 1000; ++n)
    file = fmt::format("{}-{}.mp4", base, n);
  s_clip_file = file;
  s_clip_folder = PathToString(dir);
  s_clip_path = PathToString(dir / StringToPath(file));
}

void ClipName(int from, int to)
{
  const std::string stem = s_clip_stem.empty() ? "replay" : s_clip_stem;
  ClipFileIn("Clips", fmt::format("{}_clip{}-{}", stem, ClipTime(from), ClipTime(to)));
}

void RenderName()
{
  ClipFileIn("Renders", fmt::format("{}_render", s_clip_stem.empty() ? "replay" : s_clip_stem));
}

int ClipKbps(int frames, double budget)
{
  const double seconds = std::max(frames, 1) / 60.0;
  const double total = budget * 8.0 / seconds / 1000.0;
  return std::max(static_cast<int>((total - CLIP_SOUND_KBPS) * CLIP_SMALL_SHARE), CLIP_MIN_KBPS);
}

bool ClipRewind(Core::System& system, int now)
{
  StopRun();
  if (!Seek(system, s_clip_from, now))
    return false;
  s_clip_stage = ClipStage::Rewind;
  return true;
}

void ClipLeaveNaming()
{
  SaveName::Forget();
  s_clip_stage = ClipStage::Idle;
  s_clip_busy = false;
  s_clip_naming = false;
  s_clip_cancel = false;
  s_clip_render = false;
  s_paused = s_clip_was_paused;
}

bool ClipAsk(int now, bool render)
{
  if (s_clip_stage != ClipStage::Idle)
    return false;
  if (!ReplayClip::Available())
  {
    ClipNote("Clips aren't part of this build");
    return false;
  }
  if (render && s_live && !s_live_final)
  {
    ClipNote(RENDER_LOCKED_NOTE);
    return false;
  }
  const int last = s_end >= 0 ? s_end : s_start + s_total;
  const int from = render ? s_start + 1 : std::max(s_start + 1, now - s_clip_length * 60);
  const int to = render ? last : now;
  if (to - from < CLIP_MIN_FRAMES)
  {
    ClipNote(render ? "This replay is too short to render" : "Too close to the start for a clip");
    return false;
  }
  s_clip_from = from;
  s_clip_to = to;
  s_clip_return = now;
  if (render)
    RenderName();
  else
    ClipName(from - s_start, to - s_start);
  if (!SaveName::Ask("Render As", s_clip_folder, s_clip_file))
  {
    ClipNote("The save window couldn't be opened");
    return false;
  }
  s_steps = 0;
  s_backs = 0;
  s_seek = -1;
  s_jump = 0;
  s_fast = false;
  s_clip_cancel = false;
  s_clip_percent = 0;
  s_clip_busy = true;
  s_clip_naming = true;
  s_clip_render = render;
  s_clip_was_paused = s_paused;
  s_paused = true;
  s_clip_stage = ClipStage::Name;
  return true;
}

bool ClipNameStep()
{
  if (s_clip_stage != ClipStage::Name)
    return false;
  if (s_clip_cancel.exchange(false))
  {
    ClipLeaveNaming();
    return false;
  }
  std::string chosen;
  const SaveName::Answer answer = SaveName::Poll(&chosen);
  if (answer == SaveName::Answer::Waiting)
    return false;
  if (answer == SaveName::Answer::Cancelled)
  {
    ClipLeaveNaming();
    return false;
  }
  s_clip_path = chosen;
  s_clip_file = PathToString(StringToPath(chosen).filename());
  s_clip_naming = false;
  s_clip_stage = ClipStage::Named;
  return true;
}

bool ClipStart(Core::System& system, int now)
{
  if (s_clip_stage != ClipStage::Named)
    return false;
  s_clip_try = 0;
  s_clip_kbps = 0;
  const bool render = s_clip_render;
  s_clip_height = render ? s_render_resolution.load() : s_clip_resolution.load();
  s_clip_stepped = false;
  if (render)
  {
    std::error_code ec;
    const auto space = std::filesystem::space(StringToPath(s_clip_path).parent_path(), ec);
    if (!ec && space.available < RENDER_FREE_BYTES)
    {
      ClipEnd("Clip failed: less than 1 GB is free on that disk");
      return false;
    }
  }
  ClipRaiseScale(s_clip_height);
  NOTICE_LOG_FMT(ROLLBACK, "Replay {}: {} s ending at frame {}, {}p, {}, to {}",
                 render ? "render" : "clip", (s_clip_to - s_clip_from) / 60, s_clip_to - s_start,
                 s_clip_height, s_clip_small && !render ? "kept under 10 MB" : "any size",
                 s_clip_file);
  if (ClipRewind(system, now))
    return true;
  ClipEnd("Clip failed: the replay couldn't be rewound");
  return false;
}

void ClipRecord(Core::System& system, int now)
{
  ReplayClip::Job job;
  job.path = s_clip_path;
  job.frames = s_clip_to - now;
  job.rate_num = static_cast<int>(system.GetVideoInterface().GetTargetRefreshRateNumerator());
  job.rate_den = static_cast<int>(system.GetVideoInterface().GetTargetRefreshRateDenominator());
  job.ticks_per_second = system.GetSystemTimers().GetTicksPerSecond();
  job.video_kbps = s_clip_kbps;
  job.height = s_clip_height;
  job.sound_kbps = CLIP_SOUND_KBPS;
  if (s_video_info.match.readable)
  {
    s_video_info.render = s_clip_render;
    // The header's count is only right once the game is over (0: not known).
    if (s_feed)
      s_video_info.match.frames = s_live_final ? s_total : 0;
    s_video_info.from_frame = std::max(s_clip_from - s_start, 0);
    s_video_info.to_frame = std::max(s_clip_to - s_start, s_video_info.from_frame);
    job.info = ReplayVideoInfo::Build(s_video_info);
  }
  if (job.frames < 1 || !ReplayClip::Begin(job))
  {
    s_paused = true;
    s_seek = s_clip_return;
    ClipEnd("Clip failed: the recorder couldn't start");
    return;
  }
  NoteClipPart(s_clip_path);
  s_clip_frames = job.frames;
  s_clip_stage = ClipStage::Record;
  s_paused = false;
}

void ClipRecordStep(int now)
{
  const int span = std::max(s_clip_frames, 1);
  s_clip_percent = std::clamp((span - (s_clip_to - now)) * 100 / span, 0, 99);
  if (s_clip_cancel.exchange(false))
  {
    ReplayClip::Drop();
    s_paused = true;
    s_seek = s_clip_return;
    ClipEnd("Clipping canceled");
    return;
  }
  if (ReplayClip::Failing())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay clip: the writer failed, stopping early");
    ReplayClip::Finish();
    s_clip_percent = 100;
    s_clip_stage = ClipStage::Save;
    s_paused = true;
    s_seek = s_clip_return;
    return;
  }
  if (now < s_clip_to && !s_ended)
    return;
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();
  auto changed = started;
  auto flushed = started - std::chrono::milliseconds(CLIP_FLUSH_EVERY_MS);
  int seen = ReplayClip::FramesTaken();
  while (seen < s_clip_frames)
  {
    const auto at = Clock::now();
    if (at - flushed >= std::chrono::milliseconds(CLIP_FLUSH_EVERY_MS))
    {
      ReplayClip::FlushFrames();
      flushed = at;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const int taken = ReplayClip::FramesTaken();
    if (taken != seen)
    {
      seen = taken;
      changed = Clock::now();
    }
    if (Clock::now() - changed > std::chrono::milliseconds(CLIP_QUIET_MS) ||
        Clock::now() - started > std::chrono::milliseconds(CLIP_LAST_WAIT_MS))
    {
      break;
    }
  }
  const int played = s_clip_frames - std::max(s_clip_to - now, 0);
  NOTICE_LOG_FMT(ROLLBACK, "Replay clip: captured {} of {} frames, {} played, saving", seen,
                 s_clip_frames, played);
  ReplayClip::Finish(played < s_clip_frames ? std::max(played, 1) : 0);
  s_clip_percent = 100;
  s_clip_stage = ClipStage::Save;
  s_paused = true;
  if (s_clip_render)
    s_seek = s_clip_return;
}

bool ClipSaveStep()
{
  if (s_clip_stage != ClipStage::Save)
    return false;
  const ReplayClip::State state = ReplayClip::Poll();
  if (state == ReplayClip::State::Working)
    return false;
  if (state != ReplayClip::State::Done)
  {
    const std::string error = ReplayClip::Error();
    ReplayClip::Reset();
    ClipEnd("Clip failed: " + (error.empty() ? std::string("unknown error") : error));
    return false;
  }
  const u64 bytes = ReplayClip::Bytes();
  const int height = ReplayClip::PictureHeight();
  ReplayClip::Reset();
  const bool small = s_clip_small && !s_clip_render;
  if (small && bytes > CLIP_SMALL_LIMIT && s_clip_try + 1 < CLIP_TRIES)
  {
    std::error_code ec;
    std::filesystem::remove(StringToPath(s_clip_path), ec);
    ++s_clip_try;
    const double share = CLIP_SMALL_BUDGET / static_cast<double>(bytes) * CLIP_RETRY_SHARE;
    if (s_clip_kbps == 0)
    {
      s_clip_kbps = ClipKbps(s_clip_to - s_clip_from, CLIP_SMALL_BUDGET);
      if (share < CLIP_SMALLER_BELOW && height > 0)
      {
        for (const int smaller : CLIP_HEIGHTS)
        {
          if (smaller >= height)
            continue;
          s_clip_height = smaller;
          s_clip_stepped = true;
          const double scale = static_cast<double>(smaller) / height;
          if (share / std::pow(scale, CLIP_SIZE_POWER) >= CLIP_SMALLER_BELOW)
            break;
        }
      }
    }
    else
    {
      s_clip_kbps = std::max(static_cast<int>(s_clip_kbps * share), CLIP_MIN_KBPS);
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay clip: {} bytes is over the limit, again at {} kbps, {}",
                   bytes, s_clip_kbps,
                   s_clip_stepped ? fmt::format("{}p", s_clip_height) :
                                    std::string("same size"));
    s_clip_percent = 0;
    s_clip_stage = ClipStage::Again;
    return true;
  }
  if (small && bytes > CLIP_SMALL_LIMIT)
  {
    ClipEnd(fmt::format("Couldn't get this clip under 10mb. Saved clip: {} ({:.1f} MB{})",
                        s_clip_file, static_cast<double>(bytes) / 1'000'000.0,
                        s_clip_stepped ? fmt::format(", {}p", s_clip_height) :
                                                std::string()));
    return false;
  }
  ClipEnd(fmt::format("Saved clip: {} ({:.1f} MB{})", s_clip_file,
                      static_cast<double>(bytes) / 1'000'000.0,
                      s_clip_stepped ? fmt::format(", {}p", s_clip_height) :
                                              std::string()));
  return false;
}

// Following: the wait after a game's end is over and the game may be left. Never while a clip
// or a render of this game is being named, recorded or saved (leaving would drop it: Hold()
// aborts a clip when no game is being played); when the clip is done the game stays a little
// longer so that its "Saved clip" note is seen.
bool AfterGameDue()
{
  if (!(s_follow && s_after_set && s_ended))
    return false;
  const auto now = std::chrono::steady_clock::now();
  if (s_clip_stage != ClipStage::Idle || s_clip_request != 0)
  {
    if (now >= s_after_until && !std::exchange(s_after_clip, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the wait after the game's end is over "
                               "but a clip of this game is in work (stage {}, naming {}): the "
                               "game is kept until the clip is done",
                     static_cast<int>(s_clip_stage), s_clip_naming.load() ? "yes" : "no");
    }
    return false;
  }
  if (std::exchange(s_after_clip, false))
  {
    s_after_until = std::max(s_after_until, now + WATCH_AFTER_GAME_NEXT_READY);
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the clip of the ended game is done; the "
                             "game is left in {} s",
                   WATCH_AFTER_GAME_NEXT_READY.count());
  }
  return now >= s_after_until;
}

// Also waits while a live source has no record for the coming pass (the bar keeps working: a
// seek or a step back ends the wait; a step forward does not).
void WaitWhilePaused(const Core::CPUThreadGuard& guard)
{
  Core::System& system = guard.GetSystem();
  auto& cpu = system.GetCPU();
  bool was_starved = false;
  std::chrono::steady_clock::time_point starved_from;
  std::chrono::steady_clock::time_point next_said;
  for (;;)
  {
    const bool starved = LiveStarving(guard, was_starved ? LiveRebuffer() : LIVE_MARGIN);
    WatchNote();
    SyncRenderLock();
    if (starved && !was_starved)
    {
      was_starved = true;
      starved_from = std::chrono::steady_clock::now();
      ++s_live_bar_waits;
      if (s_feed_socket)
      {
        s_pace.from_wait = true;
        ++s_pace.waits;
        PaceStop(system, "a wait for data");
        next_said = starved_from + std::chrono::seconds(2);
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: wait begins, ahead {}, at record {}",
                       WatchAhead(guard), RecordsPlayed(guard).value_or(0));
      }
      SyncQuiet(system, true);
    }
    if (starved && s_feed_socket && std::chrono::steady_clock::now() >= next_said)
    {
      next_said += std::chrono::seconds(4);
      Core::DisplayMessage("Waiting for the players...", 4000);
    }
    if (!(s_paused || s_ended || starved))
      break;
    if (!starved && s_steps != 0)
      break;
    if (!(s_backs == 0 && s_seek < 0 && s_jump == 0 && s_clip_request == 0 && !ClipSaveStep() &&
          !ClipNameStep() && cpu.GetState() == CPU::State::Running))
    {
      break;
    }
    // Following: the wait after a game's end is over; Hold() goes back to the menu image.
    if (AfterGameDue())
      break;
    RepresentForReplay();
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
  if (was_starved)
  {
    s_live_bar_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                               starved_from)
                         .count();
    if (s_feed_socket)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: wait over at {} after {:.0f} ms{}",
                     WatchAhead(guard),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                               starved_from)
                         .count(),
                     s_live_final ? " (the game's end is here)" : "");
    }
  }
}

BarItem ItemAt(const BarLayout& layout, float x, float y, bool menu, bool overlay_menu,
               bool render_menu)
{
  if (render_menu)
  {
    for (const BarItem item : RENDER_MENU_ITEMS)
    {
      if (layout.items[static_cast<std::size_t>(item)].Has(x, y))
        return item;
    }
    if (layout.render_menu.Has(x, y))
      return BarItem::None;
  }
  if (menu)
  {
    for (const BarItem item : CLIP_MENU_ITEMS)
    {
      if (layout.items[static_cast<std::size_t>(item)].Has(x, y))
        return item;
    }
    if (layout.menu.Has(x, y))
      return BarItem::None;
  }
  if (overlay_menu)
  {
    for (const BarItem item : OVERLAY_MENU_ITEMS)
    {
      if (layout.items[static_cast<std::size_t>(item)].Has(x, y))
        return item;
    }
    if (layout.overlay_menu.Has(x, y))
      return BarItem::None;
  }
  for (std::size_t i = 1; i < layout.items.size(); ++i)
  {
    const BarItem item = static_cast<BarItem>(i);
    if (std::find(CLIP_MENU_ITEMS.begin(), CLIP_MENU_ITEMS.end(), item) != CLIP_MENU_ITEMS.end())
      continue;
    if (std::find(OVERLAY_MENU_ITEMS.begin(), OVERLAY_MENU_ITEMS.end(), item) !=
        OVERLAY_MENU_ITEMS.end())
    {
      continue;
    }
    if (std::ranges::find(RENDER_MENU_ITEMS, item) != RENDER_MENU_ITEMS.end())
      continue;
    if ((item == BarItem::Clip || item == BarItem::Render) && !ReplayClip::Available())
      continue;
    if (layout.items[i].Has(x, y))
      return item;
  }
  return BarItem::None;
}

float TrackFraction(const BarLayout& layout, float x)
{
  const float length = layout.track.x1 - layout.track.x0;
  return length > 0 ? std::clamp((x - layout.track.x0) / length, 0.0f, 1.0f) : 0.0f;
}

void FinishDrag()
{
  s_pointer.dragging = false;
  s_pointer.pressed = BarItem::None;
  const int start = s_ui_start;
  if (start >= 0)
    s_seek = start + 1 + static_cast<int>(std::lround(s_pointer.drag * s_ui_total));
}
}

bool Press(Control control)
{
  if (control == Control::FastOff)
    return s_fast.exchange(false);
  if (!s_controls)
    return false;
  WakeBar();
  if (s_clip_busy)
    return true;
  switch (control)
  {
  case Control::PlayPause:
    s_steps = 0;
    if (s_ended)
    {
      s_seek = s_ui_start + 1;
      s_paused = false;
    }
    else
    {
      s_paused = !s_paused;
    }
    break;
  case Control::Forward:
    if (s_ended)
      break;
    if (s_paused)
      ++s_steps;
    s_paused = true;
    break;
  case Control::Back:
    s_paused = true;
    ++s_backs;
    break;
  case Control::Back10:
    s_jump -= JUMP_FRAMES;
    break;
  case Control::Ahead10:
    if (!s_ended)
      s_jump += JUMP_FRAMES;
    break;
  case Control::FastOn:
    s_fast = true;
    break;
  default:
    break;
  }
  return true;
}

int Clock()
{
  return s_clock;
}

int SkipDrawTest()
{
  static const int s_mode = [] {
    const char* v = std::getenv("ORCA_TEST_REPLAY_SKIP_DRAW");
    return v ? static_cast<int>(std::strtol(v, nullptr, 0)) : -1;
  }();
  return s_mode;
}

bool DrawSkipped()
{
  return s_skip_draws || s_catch_skip || (SkipDrawTest() == 1 && s_controls);
}

bool Requested()
{
  static const bool requested = [] {
    const char* v = std::getenv("ORCA_REPLAY_PLAY");
    return v && *v;
  }();
  return requested;
}

void PrepareStop()
{
  if (!Requested())
    return;
  if (s_clip_busy)
    s_clip_cancel = true;
  s_stop_coming = true;
  s_skip_draws = false;
  s_catch_skip = false;
  // The feed socket's thread is told now and joined after the wait below (it leaves the room's
  // watch socket; s_mutex is not held here, and the thread never takes it).
  s_socket.stop = true;
  const int from = s_boundaries;
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(STOP_WAIT_MS);
  while (s_boundaries - from < STOP_DRAWN_BOUNDARIES && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  if (s_feed_socket)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: feed socket: stopping with the emulation{}",
                   SocketStatsText());
  }
  StopFeedSocket(std::chrono::seconds(3));
}

void TraceAfterEnd(AfterEnd kind)
{
  if (SkipDrawTest() < 0 || s_phase != Phase::Done)
    return;
  constexpr int FIRST_LOGGED = 3;
  constexpr int THEN_EVERY = 600;
  constexpr std::array<const char*, static_cast<std::size_t>(AfterEnd::Count)> names{
      "boundary", "logic step", "draw call"};
  static std::array<int, static_cast<std::size_t>(AfterEnd::Count)> s_counts{};
  const std::size_t index = static_cast<std::size_t>(kind);
  const int count = ++s_counts[index];
  if (count <= FIRST_LOGGED || count % THEN_EVERY == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay skip-draw test: after the end: {} {}", names[index],
                   count);
  }
}

void LogicStep(const Core::CPUThreadGuard& guard)
{
  // One-copy rollback benchmark (TEST ONLY; one read of a bool, false unless
  // ORCA_TEST_BENCH_ROLLBACK began a run): a re-run pass's step is not counted or traced.
  if (Rollback::Bench::Rerunning())
    return;
  TraceAfterEnd(AfterEnd::LogicStep);
  // Trace: L = one game-logic step (gameProc) starts; with the P line of each loop top this
  // shows how many steps a pass ran and which record the recorder stood at.
  if (s_pending && s_phase == Phase::Playing && ReplayCapture::Tracing())
  {
    const GuardMemory tm(guard);
    const u32 pad = tm.Valid(PAD_SYSTEM) ? tm.Read32(PAD_SYSTEM) : 0;
    const u32 rec = Pointer(tm, pad) ? tm.Read32(pad + PAD_RECORDER) : 0;
    if (Pointer(tm, rec) && tm.Read32(rec + REC_STATE) == STATE_PLAYING)
    {
      ReplayCapture::Trace(fmt::format(
          "L cursor={:08x} gf={}", tm.Read32(rec + REC_CURSOR),
          Rollback::Region::ReadMatchEnd(guard.GetSystem().GetMemory()).game_frame));
    }
  }
  if (SkipDrawTest() < 0 || !s_pending || s_phase != Phase::Playing)
    return;
  if (s_test_steps < 0)
  {
    GuardMemory m(guard);
    if (RecorderState(m) != static_cast<int>(STATE_PLAYING))
      return;
    s_test_steps = 0;
    s_test_started = std::chrono::steady_clock::now();
  }
  if (s_test_steps % GAMEPLAY_LOG_STEPS == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay gameplay: step {} {}", s_test_steps,
                   Rollback::Harness::GameplayLine(guard.GetSystem()));
  }
  ++s_test_steps;
}

BarLayout LayoutBar(float width, float height)
{
  BarLayout layout;
  const float one_row = std::min(height / 720.0f, width / BAR_FULL_WIDTH);
  const float stacked = std::min(height / 720.0f, width / BAR_STACKED_WIDTH);
  layout.two_rows = one_row < BAR_READABLE;
  layout.short_labels = layout.two_rows && stacked < BAR_READABLE;
  const float k = std::clamp(layout.two_rows ? stacked : one_row, 0.45f, 3.0f);
  layout.scale = k;
  const float lift = layout.two_rows ? BAR_SECOND_ROW * k : 0.0f;
  layout.panel = {0, height - 92 * k - lift, width, height};
  const float track_y = height - 66 * k - lift;
  layout.track = {24 * k, track_y - 3 * k, width - 24 * k, track_y + 3 * k};
  const auto place = [&layout](BarItem item, BarRect rect) {
    layout.items[static_cast<std::size_t>(item)] = rect;
  };
  place(BarItem::Scrubber,
        {layout.track.x0 - 8 * k, track_y - 12 * k, layout.track.x1 + 8 * k, track_y + 12 * k});
  const float row = height - 30 * k - lift;
  constexpr std::array<std::pair<BarItem, float>, 5> middle{{{BarItem::Back10, 56.0f},
                                                             {BarItem::StepBack, 40.0f},
                                                             {BarItem::Play, 44.0f},
                                                             {BarItem::StepForward, 40.0f},
                                                             {BarItem::Ahead10, 56.0f}}};
  float left = width / 2 - 142 * k;
  for (const auto& button : middle)
  {
    place(button.first, {left, row - 18 * k, left + button.second * k, row + 18 * k});
    left += (button.second + 12) * k;
  }
  const float toggle_row = layout.two_rows ? height - 24 * k : row;
  const float right = width - 24 * k;
  place(BarItem::Overlays, {right - 104 * k, toggle_row - 17 * k, right, toggle_row + 17 * k});
  const float overlay_row = 32 * k;
  const float overlay_bottom = toggle_row - 23 * k;
  const float overlay_height =
      8 * k + overlay_row * static_cast<float>(OVERLAY_MENU_ITEMS.size());
  layout.overlay_menu = {right - 196 * k, overlay_bottom - overlay_height, right,
                         overlay_bottom};
  for (std::size_t i = 0; i < OVERLAY_MENU_ITEMS.size(); ++i)
  {
    const float top = layout.overlay_menu.y0 + 4 * k + overlay_row * static_cast<float>(i);
    place(OVERLAY_MENU_ITEMS[i],
          {layout.overlay_menu.x0, top, layout.overlay_menu.x1, top + overlay_row});
  }
  const float clip_row = layout.two_rows ? toggle_row : row;
  const float render_left = (layout.two_rows ? 24.0f : 174.0f) * k;
  const float clip_left = render_left + 52 * k;
  place(BarItem::Render,
        {render_left, clip_row - 17 * k, render_left + 44 * k, clip_row + 17 * k});
  place(BarItem::Clip, {clip_left, clip_row - 17 * k, clip_left + 44 * k, clip_row + 17 * k});
  const float menu_row = 32 * k;
  const float menu_bottom = clip_row - 23 * k;
  constexpr float MENU_WIDTH = 364.0f, MENU_LABEL = 104.0f, MENU_CELL = 62.0f;
  const float menu_left =
      std::max(8 * k, std::min(clip_left, width - 8 * k - MENU_WIDTH * k));
  layout.menu = {menu_left, menu_bottom - 8 * k - 4 * menu_row, menu_left + MENU_WIDTH * k,
                 menu_bottom};
  const float menu_top = layout.menu.y0 + 4 * k;
  const auto cell = [&](BarItem item, int line, int column) {
    const float x = layout.menu.x0 + (MENU_LABEL + MENU_CELL * static_cast<float>(column)) * k;
    const float y = menu_top + menu_row * static_cast<float>(line);
    place(item, {x, y, x + MENU_CELL * k, y + menu_row});
  };
  cell(BarItem::Clip10, 0, 0);
  cell(BarItem::Clip20, 0, 1);
  cell(BarItem::Clip30, 0, 2);
  cell(BarItem::ClipQ360, 1, 0);
  cell(BarItem::ClipQ480, 1, 1);
  cell(BarItem::ClipQ720, 1, 2);
  cell(BarItem::ClipQ1080, 1, 3);
  place(BarItem::ClipSmall,
        {layout.menu.x0, menu_top + 2 * menu_row, layout.menu.x1, menu_top + 3 * menu_row});
  place(BarItem::ClipRenderAs, {layout.menu.x0 + 10 * k, menu_top + 3 * menu_row + 3 * k,
                                layout.menu.x1 - 10 * k, menu_top + 4 * menu_row - 3 * k});
  const float render_menu_left =
      std::max(8 * k, std::min(render_left, width - 8 * k - MENU_WIDTH * k));
  layout.render_menu = {render_menu_left, menu_bottom - 8 * k - 2 * menu_row,
                        render_menu_left + MENU_WIDTH * k, menu_bottom};
  const float render_top = layout.render_menu.y0 + 4 * k;
  constexpr std::array<BarItem, 4> render_cells{BarItem::RenderQ360, BarItem::RenderQ480,
                                                BarItem::RenderQ720, BarItem::RenderQ1080};
  for (std::size_t i = 0; i < render_cells.size(); ++i)
  {
    const float x =
        layout.render_menu.x0 + (MENU_LABEL + MENU_CELL * static_cast<float>(i)) * k;
    place(render_cells[i], {x, render_top, x + MENU_CELL * k, render_top + menu_row});
  }
  place(BarItem::RenderAs,
        {layout.render_menu.x0 + 10 * k, render_top + menu_row + 3 * k,
         layout.render_menu.x1 - 10 * k, render_top + 2 * menu_row - 3 * k});
  return layout;
}

BarView Bar()
{
  BarView view;
  if (!s_controls || SkipDrawTest() >= 0)
    return view;
  SaveOverlaySettingIfChanged();
  PointerState pointer;
  std::string note;
  double note_ms = 0;
  {
    std::lock_guard lock(s_bar_mutex);
    pointer = s_pointer;
    note = s_clip_note;
    note_ms = s_clip_note_ms;
  }
  view.ended = s_ended;
  view.seeking = s_ui_seeking;
  view.seek_percent = s_ui_seek_percent;
  view.clip_shown = ReplayClip::Available();
  view.clip_menu = pointer.clip_menu;
  view.overlay_menu = pointer.overlay_menu;
  view.render_menu = pointer.render_menu;
  view.clip_render = s_clip_render;
  view.render_locked = s_render_locked;
  view.render_resolution = s_render_resolution;
  view.clip_small = s_clip_small;
  view.clip_naming = s_clip_naming;
  view.clip_length = s_clip_length;
  view.clip_resolution = s_clip_resolution;
  view.clip_busy = s_clip_busy;
  view.clip_percent = s_clip_percent;
  if (BarClockMs() - note_ms < CLIP_NOTE_MS)
    view.clip_note = std::move(note);
  if (s_catching && view.clip_note.empty())
    view.clip_note = "Catching up to live";
  const bool kept = pointer.dragging || pointer.over_panel || view.ended || view.seeking ||
                    view.clip_menu || view.overlay_menu || view.render_menu || view.clip_busy ||
                    !view.clip_note.empty();
  const double idle = BarClockMs() - pointer.woke_ms;
  view.alpha = kept || idle < BAR_SHOWN_MS ?
                   1.0f :
                   static_cast<float>(std::clamp(1.0 - (idle - BAR_SHOWN_MS) / BAR_FADE_MS, 0.0,
                                                 1.0));
  view.on = view.alpha > 0;
  view.position = s_ui_position;
  view.total = s_ui_total;
  view.paused = s_paused;
  view.hover = pointer.hover;
  view.pressed = pointer.pressed;
  view.dragging = pointer.dragging;
  view.drag = pointer.drag;
  view.pointer_x = pointer.x;
  view.pointer_y = pointer.y;
  view.hover_ms = BarClockMs() - pointer.hover_since_ms;
  return view;
}

void PointerAt(float x, float y, float width, float height, bool over, bool down)
{
  if (!s_controls || width <= 0 || height <= 0)
    return;
  const BarLayout layout = LayoutBar(width, height);
  std::lock_guard lock(s_bar_mutex);
  const bool inside = over && x >= 0 && y >= 0 && x < width && y < height;
  const float fx = x / width, fy = y / height;
  const bool moved =
      inside && (std::abs(fx - s_pointer.x) > BAR_MOVE || std::abs(fy - s_pointer.y) > BAR_MOVE);
  if (moved)
    s_pointer.woke_ms = BarClockMs();
  if (inside || s_pointer.dragging)
  {
    s_pointer.x = fx;
    s_pointer.y = fy;
  }
  else
  {
    s_pointer.x = -1;
    s_pointer.y = -1;
  }
  s_pointer.over_panel =
      inside && (layout.panel.Has(x, y) || (s_pointer.clip_menu && layout.menu.Has(x, y)) ||
                 (s_pointer.overlay_menu && layout.overlay_menu.Has(x, y)) ||
                 (s_pointer.render_menu && layout.render_menu.Has(x, y)));
  const BarItem hover = inside ? ItemAt(layout, x, y, s_pointer.clip_menu, s_pointer.overlay_menu,
                                        s_pointer.render_menu) :
                                 BarItem::None;
  if (hover != s_pointer.hover || moved)
    s_pointer.hover_since_ms = BarClockMs();
  s_pointer.hover = hover;
  if (!s_pointer.dragging)
    return;
  s_pointer.drag = TrackFraction(layout, x);
  s_pointer.woke_ms = BarClockMs();
  if (!down)
    FinishDrag();
}

BarItem PointerDown(float x, float y, float width, float height)
{
  if (!s_controls || SkipDrawTest() >= 0 || width <= 0 || height <= 0)
    return BarItem::None;
  const BarLayout layout = LayoutBar(width, height);
  const bool busy = s_clip_busy;
  BarItem item = BarItem::None;
  bool save_setting = false;
  {
    std::lock_guard lock(s_bar_mutex);
    const bool menu = s_pointer.clip_menu;
    const bool overlays = s_pointer.overlay_menu;
    const bool renders = s_pointer.render_menu;
    item = ItemAt(layout, x, y, menu, overlays, renders);
    s_pointer.woke_ms = BarClockMs();
    s_pointer.hover_since_ms = HOVER_SPENT_MS;
    s_pointer.clip_menu = false;
    s_pointer.overlay_menu = false;
    s_pointer.render_menu = false;
    if (busy)
    {
      if (item == (s_clip_render ? BarItem::Render : BarItem::Clip))
        s_clip_cancel = true;
      return item == BarItem::None ? BarItem::None : BarItem::Clip;
    }
    s_pointer.pressed = item;
    switch (item)
    {
    case BarItem::Scrubber:
      s_pointer.dragging = true;
      s_pointer.drag = TrackFraction(layout, x);
      break;
    case BarItem::Clip:
      s_pointer.clip_menu = !menu;
      break;
    case BarItem::Overlays:
      s_pointer.overlay_menu = !overlays;
      break;
    case BarItem::Hitboxes:
    case BarItem::Hurtboxes:
    case BarItem::Ecb:
    case BarItem::Names:
    case BarItem::Angles:
      s_pointer.overlay_menu = true;
      break;
    case BarItem::ClipSmall:
      s_clip_small = !s_clip_small;
      s_pointer.clip_menu = true;
      save_setting = true;
      break;
    case BarItem::Clip10:
    case BarItem::Clip20:
    case BarItem::Clip30:
      s_clip_length = item == BarItem::Clip10 ? 10 : item == BarItem::Clip20 ? 20 : 30;
      s_pointer.clip_menu = true;
      save_setting = true;
      break;
    case BarItem::ClipQ360:
    case BarItem::ClipQ480:
    case BarItem::ClipQ720:
    case BarItem::ClipQ1080:
      s_clip_resolution = item == BarItem::ClipQ360 ? 360 :
                       item == BarItem::ClipQ480 ? 480 :
                       item == BarItem::ClipQ720 ? 720 :
                                                   1080;
      s_pointer.clip_menu = true;
      save_setting = true;
      break;
    case BarItem::ClipRenderAs:
      s_clip_request = CLIP_REQUEST_CLIP;
      break;
    case BarItem::Render:
      if (s_render_locked)
      {
        s_clip_note = RENDER_LOCKED_NOTE;
        s_clip_note_ms = BarClockMs();
        NOTICE_LOG_FMT(ROLLBACK, "Replay clip: full replay render refused: the game is not over");
        break;
      }
      s_pointer.render_menu = !renders;
      break;
    case BarItem::RenderQ360:
    case BarItem::RenderQ480:
    case BarItem::RenderQ720:
    case BarItem::RenderQ1080:
      s_render_resolution = item == BarItem::RenderQ360 ? 360 :
                            item == BarItem::RenderQ480 ? 480 :
                            item == BarItem::RenderQ720 ? 720 :
                                                          1080;
      s_pointer.render_menu = true;
      save_setting = true;
      break;
    case BarItem::RenderAs:
      s_clip_request = CLIP_REQUEST_RENDER;
      break;
    default:
      break;
    }
  }
  if (save_setting)
    SaveClipSetting();
  if (item == BarItem::Names)
    Online::ToggleHudNames();
  switch (item)
  {
  case BarItem::Back10:
    Press(Control::Back10);
    break;
  case BarItem::StepBack:
    Press(Control::Back);
    break;
  case BarItem::Play:
    Press(Control::PlayPause);
    break;
  case BarItem::StepForward:
    Press(Control::Forward);
    break;
  case BarItem::Ahead10:
    Press(Control::Ahead10);
    break;
  default:
    break;
  }
  return item;
}

void PointerUp(float x, float width, float height)
{
  if (width <= 0 || height <= 0)
    return;
  const BarLayout layout = LayoutBar(width, height);
  std::lock_guard lock(s_bar_mutex);
  if (s_pointer.dragging)
  {
    s_pointer.drag = TrackFraction(layout, x);
    FinishDrag();
  }
  s_pointer.pressed = BarItem::None;
}

namespace
{
// The cover while no game is being played. `spinner` false for a note that waits for nothing.
void IdleCover(const std::string& note, bool spinner = true)
{
  const std::string text = (spinner ? std::string(LoadCover::SPINNER) : std::string()) + note;
  if (!LoadCover::Active())
    LoadCover::Begin(COVER_LINES[std::random_device{}() % COVER_LINES.size()], 0, text);
  else
    LoadCover::SetNote(text);
}

// Following: the game that was being played is left and the process waits for the next one
// (IdleHold). Called from Hold(), never with s_mutex held.
void ToIdle(Core::System& system, int now, std::string_view why)
{
  {
    std::lock_guard lock(s_mutex);
    if (s_watching)
    {
      const std::string failed = std::exchange(s_watch_fail_why, {});
      WatchPopPlayed(failed.empty() ? "played" : "failed", failed.empty() ? why : failed);
    }
    // Nothing of the game that ended is looked at until the next one is loaded.
    s_live = false;
    s_live_final = true;
    s_phase = Phase::Idle;
  }
  s_to_idle = false;
  s_after_set = false;
  s_after_clip = false;
  s_ended = false;
  s_end_held = false;
  s_paused = false;
  s_controls = false;
  PaceStop(system, "the game is left");
  Rush(false);
  // The sound's own mute is given back before the cover takes it (LoadCover remembers the
  // setting it finds).
  SyncQuiet(system, false);
  IdleCover("Waiting for the next game...");
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: back to waiting at frame {}: {}", now, why);
}

// Following, the fallback restart (owner's decision 1): the in-place restart from the main menu
// image can't be done, so the console's Reset button is tapped. The game restarts itself and
// boots to its title and main menu again under the cover (the path of the process's first
// start: Phase::Menu presses Start on the title, FollowHold takes a new menu image when the
// menu has settled). The process, its window and the room's socket stay as they are; games
// arriving meanwhile queue up as they do during any game. Nothing of the players' game is
// touched: this is the watcher's own machine.
void RestartByReset(Core::System& system, int now, std::string_view trouble)
{
  ++s_restarts;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: FALLBACK RESTART {}: the main menu image {} "
                           "at frame {}: the console is reset and the game boots to its main "
                           "menu again under the cover (limit {} s); the window and the room "
                           "connection are kept{}",
                 s_restarts, trouble, now, RESTART_LIMIT.count(), SocketStatsText());
  {
    std::lock_guard lock(s_mutex);
    s_phase = Phase::Menu;
    s_settled = 0;
  }
  s_restart_wait = true;
  s_restart_title = false;
  s_restart_from = std::chrono::steady_clock::now();
  s_menu_image = {};
  s_menu_settled = false;
  s_menu_holds = 0;
  s_menu_frames = 0;
  s_press_until = -1;
  s_covered_frames = 0;
  s_fight_seen = false;
  s_start = -1;
  s_lifted_at = -1;
  s_ended = false;
  s_end_held = false;
  s_after_set = false;
  s_to_idle = false;
  s_pending = true;
  StopRun();
  IdleCover("Restarting the game for the next match...");
  system.GetProcessorInterface().ResetButton_Tap(true);
}

// Following: the next game begins. The machine goes back to the main menu image unless it
// still stands there, then the game's data is loaded and the usual path runs (Waiting, Inject,
// Steering, ToFight, Playing). False: this game did not begin (it left the queue).
bool BeginGame(Core::System& system, int now)
{
  if (!s_machine_fresh)
  {
    const auto from = std::chrono::steady_clock::now();
    Rollback::MachineImage image = s_menu_image;
    const char* trouble = RestartSwitch()      ? "is not used (test switch "
                                                 "ORCA_REPLAY_WATCH_RESTART=reset)" :
                          image.state.empty() ? "was never taken" :
                                                nullptr;
    if (!trouble && !Ring().LoadMachineImage(system, std::move(image), now))
      trouble = "could not be loaded";
    if (trouble)
    {
      // The window and the room's socket are kept: the game comes back to its main menu by a
      // console reset, and this game begins from there (IdleHold comes back here).
      RestartByReset(system, now, trouble);
      return false;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: main menu image loaded at frame {} in "
                             "{:.1f} ms (state {} bytes)",
                   now,
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                             from)
                       .count(),
                   s_menu_image.state.size());
  }
  s_machine_fresh = false;
  int number = 0;
  std::string about;
  if (s_watching)
  {
    std::lock_guard lock(s_mutex);
    if (s_watch_games.empty())
      return false;
    WatchGame& g = s_watch_games.front();
    std::vector<FeedBlock> head(1);
    head[0].tag = ReplayCapture::FEED_HEAD;
    head[0].payload = g.head;
    std::vector<FeedBlock> rest;
    std::string error;
    std::optional<std::vector<u8>> body = FeedHeadBody(&head, &rest, &error);
    if (!body)
    {
      WatchSkip(0, error);
      return false;
    }
    number = g.number;
    s_body = std::move(*body);
    s_stream_offset = static_cast<u32>(s_body.size());
    s_stream_length = 0;
    // For a socket this only clears the record table and the per-game counters.
    LoadChecks("watch:");
    s_live = true;
    s_live_final = false;
    s_live_started = false;
    s_live_holding = false;
    s_live_holds = s_live_hold_tops = s_live_appends = s_live_no_room = 0;
    s_live_hold_ms = 0;
    s_feed = true;
    s_feed_socket = true;
    s_feed_blocks = 0;
    s_feed_reason = 0;
    s_feed_bad = false;
    s_live_bar_waits = 0;
    s_live_bar_ms = 0;
    s_overlap_same = 0;
    s_overlap_differ = 0;
    s_overlap_first = -1;
    s_overlap_logs = 0;
    s_early = false;
    s_watch_check = {};
    s_pace = {};
    // The names over the players and in the corners ("Display Names"), where their ports are certain.
    WatchUseNames(g);
    s_watch_playing = true;
    std::deque<FeedBlock> blocks;
    blocks.swap(g.waiting);
    for (const FeedBlock& block : blocks)
      ApplyFeedBlock(block);
    g.held = 0;
    s_total = static_cast<int>(s_record_ends.size());
    ++s_watch_begun;
    NoteLog(g, "playing");
    WatchEvent(GameEvent("begin", g));
    about = fmt::format("header {} bytes, {} records there already{}; replay id {}, link {}; "
                        "games waiting {}",
                        s_stream_offset, s_record_ends.size(),
                        s_live_final ? fmt::format(", and its end (reason {})", s_feed_reason) :
                                       std::string(),
                        g.id.empty() ? "not known yet" : g.id, g.link.empty() ? "none" : g.link,
                        s_watch_games.size() - 1);
  }
  else
  {
    if (!s_chain_first)
    {
      if (s_next_files.empty())
        return false;
      const std::string path = s_next_files.front();
      s_next_files.pop_front();
      std::string error;
      s_chain_loading = true;
      const bool loaded = SetPending(path, &error);
      s_chain_loading = false;
      ++s_chain_number;
      if (!loaded)
      {
        ERROR_LOG_FMT(ROLLBACK, "Replay playback: watch: file {} of the test chain ({}) can't be "
                                "played: {}",
                      s_chain_number, path, error);
        return false;
      }
    }
    s_chain_first = false;
    number = s_chain_number;
    about = fmt::format("file {}, {} file(s) after it", s_name, s_next_files.size());
  }
  // What SetPending sets for a first game, and the host-side state the menu image does not
  // hold (every C++ value that followed the last fight).
  s_phase = Phase::Waiting;
  s_fight_seen = false;
  s_settled = 0;
  s_lifted_at = -1;
  s_unmute_at = -1;
  s_covered_frames = 0;
  s_test_steps = -1;
  s_ended = false;
  s_end_held = false;
  s_start = -1;
  s_end = -1;
  s_seek = -1;
  s_jump = 0;
  s_steps = 0;
  s_backs = 0;
  s_ui_start = -1;
  s_ui_position = 0;
  s_ui_total = 0;
  s_start_image = {};
  s_keyframes.clear();
  s_chunk_base = 0;
  s_chunk_length = 0;
  s_paused = false;
  s_press_until = -1;
  s_after_set = false;
  s_to_idle = false;
  StopRun();
  Rollback::Region::ResetReplayIoWait();
  Music::SetMenuSongHold(false);
  s_pending = true;
  SyncQuiet(system, false);
  LoadCover::Begin(COVER_LINES[std::random_device{}() % COVER_LINES.size()], 0,
                   std::string(LoadCover::SPINNER) + "Loading replay...");
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: game {} begins at frame {}: {}", number, now,
                 about);
  return true;
}

// Following, between games: the machine is held at this frame boundary (where a seek loads its
// images too) until a game is ready. The socket is pumped and the cover redrawn meanwhile.
void IdleHold(const Core::CPUThreadGuard& guard, int now)
{
  Core::System& system = guard.GetSystem();
  auto& cpu = system.GetCPU();
  const auto from = std::chrono::steady_clock::now();
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: idle hold: entered at frame {} (Hold), the "
                           "machine {}",
                 now, s_machine_fresh ? "stands at the main menu image" :
                                        "has moved on: the image is loaded before the next game");
  std::string shown;
  const char* why = "";
  bool begun = false;
  bool closed_said = false;
  bool refused_said = false;
  std::chrono::steady_clock::time_point refused_until;
  for (;;)
  {
    int ready = 0;
    std::string note;
    if (s_watching)
    {
      std::lock_guard lock(s_mutex);
      WatchPump();
      ready = WatchReady(&note);
    }
    else
    {
      ready = s_chain_first || !s_next_files.empty() ? 1 : 2;
    }
    if (ready == 1)
    {
      if (BeginGame(system, now))
      {
        begun = true;
        why = "a game is ready";
        break;
      }
      if (s_phase != Phase::Idle)
      {
        why = s_restart_wait ? "the fallback restart is running: the machine is let go until "
                               "the main menu is back" :
                               "the next game could not be started";
        break;
      }
      continue;
    }
    if (ready == 2)
    {
      if (!std::exchange(closed_said, true))
      {
        std::string games;
        {
          std::lock_guard lock(s_watch_log_mutex);
          for (const WatchLogEntry& row : s_watch_log)
          {
            games += fmt::format("{}game {} {} (reason {}, {} records, id {})",
                                 games.empty() ? "" : "; ", row.game, row.outcome, row.reason,
                                 row.total, row.id.empty() ? "none" : row.id);
          }
        }
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: room closed and nothing left to play "
                                 "({}); games: {}{}",
                       s_watching ? s_watch_room.closed_why : std::string("the last file ended"),
                       games.empty() ? "none" : games, SocketStatsText());
      }
      if (SkipDrawTest() >= 0)
      {
        CloseWindow(system, now, "the room has closed");
        why = "the room has closed (test switch: the process stops)";
        break;
      }
      note = s_watching && !s_watch_room.closed_shown.empty() ? s_watch_room.closed_shown :
                                                                "The room has closed";
    }
    if (ready == 3)
    {
      // Every game of this room would need the other version: the sentence stays on the cover for
      // a while, then the process ends as at any replay's end.
      if (!std::exchange(refused_said, true))
      {
        refused_until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: compat: not shown (\"{}\"); closing in "
                                 "10 s",
                       note);
        picojson::object o = GameEvent("compat", s_watch_games.front());
        o["text"] = picojson::value(note);
        WatchEvent(std::move(o));
        LeaveFeedSocket("this build can't show the game");
      }
      if (SkipDrawTest() >= 0 || std::chrono::steady_clock::now() >= refused_until)
      {
        CloseWindow(system, now, "the game needs another version of this program");
        why = "the game needs another version of this program";
        break;
      }
    }
    if (cpu.GetState() != CPU::State::Running)
    {
      why = "the CPU is not running";
      break;
    }
    if (s_stop_coming)
    {
      why = "a stop is coming";
      break;
    }
    if (note != shown)
    {
      IdleCover(note, ready == 0);
      shown = note;
    }
    RepresentForReplay();
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
  // Left without a game: the machine runs on from the menu, so the image is loaded next time.
  if (!begun)
    s_machine_fresh = false;
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: idle hold: left after {:.1f} s: {}",
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count(),
                 why);
}

// Following: what Hold() does before anything else.
void FollowHold(const Core::CPUThreadGuard& guard, int now)
{
  Core::System& system = guard.GetSystem();
  if (s_phase == Phase::Menu)
  {
    ++s_menu_holds;
    if (!s_menu_settled)
    {
      if (s_restart_wait && std::chrono::steady_clock::now() - s_restart_from > RESTART_LIMIT)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: FALLBACK RESTART {} FAILED: the main "
                                 "menu was not reached in {} s after the reset (title seen: {}, "
                                 "Hold() ran {} times, Frame() {} times); the process stops",
                       s_restarts, RESTART_LIMIT.count(), s_restart_title ? "yes" : "no",
                       s_menu_holds, s_menu_frames);
        s_restart_wait = false;
        CloseWindow(system, now, "the fallback restart did not reach the main menu");
      }
      return;
    }
    const auto from = std::chrono::steady_clock::now();
    const bool taken = Rollback::SnapshotRing::Capture(system, &s_menu_image, false);
    if (!taken)
      s_menu_image = {};
    if (std::exchange(s_restart_wait, false))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: FALLBACK RESTART {} DONE: the main menu "
                               "is back at frame {}, {:.1f} s after the reset; the next game "
                               "begins from here{}",
                     s_restarts, now,
                     std::chrono::duration<double>(from - s_restart_from).count(),
                     SocketStatsText());
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: main menu image {} at frame {} in {:.1f} "
                             "ms (state {} bytes, RAM {} + {} bytes); Hold() ran {} times and "
                             "Frame() {} times on the way to the menu",
                   taken ? "taken" :
                           "NOT taken (the games after the first begin with the fallback restart)",
                   now,
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                             from)
                       .count(),
                   s_menu_image.state.size(), s_menu_image.mem1.size(), s_menu_image.mem2.size(),
                   s_menu_holds, s_menu_frames);
    s_machine_fresh = true;
    s_phase = Phase::Idle;
    if (s_watching)
      IdleCover("Waiting for the next game...");
  }
  else if (s_to_idle)
  {
    ToIdle(system, now, "the game ended");
  }
  else if (s_phase == Phase::Playing && s_after_set)
  {
    if (!s_ended)
    {
      s_after_set = false;
      s_after_clip = false;
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: watch: the wait after the game's end is "
                               "cancelled at frame {}: the viewer went back into the game",
                     now);
    }
    else if (AfterGameDue())
    {
      ToIdle(system, now, "the game is over");
    }
  }
  if (s_phase == Phase::Idle)
    IdleHold(guard, now);
}
}  // namespace

std::vector<WatchLogEntry> WatchLog()
{
  std::lock_guard lock(s_watch_log_mutex);
  return s_watch_log;
}

void Hold(const Core::CPUThreadGuard& guard)
{
  // One-copy rollback benchmark (TEST ONLY; one read of a bool, false unless
  // ORCA_TEST_BENCH_ROLLBACK began a run): a re-run pass. The playback clock, the boundary count
  // and the controls stand still; the frame's own boundary runs all of this once.
  if (Rollback::Bench::Rerunning())
    return;
  Core::System& system = guard.GetSystem();
  const int now = s_clock;
  ++s_boundaries;
  if (s_pending && s_follow)
    FollowHold(guard, now);
  const bool live = s_pending && s_phase == Phase::Playing && s_lifted_at >= 0 &&
                    !LoadCover::Active();
  s_controls = live;
  if (!live)
  {
    TraceAfterEnd(AfterEnd::Boundary);
    s_paused = false;
    s_steps = 0;
    s_backs = 0;
    s_seek = -1;
    s_jump = 0;
    ClipAbort();
    StopRun();
    PaceStop(system, "the cover");
    SyncThrottle();
    SyncQuiet(system, false);
    ++s_clock;
    return;
  }
  const bool testing = SkipDrawTest() >= 0;
  // One-copy rollback benchmark (TEST ONLY; with the switch off: one test of a static, `bench`
  // false and every line below as before). Playback's own snapshots are skipped: the start image
  // and the keyframes would take copy-on-write away from the benchmark's ring (one ring at a
  // time), and a keyframe's save is not part of a live frame.
  const bool bench = Rollback::Bench::SwitchOn() && !s_live && !s_follow && !s_watching;
  const bool starting = s_start < 0;
  if (starting)
    SaveStart(system, now, testing || bench);
  if (testing)
    ReplaySeekStats::Mark(system, now - s_start);
  if (s_paused || s_ended || s_stop_coming)
    PaceStop(system, "a pause, the game's end or a stop");
  SyncQuiet(system,
            testing || s_paused || s_rewinding || s_backs > 0 || s_catching || ClipQuiet());
  if (!bench && (starting || now % KEYFRAME_EVERY == 0))
    SaveKeyframe(system, now);
  // The benchmark's run does not count once playback is paused, stepped, sought, clipped or run
  // fast (NoteDisturbed does nothing outside a run).
  if (bench && !s_ended &&
      (s_paused || s_fast || s_rewinding || s_catching || s_target >= 0 || s_seek >= 0 ||
       s_backs > 0 || s_steps > 0 || s_clip_stage != ClipStage::Idle))
  {
    Rollback::Bench::NoteDisturbed();
  }
  if (s_ended && !s_end_held)
  {
    s_end = now;
    if (s_target >= 0)
    {
      StopRun();
      s_seek = now - 1;
      s_paused = false;
    }
    else
    {
      s_end_held = true;
      s_paused = true;
    }
  }
  s_ui_position = std::max(now - s_start, 0);
  s_ui_total = s_end >= 0 ? s_end - s_start : std::max(s_total, now - s_start);
  SyncRenderLock();
  if (s_clip_stage == ClipStage::Rewind && s_clip_cancel.exchange(false))
  {
    s_paused = true;
    s_seek = s_clip_return;
    ClipEnd("Clipping canceled");
  }
  // Test hook: ORCA_TEST_PLAYBACK_SEEK="AT:TO[,AT:TO...]" (fight frames): at frame AT, seek to
  // frame TO, once each, through the same request path as the bar.
  {
    struct TestSeek
    {
      int at, to;
      bool fired;
    };
    static std::vector<TestSeek> s_test_seeks = [] {
      std::vector<TestSeek> out;
      const std::string text = Orca::GetEnv("ORCA_TEST_PLAYBACK_SEEK");
      for (std::size_t from = 0; from < text.size();)
      {
        int at = 0, to = 0;
        if (std::sscanf(text.c_str() + from, "%d:%d", &at, &to) == 2 && at > 0 && to > 0)
          out.push_back({at, to, false});
        const std::size_t comma = text.find(',', from);
        if (comma == std::string::npos)
          break;
        from = comma + 1;
      }
      return out;
    }();
    for (TestSeek& seek : s_test_seeks)
    {
      if (!seek.fired && s_target < 0 && now - s_start == seek.at)
      {
        seek.fired = true;
        s_seek = s_start + seek.to;
        NOTICE_LOG_FMT(ROLLBACK, "Replay seek test: at frame {} asking for frame {}", seek.at,
                       seek.to);
      }
    }
  }
  if (const int request = TakeRequest(now); request >= 0)
  {
    StopRun();
    const bool sought = Seek(system, request, now);
    if (!sought && request != now)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay seek: frame {} asked at frame {}: not done (no keyframe "
                               "or image to start from, or already there)",
                     request - s_start, now - s_start);
    }
    if (sought)
    {
      SyncThrottle();
      return;
    }
  }
  if (s_target >= 0)
  {
    if (now + 1 < s_target)
    {
      s_skip_draws = s_target - now > DRAWN_TAIL_FRAMES && !s_stop_coming;
      s_run_drawn += s_skip_draws ? 0 : 1;
      ShowRun(now);
      ++s_clock;
      return;
    }
    s_skip_draws = false;
    if (now + 1 == s_target)
    {
      s_rewinding = false;
      Rollback::SetResimulating(false);
      ++s_clock;
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay seek: frame {} reached from {} at frame {}: {} frames ({} with "
                   "drawing), load {:.1f} ms, {:.0f} ms in all",
                   s_target - s_start, s_run_source, s_run_from - s_start, s_target - s_run_from,
                   s_run_drawn + 1, s_run_load_ms,
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                             s_run_started)
                       .count());
    s_target = -1;
    if (s_paused)
      Brawl::HitboxView::Refresh(GuardMemory(guard));
  }
  s_ui_seeking = false;
  if (s_clip_stage == ClipStage::Rewind)
    ClipRecord(system, now);
  if (s_clip_stage == ClipStage::Record)
    ClipRecordStep(now);
  SyncThrottle();
  for (;;)
  {
    WaitWhilePaused(guard);
    if (s_clip_stage == ClipStage::Again)
    {
      if (ClipRewind(system, now))
      {
        SyncThrottle();
        return;
      }
      ClipEnd("Clip failed: the replay couldn't be rewound");
      continue;
    }
    if (s_clip_stage == ClipStage::Named)
    {
      if (ClipStart(system, now))
      {
        SyncThrottle();
        return;
      }
      continue;
    }
    const int clip_request = s_clip_request.exchange(0);
    if (clip_request <= 0)
      break;
    ClipAsk(now, clip_request == CLIP_REQUEST_RENDER);
  }
  WatchPace(guard);
  SyncQuiet(system, testing || s_paused || s_backs > 0 || s_catching || ClipQuiet());
  int wanted = TakeRequest(now);
  if (const int backs = s_backs.exchange(0); backs > 0 && wanted < 0)
    wanted = std::max(now - backs, 0);
  if (wanted >= 0 && Seek(system, wanted, now))
  {
    SyncThrottle();
    return;
  }
  if (s_ended)
    return;
  if (s_steps > 0)
    --s_steps;
  ++s_clock;
}
}
