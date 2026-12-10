// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayPlayback.h"

#include <algorithm>
#include <array>
#include <random>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include "AudioCommon/AudioCommon.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Core/System.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/UX/LoadCover.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/CPU.h"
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
  const bool off = s_rushing || (s_fast && s_controls);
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
  LoadCover::End(system, "the replay ended");
  Rush(false);
  s_phase = Phase::Done;
  s_pending = false;
  s_controls = false;
  s_paused = false;
  SyncThrottle();
  SyncQuiet(system, false);
  Core::QueueHostJob([](Core::System& host_system) { Core::Stop(host_system); });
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
  std::lock_guard lock(s_mutex);
  s_body = std::move(*body);
  s_name = std::filesystem::path(path).filename().string();
  s_port_names = ReadNames(path);
  NOTICE_LOG_FMT(ROLLBACK, "Replay playback: names [{}] [{}] [{}] [{}]", s_port_names[0],
                 s_port_names[1], s_port_names[2], s_port_names[3]);
  s_stream_offset = stream_offset;
  s_stream_length = stream_length;
  s_phase = Phase::Waiting;
  s_fight_seen = false;
  s_settled = 0;
  s_lifted_at = -1;
  s_unmute_at = -1;
  s_covered_frames = 0;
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
      CloseWindow(guard.GetSystem(), frame, in_fight ? "the fight is over" : "the fight left");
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
    Refill(m);
    if (sequence_name == "sqReplay" && m.Read32(sequence + SEQ_STATE) == REPLAY_WAIT_MEMORY &&
        m.Read32(sequence + SEQ_NEXT) == REPLAY_SHOW_INFO)
    {
      CloseWindow(guard.GetSystem(), frame, "the replay sequence moved on");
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

bool Rewind(Core::System& system, int target)
{
  int best = -1;
  int earliest = -1;
  for (const auto& [frame, keyframe] : s_keyframes)
  {
    if (!Ring().Has(frame))
      continue;
    if (earliest < 0)
      earliest = frame;
    if (frame <= target - 1)
      best = frame;
  }
  if (best < 0)
  {
    if (earliest < 0 || earliest + 1 >= s_clock)
      return false;
    best = earliest;
    target = earliest + 1;
  }
  if (!Ring().Load(system, best))
    return false;
  const Keyframe& keyframe = s_keyframes[best];
  s_chunk_base = keyframe.chunk_base;
  s_chunk_length = keyframe.chunk_length;
  s_unmute_at = keyframe.unmute_at;
  s_fight_seen = keyframe.fight_seen;
  s_clock = best + 1;
  s_target = target;
  s_rewinding = best + 1 < target;
  Rollback::SetResimulating(s_rewinding);
  return true;
}

void WaitWhilePaused(Core::System& system)
{
  auto& cpu = system.GetCPU();
  while (s_paused && s_steps == 0 && s_backs == 0 && cpu.GetState() == CPU::State::Running)
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
}
}

bool Press(Control control)
{
  if (control == Control::FastOff)
    return s_fast.exchange(false);
  if (!s_controls)
    return false;
  switch (control)
  {
  case Control::PlayPause:
    s_steps = 0;
    s_paused = !s_paused;
    break;
  case Control::Forward:
    if (s_paused)
      ++s_steps;
    s_paused = true;
    break;
  case Control::Back:
    s_paused = true;
    ++s_backs;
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

void Hold(const Core::CPUThreadGuard& guard)
{
  Core::System& system = guard.GetSystem();
  const int now = s_clock;
  const bool live = s_pending && s_phase == Phase::Playing && s_lifted_at >= 0 &&
                    !LoadCover::Active();
  s_controls = live;
  if (!live)
  {
    s_paused = false;
    s_steps = 0;
    s_backs = 0;
    s_target = -1;
    if (std::exchange(s_rewinding, false))
      Rollback::SetResimulating(false);
    SyncThrottle();
    SyncQuiet(system, false);
    ++s_clock;
    return;
  }
  SyncQuiet(system, s_paused || s_rewinding || s_backs > 0);
  if (now % KEYFRAME_EVERY == 0)
    SaveKeyframe(system, now);
  if (s_target >= 0)
  {
    if (now + 1 < s_target)
    {
      ++s_clock;
      return;
    }
    if (now + 1 == s_target)
    {
      s_rewinding = false;
      Rollback::SetResimulating(false);
      ++s_clock;
      return;
    }
    s_target = -1;
  }
  SyncThrottle();
  WaitWhilePaused(system);
  SyncQuiet(system, s_paused || s_backs > 0);
  if (const int backs = s_backs.exchange(0); backs > 0)
  {
    if (Rewind(system, now - backs))
      return;
  }
  else if (s_steps > 0)
  {
    --s_steps;
  }
  ++s_clock;
}
}
