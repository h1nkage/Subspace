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
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <string_view>
#include <system_error>
#include <utility>

#include <fmt/format.h>

#include "AudioCommon/AudioCommon.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/System.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Profile.h"
#include "VideoCommon/FramebufferManager.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/UX/LoadCover.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/SaveName.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/CPU.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Harness.h"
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
  const bool off = s_rushing || s_rewinding || s_clip_stage == ClipStage::Record ||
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
bool s_checks_reported = false;

void LoadChecks(const std::string& path)
{
  s_checks.clear();
  s_check_window.clear();
  s_record_ends.clear();
  s_check_played = -1;
  s_checks_matched = 0;
  s_checks_differed = 0;
  s_checks_reported = false;
  const std::size_t stream_end = std::size_t{s_stream_offset} + s_stream_length;
  for (std::size_t at = s_stream_offset; at < stream_end && at < s_body.size();)
  {
    at += ReplayCapture::RecordSize(s_body[at]);
    if (at > stream_end)
      break;
    s_record_ends.push_back(static_cast<u32>(at - s_stream_offset));
  }
  std::string bytes;
  if (!File::ReadFileToString(path, bytes) || bytes.size() < FILE_HEADER)
    return;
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
    at += RESULT_MAGIC.size() + 1 + RESULT_BYTES;
  const std::size_t head = CHECKS_MAGIC.size() + 3;
  if (at + head > file.size() || !file.substr(at).starts_with(CHECKS_MAGIC) ||
      static_cast<u8>(file[at + CHECKS_MAGIC.size()]) != CHECKS_VERSION)
  {
    return;
  }
  const std::size_t count = std::size_t{static_cast<u8>(file[at + head - 2])} << 8 |
                            std::size_t{static_cast<u8>(file[at + head - 1])};
  at += head;
  for (std::size_t i = 0; i < count && at + CHECK_BYTES <= file.size(); ++i, at += CHECK_BYTES)
    s_checks[static_cast<int>(word(at))] = u64{word(at + 4)} << 32 | word(at + 8);
}

void JudgeCheck(int record, u64 recorded)
{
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
  if (s_checks.empty())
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
    return;
  s_check_played = played;
  const auto around = s_checks.lower_bound(played - CHECK_WINDOW);
  if (around != s_checks.end() && around->first <= played + CHECK_WINDOW)
    s_check_window[played] = Rollback::Harness::GameplaySum(guard.GetSystem());
  const auto due = s_checks.find(played - CHECK_WINDOW);
  if (due == s_checks.end())
    return;
  JudgeCheck(due->first, due->second);
  s_check_window.clear();
}

void ReportChecks()
{
  if (std::exchange(s_checks_reported, true))
    return;
  if (s_checks.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay check: this replay has no recorded gameplay checks");
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay check: {} recorded gameplay checks; in playback {} matched and {} "
                 "differed",
                 s_checks.size(), s_checks_matched, s_checks_differed);
}

void Rush(bool on)
{
  if (s_rushing == on)
    return;
  s_rushing = on;
  SyncThrottle();
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: loading {}", on ? "unthrottled" : "done, normal speed");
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
  s_controls = false;
  s_paused = false;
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

void ReachEnd(Core::System& system, int frame, std::string_view why)
{
  ReportChecks();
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
  Rush(false);
  LoadCover::End(Core::System::GetInstance(), "the replay couldn't start");
  s_phase = Phase::Done;
  s_pending = false;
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

bool SetPending(const std::string& path, std::string* error)
{
  std::optional<std::vector<u8>> body = ReadReplay(path, error);
  if (!body)
    return false;
  const u32 stream_offset = Get32(*body, HEADER_SECTIONS);
  const u32 stream_length = Get32(*body, HEADER_LENGTH);
  if (stream_offset < HEADER_SIZE || size_t(stream_offset) + stream_length != body->size())
  {
    *error = "the replay's sizes don't match";
    return false;
  }
  ReplayVideoInfo::VideoInfo video_info;
  video_info.match = ReplayInfo::Read(path);
  video_info.mode = Orca::GetEnv("ORCA_REPLAY_MODE");
  std::lock_guard lock(s_mutex);
  s_body = std::move(*body);
  s_name = std::filesystem::path(path).filename().string();
  s_clip_stem = PathToString(StringToPath(path).stem());
  s_video_info = std::move(video_info);
  LoadClipSetting();
  RemoveLeftoverClipPart();
  LoadOverlaySetting();
  s_port_names = ReadNames(path);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: names [{}] [{}] [{}] [{}]", s_port_names[0],
                 s_port_names[1], s_port_names[2], s_port_names[3]);
  s_stream_offset = stream_offset;
  s_stream_length = stream_length;
  LoadChecks(path);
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
  s_total = Get16(s_body, 0x06);
  s_seek = -1;
  s_jump = 0;
  s_ui_start = -1;
  s_start_image = {};
  s_pending = true;
  LoadCover::Begin(COVER_LINES[std::random_device{}() % COVER_LINES.size()], 0,
                   std::string(LoadCover::SPINNER) + "Loading replay...");
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: {} is ready ({} frames)", s_name,
                 Get16(s_body, 0x06));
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

void Frame(const Core::CPUThreadGuard& guard, int frame)
{
  if (!s_pending)
    return;
  s_frame = frame;
  std::lock_guard lock(s_mutex);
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
    if (LoadCover::Active())
      LoadCover::SetNote(fmt::format("{}Loading replay... {}%", LoadCover::SPINNER, percent));
  }
  switch (s_phase)
  {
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
        WARN_LOG_FMT(ROLLBACK, "Replay playback: mode {} isn't a plain versus match", mode);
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
    if (s_fight_seen && (!in_fight || m.Read32(manager + MANAGER_STEP) == STEP_EXIT))
    {
      ReachEnd(guard.GetSystem(), frame, in_fight ? "the fight is over" : "the fight left");
      break;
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
    Refill(m);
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
  const int last = s_end >= 0 ? s_end - 1 : s_start + std::max(s_total - END_MARGIN_FRAMES, 1);
  target = std::clamp(target, first, std::max(first, last));
  if (target == now)
    return false;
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

void WaitWhilePaused(Core::System& system)
{
  auto& cpu = system.GetCPU();
  while ((s_paused || s_ended) && s_steps == 0 && s_backs == 0 && s_seek < 0 && s_jump == 0 &&
         s_clip_request == 0 && !ClipSaveStep() && !ClipNameStep() &&
         cpu.GetState() == CPU::State::Running)
  {
    RepresentForReplay();
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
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
  return s_skip_draws || (SkipDrawTest() == 1 && s_controls);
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
  const int from = s_boundaries;
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(STOP_WAIT_MS);
  while (s_boundaries - from < STOP_DRAWN_BOUNDARIES && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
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
  TraceAfterEnd(AfterEnd::LogicStep);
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
  view.render_resolution = s_render_resolution;
  view.clip_small = s_clip_small;
  view.clip_naming = s_clip_naming;
  view.clip_length = s_clip_length;
  view.clip_resolution = s_clip_resolution;
  view.clip_busy = s_clip_busy;
  view.clip_percent = s_clip_percent;
  if (BarClockMs() - note_ms < CLIP_NOTE_MS)
    view.clip_note = std::move(note);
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

void Hold(const Core::CPUThreadGuard& guard)
{
  Core::System& system = guard.GetSystem();
  const int now = s_clock;
  ++s_boundaries;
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
    SyncThrottle();
    SyncQuiet(system, false);
    ++s_clock;
    return;
  }
  const bool testing = SkipDrawTest() >= 0;
  const bool starting = s_start < 0;
  if (starting)
    SaveStart(system, now, testing);
  if (testing)
    ReplaySeekStats::Mark(system, now - s_start);
  SyncQuiet(system, testing || s_paused || s_rewinding || s_backs > 0 || ClipQuiet());
  if (starting || now % KEYFRAME_EVERY == 0)
    SaveKeyframe(system, now);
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
  if (s_clip_stage == ClipStage::Rewind && s_clip_cancel.exchange(false))
  {
    s_paused = true;
    s_seek = s_clip_return;
    ClipEnd("Clipping canceled");
  }
  if (const int request = TakeRequest(now); request >= 0)
  {
    StopRun();
    if (Seek(system, request, now))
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
    WaitWhilePaused(system);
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
  SyncQuiet(system, testing || s_paused || s_backs > 0 || ClipQuiet());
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
