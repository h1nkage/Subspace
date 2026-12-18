// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayCapture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/TimeUtil.h"
#include "Core/Core.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Rollback/Harness.h"

namespace Orca::UX::ReplayCapture
{
namespace
{
constexpr u32 PAD_SYSTEM = 0x805A00D0;
constexpr u32 PAD_RECORDER = 0x18;
constexpr u32 REC_STATE = 0x00;
constexpr u32 REC_BUFFER = 0x24;
constexpr u32 REC_CURSOR = 0x28;
constexpr u32 REC_END = 0x2C;
constexpr u32 REC_COUNT = 0x30;
constexpr u32 REC_SECTION = 0x38;
constexpr u32 STATE_RECORDING = 2;
constexpr u32 HEADER_SIZE = 0x388;
constexpr u32 HEADER_FRAMES = 0x06;
constexpr u32 HEADER_LENGTH = 0x10;
constexpr u32 HEADER_BLOB_A = 0x33A;
constexpr u32 HEADER_BLOB_B = 0x33E;
constexpr u32 HEADER_SECTIONS = 0x340;
constexpr u32 SECTION_SIZE = 12;
constexpr u32 MAX_SECTIONS = 4;
constexpr u32 REWIND_ROOM = 0x8000;
constexpr int MAX_RECORDS = 0xFFFF;
constexpr int KEEP_FRAMES = 60 * 60;
constexpr u32 MAGIC = 0x50523035;
constexpr u32 CLOCK_FRAMES_PER_SECOND = 60;
constexpr u32 MOST_GAME_SECONDS = 601;
constexpr u8 RESULT_HAS_GAME_TIME = 0x80;

struct Snap
{
  int take = -1;
  bool recording = false;
  int count = 0;
  u32 cursor = 0;
  u32 clock = 0;
};

struct Take
{
  int id = -1;
  bool broken = false;
  bool capped = false;
  std::vector<u8> header;
  u32 stream_offset = 0;
  u32 section = 0;
  std::map<int, std::vector<u8>> records;
  std::map<int, u64> sums;
  std::vector<std::string> names;
  std::vector<int> name_ports;
  std::array<std::string, 4> hud_names;
};

std::map<int, Snap> s_snaps;
std::map<int, Take> s_takes;
int s_next_take = 0;

u32 RewindRoom()
{
  static const u32 s_room = [] {
    const char* v = std::getenv("ORCA_TEST_REPLAY_REWIND");
    const long n = v ? std::strtol(v, nullptr, 0) : 0;
    return n > 0x100 ? static_cast<u32>(n) : REWIND_ROOM;
  }();
  return s_room;
}

std::string CleanName(std::string name)
{
  for (char& c : name)
  {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos)
      c = '_';
  }
  while (!name.empty() && (name.back() == ' ' || name.back() == '.'))
    name.pop_back();
  return name;
}

std::array<std::string, 4> HudNames(const std::vector<Orca::Events::PortInfo>& ports)
{
  std::array<std::string, 4> out;
  for (const Orca::Events::PortInfo& p : ports)
  {
    if (p.port >= 0 && p.port <= 3)
      out[p.port] = p.name.empty() ? fmt::format("Player {}", p.port + 1) : p.name;
  }
  return out;
}

void AppendNames(std::vector<u8>* file, const std::array<std::string, 4>& names)
{
  constexpr std::size_t MAX_BYTES = 255;
  file->insert(file->end(), UX::ReplayPlayback::NAMES_MAGIC.begin(),
               UX::ReplayPlayback::NAMES_MAGIC.end());
  file->push_back(UX::ReplayPlayback::NAMES_VERSION);
  for (const std::string& name : names)
  {
    std::size_t n = std::min(name.size(), MAX_BYTES);
    while (n > 0 && n < name.size() && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80)
      --n;
    file->push_back(static_cast<u8>(n));
    file->insert(file->end(), name.begin(), name.begin() + static_cast<std::ptrdiff_t>(n));
  }
}

u8 ModeCode()
{
  if (Orca::Online::TournamentBestOf() != 0)
    return 4;
  const char* kind = std::getenv("ORCA_REPLAY_KIND");
  const std::string_view value = kind ? kind : "";
  if (value == "friends")
    return 1;
  if (value == "casual")
    return 2;
  if (value == "ranked")
    return 3;
  return 0;
}

std::array<u8, 8> ResultBytes(const Orca::Engine::GameResult& r, u32 clock_frames)
{
  std::array<u8, 8> out{};
  out[0] = r.kind == Orca::Engine::GameResult::Kind::Win  ? 0 :
           r.kind == Orca::Engine::GameResult::Kind::Draw ? 1 :
                                                            2;
  unsigned winners = r.winning_ports;
  if (winners == 0 && r.kind == Orca::Engine::GameResult::Kind::Win && r.winner_port >= 0 &&
      r.winner_port < 4)
  {
    winners = 1u << r.winner_port;
  }
  const u32 seconds = std::min(clock_frames / CLOCK_FRAMES_PER_SECOND, MOST_GAME_SECONDS);
  out[1] = static_cast<u8>((winners & 0xF) | RESULT_HAS_GAME_TIME | ((seconds >> 8 & 3) << 4));
  out[2] = static_cast<u8>(seconds & 0xFF);
  out[3] = ModeCode();
  for (int i = 0; i < 4; ++i)
    out[4 + i] = static_cast<u8>(static_cast<s8>(std::clamp(r.stocks[i], -1, 127)));
  return out;
}

void AppendResult(std::vector<u8>* file, const std::array<u8, 8>& result)
{
  file->insert(file->end(), UX::ReplayPlayback::RESULT_MAGIC.begin(),
               UX::ReplayPlayback::RESULT_MAGIC.end());
  file->push_back(UX::ReplayPlayback::RESULT_VERSION);
  file->insert(file->end(), result.begin(), result.end());
}

void AppendChecks(std::vector<u8>* file, const std::vector<std::pair<u32, u64>>& sums)
{
  constexpr std::size_t MAX_CHECKS = 0xFFFF;
  if (sums.empty())
    return;
  const std::size_t count = std::min(sums.size(), MAX_CHECKS);
  file->insert(file->end(), UX::ReplayPlayback::CHECKS_MAGIC.begin(),
               UX::ReplayPlayback::CHECKS_MAGIC.end());
  file->push_back(UX::ReplayPlayback::CHECKS_VERSION);
  file->push_back(static_cast<u8>(count >> 8));
  file->push_back(static_cast<u8>(count));
  for (std::size_t i = 0; i < count; ++i)
  {
    for (int shift = 24; shift >= 0; shift -= 8)
      file->push_back(static_cast<u8>(sums[i].first >> shift));
    for (int shift = 56; shift >= 0; shift -= 8)
      file->push_back(static_cast<u8>(sums[i].second >> shift));
  }
}

std::vector<std::string> PortNames(const std::vector<Orca::Events::PortInfo>& ports)
{
  std::vector<std::pair<int, std::string>> named;
  for (const Orca::Events::PortInfo& p : ports)
  {
    if (p.port < 0 || p.port > 3)
      continue;
    std::string name = CleanName(p.name);
    if (name.empty())
      name = fmt::format("P{}", p.port + 1);
    named.emplace_back(p.port, std::move(name));
  }
  std::sort(named.begin(), named.end());
  std::vector<std::string> out;
  for (auto& [port, name] : named)
    out.push_back(std::move(name));
  return out;
}

std::vector<int> NamePorts(const std::vector<Orca::Events::PortInfo>& ports)
{
  std::vector<int> out;
  for (const Orca::Events::PortInfo& p : ports)
  {
    if (p.port >= 0 && p.port <= 3)
      out.push_back(p.port);
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<u8> ReadBytes(const GuestMemory& m, u32 address, u32 size)
{
  std::vector<u8> out(size);
  for (u32 i = 0; i < size; ++i)
    out[i] = m.Read8(address + i);
  return out;
}

u32 Get32(const std::vector<u8>& b, u32 at)
{
  return u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
}

u16 Get16(const std::vector<u8>& b, u32 at)
{
  return static_cast<u16>(b[at] << 8 | b[at + 1]);
}

void Put32(std::vector<u8>& b, u32 at, u32 v)
{
  b[at] = u8(v >> 24);
  b[at + 1] = u8(v >> 16);
  b[at + 2] = u8(v >> 8);
  b[at + 3] = u8(v);
}

void Put16(std::vector<u8>& b, u32 at, u16 v)
{
  b[at] = u8(v >> 8);
  b[at + 1] = u8(v);
}

void Put64(std::vector<u8>& b, u32 at, u64 v)
{
  Put32(b, at, u32(v >> 32));
  Put32(b, at + 4, u32(v));
}

bool CaptureHeader(const GuestMemory& m, u32 buffer, u32 section, Take* take)
{
  if (!m.Valid(buffer) || !m.Valid(buffer + HEADER_SIZE - 1))
    return false;
  std::vector<u8> header = ReadBytes(m, buffer, HEADER_SIZE);
  if (Get32(header, 0) != MAGIC || section >= MAX_SECTIONS)
    return false;
  const u32 blobs = u32(Get16(header, HEADER_BLOB_A)) + Get16(header, HEADER_BLOB_B);
  const u32 stream = Get32(header, HEADER_SECTIONS + section * SECTION_SIZE);
  if (stream < HEADER_SIZE + blobs || !m.Valid(buffer + stream))
    return false;
  if (blobs)
  {
    const std::vector<u8> extra = ReadBytes(m, buffer + HEADER_SIZE, blobs);
    header.insert(header.end(), extra.begin(), extra.end());
  }
  take->header = std::move(header);
  take->stream_offset = stream;
  take->section = section;
  return true;
}

bool ParseRecords(const GuestMemory& m, u32 from, u32 to, int first, int count, Take* take)
{
  u32 at = from;
  for (int i = 0; i < count; ++i)
  {
    if (at >= to || !m.Valid(at))
      return false;
    const u32 size = RecordSize(m.Read8(at));
    if (at + size > to)
      return false;
    take->records[first + i] = ReadBytes(m, at, size);
    at += size;
  }
  return at == to;
}

void Prune(int frame)
{
  s_snaps.erase(s_snaps.begin(), s_snaps.lower_bound(frame - KEEP_FRAMES));
  int newest_take = -1;
  for (const auto& [f, snap] : s_snaps)
    newest_take = std::max(newest_take, snap.take);
  int oldest_take = newest_take;
  for (const auto& [f, snap] : s_snaps)
  {
    if (snap.take >= 0)
      oldest_take = std::min(oldest_take, snap.take);
  }
  std::erase_if(s_takes, [oldest_take](const auto& e) { return e.first < oldest_take; });
}

std::filesystem::path ReplayDir()
{
  return std::filesystem::path(File::GetExeDirectory()) / "Replays";
}

std::filesystem::path KindFolder()
{
  if (Orca::Online::TournamentBestOf() != 0)
    return "Tournament";
  const char* kind = std::getenv("ORCA_REPLAY_KIND");
  const std::string_view value = kind ? kind : "";
  if (value == "friends")
    return "Friends";
  if (value == "casual")
    return std::filesystem::path("Anyone") / "Casual";
  if (value == "ranked")
    return std::filesystem::path("Anyone") / "Ranked";
  return {};
}

std::string FileName(const std::vector<std::string>& names, const std::vector<int>& ports,
                     const std::vector<u8>& body, const std::optional<std::tm>& t)
{
  std::string base;
  for (std::size_t i = 0; i < names.size(); ++i)
  {
    const int port = i < ports.size() ? ports[i] : -1;
    const std::string character =
        ReplayInfo::CharacterName(ReplayInfo::BodyCharacter(body, port));
    base += (base.empty() ? "" : "-") + names[i];
    if (!character.empty())
      base += "(" + character + ")";
  }
  if (base.empty())
    base = "replay";
  if (t)
  {
    base += fmt::format("-{:02}-{:02}-{:04}-{:02}{:02}", t->tm_mon + 1, t->tm_mday,
                        t->tm_year + 1900, t->tm_hour, t->tm_min);
  }
  return base;
}

u64 OsTimeNow()
{
  constexpr u64 TICKS_PER_SECOND = 60750000;
  const std::optional<std::tm> t = Common::LocalTime(std::time(nullptr));
  if (!t || t->tm_year < 100)
    return 0;
  const std::chrono::year_month_day ymd{std::chrono::year{t->tm_year + 1900},
                                        std::chrono::month{unsigned(t->tm_mon + 1)},
                                        std::chrono::day{unsigned(t->tm_mday)}};
  const std::chrono::sys_days days{ymd};
  const std::chrono::sys_days epoch{std::chrono::year{2000} / 1 / 1};
  const s64 seconds = s64((days - epoch).count()) * 86400 + t->tm_hour * 3600 + t->tm_min * 60 +
                      t->tm_sec;
  return u64(seconds) * TICKS_PER_SECOND;
}

void WriteAsync(std::vector<u8> body, std::vector<std::string> names, std::vector<int> ports,
                std::array<std::string, 4> hud_names, int records, std::array<u8, 8> result,
                std::vector<std::pair<u32, u64>> sums)
{
  std::thread([body = std::move(body), names = std::move(names), ports = std::move(ports),
               hud_names = std::move(hud_names),
               records, result, sums = std::move(sums)] {
    std::vector<u8> file = BuildFile(body, OsTimeNow());
    AppendNames(&file, hud_names);
    AppendResult(&file, result);
    AppendChecks(&file, sums);
    const std::optional<std::tm> t = Common::LocalTime(std::time(nullptr));
    std::filesystem::path dir = ReplayDir() / KindFolder();
    if (t)
      dir = dir / fmt::format("{:04}", t->tm_year + 1900) / fmt::format("{:02}", t->tm_mon + 1);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string base = FileName(names, ports, body, t);
    std::filesystem::path path = dir / (base + EXTENSION);
    for (int n = 2; std::filesystem::exists(path, ec) && n < 1000; ++n)
      path = dir / fmt::format("{}-{}{}", base, n, EXTENSION);
    File::IOFile out(path.string(), "wb");
    if (!out || !out.WriteBytes(file.data(), file.size()))
    {
      ERROR_LOG_FMT(ROLLBACK, "Replay: couldn't write {}", path.string());
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay: saved {} ({} frames, {} bytes, {} gameplay checks)",
                   path.filename().string(), records, file.size(), sums.size());
  }).detach();
}
}

u32 RecordSize(u8 flag)
{
  return 1 + 4 * static_cast<u32>(std::popcount(static_cast<unsigned>(flag & 0xF))) +
         4 * ((flag >> 4) & 7);
}

void Frame(const Core::CPUThreadGuard& guard, int frame,
           const std::vector<Orca::Events::PortInfo>& ports)
{
  GuardMemory m(guard);
  Snap snap;
  const u32 pad = m.Valid(PAD_SYSTEM) ? m.Read32(PAD_SYSTEM) : 0;
  const u32 rec = pad && m.Valid(pad + PAD_RECORDER) ? m.Read32(pad + PAD_RECORDER) : 0;
  if (!rec || !m.Valid(rec + REC_SECTION + 1))
  {
    s_snaps[frame] = snap;
    Prune(frame);
    return;
  }
  const u32 state = m.Read32(rec + REC_STATE);
  const u32 buffer = m.Read32(rec + REC_BUFFER);
  u32 cursor = m.Read32(rec + REC_CURSOR);
  const u32 end = m.Read32(rec + REC_END);
  const int count = m.Read16(rec + REC_COUNT);
  const u32 section = m.Read16(rec + REC_SECTION);
  const auto prev_it = s_snaps.find(frame - 1);
  const Snap prev = prev_it != s_snaps.end() ? prev_it->second : Snap{};
  const bool recording = state == STATE_RECORDING;

  int seen = count;
  if (recording && (!prev.recording || prev.take < 0))
  {
    Take take;
    take.id = s_next_take++;
    take.names = PortNames(ports);
    take.name_ports = NamePorts(ports);
    take.hud_names = HudNames(ports);
    if (!CaptureHeader(m, buffer, section, &take))
      take.broken = true;
    if (!take.broken)
    {
      const u32 from = buffer + take.stream_offset;
      if (count > MAX_RECORDS ||
          !ParseRecords(m, from, cursor, 0, std::min(count, MAX_RECORDS), &take))
      {
        take.broken = true;
      }
    }
    snap.take = take.id;
    s_takes[take.id] = std::move(take);
  }
  else if (prev.take >= 0 && prev.recording)
  {
    snap.take = prev.take;
    auto take_it = s_takes.find(prev.take);
    if (take_it != s_takes.end() && (count < prev.count || take_it->second.capped))
    {
      take_it->second.capped = true;
      seen = prev.count;
    }
    else if (take_it != s_takes.end() && !take_it->second.broken && count > prev.count &&
             cursor >= prev.cursor)
    {
      Take& take = take_it->second;
      const int last = std::min(count, MAX_RECORDS);
      if (prev.count < last &&
          !ParseRecords(m, prev.cursor, cursor, prev.count, last - prev.count, &take))
      {
        if (count <= MAX_RECORDS)
        {
          WARN_LOG_FMT(ROLLBACK, "Replay: records {}-{} didn't parse at frame {}", prev.count,
                       count, frame);
          take.broken = true;
        }
      }
    }
  }
  else if (prev.take >= 0)
  {
    snap.take = prev.take;
  }

  if (recording && end > buffer && cursor + RewindRoom() > end && section < MAX_SECTIONS &&
      m.Valid(buffer + HEADER_SIZE) && m.Read32(buffer) == MAGIC)
  {
    const u32 stream = m.Read32(buffer + HEADER_SECTIONS + section * SECTION_SIZE);
    if (stream >= HEADER_SIZE && buffer + stream < cursor)
    {
      cursor = buffer + stream;
      m.Write32(rec + REC_CURSOR, cursor);
    }
  }

  if (recording && snap.take >= 0 && seen > 0 && seen != prev.count &&
      seen % UX::ReplayPlayback::CHECK_EVERY == 0)
  {
    const auto checked = s_takes.find(snap.take);
    if (checked != s_takes.end() && !checked->second.broken && !checked->second.capped)
      checked->second.sums[seen] = Rollback::Harness::GameplaySum(guard.GetSystem());
  }

  const bool fresh_take = recording && (!prev.recording || prev.take < 0);
  const u32 clock_before = fresh_take ? 0 : prev.clock;
  const u32 clock = recording ? RankedSet::ReadFightClock(m).value_or(0) : 0;
  snap.clock = std::max(clock_before, clock);
  snap.recording = recording;
  snap.count = seen;
  snap.cursor = cursor;
  if (!recording && !prev.recording && snap.take >= 0)
  {
    snap.count = prev.count;
    snap.cursor = prev.cursor;
  }
  s_snaps[frame] = snap;
  Prune(frame);
}

void GameEnded(const Orca::Engine::GameResult& result)
{
  const int frame = result.frame;
  auto it = s_snaps.upper_bound(frame);
  if (it == s_snaps.begin())
    return;
  const Snap& snap = std::prev(it)->second;
  if (snap.take < 0)
    return;
  auto take_it = s_takes.find(snap.take);
  if (take_it == s_takes.end())
    return;
  Take& take = take_it->second;
  if (take.broken || take.header.size() < HEADER_SIZE)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: game at frame {} not saved: the recording is incomplete",
                   frame);
    s_takes.erase(take_it);
    return;
  }
  const int count = std::min(snap.count, MAX_RECORDS);
  const u32 clock_frames = snap.clock;
  NOTICE_LOG_FMT(ROLLBACK, "Replay: game at frame {} ran {} clock frames over {} records", frame,
                 clock_frames, count);
  std::vector<u8> stream;
  for (int i = 0; i < count; ++i)
  {
    const auto r = take.records.find(i);
    if (r == take.records.end())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: game at frame {} not saved: record {} is missing", frame,
                     i);
      s_takes.erase(take_it);
      return;
    }
    stream.insert(stream.end(), r->second.begin(), r->second.end());
  }
  std::vector<u8> body = take.header;
  body.resize(take.stream_offset, 0);
  body.insert(body.end(), stream.begin(), stream.end());
  Put16(body, HEADER_FRAMES, static_cast<u16>(count));
  Put32(body, HEADER_LENGTH, static_cast<u32>(stream.size()));
  const u32 entry = HEADER_SECTIONS + take.section * SECTION_SIZE;
  Put32(body, entry + 4, static_cast<u32>(stream.size()));
  Put16(body, entry + 8, static_cast<u16>(count));
  std::vector<std::pair<u32, u64>> sums;
  for (const auto& [record, sum] : take.sums)
  {
    if (record <= count)
      sums.emplace_back(static_cast<u32>(record), sum);
  }
  WriteAsync(std::move(body), take.names, take.name_ports, take.hud_names, count,
             ResultBytes(result, clock_frames),
             std::move(sums));
  s_takes.erase(take_it);
}

std::vector<u8> Lz11(const std::vector<u8>& src)
{
  constexpr int WINDOW = 0x1000;
  constexpr int MAX_LEN = 0x10110;
  constexpr int HASH_BITS = 15;
  constexpr int CHAIN = 128;
  const int n = static_cast<int>(src.size());
  std::vector<u8> out{0x11, u8(n), u8(n >> 8), u8(n >> 16)};
  std::vector<int> head(1 << HASH_BITS, -1);
  std::vector<int> prev(n, -1);
  const auto hash = [&](int i) {
    return ((src[i] << 10) ^ (src[i + 1] << 5) ^ src[i + 2]) & ((1 << HASH_BITS) - 1);
  };
  const auto insert = [&](int i) {
    if (i + 2 < n)
    {
      const int h = hash(i);
      prev[i] = head[h];
      head[h] = i;
    }
  };
  int i = 0;
  while (i < n)
  {
    const size_t flag_at = out.size();
    out.push_back(0);
    u8 flags = 0;
    for (int bit = 0; bit < 8 && i < n; ++bit)
    {
      int best = 0, best_dist = 0;
      if (i + 2 < n)
      {
        const int limit = std::min(MAX_LEN, n - i);
        int steps = 0;
        for (int j = head[hash(i)]; j >= 0 && i - j <= WINDOW && steps < CHAIN;
             j = prev[j], ++steps)
        {
          int len = 0;
          while (len < limit && src[j + len] == src[i + len])
            ++len;
          if (len > best)
          {
            best = len;
            best_dist = i - j;
            if (len == limit)
              break;
          }
        }
      }
      if (best >= 3)
      {
        flags |= u8(0x80 >> bit);
        const int d = best_dist - 1;
        if (best <= 0x10)
        {
          out.push_back(u8((best - 1) << 4 | d >> 8));
          out.push_back(u8(d));
        }
        else if (best <= 0x110)
        {
          const int l = best - 0x11;
          out.push_back(u8(l >> 4));
          out.push_back(u8((l & 0xF) << 4 | d >> 8));
          out.push_back(u8(d));
        }
        else
        {
          const int l = best - 0x111;
          out.push_back(u8(0x10 | l >> 12));
          out.push_back(u8(l >> 4));
          out.push_back(u8((l & 0xF) << 4 | d >> 8));
          out.push_back(u8(d));
        }
        for (int k = 0; k < best; ++k)
          insert(i + k);
        i += best;
      }
      else
      {
        out.push_back(src[i]);
        insert(i);
        ++i;
      }
    }
    out[flag_at] = flags;
  }
  return out;
}

std::vector<u8> BuildFile(const std::vector<u8>& body, u64 os_time)
{
  constexpr u32 PAYLOAD_PAD = 0x34;
  std::vector<u8> raw(PAYLOAD_PAD, 0);
  raw.insert(raw.end(), body.begin(), body.end());
  const std::vector<u8> comp = Lz11(raw);
  std::vector<u8> file(0x20, 0);
  Put64(file, 0x08, os_time);
  Put32(file, 0x10, 0xDEADBEEF);
  file[0x14] = 0x21;
  file[0x15] = 0x02;
  file[0x16] = 0x00;
  file[0x17] = 0xDB;
  Put32(file, 0x18, static_cast<u32>(raw.size()));
  Put32(file, 0x1C, static_cast<u32>(comp.size()));
  file.insert(file.end(), comp.begin(), comp.end());
  Put32(file, 0x10, Common::ComputeCRC32(file.data(), file.size()));
  file.resize((file.size() + 0x1F) & ~size_t(0x1F), 0);
  return file;
}

std::string ReplayFolder()
{
  return ReplayDir().string();
}

namespace
{
void MoveTree(const std::filesystem::path& from, const std::filesystem::path& to)
{
  std::error_code ec;
  if (!std::filesystem::exists(to, ec))
  {
    std::filesystem::create_directories(to.parent_path(), ec);
    std::filesystem::rename(from, to, ec);
    if (!ec)
      return;
    ec.clear();
  }
  std::filesystem::create_directories(to, ec);
  std::vector<std::filesystem::directory_entry> children;
  for (const auto& entry : std::filesystem::directory_iterator(from, ec))
    children.push_back(entry);
  for (const auto& child : children)
  {
    const std::filesystem::path target = to / child.path().filename();
    if (child.is_directory(ec))
      MoveTree(child.path(), target);
    else if (!std::filesystem::exists(target, ec))
      std::filesystem::rename(child.path(), target, ec);
  }
  std::filesystem::remove(from, ec);
}
}

void MoveOldReplays()
{
  const std::filesystem::path root = ReplayDir();
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec))
    return;
  std::vector<std::filesystem::path> years;
  for (const auto& entry : std::filesystem::directory_iterator(root, ec))
  {
    const std::string name = entry.path().filename().string();
    if (entry.is_directory(ec) && name.size() == 4 &&
        std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; }))
    {
      years.push_back(entry.path());
    }
  }
  for (const auto& year : years)
    MoveTree(year, root / "Friends" / year.filename());
}
}
