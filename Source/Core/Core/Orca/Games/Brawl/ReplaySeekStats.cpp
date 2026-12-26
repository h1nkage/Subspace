// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplaySeekStats.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <xxh3.h>
#include <zstd.h>

#include "Common/CommonTypes.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Orca::UX::ReplaySeekStats
{
namespace
{
constexpr std::array<int, 3> SPACINGS{60, 120, 300};
constexpr std::size_t PAGE = 4096;
constexpr int PACK_LEVEL = 3;

struct Range
{
  std::size_t start;
  std::size_t end;
};

constexpr std::array<Range, 1> MEM1_LEFT_OUT{{{0x005D1E60, 0x00611F60}}};
constexpr std::array<Range, 4> MEM2_LEFT_OUT{{{0x00260000, 0x00273000},
                                              {0x0027C000, 0x0028F000},
                                              {0x00DFF000, 0x00E08000},
                                              {0x00E0A000, 0x00E13000}}};

enum Region : std::size_t
{
  REGION_MEM1,
  REGION_MEM2,
  REGION_FIFO,
  REGION_SOUND,
  REGION_COUNT,
};

struct Totals
{
  int marks = 0;
  u64 kept = 0;
  u64 left_out = 0;
  u64 state = 0;
  u64 largest = 0;
  double pack_ms = 0;
};

struct Spacing
{
  std::vector<u64> hashes;
  Totals totals;
};

std::array<Spacing, SPACINGS.size()> s_spacings;
u64 s_start_packed = 0;
int s_captures = 0;
double s_capture_ms = 0;
double s_hash_ms = 0;
bool s_started = false;
bool s_finished = false;
std::vector<u8> s_scratch;

using Time = std::chrono::steady_clock::time_point;

Time Now()
{
  return std::chrono::steady_clock::now();
}

double MsSince(Time from)
{
  return std::chrono::duration<double, std::milli>(Now() - from).count();
}

const std::string& Folder()
{
  static const std::string folder = [] {
    const char* v = std::getenv("ORCA_TEST_REPLAY_SEEK_STATS");
    return std::string(v ? v : "");
  }();
  return folder;
}

std::size_t Packed(std::span<const u8> data)
{
  if (data.empty())
    return 0;
  s_scratch.resize(ZSTD_compressBound(data.size()));
  const std::size_t size =
      ZSTD_compress(s_scratch.data(), s_scratch.size(), data.data(), data.size(), PACK_LEVEL);
  return ZSTD_isError(size) ? 0 : size;
}

template <std::size_t N>
bool LeftOut(const std::array<Range, N>& ranges, std::size_t page_start)
{
  return std::ranges::any_of(ranges, [page_start](const Range& range) {
    return page_start >= range.start && page_start + PAGE <= range.end;
  });
}

void WriteFile(const std::string& name, std::span<const u8> data)
{
  std::error_code error;
  std::filesystem::create_directories(Folder(), error);
  File::IOFile out((std::filesystem::path(Folder()) / name).string(), "wb");
  if (!out || !out.WriteBytes(data.data(), data.size()))
    NOTICE_LOG_FMT(ROLLBACK, "Replay seek stats: couldn't write {}", name);
}

void AddHashes(std::span<const u8> memory, std::vector<u64>* hashes)
{
  for (std::size_t at = 0; at + PAGE <= memory.size(); at += PAGE)
    hashes->push_back(XXH3_64bits(memory.data() + at, PAGE));
}

void First(const Rollback::MachineImage& image, const std::vector<u64>& hashes,
           double capture_ms)
{
  WriteFile("fight0-pages.bin",
            {reinterpret_cast<const u8*>(hashes.data()), hashes.size() * sizeof(u64)});
  WriteFile("fight0-state.bin", image.state);
  WriteFile("fight0-l1.bin", image.l1_cache);
  const Time started = Now();
  const std::size_t mem1 = Packed(image.mem1);
  const std::size_t mem2 = Packed(image.mem2);
  const std::size_t state = Packed(image.state);
  const std::size_t l1 = Packed(image.l1_cache);
  s_start_packed = mem1 + mem2 + state + l1;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay seek stats: start capture_ms={:.1f} mem1_pages={} mem2_pages={} "
                 "mem1_raw={} mem2_raw={} state_raw={} l1_raw={} mem1_packed={} mem2_packed={} "
                 "state_packed={} l1_packed={} pack_ms={:.1f}",
                 capture_ms, image.mem1.size() / PAGE, image.mem2.size() / PAGE,
                 image.mem1.size(), image.mem2.size(), image.state.size(), image.l1_cache.size(),
                 mem1, mem2, state, l1, MsSince(started));
}

void Compare(const Rollback::MachineImage& image, const std::vector<u64>& hashes, int every,
             int fight_frame, std::size_t state_packed, Spacing* spacing)
{
  const Time started = Now();
  std::array<u64, REGION_COUNT> pages{};
  std::vector<u8> kept;
  std::vector<u8> left_out;
  const std::size_t mem1_pages = image.mem1.size() / PAGE;
  for (std::size_t index = 0; index < hashes.size() && index < spacing->hashes.size(); ++index)
  {
    if (hashes[index] == spacing->hashes[index])
      continue;
    const bool in_mem1 = index < mem1_pages;
    const std::size_t at = (in_mem1 ? index : index - mem1_pages) * PAGE;
    const bool out = in_mem1 ? LeftOut(MEM1_LEFT_OUT, at) : LeftOut(MEM2_LEFT_OUT, at);
    const u8* page = (in_mem1 ? image.mem1.data() : image.mem2.data()) + at;
    std::vector<u8>& buffer = out ? left_out : kept;
    buffer.insert(buffer.end(), page, page + PAGE);
    ++pages[in_mem1 ? (out ? REGION_FIFO : REGION_MEM1) : (out ? REGION_SOUND : REGION_MEM2)];
  }
  const std::size_t kept_packed = Packed(kept);
  const std::size_t left_out_packed = Packed(left_out);
  const double pack_ms = MsSince(started);
  Totals& totals = spacing->totals;
  ++totals.marks;
  totals.kept += kept_packed;
  totals.left_out += left_out_packed;
  totals.state += state_packed;
  totals.largest = std::max<u64>(totals.largest, kept_packed + left_out_packed + state_packed);
  totals.pack_ms += pack_ms;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay seek stats: mark every={} frame={} pack_ms={:.1f} mem1_pages={} "
                 "mem2_pages={} fifo_pages={} sound_pages={} kept={} left_out={} state={}",
                 every, fight_frame, pack_ms, pages[REGION_MEM1], pages[REGION_MEM2],
                 pages[REGION_FIFO], pages[REGION_SOUND], kept_packed, left_out_packed,
                 state_packed);
}
}

bool On()
{
  return !Folder().empty();
}

void Mark(Core::System& system, int fight_frame)
{
  if (!On() || s_finished || fight_frame < 0 || fight_frame % SPACINGS.front() != 0)
    return;
  Time started = Now();
  Rollback::MachineImage image;
  if (!Rollback::SnapshotRing::Capture(system, &image, false))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay seek stats: no capture at fight frame {}", fight_frame);
    return;
  }
  const double capture_ms = MsSince(started);
  started = Now();
  std::vector<u64> hashes;
  hashes.reserve((image.mem1.size() + image.mem2.size()) / PAGE);
  AddHashes(image.mem1, &hashes);
  AddHashes(image.mem2, &hashes);
  const double hash_ms = MsSince(started);
  if (!std::exchange(s_started, true))
  {
    First(image, hashes, capture_ms);
    for (Spacing& spacing : s_spacings)
      spacing.hashes = hashes;
    return;
  }
  ++s_captures;
  s_capture_ms += capture_ms;
  s_hash_ms += hash_ms;
  const std::size_t state_packed = Packed(image.state);
  for (std::size_t i = 0; i < SPACINGS.size(); ++i)
  {
    if (fight_frame % SPACINGS[i] != 0)
      continue;
    Compare(image, hashes, SPACINGS[i], fight_frame, state_packed, &s_spacings[i]);
    s_spacings[i].hashes = hashes;
  }
}

void Finish()
{
  if (!On() || s_finished)
    return;
  s_finished = true;
  const int captures = std::max(s_captures, 1);
  for (std::size_t i = 0; i < SPACINGS.size(); ++i)
  {
    const Totals& totals = s_spacings[i].totals;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay seek stats: summary every={} marks={} start_packed={} kept={} "
                   "left_out={} state={} largest_mark={} capture_ms_each={:.1f} "
                   "hash_ms_each={:.1f} pack_ms_each={:.1f}",
                   SPACINGS[i], totals.marks, s_start_packed, totals.kept, totals.left_out,
                   totals.state, totals.largest, s_capture_ms / captures, s_hash_ms / captures,
                   totals.pack_ms / std::max(totals.marks, 1));
    s_spacings[i].hashes = {};
  }
}
}
