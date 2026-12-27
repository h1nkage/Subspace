// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Diag.h"

#include <algorithm>
#include <functional>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#if defined(_M_X86_64)
#include <emmintrin.h>
#endif

#include "Common/CommonPaths.h"
#include "Common/Crypto/SHA1.h"
#include "Common/Version.h"
#include "Core/ConfigManager.h"
#include "Core/Orca/Games/Brawl/MatchBlock.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <cwchar>
#else
#include <ctime>
#include <filesystem>
#include <unistd.h>
// The process's environment, declared here at file level: inside the namespace below the name
// would mean a variable of our own, which nothing defines.
extern char** environ;
#endif

namespace Rollback::Diag
{
namespace
{
using Clock = std::chrono::steady_clock;

int EnvInt(const char* name, int fallback)
{
  const char* value = std::getenv(name);
  return value && *value ? std::atoi(value) : fallback;
}

const int s_frametime_from = EnvInt("ORCA_FRAMETIME", -1);
const bool s_keep_throttle = EnvInt("ORCA_THROTTLE", 0) != 0;
const bool s_snaptime = EnvInt("ORCA_SNAPTIME", 0) != 0;
const bool s_ntcopy = EnvInt("ORCA_NTCOPY", 0) != 0;
const int s_pagediff_from = EnvInt("ORCA_PAGEDIFF", -1);
const bool s_framesplit = EnvInt("ORCA_FRAMESPLIT", 0) != 0;
const int s_phasetimes_from = EnvInt("ORCA_PHASETIMES", -1);

constexpr std::array<const char*, LOGIC_PHASES> PHASE_NAMES{
    "Default",      "Begin",     "Anim",  "Update", "PreMapCorrection", "MapCorrection",
    "FixPosition",  "PreCollision", "Collision", "Catch", "Hit",        "Camera",
    "FixCamera",    "Effect",    "GameProc", "End"};

struct PhaseTimesState
{
  std::array<std::array<double, LOGIC_PHASES>, 2> ms{};
  std::array<u64, 2> runs{};
  bool counting = false;
  int phase = -1;
  bool replayed = false;
  Clock::time_point since{};
} s_phases;

struct ShadowTimesState
{
  std::array<double, 2> ms{};
  std::array<u64, 2> passes{};
  bool running = false;
  bool replayed = false;
  Clock::time_point since{};
} s_shadows;

std::array<std::array<u64, PAD_QUEUE_SLOTS + 1>, 2> s_pad_queue_steps{};

enum class DrawSiteKind
{
  Frame,
  TaskStart,
  TaskStop,
  Segment,
};

struct DrawSite
{
  u32 address;
  u32 word;
  DrawSiteKind kind;
  int pass;
  const char* label;
};

constexpr int DRAW_PASSES = 3;
constexpr std::array<const char*, DRAW_PASSES> DRAW_PASS_NAMES{"before drawing", "solid pass",
                                                               "see-through pass"};
constexpr std::size_t DRAW_TASKS_LOGGED = 16;

constexpr std::array<DrawSite, 19> DRAW_SITES{{
    {0x8002E79C, 0x9421FFE0, DrawSiteKind::Frame, 0, ""},
    {0x8002E804, 0x4E800421, DrawSiteKind::TaskStart, 0, ""},
    {0x8002E808, 0x7FE3FB78, DrawSiteKind::TaskStop, 0, ""},
    {0x8002E8A4, 0x4BFFF639, DrawSiteKind::TaskStart, 1, ""},
    {0x8002E8A8, 0x7FE3FB78, DrawSiteKind::TaskStop, 1, ""},
    {0x8002E8F4, 0x4BFFF5E9, DrawSiteKind::TaskStart, 2, ""},
    {0x8002E8F8, 0x7FE3FB78, DrawSiteKind::TaskStop, 2, ""},
    {0x8000E2BC, 0x48000861, DrawSiteKind::Segment, 0, "loupe texture and depth clears"},
    {0x8000E384, 0x4819E869, DrawSiteKind::Segment, 0, "view matrices (CalcView)"},
    {0x8000E38C, 0x4819E8D9, DrawSiteKind::Segment, 0, "gather visible (GatherDrawScnObj)"},
    {0x8000E394, 0x4819E9BD, DrawSiteKind::Segment, 0, "depth sort (ZSort)"},
    {0x8000E3A4, 0x4819EAF5, DrawSiteKind::Segment, 0, "draw commands (DrawOpaAndXlu)"},
    {0x8000E3A8, 0x837F038C, DrawSiteKind::Segment, 0, "after-draw callbacks"},
    {0x8000E408, 0x4804D431, DrawSiteKind::Segment, 0, "effects"},
    {0x8000E430, 0x4804D409, DrawSiteKind::Segment, 0, "effects"},
    {0x8000E458, 0x4804D3E1, DrawSiteKind::Segment, 0, "effects"},
    {0x8000E45C, 0x881F0399, DrawSiteKind::Segment, 0, "screen copies"},
    {0x8000E4C0, 0x4804F765, DrawSiteKind::Segment, 0, "screen effects (efScreen)"},
    {0x8000E4C4, 0x57A00DFC, DrawSiteKind::Segment, 0, "rest of the scene draw"},
}};

struct DrawTimesState
{
  std::array<u64, 2> frames{};
  std::map<std::string, std::array<double, 2 * DRAW_PASSES>> task_ms;
  std::map<std::string, std::array<double, 2>> segment_ms;
  bool task_open = false;
  int task_pass = 0;
  bool task_replayed = false;
  std::string task_name;
  Clock::time_point task_since{};
  const char* segment = nullptr;
  bool segment_replayed = false;
  Clock::time_point segment_since{};
  std::atomic<u64> dma_writes{0};
  std::atomic<u64> dma_blocks{0};
  std::atomic<u64> lock_writes{0};
} s_draw;

constexpr std::size_t PAGE = 4096;
constexpr std::size_t BUCKET = 1024 * 1024;
constexpr std::array<int, 3> GAPS{1, 2, 4};

double Ms(Clock::time_point from, Clock::time_point to)
{
  return std::chrono::duration<double, std::milli>(to - from).count();
}

void CloseDrawSegment(Clock::time_point now)
{
  if (!s_draw.segment)
    return;
  if (s_phases.counting)
    s_draw.segment_ms[s_draw.segment][s_draw.segment_replayed] += Ms(s_draw.segment_since, now);
  s_draw.segment = nullptr;
}

template <typename T>
std::string Describe(std::vector<T> v)
{
  if (v.empty())
    return "no samples";
  std::sort(v.begin(), v.end());
  double sum = 0;
  for (const T x : v)
    sum += static_cast<double>(x);
  const auto at = [&](std::size_t i) { return static_cast<double>(v[i]); };
  return fmt::format("mean {:.2f} p50 {:.1f} p90 {:.1f} p99 {:.1f} max {:.1f}", sum / v.size(),
                     at(v.size() / 2), at(v.size() * 9 / 10), at(v.size() * 99 / 100),
                     at(v.size() - 1));
}

struct FrameTimes
{
  std::vector<float> ms;
  Clock::time_point first{}, last{};
} s_frames;

struct SnapTimes
{
  double state = 0, mem1 = 0, mem2 = 0;
  int saves = 0;
  std::vector<float> port_saves, port_loads;
  double cow_state = 0, cow_protect = 0;
  int cow_saves = 0;
  std::vector<float> cow_faults, cow_recorded, cow_copied;
  bool cow_sampled = false;
  Rollback::Cow::Counters cow_last;
  std::vector<float> ring_loads, ring_load_blocks;
} s_snap;

struct SplitMark
{
  u32 address;
  const char* label;
  bool block;
};

constexpr std::array<SplitMark, 22> SPLIT_MARKS{{
    {0x80017350, "logic", false},
    {0x800173AC, "logic end", false},
    {0x800173C4, "801473A0", true},
    {0x800173C8, "8001B580", true},
    {0x800173CC, "8001B07C", true},
    {0x800173D4, "80030808", true},
    {0x800173E4, "8005A470", true},
    {0x800173F4, "800737E4", true},
    {0x800173FC, "80146950", true},
    {0x80017410, "801B5AC8", true},
    {0x80017414, "801F0248", true},
    {0x80017418, "801F3194", true},
    {0x8001741C, "80023AE4", true},
    {0x80017424, "8001A440", true},
    {0x8001742C, "8001B0E0", true},
    {0x80017434, "8001B244", true},
    {0x8001743C, "800374DC", true},
    {0x80017464, "8001789C", true},
    {0x8001746C, "80033480", true},
    {0x800174C8, "80076D00", true},
    {0x800174EC, "80023C70", true},
    {0x800174F4, "80036C5C", true},
}};

constexpr u64 SPLIT_LOG_FRAMES = 3600;

struct FrameSplitTimes
{
  std::array<std::map<u32, double>, 2> ms;
  std::array<u64, 2> frames{};
  bool started = false;
  u32 last = 0;
  bool last_replayed = false;
  Clock::time_point last_time{};
  u64 logged_at = 0;
} s_split;

void LogFrameSplit()
{
  for (const int replayed : {1, 0})
  {
    const u64 frames = s_split.frames[replayed];
    if (frames == 0)
      continue;
    const auto& ms = s_split.ms[replayed];
    const auto at = [&](u32 address) {
      const auto it = ms.find(address);
      return it == ms.end() ? 0.0 : it->second / static_cast<double>(frames);
    };
    double logic = at(FRAME_SPLIT_BOUNDARY_DONE);
    double block = 0;
    std::string calls;
    for (const SplitMark& mark : SPLIT_MARKS)
    {
      const double each = at(mark.address);
      if (!mark.block)
      {
        logic += each;
        continue;
      }
      block += each;
      calls += fmt::format("{}{} {:.3f}", calls.empty() ? "" : ", ", mark.label, each);
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag frame split, {} {} frames, ms per frame: logic {:.3f}, post-logic block "
                   "{:.3f}, boundary {:.3f}; post-logic calls: {}",
                   frames, replayed ? "replayed" : "shown", logic, block,
                   at(FRAME_SPLIT_BOUNDARY), calls);
  }
}

struct PageDiff
{
  struct Copy
  {
    int frame = -1;
    std::vector<u8> mem1, mem2;
  };
  std::deque<Copy> history;
  std::array<std::array<std::vector<int>, 2>, GAPS.size()> counts;
  std::vector<u64> mem1_buckets, mem2_buckets;
} s_pages;

int CountDirty(const u8* live, const std::vector<u8>& old, std::vector<u64>* buckets)
{
  int dirty = 0;
  for (std::size_t offset = 0; offset < old.size(); offset += PAGE)
  {
    const std::size_t length = std::min(PAGE, old.size() - offset);
    if (std::memcmp(live + offset, old.data() + offset, length) == 0)
      continue;
    ++dirty;
    if (buckets)
      ++(*buckets)[offset / BUCKET];
  }
  return dirty;
}

void SamplePages(Core::System& system, int frame)
{
  auto& memory = system.GetMemory();
  const u8* mem1 = memory.GetRAM();
  const u8* mem2 = memory.GetEXRAM();
  const std::size_t mem1_size = memory.GetRamSize();
  const std::size_t mem2_size = mem2 ? memory.GetExRamSize() : 0;
  if (s_pages.mem1_buckets.empty())
  {
    s_pages.mem1_buckets.resize((mem1_size + BUCKET - 1) / BUCKET);
    s_pages.mem2_buckets.resize((mem2_size + BUCKET - 1) / BUCKET);
  }
  for (std::size_t g = 0; g < GAPS.size() && frame >= s_pagediff_from; ++g)
  {
    const auto old = std::find_if(s_pages.history.begin(), s_pages.history.end(),
                                  [&](const auto& c) { return c.frame == frame - GAPS[g]; });
    if (old == s_pages.history.end())
      continue;
    s_pages.counts[g][0].push_back(
        CountDirty(mem1, old->mem1, g == 0 ? &s_pages.mem1_buckets : nullptr));
    if (mem2)
    {
      s_pages.counts[g][1].push_back(
          CountDirty(mem2, old->mem2, g == 0 ? &s_pages.mem2_buckets : nullptr));
    }
  }
  PageDiff::Copy copy;
  if (s_pages.history.size() >= GAPS.back())
  {
    copy = std::move(s_pages.history.back());
    s_pages.history.pop_back();
  }
  copy.frame = frame;
  copy.mem1.assign(mem1, mem1 + mem1_size);
  if (mem2)
    copy.mem2.assign(mem2, mem2 + mem2_size);
  s_pages.history.push_front(std::move(copy));
}

std::string TopBuckets(const std::vector<u64>& buckets, u32 base)
{
  u64 total = 0;
  for (const u64 b : buckets)
    total += b;
  if (total == 0)
    return "none";
  std::vector<std::size_t> order(buckets.size());
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  std::sort(order.begin(), order.end(), [&](auto a, auto b) { return buckets[a] > buckets[b]; });
  std::string out;
  for (std::size_t i = 0; i < std::min<std::size_t>(8, order.size()) && buckets[order[i]]; ++i)
  {
    out += fmt::format("{}{:08x} {:.1f}%", out.empty() ? "" : ", ",
                       base + static_cast<u32>(order[i] * BUCKET),
                       100.0 * static_cast<double>(buckets[order[i]]) / static_cast<double>(total));
  }
  return out;
}
}

bool KeepThrottle()
{
  return s_keep_throttle;
}

bool SnapTime()
{
  return s_snaptime;
}

void OnFirstPassBoundary(Core::System& system, int frame)
{
  if (s_phasetimes_from >= 0 && frame >= s_phasetimes_from)
    s_phases.counting = true;
  if (s_frametime_from >= 0 && frame >= s_frametime_from)
  {
    const auto now = Clock::now();
    if (frame == s_frametime_from)
      s_frames.first = now;
    else if (s_frames.last != Clock::time_point{})
      s_frames.ms.push_back(static_cast<float>(Ms(s_frames.last, now)));
    s_frames.last = now;
  }
  if (s_pagediff_from >= 0 && frame >= s_pagediff_from - GAPS.back())
    SamplePages(system, frame);
  if (s_snaptime && s_snap.cow_saves > 0)
  {
    const Rollback::Cow::Counters now = Rollback::Cow::GetCounters();
    if (s_snap.cow_sampled && (s_frametime_from < 0 || frame > s_frametime_from))
    {
      s_snap.cow_faults.push_back(static_cast<float>(now.faults - s_snap.cow_last.faults));
      s_snap.cow_recorded.push_back(
          static_cast<float>(now.pages_recorded - s_snap.cow_last.pages_recorded));
      s_snap.cow_copied.push_back(
          static_cast<float>(now.pages_copied - s_snap.cow_last.pages_copied));
    }
    s_snap.cow_last = now;
    s_snap.cow_sampled = true;
  }
}

bool FrameSplit()
{
  return s_framesplit;
}

bool PhaseTimes()
{
  return s_phasetimes_from >= 0;
}

void PhaseMark(int phase)
{
  if (s_phasetimes_from < 0)
    return;
  const Clock::time_point now = Clock::now();
  if (s_phases.phase >= 0 && s_phases.counting)
    s_phases.ms[s_phases.replayed][s_phases.phase] += Ms(s_phases.since, now);
  if (phase < 0 || phase >= LOGIC_PHASES)
  {
    if (s_phases.phase >= 0 && s_phases.counting)
      ++s_phases.runs[s_phases.replayed];
    s_phases.phase = -1;
    return;
  }
  s_phases.phase = phase;
  s_phases.replayed = Rollback::IsResimulating();
  s_phases.since = Clock::now();
}

void ShadowMark(bool start)
{
  if (s_phasetimes_from < 0)
    return;
  const Clock::time_point now = Clock::now();
  if (start)
  {
    s_shadows.running = true;
    s_shadows.replayed = Rollback::IsResimulating();
    s_shadows.since = now;
    return;
  }
  if (!s_shadows.running)
    return;
  s_shadows.running = false;
  if (!s_phases.counting)
    return;
  s_shadows.ms[s_shadows.replayed] += Ms(s_shadows.since, now);
  ++s_shadows.passes[s_shadows.replayed];
}

void PadQueueMark(int readings)
{
  if (s_phasetimes_from < 0 || !s_phases.counting)
    return;
  ++s_pad_queue_steps[Rollback::IsResimulating()][std::clamp(readings, 0, PAD_QUEUE_SLOTS)];
}

const std::vector<DrawHookSite>& DrawHookSites()
{
  static const std::vector<DrawHookSite> sites = [] {
    std::vector<DrawHookSite> out;
    for (const DrawSite& site : DRAW_SITES)
      out.push_back({site.address, site.word, site.kind == DrawSiteKind::TaskStart});
    return out;
  }();
  return sites;
}

void DrawMark(u32 address, const std::string& task_name)
{
  if (s_phasetimes_from < 0)
    return;
  const Clock::time_point now = Clock::now();
  const auto site = std::ranges::find(DRAW_SITES, address, &DrawSite::address);
  if (site == DRAW_SITES.end())
    return;
  const bool replayed = Rollback::IsResimulating();
  switch (site->kind)
  {
  case DrawSiteKind::Frame:
    if (s_phases.counting)
      ++s_draw.frames[replayed];
    break;
  case DrawSiteKind::TaskStart:
    CloseDrawSegment(now);
    s_draw.task_open = true;
    s_draw.task_pass = site->pass;
    s_draw.task_replayed = replayed;
    s_draw.task_name = task_name;
    s_draw.task_since = Clock::now();
    break;
  case DrawSiteKind::TaskStop:
    if (!s_draw.task_open || s_draw.task_pass != site->pass)
      break;
    CloseDrawSegment(now);
    s_draw.task_open = false;
    if (s_phases.counting)
    {
      s_draw.task_ms[s_draw.task_name][s_draw.task_replayed * DRAW_PASSES + site->pass] +=
          Ms(s_draw.task_since, now);
    }
    break;
  case DrawSiteKind::Segment:
    CloseDrawSegment(now);
    s_draw.segment = site->label;
    s_draw.segment_replayed = replayed;
    s_draw.segment_since = Clock::now();
    break;
  }
}

void NoteLockedCacheWrite(bool dma, u32 blocks)
{
  if (s_phasetimes_from < 0 || !s_phases.counting)
    return;
  if (dma)
  {
    s_draw.dma_writes.fetch_add(1, std::memory_order_relaxed);
    s_draw.dma_blocks.fetch_add(blocks, std::memory_order_relaxed);
  }
  else
  {
    s_draw.lock_writes.fetch_add(1, std::memory_order_relaxed);
  }
}

const std::vector<TraceSite>& TraceSites()
{
  static const std::vector<TraceSite> sites{
      {0x80029438, 0x9421FAD0, 'P', false},
      {0x80017618, 0x9421FFE0, 'L', false},
      {0x801F1D24, 0x2C040000, 'C', true},
      {0x8000E214, 0x9421FFD0, 'R', false},
      {0x801F08D8, 0x9421FFE0, 'Y', true},
      {0x80023C70, 0x9421FFF0, 'E', false},
  };
  return sites;
}

namespace
{
constexpr u64 TRACE_FLUSH_EVERY = 256;

struct FrameTrace
{
  std::mutex mutex;
  File::IOFile file;
  std::chrono::steady_clock::time_point start;
  u64 lines = 0;
};

FrameTrace& TraceState()
{
  static FrameTrace* const trace = [] {
    auto* created = new FrameTrace();
    const char* path = std::getenv("ORCA_FRAME_TRACE");
    if (path && *path)
      created->file.Open(path, "w");
    created->start = std::chrono::steady_clock::now();
    return created;
  }();
  return *trace;
}
}

bool FrameTraceOn()
{
  return TraceState().file.IsOpen();
}

void TraceEvent(char kind, u64 ticks, u32 arg)
{
  FrameTrace& trace = TraceState();
  if (!trace.file.IsOpen())
    return;
  const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - trace.start)
                          .count();
  const std::string line = fmt::format("{} {} {} {:x}\n", kind, micros, ticks, arg);
  std::lock_guard lock(trace.mutex);
  trace.file.WriteBytes(line.data(), line.size());
  if (++trace.lines % TRACE_FLUSH_EVERY == 0)
    trace.file.Flush();
}

namespace
{
std::atomic<u64> s_hidden_frames{0};
std::array<std::atomic<u64>, 3> s_hidden_draws{};
}

void NoteHiddenFrame()
{
  s_hidden_frames.fetch_add(1, std::memory_order_relaxed);
}

void NoteHiddenDraw(HiddenDraw kind)
{
  s_hidden_draws[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed);
}

void LogResimHide()
{
  const u64 frames = s_hidden_frames.load(std::memory_order_relaxed);
  if (frames == 0)
    return;
  const double per = static_cast<double>(frames);
  const auto draws = [per](HiddenDraw kind) {
    return static_cast<double>(
               s_hidden_draws[static_cast<std::size_t>(kind)].load(std::memory_order_relaxed)) /
           per;
  };
  NOTICE_LOG_FMT(ROLLBACK,
                 "Resim hide: {} re-run frames hid the scene; per hidden frame {:.2f} layer draws, "
                 "{:.2f} shadow passes, {:.2f} texture copies skipped",
                 frames, draws(HiddenDraw::Layer), draws(HiddenDraw::Shadow),
                 draws(HiddenDraw::Copy));
}

void LogDrawTimes()
{
  for (const int replayed : {1, 0})
  {
    const u64 frames = s_draw.frames[replayed];
    if (frames == 0)
      continue;
    const double per = static_cast<double>(frames);
    std::array<double, DRAW_PASSES> pass_ms{};
    std::vector<std::pair<double, const std::string*>> order;
    for (const auto& [name, ms] : s_draw.task_ms)
    {
      double total = 0;
      for (int pass = 0; pass < DRAW_PASSES; ++pass)
      {
        pass_ms[pass] += ms[replayed * DRAW_PASSES + pass] / per;
        total += ms[replayed * DRAW_PASSES + pass] / per;
      }
      if (total > 0)
        order.emplace_back(total, &name);
    }
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag draw from frame {}, {} {} frames, ms per frame: {} {:.3f}, {} {:.3f}, "
                   "{} {:.3f}",
                   s_phasetimes_from, frames, replayed ? "re-run" : "first-run", DRAW_PASS_NAMES[0],
                   pass_ms[0], DRAW_PASS_NAMES[1], pass_ms[1], DRAW_PASS_NAMES[2], pass_ms[2]);
    std::string tasks;
    for (std::size_t i = 0; i < order.size() && i < DRAW_TASKS_LOGGED; ++i)
    {
      const auto& ms = s_draw.task_ms[*order[i].second];
      tasks += fmt::format("{}{} {:.3f} ({:.3f}/{:.3f}/{:.3f})", tasks.empty() ? "" : "; ",
                           *order[i].second, order[i].first,
                           ms[replayed * DRAW_PASSES] / per, ms[replayed * DRAW_PASSES + 1] / per,
                           ms[replayed * DRAW_PASSES + 2] / per);
    }
    NOTICE_LOG_FMT(ROLLBACK, "Diag draw by task, {} frames, ms per frame (before/solid/see-through): {}",
                   replayed ? "re-run" : "first-run", tasks);
    std::string segments;
    for (const auto& [label, ms] : s_draw.segment_ms)
    {
      if (ms[replayed] > 0)
        segments += fmt::format("{}{} {:.3f}", segments.empty() ? "" : ", ", label, ms[replayed] / per);
    }
    NOTICE_LOG_FMT(ROLLBACK, "Diag draw inside the scene's see-through pass, {} frames, ms per frame: {}",
                   replayed ? "re-run" : "first-run", segments);
  }
  const u64 all_frames = s_draw.frames[0] + s_draw.frames[1];
  if (all_frames > 0)
  {
    const double per = static_cast<double>(all_frames);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag locked cache, per frame: {:.1f} DMA register writes ({:.1f} blocks of 32 "
                   "bytes), {:.1f} lock register writes",
                   s_draw.dma_writes.load() / per, s_draw.dma_blocks.load() / per,
                   s_draw.lock_writes.load() / per);
  }
}

void LogPhaseTimes()
{
  LogDrawTimes();
  for (const int replayed : {1, 0})
  {
    std::string each;
    u64 steps = 0;
    for (int readings = 0; readings <= PAD_QUEUE_SLOTS; ++readings)
    {
      steps += s_pad_queue_steps[replayed][readings];
      each += fmt::format("{}{} waiting on {} steps", each.empty() ? "" : ", ", readings,
                          s_pad_queue_steps[replayed][readings]);
    }
    if (steps == 0)
      continue;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag pad queue from frame {}, {} {} reads by the game, controller readings "
                   "waiting before each read: {}",
                   s_phasetimes_from, steps, replayed ? "re-run" : "first-run", each);
  }
  for (const int replayed : {1, 0})
  {
    const u64 passes = s_shadows.passes[replayed];
    if (passes == 0)
      continue;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag shadow pass from frame {}, {} passes on {} frames: {:.3f} ms each on the "
                   "main thread",
                   s_phasetimes_from, passes, replayed ? "re-run" : "first-run",
                   s_shadows.ms[replayed] / static_cast<double>(passes));
  }
  for (const int replayed : {1, 0})
  {
    const u64 runs = s_phases.runs[replayed];
    if (runs == 0)
      continue;
    double total = 0;
    std::string each;
    for (int phase = 0; phase < LOGIC_PHASES; ++phase)
    {
      const double ms = s_phases.ms[replayed][phase] / static_cast<double>(runs);
      total += ms;
      each += fmt::format("{}{} {:.3f}", each.empty() ? "" : ", ", PHASE_NAMES[phase], ms);
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag logic phases from frame {}, {} {} logic steps, ms per step: total {:.3f}; "
                   "{}",
                   s_phasetimes_from, runs, replayed ? "re-run" : "first-run", total, each);
  }
}

const std::vector<u32>& FrameSplitMarks()
{
  static const std::vector<u32> marks = [] {
    std::vector<u32> v;
    for (const SplitMark& mark : SPLIT_MARKS)
      v.push_back(mark.address);
    return v;
  }();
  return marks;
}

void FrameMark(u32 address)
{
  if (!s_framesplit)
    return;
  const Clock::time_point now = Clock::now();
  if (s_split.started)
    s_split.ms[s_split.last_replayed][s_split.last] += Ms(s_split.last_time, now);
  const bool replayed = Rollback::IsResimulating();
  if (address == FRAME_SPLIT_BOUNDARY_DONE)
  {
    ++s_split.frames[replayed];
    const u64 total = s_split.frames[0] + s_split.frames[1];
    if (total >= s_split.logged_at + SPLIT_LOG_FRAMES)
    {
      LogFrameSplit();
      s_split.logged_at = total;
    }
  }
  s_split.started = true;
  s_split.last = address;
  s_split.last_replayed = replayed;
  s_split.last_time = Clock::now();
}

void LogSummary()
{
  if (s_framesplit)
    LogFrameSplit();
  if (s_phasetimes_from >= 0)
    LogPhaseTimes();
  CostLog("whole run");
  if (!s_frames.ms.empty())
  {
    const auto& v = s_frames.ms;
    const double wall = Ms(s_frames.first, s_frames.last) / 1000.0;
    const auto over = [&](float limit) { return std::count_if(v.begin(), v.end(), [&](float x) { return x > limit; }); };
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag frame times from frame {}: {} frames in {:.1f} s ({:.1f} fps), ms {}, "
                   ">16.7 ms {}, >33 ms {}, >50 ms {}",
                   s_frametime_from, v.size(), wall, v.size() / wall, Describe(v), over(16.7f),
                   over(33.334f), over(50.f));
  }
  if (s_snap.saves > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag snapshot saves ({} copy): {}, state {:.2f} ms, MEM1 {:.2f} ms, MEM2 {:.2f} ms",
                   s_ntcopy ? "non-temporal" : "plain", s_snap.saves, s_snap.state / s_snap.saves,
                   s_snap.mem1 / s_snap.saves, s_snap.mem2 / s_snap.saves);
  }
  if (s_snap.cow_saves > 0)
  {
    const Rollback::Cow::Counters c = Rollback::Cow::GetCounters();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag copy-on-write snapshots ({} KB pages): {} saves, state {:.3f} ms, "
                   "save {:.3f} ms; per frame: faults {}; pages recorded by faults {}; hot pages "
                   "copied {}; {} mapping changes",
                   Rollback::Cow::PageSize() / 1024, s_snap.cow_saves,
                   s_snap.cow_state / s_snap.cow_saves, s_snap.cow_protect / s_snap.cow_saves,
                   Describe(s_snap.cow_faults), Describe(s_snap.cow_recorded),
                   Describe(s_snap.cow_copied), c.remaps);
  }
  if (!s_snap.ring_loads.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Diag ring loads: {}, ms {}; 4 KB blocks restored {}",
                   s_snap.ring_loads.size(), Describe(s_snap.ring_loads),
                   Describe(s_snap.ring_load_blocks));
  }
  if (!s_snap.port_saves.empty() || !s_snap.port_loads.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Diag session port: {} saves, ms {}; {} loads, ms {}",
                   s_snap.port_saves.size(), Describe(s_snap.port_saves), s_snap.port_loads.size(),
                   Describe(s_snap.port_loads));
  }
  for (std::size_t g = 0; g < GAPS.size(); ++g)
  {
    if (s_pages.counts[g][0].empty())
      continue;
    NOTICE_LOG_FMT(ROLLBACK, "Diag dirty 4 KB pages vs {} frame(s) earlier, {} frames: MEM1 {}; MEM2 {}",
                   GAPS[g], s_pages.counts[g][0].size(), Describe(s_pages.counts[g][0]),
                   Describe(s_pages.counts[g][1]));
  }
  if (!s_pages.counts[0][0].empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Diag dirty pages by 1 MB (1-frame gap): MEM1 {}; MEM2 {}",
                   TopBuckets(s_pages.mem1_buckets, 0x80000000u),
                   TopBuckets(s_pages.mem2_buckets, 0x90000000u));
  }
}

void CopyRam(std::vector<u8>* dst, const u8* src, std::size_t size)
{
#if defined(_M_X86_64)
  if (s_ntcopy)
  {
    dst->resize(size);
    u8* const out = dst->data();
    const std::size_t head =
        std::min(size, (16 - (reinterpret_cast<std::uintptr_t>(out) & 15)) & std::size_t{15});
    std::memcpy(out, src, head);
    std::size_t i = head;
    for (; i + 64 <= size; i += 64)
    {
      const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16));
      const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 32));
      const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 48));
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i), a);
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i + 16), b);
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i + 32), c);
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i + 48), d);
    }
    std::memcpy(out + i, src + i, size - i);
    _mm_sfence();
    return;
  }
#endif
  dst->assign(src, src + size);
}

void AddSnapshotSave(double state_ms, double mem1_ms, double mem2_ms)
{
  s_snap.state += state_ms;
  s_snap.mem1 += mem1_ms;
  s_snap.mem2 += mem2_ms;
  ++s_snap.saves;
}

void AddCowSave(double state_ms, double protect_ms)
{
  s_snap.cow_state += state_ms;
  s_snap.cow_protect += protect_ms;
  ++s_snap.cow_saves;
}

void AddRingLoad(double ms, std::size_t changed_blocks)
{
  s_snap.ring_loads.push_back(static_cast<float>(ms));
  s_snap.ring_load_blocks.push_back(static_cast<float>(changed_blocks));
}

void AddPortSave(double ms)
{
  s_snap.port_saves.push_back(static_cast<float>(ms));
}

namespace
{
struct JitCodeWord
{
  u32 word = 0;
  u32 clears = 0;
  bool guest = false;
  bool forced = false;
};
FILE* const s_jit_code_file = [] {
  const char* path = std::getenv("ORCA_JITCODE_LOG");
  return path && *path ? std::fopen(path, "w") : nullptr;
}();
std::unordered_map<u32, JitCodeWord> s_jit_words;
std::unordered_map<u32, std::vector<std::pair<u32, u32>>> s_jit_block_words;
u32 s_jit_clears = 0;
int s_jit_frame = 0;

std::optional<u32> RamWord(Memory::MemoryManager& memory, u32 address)
{
  const u32 physical = address & 0x3FFFFFFF;
  if (physical <= memory.GetRamSizeReal() - 4)
    return Common::swap32(memory.GetRAM() + physical);
  const u32 offset = physical & 0x0FFFFFFF;
  if (memory.GetEXRAM() && (physical >> 28) == 1 && memory.GetExRamSizeReal() >= 4 &&
      offset <= memory.GetExRamSizeReal() - 4)
  {
    return Common::swap32(memory.GetEXRAM() + offset);
  }
  return std::nullopt;
}

std::optional<u32> FetchWord(Memory::MemoryManager& memory, u32 address)
{
  const std::optional<u32> ram = RamWord(memory, address);
  if (!ram)
    return std::nullopt;
  return Orca::KeptInstruction(address & 0x3FFFFFFF, *ram);
}
}

const bool g_jit_code_log = s_jit_code_file != nullptr;
static int s_jit_blocks_compiled = 0;

void JitCodeSetFrame(int frame)
{
  if (s_jit_code_file && s_jit_blocks_compiled > 0)
  {
    std::fprintf(s_jit_code_file, "%d compiled %d\n", s_jit_frame, s_jit_blocks_compiled);
    s_jit_blocks_compiled = 0;
  }
  s_jit_frame = frame;
  if (s_jit_code_file && frame % 60 == 0)
    std::fflush(s_jit_code_file);
}

void JitCodeCompiled(u32 block_start, const std::vector<std::pair<u32, u32>>& words)
{
  if (!s_jit_code_file)
    return;
  ++s_jit_blocks_compiled;
  auto& memory = Core::System::GetInstance().GetMemory();
  for (const auto& [address, word] : words)
  {
    const std::optional<u32> in_ram = FetchWord(memory, address);
    if (!in_ram)
      continue;
    const u32 ram = *in_ram;
    auto [it, fresh] = s_jit_words.try_emplace(address);
    JitCodeWord& w = it->second;
    if (!fresh && w.word != word)
    {
      const char* why = w.guest  ? "guest" :
                        w.forced ? "forced" :
                        w.clears != s_jit_clears ? "clear" :
                                                   "none";
      std::fprintf(s_jit_code_file, "%d chg %08x %08x %08x %08x %s %08x\n", s_jit_frame, address,
                   w.word, word, ram, why, block_start);
    }
    if (word != ram)
    {
      std::fprintf(s_jit_code_file, "%d stale %08x %08x %08x %08x - %08x\n", s_jit_frame, address,
                   w.word, word, ram, block_start);
    }
    w = {word, s_jit_clears, false, false};
  }
  s_jit_block_words[block_start] = words;
}

void JitCodeCensus(const Core::CPUThreadGuard& guard, const char* why)
{
  if (!s_jit_code_file)
    return;
  Core::System& system = guard.GetSystem();
  auto& memory = system.GetMemory();
  std::map<u32, std::pair<u32, u32>> stale;
  std::size_t blocks = 0;
  system.GetJitInterface().RunOnBlocks(guard, [&](const JitBlock& block) {
    ++blocks;
    const auto it = s_jit_block_words.find(block.effectiveAddress);
    if (it == s_jit_block_words.end())
      return;
    for (const auto& [address, word] : it->second)
    {
      if (const std::optional<u32> ram = FetchWord(memory, address); ram && *ram != word)
        stale[address] = {word, *ram};
    }
  });
  for (const auto& [address, words] : stale)
  {
    std::fprintf(s_jit_code_file, "%d stalecode %08x %08x %08x %s\n", s_jit_frame, address,
                 words.first, words.second, why);
  }
  std::fprintf(s_jit_code_file, "%d census %s: %zu blocks, %zu words compiled other than RAM\n",
               s_jit_frame, why, blocks, stale.size());
  std::fflush(s_jit_code_file);
}

void JitCodeInvalidated(u32 address, u32 length, bool forced)
{
  if (!s_jit_code_file || length == 0)
    return;
  const u64 end = static_cast<u64>(address) + length;
  if (length <= 4096)
  {
    for (u64 a = address & ~3u; a < end; a += 4)
    {
      if (auto it = s_jit_words.find(static_cast<u32>(a)); it != s_jit_words.end())
        (forced ? it->second.forced : it->second.guest) = true;
    }
    return;
  }
  for (auto& [a, w] : s_jit_words)
  {
    if (a >= address && a < end)
      (forced ? w.forced : w.guest) = true;
  }
}

void JitCodeCleared(const char* why)
{
  if (!s_jit_code_file)
    return;
  ++s_jit_clears;
  std::fprintf(s_jit_code_file, "%d clear %s\n", s_jit_frame, why);
}

void JitCodeNote(const std::string& line)
{
  if (s_jit_code_file)
    std::fprintf(s_jit_code_file, "%d note %s\n", s_jit_frame, line.c_str());
}

void AddPortLoad(double ms)
{
  s_snap.port_loads.push_back(static_cast<float>(ms));
}

namespace
{
constexpr std::size_t CATCH_UP_PARTS = static_cast<std::size_t>(CatchUpPart::Count);
constexpr u64 CATCH_UP_LOG_EVERY = 1200;
std::array<std::atomic<u64>, CATCH_UP_PARTS> s_catch_up_ns{};

struct CatchUpBucket
{
  u64 frames = 0;
  double wall_ms = 0;
  double boundary_ms = 0;
  std::array<double, CATCH_UP_PARTS> part_ms{};
  u64 ticks = 0;
  u64 idle_ticks = 0;
};

struct CatchUpState
{
  bool was_catching = false;
  bool have_last = false;
  std::chrono::steady_clock::time_point last{};
  std::chrono::steady_clock::time_point started{};
  std::array<u64, CATCH_UP_PARTS> last_ns{};
  u64 last_ticks = 0;
  u64 last_idle = 0;
  u64 window_frames = 0;
  std::array<CatchUpBucket, 2> window{};
  std::array<CatchUpBucket, 2> total{};
};
CatchUpState s_catch_up;

void AddBucket(CatchUpBucket* into, const CatchUpBucket& from)
{
  into->frames += from.frames;
  into->wall_ms += from.wall_ms;
  into->boundary_ms += from.boundary_ms;
  for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
    into->part_ms[i] += from.part_ms[i];
  into->ticks += from.ticks;
  into->idle_ticks += from.idle_ticks;
}

std::string BucketText(const CatchUpBucket& b)
{
  if (b.frames == 0)
    return "none";
  const double n = static_cast<double>(b.frames);
  double parts = 0;
  for (const double ms : b.part_ms)
    parts += ms;
  const double guest = std::max(0.0, b.wall_ms - b.boundary_ms - parts);
  const double busy =
      b.ticks != 0 ? 100.0 * (1.0 - static_cast<double>(b.idle_ticks) / b.ticks) : 0.0;
  const auto part = [&b, n](CatchUpPart p) {
    return b.part_ms[static_cast<std::size_t>(p)] / n;
  };
  return fmt::format("{} frames, {:.0f}/s; ms per frame: wall {:.3f}, guest code {:.3f}, GPU "
                     "work on the CPU thread {:.3f}, waits for the GPU thread {:.3f}, sound "
                     "mixing {:.3f}, JIT compiling {:.3f}, boundary {:.3f}; emulated CPU busy "
                     "{:.1f}% of each frame",
                     b.frames, n * 1000.0 / std::max(b.wall_ms, 0.001), b.wall_ms / n, guest / n,
                     part(CatchUpPart::Gpu), part(CatchUpPart::GpuWait),
                     part(CatchUpPart::Sound), part(CatchUpPart::Jit), b.boundary_ms / n, busy);
}

void LogCatchUp(const char* what, const std::array<CatchUpBucket, 2>& buckets)
{
  CatchUpBucket all;
  for (const CatchUpBucket& b : buckets)
    AddBucket(&all, b);
  NOTICE_LOG_FMT(ROLLBACK, "Catch-up profile ({}): all {}", what, BucketText(all));
  NOTICE_LOG_FMT(ROLLBACK, "Catch-up profile ({}): fights {}", what, BucketText(buckets[1]));
  NOTICE_LOG_FMT(ROLLBACK, "Catch-up profile ({}): menus and other {}", what,
                 BucketText(buckets[0]));
}
}

bool CatchUpProfile()
{
  static const bool on = [] {
    const char* env = std::getenv("ORCA_TEST_CATCHUP_PROFILE");
    return env && std::strcmp(env, "1") == 0;
  }();
  return on;
}

void CatchUpAdd(CatchUpPart part, u64 nanoseconds)
{
  s_catch_up_ns[static_cast<std::size_t>(part)].fetch_add(nanoseconds, std::memory_order_relaxed);
}

void CatchUpBoundary(Core::System& system, bool catching, bool fight, double boundary_ms)
{
  if (!CatchUpProfile())
    return;
  CatchUpState& s = s_catch_up;
  const auto now = std::chrono::steady_clock::now();
  const u64 ticks = system.GetCoreTiming().GetTicks();
  const u64 idle = system.GetCoreTiming().GetIdleTicks();
  std::array<u64, CATCH_UP_PARTS> ns{};
  for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
    ns[i] = s_catch_up_ns[i].load(std::memory_order_relaxed);
  if (catching && s.was_catching && s.have_last)
  {
    CatchUpBucket frame;
    frame.frames = 1;
    frame.wall_ms = std::chrono::duration<double, std::milli>(now - s.last).count();
    frame.boundary_ms = boundary_ms;
    for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
      frame.part_ms[i] = static_cast<double>(ns[i] - s.last_ns[i]) / 1e6;
    frame.ticks = ticks > s.last_ticks ? ticks - s.last_ticks : 0;
    frame.idle_ticks = idle > s.last_idle ? std::min(idle - s.last_idle, frame.ticks) : 0;
    const std::size_t bucket = fight ? 1 : 0;
    AddBucket(&s.window[bucket], frame);
    AddBucket(&s.total[bucket], frame);
    if (++s.window_frames >= CATCH_UP_LOG_EVERY)
    {
      LogCatchUp("last 1200 frames", s.window);
      s.window = {};
      s.window_frames = 0;
    }
  }
  if (catching && !s.was_catching)
  {
    s.started = now;
    NOTICE_LOG_FMT(ROLLBACK, "Catch-up profile: catching up from here");
  }
  if (!catching && s.was_catching)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Catch-up profile: caught up after {:.1f} s",
                   std::chrono::duration<double>(now - s.started).count());
    LogCatchUp("whole catch-up", s.total);
    s.total = {};
    s.window = {};
    s.window_frames = 0;
  }
  s.was_catching = catching;
  s.have_last = true;
  s.last = now;
  s.last_ns = ns;
  s.last_ticks = ticks;
  s.last_idle = idle;
}

void CatchUpFinish()
{
  if (!CatchUpProfile())
    return;
  CatchUpState& s = s_catch_up;
  if (!s.was_catching)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Catch-up profile: ended while catching up, after {:.1f} s",
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - s.started)
                     .count());
  LogCatchUp("whole catch-up", s.total);
  s = {};
}

namespace
{
constexpr std::size_t COST_PARTS = static_cast<std::size_t>(CostPart::Count);
constexpr u64 COST_LOG_EVERY = 1200;
std::array<std::atomic<u64>, COST_PARTS> s_cost_ns{};
std::atomic<u64> s_cost_counts_saves{0};
std::atomic<u64> s_cost_counts_loads{0};
std::atomic<u64> s_cost_blocks{0};
std::atomic<u64> s_cost_code_kept{0};
std::atomic<u64> s_cost_code_erased{0};
// JIT stall diagnostics: where compiled blocks live, warm-up's share, guest invalidations.
enum BlockArea : std::size_t
{
  AREA_MAIN,  // the main program (DOL) and its data
  AREA_MEM1,  // MEM1 heaps: loaded modules (RELs)
  AREA_MEM2,
  AREA_WARM,  // compiled by JIT warm-up (any area)
  AREA_COUNT,
};
std::array<std::atomic<u64>, AREA_COUNT> s_cost_block_areas{};
std::atomic<bool> s_warm_compiling{false};
std::atomic<u64> s_guest_inval_kept{0};
std::atomic<u64> s_guest_inval_erased{0};
constexpr double JIT_STALL_MS = 5.0;
// Stall notes: fights and the rest are capped apart (menus used to use them all up), and frames
// whose compiling was mostly JIT warm-up's (budgeted, spare time) are only counted.
constexpr u64 FIGHT_STALL_NOTES = 60;
constexpr u64 FIGHT_STALL_EVERY = 50;
constexpr u64 OTHER_STALL_NOTES = 20;
constexpr u64 OTHER_STALL_EVERY = 100;
constexpr double WARM_FRAME_SHARE = 0.9;
struct StallCounts
{
  u64 fight = 0;
  u64 other = 0;
  u64 warm = 0;
};
StallCounts s_jit_stalls;        // whole run
StallCounts s_jit_stalls_match;  // this match
u64 s_jit_stalls_total = 0;      // numbering
// Blocks compiled this frame outside JIT warm-up (start addresses), for naming the code.
std::mutex s_frame_compiles_mutex;
std::vector<u32> s_frame_compiles;
constexpr std::size_t FRAME_COMPILES_MAX = 1 << 16;
constexpr u32 CODE_PAGE = 0x1000;
// In-fight compiling this match (outside warm-up), by 4 KB code page: early (the first
// EARLY_FIGHT_FRAMES fight frames) and later, with the JIT ms of those frames.
constexpr u64 EARLY_FIGHT_FRAMES = 1200;
struct FightCompiles
{
  u64 fight_frames = 0;
  std::array<u64, 2> blocks{};  // [early, later]
  std::array<double, 2> ms{};
  std::array<std::map<u32, u64>, 2> pages;
};
FightCompiles s_fight_compiles;

// Block life tracking (BlockGone): see Diag.h.
constexpr std::size_t RECOMPILE_KINDS = 10;
constexpr std::array<const char*, RECOMPILE_KINDS> RECOMPILE_NAMES{
    "new code (never compiled in this process)",
    "erased: guest invalidation, code changed",
    "erased: guest invalidation, erase-all path",
    "erased: rollback restore, code changed",
    "erased: whole cache cleared",
    "erased: other",
    "still cached under other CPU flags",
    "still cached with the same flags (lookup miss)",
    "new start inside code the JIT warm-up compiled",
    "new start inside code the game compiled"};
constexpr std::size_t KIND_NEW = 0, KIND_OTHER_FLAGS = 6, KIND_SAME_FLAGS = 7,
                      KIND_INSIDE_WARM = 8, KIND_INSIDE_GAME = 9;
// Words are kept only outside the main program (module code), to bound memory.
constexpr u32 KEEP_WORDS_FROM = 0x805B0000;
constexpr u32 COVER_BASE = 0x80000000;
constexpr u32 COVER_END = 0x81800000;
struct BlockRecord
{
  u32 flags = 0;
  bool by_warm = false;
  bool alive = false;
  BlockGone why = BlockGone::Other;
  u64 compiled_at = 0;
  u64 gone_at = 0;
  u32 range_address = 0;
  u32 range_length = 0;
  std::vector<std::pair<u32, u32>> words;  // the copy compiled last (module code only)
};
// Every MEM1 instruction word ever inside a compiled block, by who compiled it.
std::vector<bool> s_covered_warm, s_covered_game;
// Erased-then-recompiled in fights: are the words now the same as the erased copy's?
struct WordCompare
{
  u64 same = 0;       // every shared address holds the word the erased copy had
  u64 differ = 0;     // some words differ
  u64 no_words = 0;   // main program or nothing kept
};
// Loaded modules (from the link hooks): text start -> (end, id).
std::map<u32, std::pair<u32, u32>> s_module_text;
struct ModuleEvent
{
  bool open = false;
  bool unlink = false;
  u32 id = 0;
  u32 address = 0;
  u32 text_start = 0, text_end = 0;
  u64 boundary = 0;
  bool rerun = false;
  bool fight = false;
  // patched module id -> import sites rewritten in it
  std::map<u32, u64> patched;
  u64 sites = 0;
};
ModuleEvent s_module_event;
struct ModuleCounts
{
  std::array<u64, 2> links{}, unlinks{}, sites{};  // [outside fights, in fights]
  u64 logged = 0;
};
ModuleCounts s_module_counts;  // this match
bool s_last_fight = false;
constexpr u64 MODULE_EVENT_NOTES = 80;
struct GoneContext
{
  BlockGone why = BlockGone::Other;
  u32 address = 0;
  u32 length = 0;
};
thread_local GoneContext t_gone;
std::mutex s_blocks_mutex;
std::unordered_map<u32, BlockRecord> s_blocks;
u64 s_boundary_count = 0;
using RecompileCounts = std::array<u64, RECOMPILE_KINDS>;
RecompileCounts s_frame_kinds{};       // the game's own compiles this frame, by kind
RecompileCounts s_frame_kinds_warm{};  // of those, the earlier copy was the warm-up's
std::vector<std::string> s_frame_examples;
WordCompare s_frame_words;
struct FightRecompiles
{
  std::array<RecompileCounts, 2> kinds{};  // [early, later] fight frames
  std::array<RecompileCounts, 2> kinds_warm{};
  std::array<WordCompare, 2> words{};
  std::vector<std::string> examples;
};
FightRecompiles s_fight_recompiles;
constexpr std::size_t RECOMPILE_EXAMPLES = 25;

std::size_t KindOf(BlockGone why)
{
  switch (why)
  {
  case BlockGone::GuestChanged:
    return 1;
  case BlockGone::GuestInvalidated:
    return 2;
  case BlockGone::RestoreChanged:
    return 3;
  case BlockGone::Cleared:
    return 4;
  default:
    return 5;
  }
}

std::string RecompileCountsText(const RecompileCounts& kinds, const RecompileCounts& warm)
{
  std::string out;
  for (std::size_t k = 0; k < RECOMPILE_KINDS; ++k)
  {
    if (kinds[k] == 0)
      continue;
    out += fmt::format("{}{} {}", out.empty() ? "" : "; ", RECOMPILE_NAMES[k], kinds[k]);
    if (k != KIND_NEW)
      out += fmt::format(" ({} warm-up's)", warm[k]);
  }
  return out.empty() ? "none" : out;
}

std::string WordCompareText(const WordCompare& w)
{
  return fmt::format("erased copies' words now: same {}, differ {}, not kept {}", w.same, w.differ,
                     w.no_words);
}

std::string FightRecompilesText(const FightRecompiles& r)
{
  return fmt::format("first {} fight frames: {} ({}). After: {} ({})", EARLY_FIGHT_FRAMES,
                     RecompileCountsText(r.kinds[0], r.kinds_warm[0]), WordCompareText(r.words[0]),
                     RecompileCountsText(r.kinds[1], r.kinds_warm[1]), WordCompareText(r.words[1]));
}

// Module whose text holds `address` ("" if none known). Call with s_blocks_mutex held.
std::string ModuleOf(u32 address)
{
  auto it = s_module_text.upper_bound(address);
  if (it == s_module_text.begin())
    return {};
  --it;
  if (address >= it->second.first)
    return {};
  return fmt::format(" (module id {}, text +{:x})", it->second.second, address - it->first);
}

std::string ModuleCountsText(const ModuleCounts& c)
{
  return fmt::format("links {} outside fights, {} in fights; unlinks {} / {}; import sites "
                     "rewritten {} / {}",
                     c.links[0], c.links[1], c.unlinks[0], c.unlinks[1], c.sites[0], c.sites[1]);
}

// Logs the module event in progress. Call with s_blocks_mutex held.
void FlushModuleEvent()
{
  ModuleEvent& e = s_module_event;
  if (!e.open)
    return;
  e.open = false;
  const std::size_t f = e.fight ? 1 : 0;
  ++(e.unlink ? s_module_counts.unlinks : s_module_counts.links)[f];
  s_module_counts.sites[f] += e.sites;
  if (s_module_counts.logged++ >= MODULE_EVENT_NOTES)
    return;
  std::string patched;
  for (const auto& [id, sites] : e.patched)
    patched += fmt::format("{}id {} {}", patched.empty() ? "" : ", ", id, sites);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Module {} id {} at {:08x} (text {:08x}-{:08x}), boundary {}, {} {}: import "
                 "sites rewritten {} (by module patched: {})",
                 e.unlink ? "unlink" : "link", e.id, e.address, e.text_start, e.text_end,
                 e.boundary, e.rerun ? "re-run" : "first run",
                 e.fight ? "in a fight" : "outside fights", e.sites,
                 patched.empty() ? "none" : patched);
}

std::string TopPagesText(const std::map<u32, u64>& pages, std::size_t count)
{
  std::vector<std::pair<u64, u32>> sorted;
  sorted.reserve(pages.size());
  for (const auto& [page, blocks] : pages)
    sorted.emplace_back(blocks, page);
  std::sort(sorted.begin(), sorted.end(), std::greater<>());
  std::string out;
  for (std::size_t i = 0; i < std::min(count, sorted.size()); ++i)
    out += fmt::format("{}{:08x} {}", i ? ", " : "", sorted[i].second, sorted[i].first);
  return out.empty() ? "none" : out;
}

std::string FightCompilesText(const FightCompiles& c)
{
  return fmt::format(
      "{} fight frames; first {}: {} blocks, {:.1f} ms compiling; after: {} blocks, {:.1f} ms. "
      "Busiest 4 KB code pages (page blocks), first {}: {}; after: {}",
      c.fight_frames, EARLY_FIGHT_FRAMES, c.blocks[0], c.ms[0], c.blocks[1], c.ms[1],
      EARLY_FIGHT_FRAMES, TopPagesText(c.pages[0], 16), TopPagesText(c.pages[1], 8));
}

std::string StallCountsText(const StallCounts& c)
{
  return fmt::format("{} in fights, {} outside fights, {} more that were mostly JIT warm-up",
                     c.fight, c.other, c.warm);
}
// Host memory functions: [memcpy, __fill_mem] calls, bytes, fallbacks.
std::array<std::atomic<u64>, 2> s_host_mem_calls{};
std::array<std::atomic<u64>, 2> s_host_mem_bytes{};
std::array<std::atomic<u64>, 2> s_host_mem_fallbacks{};
struct HostMemMark
{
  std::array<u64, 2> calls{}, bytes{}, fallbacks{};
};
HostMemMark s_host_mem_window;
HostMemMark s_host_mem_report;
// Copy sizes: under 32 bytes, 32-255, 256-4095, 4096 and over. A Replace hook ends the compiled
// block it is called from, so for tiny copies it may cost more than it saves.
constexpr std::size_t SIZE_BUCKETS = 4;
constexpr std::array<const char*, SIZE_BUCKETS> SIZE_NAMES{"<32 B", "32-255 B", "256 B-4 KB",
                                                           ">=4 KB"};
std::array<std::array<std::atomic<u64>, SIZE_BUCKETS>, 2> s_host_mem_sizes{};
std::array<std::array<u64, SIZE_BUCKETS>, 2> s_host_mem_sizes_report{};
std::size_t SizeBucket(u32 bytes)
{
  return bytes < 32 ? 0 : bytes < 256 ? 1 : bytes < 4096 ? 2 : 3;
}
std::string HostMemSizesText(bool since_report)
{
  std::string out;
  for (std::size_t i = 0; i < 2; ++i)
  {
    out += i == 0 ? "memcpy " : "; __fill_mem ";
    for (std::size_t b = 0; b < SIZE_BUCKETS; ++b)
    {
      const u64 now = s_host_mem_sizes[i][b].load(std::memory_order_relaxed);
      out += fmt::format("{}{} {}", b ? ", " : "", SIZE_NAMES[b],
                         now - (since_report ? s_host_mem_sizes_report[i][b] : 0));
    }
  }
  return out;
}
void MarkHostMemSizesReported()
{
  for (std::size_t i = 0; i < 2; ++i)
    for (std::size_t b = 0; b < SIZE_BUCKETS; ++b)
      s_host_mem_sizes_report[i][b] = s_host_mem_sizes[i][b].load(std::memory_order_relaxed);
}
// Time spent checking code bytes on guest invalidations (KeepUnchangedCodeOn): all, and this match.
struct InvalCheck
{
  u64 calls = 0;
  u64 ns = 0;
  u64 max_ns = 0;
};
InvalCheck s_inval_check;
InvalCheck s_inval_check_match;
std::string InvalCheckText(const InvalCheck& c)
{
  return fmt::format("{} checks, {:.2f} ms in all, {:.3f} ms each, longest {:.2f} ms", c.calls,
                     c.ns / 1e6, c.calls ? c.ns / 1e6 / c.calls : 0.0, c.max_ns / 1e6);
}
// Emulated cycles of shown in-match frames, this match. Load frames (busy over 3x the median)
// are counted apart: one stage load is worth hundreds of frames and skewed the average.
struct FrameCycles
{
  u64 frames = 0;
  u64 busy = 0;
  u64 total = 0;
  u64 min_busy = 0;
  u64 max_busy = 0;
  std::vector<u64> busy_each;
};
FrameCycles s_frame_cycles;
constexpr std::size_t FRAME_CYCLES_KEPT = 1 << 16;
std::string FrameCyclesText(const FrameCycles& c)
{
  if (c.frames == 0)
    return "no shown in-match frames";
  std::vector<u64> sorted = c.busy_each;
  std::sort(sorted.begin(), sorted.end());
  const u64 median = sorted.empty() ? 0 : sorted[sorted.size() / 2];
  u64 load_frames = 0, load_busy = 0, typical_busy = 0;
  for (const u64 busy : sorted)
  {
    if (median != 0 && busy > 3 * median)
    {
      ++load_frames;
      load_busy += busy;
    }
    else
    {
      typical_busy += busy;
    }
  }
  const u64 typical_frames = sorted.size() - load_frames;
  return fmt::format(
      "{} shown in-match frames: busy (not idle) cycles median {}, average {} without load "
      "frames, fewest {}, most {}; {} load frames (busy over 3x the median) with {} busy cycles in "
      "all; {} busy cycles in all; {} cycles each including idle",
      c.frames, median, typical_frames ? typical_busy / typical_frames : 0, c.min_busy,
      c.max_busy, load_frames, load_busy, c.busy, c.total / c.frames);
}

// Slow frames in fights (wall over 16.7 ms), with the parts of each; the longest frame of the
// match. Notes: the first SLOW_NOTES, then every SLOW_EVERY-th.
constexpr u64 SLOW_NOTES = 60;
constexpr u64 SLOW_EVERY = 50;
struct SlowFrames
{
  u64 count = 0;
  double longest_ms = 0;
  std::string longest;
  // Frames over 16.7 ms that were mostly JIT warm-up compiling ahead (the hidden pre-fight
  // compile): counted here, not as slow.
  u64 warm = 0;
  double warm_longest_ms = 0;
};
SlowFrames s_slow_frames;  // this match
u64 s_slow_frames_run = 0;

// Waits for other seats' input this match: all, then 4 ms or more, 16 or more, 50 or more.
struct InputWaits
{
  u64 boundaries = 0;
  u64 waits = 0;
  std::array<u64, 3> over{};
  double ms = 0;
  double longest_ms = 0;
};
InputWaits s_input_waits;
std::string InputWaitsText(const InputWaits& w)
{
  return fmt::format("{} boundaries, {} waited ({:.0f} ms in all, longest {:.1f} ms): {} of 4 ms "
                     "or more, {} of 16 ms or more, {} of 50 ms or more",
                     w.boundaries, w.waits, w.ms, w.longest_ms, w.over[0], w.over[1], w.over[2]);
}

// Guest instructions the host memory functions stood in for, estimated from Brawl's loops
// (decomp __mem.c, rev 2 code): memcpy copies a byte per 4 instructions (lbzu, stbu, subic.,
// bne); __fill_mem fills 32 bytes per 10 in its main loop (8 stw, subic., bne), words at 3 per 4
// bytes, and bytes at 3 each.
u64 MemcpyInstructions(u32 n)
{
  return 8 + 4 * static_cast<u64>(n);
}
u64 FillInstructions(u32 n)
{
  if (n < 32)
    return 6 + 3 * static_cast<u64>(n);
  const u64 blocks = n / 32, words = (n % 32) / 4, bytes = n % 4;
  return 20 + 10 * blocks + 3 * words + 3 * bytes + 3 * 3;  // + up to 3 alignment bytes
}
std::array<std::atomic<u64>, 2> s_host_mem_instructions{};
std::array<u64, 2> s_host_mem_instructions_report{};

std::string SlowFramesText()
{
  const SlowFrames& s = s_slow_frames;
  const std::string warm =
      s.warm == 0 ? std::string{} :
                    fmt::format(" (not counted: {} JIT warm-up compile frame(s), longest {:.1f} ms)",
                                s.warm, s.warm_longest_ms);
  if (s.count == 0)
    return "slow frames in fights this match: none over 16.7 ms" + warm;
  return fmt::format("slow frames in fights this match: {} over 16.7 ms{}; longest {:.1f} ms: {}",
                     s.count, warm, s.longest_ms, s.longest);
}

// This match's estimate, per shown in-match frame when there are some.
std::string HostMemInstructionsText()
{
  std::array<u64, 2> n{};
  for (std::size_t i = 0; i < 2; ++i)
    n[i] = s_host_mem_instructions[i].load(std::memory_order_relaxed) -
           s_host_mem_instructions_report[i];
  const u64 frames = s_frame_cycles.frames;
  const double per = frames ? static_cast<double>(n[0] + n[1]) / static_cast<double>(frames) : 0;
  return fmt::format("host memory functions stood in for about {} guest instructions (memcpy {}, "
                     "__fill_mem {}; estimate from Brawl's loops), about {:.0f} per shown in-match "
                     "frame{}",
                     n[0] + n[1], n[0], n[1], per,
                     Orca::HostMemOn() ? "" : " (off: none)");
}
// Re-run frames that hid the scene, this match (LogResimHide keeps the run's total).
u64 s_hidden_frames_reported = 0;

BlockArea AreaOf(u32 address)
{
  constexpr u32 MAIN_PROGRAM_END = 0x805B0000;  // past the DOL's .sbss2 (symbols.txt)
  if (address >= 0x90000000)
    return AREA_MEM2;
  return address < MAIN_PROGRAM_END ? AREA_MAIN : AREA_MEM1;
}

std::string HostMemText(const HostMemMark& from, u64 frames)
{
  std::array<u64, 2> calls{}, bytes{}, fallbacks{};
  for (std::size_t i = 0; i < 2; ++i)
  {
    calls[i] = s_host_mem_calls[i].load(std::memory_order_relaxed) - from.calls[i];
    bytes[i] = s_host_mem_bytes[i].load(std::memory_order_relaxed) - from.bytes[i];
    fallbacks[i] = s_host_mem_fallbacks[i].load(std::memory_order_relaxed) - from.fallbacks[i];
  }
  const double n = frames ? static_cast<double>(frames) : 1.0;
  return fmt::format("memcpy {:.1f} calls, {:.0f} bytes per frame ({} fell back to guest code); "
                     "__fill_mem {:.1f} calls, {:.0f} bytes per frame ({} fell back)",
                     calls[0] / n, bytes[0] / n, fallbacks[0], calls[1] / n, bytes[1] / n,
                     fallbacks[1]);
}

HostMemMark HostMemNow()
{
  HostMemMark m;
  for (std::size_t i = 0; i < 2; ++i)
  {
    m.calls[i] = s_host_mem_calls[i].load(std::memory_order_relaxed);
    m.bytes[i] = s_host_mem_bytes[i].load(std::memory_order_relaxed);
    m.fallbacks[i] = s_host_mem_fallbacks[i].load(std::memory_order_relaxed);
  }
  return m;
}

struct CostBucket
{
  u64 frames = 0;
  double wall_ms = 0;
  double max_wall_ms = 0;
  double boundary_ms = 0;
  double throttle_ms = 0;
  double cpu_ms = 0;
  std::array<double, CATCH_UP_PARTS> catch_ms{};
  std::array<double, COST_PARTS> cost_ms{};
  u64 blocks = 0;
  u64 faults = 0;
  u64 saves = 0;
  u64 loads = 0;
  u64 over_budget = 0;
};

// [re-run][fight]
using CostBuckets = std::array<std::array<CostBucket, 2>, 2>;

struct CostState
{
  bool have_last = false;
  bool rerun = false;
  Clock::time_point last{};
  double last_slept_ms = 0;
  double last_cpu_ms = 0;
  std::array<u64, CATCH_UP_PARTS> last_catch{};
  std::array<u64, COST_PARTS> last_cost{};
  u64 last_blocks = 0;
  u64 last_faults = 0;
  u64 last_saves = 0;
  u64 last_loads = 0;
  std::array<u64, AREA_COUNT> last_areas{};
  u64 last_inval_kept = 0;
  u64 last_inval_erased = 0;
  u64 report_inval_kept = 0;
  u64 report_inval_erased = 0;
  u64 window_frames = 0;
  CostBuckets window{};
  CostBuckets total{};
  bool header_logged = false;
  // Dual core as it was during the match. Read once at the first boundary: the match-end report
  // is written after the session's settings are gone, when the setting reads false.
  bool dual_core = true;
  std::string header;
  // Counter values when the last per-match report was written: the next report counts from here.
  u64 report_loads = 0;
  u64 report_code_kept = 0;
  u64 report_code_erased = 0;
};
CostState s_cost;

double ThreadCpuMs()
{
#ifdef _WIN32
  FILETIME created, exited, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
    return 0;
  const auto as_u64 = [](const FILETIME& t) {
    return (static_cast<u64>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
  };
  return static_cast<double>(as_u64(kernel) + as_u64(user)) / 10000.0;
#else
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
    return 0;
  return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
#endif
}

// Other running processes with this executable's file name (0 if it cannot tell).
int OtherCopiesRunning(std::string* exe_name)
{
#ifdef _WIN32
  wchar_t path[MAX_PATH] = {};
  if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0)
    return 0;
  const wchar_t* name = path;
  for (const wchar_t* p = path; *p; ++p)
  {
    if (*p == L'\\' || *p == L'/')
      name = p + 1;
  }
  for (const wchar_t* p = name; *p; ++p)
    exe_name->push_back(*p < 128 ? static_cast<char>(*p) : '?');
  const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return 0;
  int others = 0;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  const DWORD self = GetCurrentProcessId();
  for (BOOL ok = Process32FirstW(snap, &entry); ok; ok = Process32NextW(snap, &entry))
  {
    if (entry.th32ProcessID != self && _wcsicmp(entry.szExeFile, name) == 0)
      ++others;
  }
  CloseHandle(snap);
  return others;
#else
  std::error_code ec;
  const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec)
    return 0;
  *exe_name = self.filename().string();
  int others = 0;
  for (const auto& entry : std::filesystem::directory_iterator("/proc", ec))
  {
    const std::string pid = entry.path().filename().string();
    if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos)
      continue;
    std::error_code link_ec;
    const auto exe = std::filesystem::read_symlink(entry.path() / "exe", link_ec);
    if (!link_ec && exe.filename() == self.filename() && pid != std::to_string(::getpid()))
      ++others;
  }
  return others;
#endif
}

void LogCostHeader()
{
  std::string exe;
  const int others = OtherCopiesRunning(&exe);
  const bool dual_core = Config::Get(Config::MAIN_CPU_THREAD);
  s_cost.dual_core = dual_core;
  s_cost.header = fmt::format(
      "{} other cop{} of {} running on this PC{}; {} core; video backend {}; {} hardware "
      "threads.",
      others, others == 1 ? "y" : "ies", exe.empty() ? "this program" : exe,
      others > 0 ? " (they compete for cores and the GPU: measure with one copy)" : "",
      dual_core ? "dual" : "single", Config::Get(Config::MAIN_GFX_BACKEND),
      std::thread::hardware_concurrency());
  NOTICE_LOG_FMT(ROLLBACK,
                 "Cost profile: on. {} Times are wall time on the emulated CPU "
                 "thread with the throttle's sleep taken out; \"CPU-thread CPU time\" is what "
                 "the OS charged that thread (coarse on Windows).",
                 s_cost.header);
}

// The switches that change what a Phase 0 run measures (guide\PHASE0-MEASURE.md).
std::string CostSwitchesText()
{
  std::string text;
  for (const char* name :
       {"ORCA_TEST_SINGLE_CORE", "ORCA_TEST_FULL_SNAPSHOTS", "ORCA_TEST_RESIM_HIDE",
        "ORCA_TEST_JIT_ERASE_ON_LOAD", "ORCA_TEST_NET_DELAY_MS", "ORCA_TEST_NET_JITTER_MS",
        "ORCA_TEST_NET_SPIKES", "ORCA_TEST_NET_UPLINK", "ORCA_TEST_SNAPSHOT_EVERY",
        "ORCA_TEST_NO_AFP", "ORCA_TEST_CPUCORE", "ORCA_ROLLBACK_FRAMES",
        "ORCA_GAMEPLAY_ROLLBACK", "ORCA_TEST_NO_MATCH_END_GUARD", "ORCA_RESIM_HIDE",
        "ORCA_KEEP_CODE", "ORCA_HOST_MEMCPY", "ORCA_TEST_NO_PREDICTION", "ORCA_TEST_MISPREDICT",
        "ORCA_SET_HASH_EVERY", "ORCA_TEST_BENCH_ROLLBACK", "ORCA_TEST_BENCH_RECORDS",
        "ORCA_TEST_MARK_SHIFT", "ORCA_MENU_IO_WAIT", "ORCA_TEST_OLD_FIGHT_START",
        "ORCA_TEST_SLOW_NAND", "ORCA_STAGE_PICK_HOLD", "ORCA_FIGHT_RESEED", "ORCA_TEST_RNG_SKEW"})
  {
    const std::string value = Orca::GetEnv(name);
    if (!value.empty())
      text += fmt::format("{}{}={}", text.empty() ? "" : ", ", name, value);
  }
  return text.empty() ? "none" : text;
}

void AddCostBucket(CostBucket* into, const CostBucket& from)
{
  into->frames += from.frames;
  into->wall_ms += from.wall_ms;
  into->max_wall_ms = std::max(into->max_wall_ms, from.max_wall_ms);
  into->boundary_ms += from.boundary_ms;
  into->throttle_ms += from.throttle_ms;
  into->cpu_ms += from.cpu_ms;
  for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
    into->catch_ms[i] += from.catch_ms[i];
  for (std::size_t i = 0; i < COST_PARTS; ++i)
    into->cost_ms[i] += from.cost_ms[i];
  into->blocks += from.blocks;
  into->faults += from.faults;
  into->saves += from.saves;
  into->loads += from.loads;
  into->over_budget += from.over_budget;
}

std::string CostText(const CostBucket& b)
{
  if (b.frames == 0)
    return "none";
  const double n = static_cast<double>(b.frames);
  const auto c = [&b, n](CatchUpPart p) { return b.catch_ms[static_cast<std::size_t>(p)] / n; };
  const auto k = [&b, n](CostPart p) { return b.cost_ms[static_cast<std::size_t>(p)] / n; };
  // Parts timed on the CPU thread. CatchUpPart::Gpu is FifoManager::RunGpuOnCpu, which always
  // runs on the CPU thread: all the GPU work in single core; in dual core only the reading of the
  // game's draw commands into the video buffer (deterministic GPU thread; zero without it), and
  // there it is NOT taken out of "guest code" below (the numbers keep their meaning; "S5 frames"
  // prints it as fifo= and guest_less_fifo=).
  const bool dual_core = s_cost.dual_core;
  double on_cpu_thread = c(CatchUpPart::GpuWait) + c(CatchUpPart::Sound) + c(CatchUpPart::Jit) +
                         k(CostPart::CowFault);
  if (!dual_core)
    on_cpu_thread += c(CatchUpPart::Gpu);
  const double boundary = b.boundary_ms / n;
  const double wall = b.wall_ms / n;
  const double guest = std::max(0.0, wall - boundary - on_cpu_thread);
  return fmt::format(
      "{} frames; ms per frame: wall {:.3f} (max {:.2f}, {} over 16.7), guest code {:.3f}, JIT "
      "compiling {:.3f} ({:.2f} blocks), waits for the GPU thread {:.3f}, GPU work {:.3f}{}, "
      "sound mixing {:.3f}, copy-on-write fault handler {:.3f} ({:.1f} faults), boundary {:.3f} "
      "[save {:.3f} ({} saves), load {:.3f} ({} loads), input wait {:.3f}]; throttle and "
      "pre-boundary waits {:.3f} (not in wall); CPU-thread CPU time {:.2f}",
      b.frames, wall, b.max_wall_ms, b.over_budget, guest, c(CatchUpPart::Jit),
      static_cast<double>(b.blocks) / n, c(CatchUpPart::GpuWait), c(CatchUpPart::Gpu),
      dual_core ? " (draw command reading on the CPU thread, inside guest code)" :
                  " (on the CPU thread)",
      c(CatchUpPart::Sound), k(CostPart::CowFault), static_cast<double>(b.faults) / n, boundary,
      k(CostPart::Save), b.saves, k(CostPart::Load), b.loads, k(CostPart::InputWait),
      b.throttle_ms / n, b.cpu_ms / n);
}

void LogCostBuckets(const char* what, const CostBuckets& buckets)
{
  static constexpr std::array<const char*, 2> RUN{"first runs", "re-runs"};
  static constexpr std::array<const char*, 2> WHERE{"outside fights", "in fights"};
  for (const int fight : {1, 0})
  {
    for (const int rerun : {0, 1})
    {
      if (buckets[rerun][fight].frames == 0)
        continue;
      NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}), {} {}: {}", what, RUN[rerun], WHERE[fight],
                     CostText(buckets[rerun][fight]));
    }
  }
}
}

// The one-copy rollback benchmark's header line (Rollback/BenchLog.cpp, which declares this in
// BenchLog.h): the same text the cost profile prints. Called only when a benchmark begins.
std::string BenchSwitchesText()
{
  return CostSwitchesText();
}

// On by default: it only adds clock reads around work that already takes microseconds, and it
// only counts frames at rollback boundaries. ORCA_COST_PROFILE=0 turns it off.
bool CostProfile()
{
  static const bool on = [] {
    const char* env = std::getenv("ORCA_COST_PROFILE");
    return !(env && std::strcmp(env, "0") == 0);
  }();
  return on;
}

void CostAdd(CostPart part, u64 nanoseconds)
{
  s_cost_ns[static_cast<std::size_t>(part)].fetch_add(nanoseconds, std::memory_order_relaxed);
  if (part == CostPart::Save)
    s_cost_counts_saves.fetch_add(1, std::memory_order_relaxed);
  else if (part == CostPart::Load)
    s_cost_counts_loads.fetch_add(1, std::memory_order_relaxed);
}

// Step 5 measurement logging (log only): copies, nothing is reset or changed.
CostTotalsNs CostTotals()
{
  const auto cost = [](CostPart part) {
    return s_cost_ns[static_cast<std::size_t>(part)].load(std::memory_order_relaxed);
  };
  const auto catch_up = [](CatchUpPart part) {
    return s_catch_up_ns[static_cast<std::size_t>(part)].load(std::memory_order_relaxed);
  };
  CostTotalsNs totals;
  totals.save = cost(CostPart::Save);
  totals.load = cost(CostPart::Load);
  totals.cow = cost(CostPart::CowFault);
  totals.jit = catch_up(CatchUpPart::Jit);
  totals.sound = catch_up(CatchUpPart::Sound);
  totals.gpuwait = catch_up(CatchUpPart::GpuWait);
  totals.gpu = catch_up(CatchUpPart::Gpu);
  totals.loads = static_cast<u32>(s_cost_counts_loads.load(std::memory_order_relaxed));
  return totals;
}

int OtherCopies()
{
  std::string exe;
  return OtherCopiesRunning(&exe);
}

void CostNoteBlockCompiled(u32 address)
{
  if (!CostProfile())
    return;
  s_cost_blocks.fetch_add(1, std::memory_order_relaxed);
  s_cost_block_areas[AreaOf(address)].fetch_add(1, std::memory_order_relaxed);
  if (s_warm_compiling.load(std::memory_order_relaxed))
  {
    s_cost_block_areas[AREA_WARM].fetch_add(1, std::memory_order_relaxed);
    return;
  }
  std::lock_guard lock(s_frame_compiles_mutex);
  if (s_frame_compiles.size() < FRAME_COMPILES_MAX)
    s_frame_compiles.push_back(address);
}

BlockGoneScope::BlockGoneScope(BlockGone why, u32 address, u32 length)
    : m_why(t_gone.why), m_address(t_gone.address), m_length(t_gone.length)
{
  t_gone = {why, address, length};
}

BlockGoneScope::~BlockGoneScope()
{
  t_gone = {m_why, m_address, m_length};
}

void NoteBlockFinalized(u32 address, u32 flags, std::span<const std::pair<u32, u32>> words)
{
  if (!CostProfile())
    return;
  const bool warm = s_warm_compiling.load(std::memory_order_relaxed);
  std::lock_guard lock(s_blocks_mutex);
  if (s_covered_warm.empty())
  {
    s_covered_warm.resize((COVER_END - COVER_BASE) / 4);
    s_covered_game.resize((COVER_END - COVER_BASE) / 4);
  }
  const auto covered = [](const std::vector<bool>& bits, u32 a) {
    return a >= COVER_BASE && a < COVER_END && bits[(a - COVER_BASE) / 4];
  };
  const auto [it, inserted] = s_blocks.try_emplace(address);
  BlockRecord& r = it->second;
  if (!warm)
  {
    std::size_t kind = KIND_NEW;
    if (!inserted)
      kind = !r.alive ? KindOf(r.why) : r.flags != flags ? KIND_OTHER_FLAGS : KIND_SAME_FLAGS;
    else if (covered(s_covered_warm, address))
      kind = KIND_INSIDE_WARM;
    else if (covered(s_covered_game, address))
      kind = KIND_INSIDE_GAME;
    ++s_frame_kinds[kind];
    if (!inserted && r.by_warm)
      ++s_frame_kinds_warm[kind];
    // An erased copy compiled again: compare the words at the addresses both copies hold.
    std::string diff;
    if (!inserted && !r.alive)
    {
      if (r.words.empty() || words.empty())
      {
        ++s_frame_words.no_words;
      }
      else
      {
        std::unordered_map<u32, u32> old_words(r.words.begin(), r.words.end());
        u64 shared = 0, changed = 0;
        for (const auto& [a, w] : words)
        {
          const auto o = old_words.find(a);
          if (o == old_words.end())
            continue;
          ++shared;
          if (o->second == w)
            continue;
          if (++changed <= 4)
          {
            diff += fmt::format("{}{:08x} {:08x}->{:08x}{}", diff.empty() ? "" : ", ", a,
                                o->second, w, ModuleOf(a));
          }
        }
        ++(changed == 0 ? s_frame_words.same : s_frame_words.differ);
        diff = changed == 0 ?
                   fmt::format("; all {} shared words the same as the erased copy's", shared) :
                   fmt::format("; {} of {} shared words differ from the erased copy's: {}", changed,
                               shared, diff);
        if (r.words.size() != words.size())
          diff += fmt::format(" (block {} words then, {} now)", r.words.size(), words.size());
      }
    }
    if (kind != KIND_NEW && s_frame_examples.size() < 8)
    {
      std::string text = fmt::format("{:08x}{}: {}", address, ModuleOf(address),
                                     RECOMPILE_NAMES[kind]);
      if (!inserted)
      {
        text += fmt::format("; earlier copy compiled by {} at boundary {}",
                            r.by_warm ? "the JIT warm-up" : "the game", r.compiled_at);
      }
      if (!inserted && !r.alive)
      {
        text += fmt::format(", gone at boundary {} (now {})", r.gone_at, s_boundary_count);
        if (r.range_length != 0)
        {
          text += fmt::format(" erasing {:08x}+{:x}{}", r.range_address, r.range_length,
                              ModuleOf(r.range_address));
        }
        text += diff;
      }
      else if (kind == KIND_OTHER_FLAGS)
      {
        text += fmt::format(", flags {:x} then, {:x} now", r.flags, flags);
      }
      s_frame_examples.push_back(std::move(text));
    }
  }
  r.flags = flags;
  r.by_warm = warm;
  r.alive = true;
  r.compiled_at = s_boundary_count;
  r.range_address = r.range_length = 0;
  if (address >= KEEP_WORDS_FROM)
    r.words.assign(words.begin(), words.end());
  std::vector<bool>& bits = warm ? s_covered_warm : s_covered_game;
  for (const auto& word : words)
  {
    if (word.first >= COVER_BASE && word.first < COVER_END)
      bits[(word.first - COVER_BASE) / 4] = true;
  }
}

void NoteModuleEvent(Core::System& system, u32 hook, u32 r3, u32 r4)
{
  if (!CostProfile())
    return;
  auto& memory = system.GetMemory();
  const auto read = [&memory](u32 a) { return memory.Read_U32(a & 0x1FFFFFFF); };
  // OSModuleInfo: id 0x0, numSections 0xC, sectionInfoOffset 0x10. OSModuleHeader: impOffset
  // 0x28, impSize 0x2C. OSSectionInfo {offset (bit 0: executable), size}. OSImportInfo {id,
  // offset}. OSRel {u16 offset, u8 type, u8 section, u32 addend}; type 203 ends the list.
  const auto text_of = [&](u32 module) {
    const u32 count = std::min<u32>(read(module + 0xC), 64);
    u32 table = read(module + 0x10);
    if (table < module)
      table += module;  // Link's start: offsets still relative to the module
    for (u32 i = 1; i < count; ++i)
    {
      const u32 offset = read(table + 8 * i);
      const u32 size = read(table + 8 * i + 4);
      if ((offset & 1) == 0 || size == 0)
        continue;
      u32 start = offset & ~1u;
      if (start < module)
        start += module;
      return std::pair<u32, u32>{start, start + size};
    }
    return std::pair<u32, u32>{0, 0};
  };
  std::lock_guard lock(s_blocks_mutex);
  if (hook == MODULE_LINK || hook == MODULE_UNLINK)
  {
    FlushModuleEvent();
    ModuleEvent& e = s_module_event;
    e = {};
    e.open = true;
    e.unlink = hook == MODULE_UNLINK;
    e.id = read(r3);
    e.address = r3;
    std::tie(e.text_start, e.text_end) = text_of(r3);
    e.boundary = s_boundary_count;
    e.rerun = Rollback::IsResimulating();
    e.fight = s_last_fight;
    if (e.unlink)
      s_module_text.erase(e.text_start);
    else if (e.text_start != 0)
      s_module_text[e.text_start] = {e.text_end, e.id};
    return;
  }
  // Relocate / Undo: rewrites `module`'s import sites that point at `newModule` (0: the main
  // program). Count the entries it will apply.
  const u32 id_new = r3 != 0 ? read(r3) : 0;
  const u32 module = r4;
  const u32 imp = read(module + 0x28);
  const u32 imp_size = std::min<u32>(read(module + 0x2C), 0x1000);
  u32 rels = 0;
  for (u32 i = 0; i < imp_size / 8; ++i)
  {
    if (read(imp + 8 * i) == id_new)
    {
      rels = read(imp + 8 * i + 4);
      break;
    }
  }
  if (rels == 0)
    return;
  u64 sites = 0;
  for (u32 i = 0; i < 200'000; ++i)
  {
    const u32 type = (read(rels + 8 * i) >> 8) & 0xFF;
    if (type == 203)
      break;
    if (type != 0 && type != 201 && type != 202)  // R_PPC_NONE, R_DOLPHIN_NOP, R_DOLPHIN_SECTION
      ++sites;
  }
  ModuleEvent& e = s_module_event;
  if (!e.open)
  {
    e = {};
    e.open = true;
    e.unlink = hook == MODULE_UNDO;
    e.id = id_new;
    e.boundary = s_boundary_count;
    e.rerun = Rollback::IsResimulating();
    e.fight = s_last_fight;
  }
  e.patched[read(module)] += sites;
  e.sites += sites;
}

void NoteBlockDestroyed(u32 address, u32 flags)
{
  if (!CostProfile())
    return;
  std::lock_guard lock(s_blocks_mutex);
  const auto it = s_blocks.find(address);
  if (it == s_blocks.end() || !it->second.alive || it->second.flags != flags)
    return;
  BlockRecord& r = it->second;
  r.alive = false;
  r.why = t_gone.why;
  r.gone_at = s_boundary_count;
  r.range_address = t_gone.address;
  r.range_length = t_gone.length;
}

void SetWarmCompiling(bool warm)
{
  s_warm_compiling.store(warm, std::memory_order_relaxed);
}

void CostNoteGuestInvalidation(u64 kept, u64 erased, u64 check_ns)
{
  if (!CostProfile())
    return;
  s_guest_inval_kept.fetch_add(kept, std::memory_order_relaxed);
  s_guest_inval_erased.fetch_add(erased, std::memory_order_relaxed);
  // Only on the CPU thread: plain fields.
  ++s_inval_check.calls;
  s_inval_check.ns += check_ns;
  s_inval_check.max_ns = std::max(s_inval_check.max_ns, check_ns);
  ++s_inval_check_match.calls;
  s_inval_check_match.ns += check_ns;
  s_inval_check_match.max_ns = std::max(s_inval_check_match.max_ns, check_ns);
}

void NoteShownFrameCycles(u64 busy, u64 total)
{
  FrameCycles& c = s_frame_cycles;
  if (c.frames == 0 || busy < c.min_busy)
    c.min_busy = busy;
  c.max_busy = std::max(c.max_busy, busy);
  ++c.frames;
  c.busy += busy;
  c.total += total;
  if (c.busy_each.size() < FRAME_CYCLES_KEPT)
    c.busy_each.push_back(busy);
}

void NoteInputWait(double ms)
{
  InputWaits& w = s_input_waits;
  ++w.boundaries;
  if (ms <= 0)
    return;
  ++w.waits;
  w.ms += ms;
  w.longest_ms = std::max(w.longest_ms, ms);
  if (ms >= 4)
    ++w.over[0];
  if (ms >= 16)
    ++w.over[1];
  if (ms >= 50)
    ++w.over[2];
}

void NoteHostMem(bool fill, u32 bytes, bool fell_back)
{
  const std::size_t i = fill ? 1 : 0;
  s_host_mem_calls[i].fetch_add(1, std::memory_order_relaxed);
  s_host_mem_bytes[i].fetch_add(bytes, std::memory_order_relaxed);
  if (fell_back)
    s_host_mem_fallbacks[i].fetch_add(1, std::memory_order_relaxed);
  s_host_mem_sizes[i][SizeBucket(bytes)].fetch_add(1, std::memory_order_relaxed);
  if (!fell_back)
  {
    s_host_mem_instructions[i].fetch_add(fill ? FillInstructions(bytes) : MemcpyInstructions(bytes),
                                         std::memory_order_relaxed);
  }
}

void CostNoteRestoredCode(u64 kept, u64 erased)
{
  if (!CostProfile())
    return;
  s_cost_code_kept.fetch_add(kept, std::memory_order_relaxed);
  s_cost_code_erased.fetch_add(erased, std::memory_order_relaxed);
}

void CostBoundary(Core::System& system, bool fight, double boundary_ms, double pre_wait_ms)
{
  if (!CostProfile())
    return;
  CostState& s = s_cost;
  if (!s.header_logged)
  {
    s.header_logged = true;
    LogCostHeader();
  }
  const auto now = Clock::now();
  const double slept = system.GetCoreTiming().ThrottleSleptMs();
  const double cpu = ThreadCpuMs();
  std::array<u64, CATCH_UP_PARTS> catch_ns{};
  for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
    catch_ns[i] = s_catch_up_ns[i].load(std::memory_order_relaxed);
  std::array<u64, COST_PARTS> cost_ns{};
  for (std::size_t i = 0; i < COST_PARTS; ++i)
    cost_ns[i] = s_cost_ns[i].load(std::memory_order_relaxed);
  const u64 blocks = s_cost_blocks.load(std::memory_order_relaxed);
  const u64 faults = Rollback::Cow::GetCounters().faults;
  const u64 saves = s_cost_counts_saves.load(std::memory_order_relaxed);
  const u64 loads = s_cost_counts_loads.load(std::memory_order_relaxed);
  if (s.have_last)
  {
    CostBucket f;
    f.frames = 1;
    f.throttle_ms = std::max({0.0, slept - s.last_slept_ms, pre_wait_ms});
    f.wall_ms = std::max(0.0, Ms(s.last, now) - f.throttle_ms);
    f.max_wall_ms = f.wall_ms;
    f.over_budget = f.wall_ms > 16.7 ? 1 : 0;
    f.boundary_ms = boundary_ms;
    f.cpu_ms = std::max(0.0, cpu - s.last_cpu_ms);
    for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
      f.catch_ms[i] = static_cast<double>(catch_ns[i] - s.last_catch[i]) / 1e6;
    for (std::size_t i = 0; i < COST_PARTS; ++i)
      f.cost_ms[i] = static_cast<double>(cost_ns[i] - s.last_cost[i]) / 1e6;
    f.blocks = blocks - s.last_blocks;
    f.faults = faults >= s.last_faults ? faults - s.last_faults : 0;
    f.saves = saves - s.last_saves;
    f.loads = loads - s.last_loads;
    // The step that just ended ran in the mode set at the previous boundary; its fight flag is
    // the scene seen now (the scene does not change inside one step).
    AddCostBucket(&s.window[s.rerun][fight], f);
    AddCostBucket(&s.total[s.rerun][fight], f);
    // Slow frame in a fight: its own parts (CostText of a one-frame bucket), and the match's
    // longest frame kept whole for the end of the match.
    const u64 frame_warm_blocks =
        s_cost_block_areas[AREA_WARM].load(std::memory_order_relaxed) - s.last_areas[AREA_WARM];
    const bool warm_frame = f.blocks > 0 && static_cast<double>(frame_warm_blocks) >=
                                                WARM_FRAME_SHARE * static_cast<double>(f.blocks);
    if (fight && f.wall_ms > 16.7 && warm_frame)
    {
      ++s_slow_frames.warm;
      s_slow_frames.warm_longest_ms = std::max(s_slow_frames.warm_longest_ms, f.wall_ms);
    }
    else if (fight && f.wall_ms > 16.7)
    {
      ++s_slow_frames_run;
      const u64 n = ++s_slow_frames.count;
      const bool note = n <= SLOW_NOTES || n % SLOW_EVERY == 0;
      const bool longest = f.wall_ms > s_slow_frames.longest_ms;
      if (note || longest)
      {
        std::size_t compiled_now;
        {
          std::lock_guard lock(s_frame_compiles_mutex);
          compiled_now = s_frame_compiles.size();
        }
        const std::string text = fmt::format("{} in a fight, {} rollback load(s), {} block(s) "
                                             "compiled outside warm-up: {}",
                                             s.rerun ? "re-run" : "first run", f.loads,
                                             compiled_now, CostText(f));
        if (note)
          NOTICE_LOG_FMT(ROLLBACK, "Slow frame #{} this match ({:.1f} ms): {}", n, f.wall_ms, text);
        if (longest)
        {
          s_slow_frames.longest_ms = f.wall_ms;
          s_slow_frames.longest = text;
        }
      }
    }
    // JIT stall: a frame that spent JIT_STALL_MS or more compiling. Where the code was and what
    // the guest invalidated since the last frame tell warm-up gaps from code thrown away.
    std::array<u64, AREA_COUNT> areas{};
    for (std::size_t i = 0; i < AREA_COUNT; ++i)
      areas[i] = s_cost_block_areas[i].load(std::memory_order_relaxed);
    const u64 inval_kept = s_guest_inval_kept.load(std::memory_order_relaxed);
    const u64 inval_erased = s_guest_inval_erased.load(std::memory_order_relaxed);
    const double jit_ms = f.catch_ms[static_cast<std::size_t>(CatchUpPart::Jit)];
    std::vector<u32> compiled;
    {
      std::lock_guard lock(s_frame_compiles_mutex);
      compiled.swap(s_frame_compiles);
    }
    std::map<u32, u64> frame_pages;
    for (const u32 address : compiled)
      ++frame_pages[address & ~(CODE_PAGE - 1)];
    RecompileCounts frame_kinds{}, frame_kinds_warm{};
    WordCompare frame_words;
    std::vector<std::string> frame_examples;
    {
      std::lock_guard lock(s_blocks_mutex);
      FlushModuleEvent();
      frame_kinds = std::exchange(s_frame_kinds, {});
      frame_kinds_warm = std::exchange(s_frame_kinds_warm, {});
      frame_words = std::exchange(s_frame_words, {});
      frame_examples.swap(s_frame_examples);
      ++s_boundary_count;
      s_last_fight = fight;
    }
    if (fight)
    {
      FightRecompiles& r = s_fight_recompiles;
      const std::size_t kpart = s_fight_compiles.fight_frames < EARLY_FIGHT_FRAMES ? 0 : 1;
      for (std::size_t k = 0; k < RECOMPILE_KINDS; ++k)
      {
        r.kinds[kpart][k] += frame_kinds[k];
        r.kinds_warm[kpart][k] += frame_kinds_warm[k];
      }
      r.words[kpart].same += frame_words.same;
      r.words[kpart].differ += frame_words.differ;
      r.words[kpart].no_words += frame_words.no_words;
      for (std::string& e : frame_examples)
      {
        if (r.examples.size() >= RECOMPILE_EXAMPLES)
          break;
        NOTICE_LOG_FMT(ROLLBACK, "In-fight recompile #{} (fight frame {}): {}",
                       r.examples.size() + 1, s_fight_compiles.fight_frames, e);
        r.examples.push_back(std::move(e));
      }
    }
    if (fight)
    {
      FightCompiles& c = s_fight_compiles;
      const std::size_t part = c.fight_frames++ < EARLY_FIGHT_FRAMES ? 0 : 1;
      c.blocks[part] += compiled.size();
      if (!compiled.empty())
        c.ms[part] += jit_ms;
      for (const auto& [page, page_blocks] : frame_pages)
        c.pages[part][page] += page_blocks;
    }
    const u64 warm_blocks = areas[AREA_WARM] - s.last_areas[AREA_WARM];
    if (jit_ms >= JIT_STALL_MS)
    {
      ++s_jit_stalls_total;
      const bool mostly_warm =
          f.blocks > 0 &&
          static_cast<double>(warm_blocks) >= WARM_FRAME_SHARE * static_cast<double>(f.blocks);
      u64* count = mostly_warm ? &s_jit_stalls.warm : fight ? &s_jit_stalls.fight :
                                                               &s_jit_stalls.other;
      ++*count;
      ++*(mostly_warm ? &s_jit_stalls_match.warm :
          fight       ? &s_jit_stalls_match.fight :
                        &s_jit_stalls_match.other);
      const bool note =
          !mostly_warm && (fight ? (*count <= FIGHT_STALL_NOTES || *count % FIGHT_STALL_EVERY == 0) :
                                   (*count <= OTHER_STALL_NOTES || *count % OTHER_STALL_EVERY == 0));
      if (note)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "JIT stall #{} ({} {}): {} {}: {:.1f} ms compiling {} blocks (main program "
                       "{}, MEM1 heaps {}, MEM2 {}; by JIT warm-up {}), frame wall {:.1f} ms; "
                       "guest cache invalidations since the last frame: {} blocks kept (code "
                       "unchanged), {} erased; busiest code pages: {}",
                       s_jit_stalls_total, fight ? "fight stall" : "other stall", *count,
                       s.rerun ? "re-run" : "first run", fight ? "in a fight" : "outside fights",
                       jit_ms, f.blocks, areas[AREA_MAIN] - s.last_areas[AREA_MAIN],
                       areas[AREA_MEM1] - s.last_areas[AREA_MEM1],
                       areas[AREA_MEM2] - s.last_areas[AREA_MEM2], warm_blocks, f.wall_ms,
                       inval_kept - s.last_inval_kept, inval_erased - s.last_inval_erased,
                       TopPagesText(frame_pages, 5));
        NOTICE_LOG_FMT(ROLLBACK, "JIT stall #{}: the game's own compiles by earlier copy: {}",
                       s_jit_stalls_total, RecompileCountsText(frame_kinds, frame_kinds_warm));
      }
    }
    if (++s.window_frames >= COST_LOG_EVERY)
    {
      LogCostBuckets("last 1200 frames", s.window);
      NOTICE_LOG_FMT(ROLLBACK, "Host memory functions (last {} frames): {}", s.window_frames,
                     HostMemText(s_host_mem_window, s.window_frames));
      s_host_mem_window = HostMemNow();
      s.window = {};
      s.window_frames = 0;
    }
  }
  s.have_last = true;
  s.rerun = Rollback::IsResimulating();
  s.last = Clock::now();
  s.last_slept_ms = system.GetCoreTiming().ThrottleSleptMs();
  s.last_cpu_ms = ThreadCpuMs();
  // Anything spent between "now" and here (this function) is left out of every bucket.
  for (std::size_t i = 0; i < CATCH_UP_PARTS; ++i)
    s.last_catch[i] = s_catch_up_ns[i].load(std::memory_order_relaxed);
  for (std::size_t i = 0; i < COST_PARTS; ++i)
    s.last_cost[i] = s_cost_ns[i].load(std::memory_order_relaxed);
  s.last_blocks = s_cost_blocks.load(std::memory_order_relaxed);
  s.last_faults = Rollback::Cow::GetCounters().faults;
  s.last_saves = s_cost_counts_saves.load(std::memory_order_relaxed);
  s.last_loads = s_cost_counts_loads.load(std::memory_order_relaxed);
  for (std::size_t i = 0; i < AREA_COUNT; ++i)
    s.last_areas[i] = s_cost_block_areas[i].load(std::memory_order_relaxed);
  s.last_inval_kept = s_guest_inval_kept.load(std::memory_order_relaxed);
  s.last_inval_erased = s_guest_inval_erased.load(std::memory_order_relaxed);
}

namespace
{
std::string UtcNow()
{
  const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  char text[32] = {};
  std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &utc);
  return text;
}

u64 Fnv(const u8* data, std::size_t size)
{
  u64 hash = 0xcbf29ce484222325ull;
  for (std::size_t i = 0; i < size; ++i)
    hash = (hash ^ data[i]) * 0x100000001b3ull;
  return hash;
}

// Guest memory as it stands, hashed; nullopt when the range isn't there.
std::optional<u64> GuestHash(const Memory::MemoryManager& memory, u32 address, u32 size)
{
  const u8* p = memory.GetPointerForRange(address, size);
  if (!p)
    return std::nullopt;
  return Fnv(p, size);
}

std::string HashText(const std::optional<u64>& hash)
{
  return hash ? fmt::format("{:016x}", *hash) : std::string("not readable");
}

std::string GuestHex(const Memory::MemoryManager& memory, u32 address, u32 size)
{
  const u8* p = memory.GetPointerForRange(address, size);
  if (!p)
    return "not readable";
  std::string text;
  for (u32 i = 0; i < size; ++i)
    text += fmt::format("{:02x}", p[i]);
  return text;
}

// A switch whose value should not be written to a log.
bool SecretName(std::string_view name)
{
  for (const char* word : {"KEY", "TOKEN", "SECRET", "PASS", "AUTH"})
  {
    if (name.find(word) != std::string_view::npos)
      return true;
  }
  return false;
}

std::string SwitchesText()
{
  std::vector<std::string> found;
  const auto take = [&found](std::string_view entry) {
    if (!entry.starts_with("ORCA_") && !entry.starts_with("SUBSPACE_"))
      return;
    const std::size_t eq = entry.find('=');
    if (eq == std::string_view::npos)
      return;
    const std::string_view name = entry.substr(0, eq);
    if (SecretName(name))
    {
      found.push_back(fmt::format("{}=(set, not shown)", name));
      return;
    }
    // A watch URL (ORCA_REPLAY_PLAY, ORCA_REPLAY_SOURCE) holds its ticket after "ticket=": the
    // ticket's value is never written.
    std::string shown(entry);
    for (std::size_t at = shown.find("ticket=", eq); at != std::string::npos;
         at = shown.find("ticket=", at))
    {
      at += 7;
      const std::size_t end = std::min(shown.find('&', at), shown.size());
      shown.replace(at, end - at, "(not shown)");
    }
    found.push_back(std::move(shown));
  };
#ifdef _WIN32
  if (wchar_t* block = GetEnvironmentStringsW())
  {
    for (const wchar_t* p = block; *p; p += std::wcslen(p) + 1)
    {
      // Switch names and values are plain ASCII; anything else shows as '?'.
      std::string entry;
      for (const wchar_t* c = p; *c; ++c)
        entry += *c < 0x80 ? static_cast<char>(*c) : '?';
      take(entry);
    }
    FreeEnvironmentStringsW(block);
  }
#else
  for (char** p = ::environ; p && *p; ++p)
    take(*p);
#endif
  std::sort(found.begin(), found.end());
  std::string text;
  for (const std::string& entry : found)
    text += (text.empty() ? "" : "; ") + entry;
  return found.empty() ? std::string("none") : fmt::format("{} set: {}", found.size(), text);
}

std::string ExeText()
{
#ifdef _WIN32
  wchar_t path[1024] = {};
  if (GetModuleFileNameW(nullptr, path, 1023) == 0)
    return "exe path not known";
  const std::filesystem::path exe(path);
#else
  std::error_code link_error;
  const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", link_error);
  if (link_error)
    return "exe path not known";
#endif
  std::error_code ec;
  const auto size = std::filesystem::file_size(exe, ec);
  if (ec)
    return "exe not readable";
  std::vector<u8> bytes(static_cast<std::size_t>(size));
  File::IOFile file(exe.string(), "rb");
  if (!file.IsOpen() || !file.ReadBytes(bytes.data(), bytes.size()))
    return fmt::format("exe not readable ({} bytes)", size);
  const std::string digest = Common::SHA1::DigestToString(Common::SHA1::CalculateDigest(bytes));
  return fmt::format("exe {} sha1 {} ({} bytes)", exe.filename().string(), digest, size);
}

std::string PcText()
{
#ifdef _WIN32
  std::string windows = "Windows version not known";
  if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
  {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (const auto get = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))))
    {
      OSVERSIONINFOW v{};
      v.dwOSVersionInfoSize = sizeof(v);
      if (get(&v) == 0)
        windows = fmt::format("Windows {}.{}.{}", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
  }
  std::string card = "graphics card not known";
  DISPLAY_DEVICEA device{};
  device.cb = sizeof(device);
  for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &device, 0); ++i)
  {
    if (device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)
    {
      card = device.DeviceString;
      break;
    }
  }
  std::string screen = "screen not known";
  DEVMODEA mode{};
  mode.dmSize = sizeof(mode);
  if (EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &mode))
  {
    screen = fmt::format("{}x{} at {} Hz", mode.dmPelsWidth, mode.dmPelsHeight,
                         mode.dmDisplayFrequency);
  }
  MEMORYSTATUSEX ram{};
  ram.dwLength = sizeof(ram);
  GlobalMemoryStatusEx(&ram);
  SYSTEM_POWER_STATUS power{};
  const bool power_known = GetSystemPowerStatus(&power) != 0;
  const DWORD priority = GetPriorityClass(GetCurrentProcess());
  DWORD_PTR process_mask = 0, system_mask = 0;
  GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask);
  return fmt::format(
      "{}; {} logical processors, affinity {:x} of {:x}; {:.1f} GiB memory; graphics card {}; "
      "main screen {}; power {}; process priority class {:#x}",
      windows, std::thread::hardware_concurrency(), static_cast<u64>(process_mask),
      static_cast<u64>(system_mask), ram.ullTotalPhys / 1073741824.0, card, screen,
      !power_known ? "not known" :
      power.ACLineStatus == 1 ? "mains" :
      power.ACLineStatus == 0 ? "battery" :
                                "not known",
      static_cast<u32>(priority));
#else
  return fmt::format("{} logical processors", std::thread::hardware_concurrency());
#endif
}
}  // namespace

void LogIdentity()
{
  NOTICE_LOG_FMT(ROLLBACK, "Identity: log format {}; build {} ({}); {}; UTC {}", LOG_FORMAT,
                 Common::GetScmRevStr(), Common::GetScmDescStr(), ExeText(), UtcNow());
  NOTICE_LOG_FMT(ROLLBACK, "Identity: PC: {}", PcText());
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Identity: settings that can change results: cpu core {}, dual core {}, sync GPU {}, "
      "fastmem {} (arena {}), MMU {}, accurate NaNs {}, FPRF {}, float exceptions {}, divide by "
      "zero exceptions {}, sync on skip idle {}, DSP HLE {}, overclock {} ({:.2f}), cheats {}, "
      "emulation speed {:.2f}; video backend {}; audio backend {}, latency {} ms",
      static_cast<int>(Config::Get(Config::MAIN_CPU_CORE)), Config::Get(Config::MAIN_CPU_THREAD),
      Config::Get(Config::MAIN_SYNC_GPU), Config::Get(Config::MAIN_FASTMEM),
      Config::Get(Config::MAIN_FASTMEM_ARENA), Config::Get(Config::MAIN_MMU),
      Config::Get(Config::MAIN_ACCURATE_NANS), Config::Get(Config::MAIN_FPRF),
      Config::Get(Config::MAIN_FLOAT_EXCEPTIONS),
      Config::Get(Config::MAIN_DIVIDE_BY_ZERO_EXCEPTIONS),
      Config::Get(Config::MAIN_SYNC_ON_SKIP_IDLE), Config::Get(Config::MAIN_DSP_HLE),
      Config::Get(Config::MAIN_OVERCLOCK_ENABLE), Config::Get(Config::MAIN_OVERCLOCK),
      Config::Get(Config::MAIN_ENABLE_CHEATS), Config::Get(Config::MAIN_EMULATION_SPEED),
      Config::Get(Config::MAIN_GFX_BACKEND), Config::Get(Config::MAIN_AUDIO_BACKEND),
      Config::Get(Config::MAIN_AUDIO_LATENCY));
  NOTICE_LOG_FMT(ROLLBACK, "Identity: switches: {}", SwitchesText());
}

void LogFightStart(Core::System& system)
{
  static u32 s_fights = 0;
  ++s_fights;
  const Memory::MemoryManager& memory = system.GetMemory();
  const SConfig& config = SConfig::GetInstance();
  namespace Block = Orca::UX::MatchBlock;
  // The game's code as it stands in memory: the code handler and its code list (where cheat and
  // mod codes sit), and the first 1 MiB of the executable. Two PCs running the same game with
  // the same codes give the same hashes; a different revision, mod or code list does not.
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Fight start {} this boot: UTC {}; game {} revision {} ({}); code handler and code list "
      "(80001800-80003000) {}; executable start (80004000-80104000) {}; settings: {}",
      s_fights, UtcNow(), config.GetGameID(), config.GetRevision(), config.GetTitleDescription(),
      HashText(GuestHash(memory, 0x80001800, 0x1800)),
      HashText(GuestHash(memory, 0x80004000, 0x100000)), Orca::SettingsText());
  // The save the session started from (in the pairing key too) and as it stands now.
  NOTICE_LOG_FMT(ROLLBACK, "Fight start {}: save data: {:016x} at session start, {:016x} now",
                 s_fights, Orca::GetSeedSaveHash(),
                 Orca::HashSessionSave(config.GetTitleID()));
  // The session's forced settings (clock, FMA, pads, graphics hacks), one line to compare.
  if (const Orca::Profile* profile = Orca::ActiveProfile())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Fight start {}: forced settings: {}", s_fights,
                   Orca::DescribeForcedSettings(*profile));
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Fight start {}: forced settings: no session profile", s_fights);
  }
  // The block sits in unused game code: a session that never wrote it (a launcher match, as the
  // test runs are) still has the game's own bytes there, which are not rules (run 085702 printed
  // them as rules). Only a block with its magic word is read as one.
  const u8* const head = memory.GetPointerForRange(Block::BASE, 4);
  const bool written = head && ((u32{head[0]} << 24) | (u32{head[1]} << 16) | (u32{head[2]} << 8) |
                                head[3]) == Block::MAGIC_VALUE;
  const auto field = [&](u32 address, u32 size) {
    return written ? GuestHex(memory, address, size) : std::string("block not written");
  };
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Fight start {}: match block ({:08x}+{:x}) {}; header {}; set {}; step {}; saved rules {}; "
      "code menu {}; items {}; stages {}",
      s_fights, Block::BASE, Block::FULL_SIZE,
      HashText(GuestHash(memory, Block::BASE, Block::FULL_SIZE)),
      GuestHex(memory, Block::BASE, Block::HEADER_SIZE),
      HashText(GuestHash(memory, Block::SET, Block::SET_SIZE)),
      HashText(GuestHash(memory, Block::STEP, Block::STEP_SIZE)),
      field(Block::SAVED_RULES, 10), field(Block::SAVED_CODE_MENU, 6),
      field(Block::SAVED_ITEMS, 12), field(Block::SAVED_STAGES, 8));
}

void CostLog(const char* when)
{
  if (!CostProfile() || !s_cost.have_last)
    return;
  LogCostBuckets(when, s_cost.total);
  const u64 loads = s_cost_counts_loads.load(std::memory_order_relaxed);
  const u64 code_kept = s_cost_code_kept.load(std::memory_order_relaxed);
  const u64 code_erased = s_cost_code_erased.load(std::memory_order_relaxed);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Cost profile ({}): compiled code on restored pages over {} loads: kept {}, "
                 "erased {} ({:.1f} erased per load){}",
                 when, loads, code_kept, code_erased,
                 loads ? static_cast<double>(code_erased) / static_cast<double>(loads) : 0.0,
                 Orca::GetEnv("ORCA_TEST_JIT_ERASE_ON_LOAD") == "1" ?
                     " - ORCA_TEST_JIT_ERASE_ON_LOAD=1, all erased, not counted" :
                     "");
  NOTICE_LOG_FMT(ROLLBACK,
                 "Cost profile ({}): guest cache invalidations over compiled code: kept {} "
                 "(code unchanged), erased {}{}; JIT stalls of {:.0f} ms or more this match: {}",
                 when, s_guest_inval_kept.load(std::memory_order_relaxed),
                 s_guest_inval_erased.load(std::memory_order_relaxed),
                 Orca::KeepUnchangedCodeOn() ? "" : " (ORCA_KEEP_CODE=0: all erased, kept not counted)",
                 JIT_STALL_MS, StallCountsText(s_jit_stalls_match));
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): in-fight compiling this match (not JIT warm-up): {}",
                 when, FightCompilesText(s_fight_compiles));
  NOTICE_LOG_FMT(ROLLBACK,
                 "Cost profile ({}): in-fight compiles by the game, by what happened to the "
                 "earlier copy at that address (warm-up's = the earlier copy was the JIT "
                 "warm-up's): {}",
                 when, FightRecompilesText(s_fight_recompiles));
  {
    std::lock_guard lock(s_blocks_mutex);
    NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): module linking this match: {}", when,
                   ModuleCountsText(s_module_counts));
  }
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): {}", when, SlowFramesText());
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): waits for other seats' input this match: {}", when,
                 InputWaitsText(s_input_waits));
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): {}", when, HostMemInstructionsText());
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): code checks on guest invalidations this match: {}",
                 when, InvalCheckText(s_inval_check_match));
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): host memory call sizes: {}", when,
                 HostMemSizesText(true));
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): emulated cycles this match: {}", when,
                 FrameCyclesText(s_frame_cycles));
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): re-run frames that hid the scene this match: {}", when,
                 s_hidden_frames.load(std::memory_order_relaxed) - s_hidden_frames_reported);
  NOTICE_LOG_FMT(ROLLBACK, "Cost profile ({}): settings: {}", when, Orca::SettingsText());
}

void CostReport(const char* when)
{
  if (!CostProfile() || !s_cost.have_last)
    return;
  CostState& s = s_cost;
  u64 frames = 0;
  for (const auto& by_fight : s.total)
    for (const CostBucket& b : by_fight)
      frames += b.frames;
  if (frames == 0)
    return;

  const u64 loads = s_cost_counts_loads.load(std::memory_order_relaxed) - s.report_loads;
  const u64 kept = s_cost_code_kept.load(std::memory_order_relaxed) - s.report_code_kept;
  const u64 erased = s_cost_code_erased.load(std::memory_order_relaxed) - s.report_code_erased;

  const std::time_t now = std::time(nullptr);
  std::tm local{};
#ifdef _WIN32
  localtime_s(&local, &now);
#else
  localtime_r(&now, &local);
#endif
  char stamp[32];
  std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
  char shown[32];
  std::strftime(shown, sizeof(shown), "%Y-%m-%d %H:%M:%S", &local);

  std::string text = fmt::format(
      "Subspace cost report (Phase 0)\n"
      "Written: {} - online match, {}\n"
      "Setup: {}\n"
      "Test switches: {}\n"
      "Times are milliseconds per frame on the emulated CPU thread, with the throttle's sleep "
      "taken out.\n\n",
      shown, when, s.header.empty() ? "(not recorded)" : s.header, CostSwitchesText());
  static constexpr std::array<const char*, 2> RUN{"First runs", "Re-runs"};
  static constexpr std::array<const char*, 2> WHERE{"outside fights", "in fights"};
  for (const int fight : {1, 0})
  {
    for (const int rerun : {1, 0})
    {
      const CostBucket& b = s.total[rerun][fight];
      if (b.frames == 0)
        continue;
      text += fmt::format("{} {}:\n  {}\n\n", RUN[rerun], WHERE[fight], CostText(b));
    }
  }
  text += fmt::format("Compiled code on restored pages over {} loads: kept {}, erased {}{}\n", loads,
                      kept, erased,
                      Orca::GetEnv("ORCA_TEST_JIT_ERASE_ON_LOAD") == "1" ?
                          " (ORCA_TEST_JIT_ERASE_ON_LOAD=1: all erased, not counted)" :
                          "");
  const u64 inval_kept = s_guest_inval_kept.load(std::memory_order_relaxed);
  const u64 inval_erased = s_guest_inval_erased.load(std::memory_order_relaxed);
  text += fmt::format("Guest cache invalidations over compiled code: kept {}, erased {}{}\n",
                      inval_kept - s.report_inval_kept, inval_erased - s.report_inval_erased,
                      Orca::KeepUnchangedCodeOn() ? "" : " (ORCA_KEEP_CODE=0: all erased)");
  text += fmt::format("Host memory functions{}: {}\n",
                      Orca::HostMemOn() ? "" : " (ORCA_HOST_MEMCPY=0: off)",
                      HostMemText(s_host_mem_report, frames));
  text += fmt::format("Host memory call sizes: {}\n", HostMemSizesText(true));
  text += fmt::format("Code checks on guest invalidations: {}\n",
                      InvalCheckText(s_inval_check_match));
  text += fmt::format("Emulated cycles: {}\n", FrameCyclesText(s_frame_cycles));
  const u64 hidden = s_hidden_frames.load(std::memory_order_relaxed);
  text += fmt::format("Re-run frames that hid the scene: {}{}\n", hidden - s_hidden_frames_reported,
                      Orca::ResimHideOn() || Orca::TestResimHide() ? "" : " (scene hiding off)");
  text += fmt::format("JIT stalls of {:.0f} ms or more: {}\n", JIT_STALL_MS,
                      StallCountsText(s_jit_stalls_match));
  text += fmt::format("In-fight compiling (not JIT warm-up): {}\n",
                      FightCompilesText(s_fight_compiles));
  text += fmt::format("In-fight compiles by what happened to the earlier copy: {}\n",
                      FightRecompilesText(s_fight_recompiles));
  {
    std::lock_guard lock(s_blocks_mutex);
    text += fmt::format("Module linking: {}\n", ModuleCountsText(s_module_counts));
    s_module_counts = {};
  }
  text += fmt::format("{}\n", SlowFramesText());
  text += fmt::format("Waits for other seats' input: {}\n", InputWaitsText(s_input_waits));
  text += fmt::format("{}\n", HostMemInstructionsText());
  text += fmt::format("Settings: {}\n", Orca::SettingsText());
  s_jit_stalls_match = {};
  s_fight_compiles = {};
  s_fight_recompiles = {};
  s_slow_frames = {};
  s_input_waits = {};
  for (std::size_t i = 0; i < 2; ++i)
    s_host_mem_instructions_report[i] = s_host_mem_instructions[i].load(std::memory_order_relaxed);
  s.report_inval_kept = inval_kept;
  s.report_inval_erased = inval_erased;
  s_host_mem_report = HostMemNow();
  MarkHostMemSizesReported();
  s_inval_check_match = {};
  s_frame_cycles = {};
  s_hidden_frames_reported = hidden;

  const std::string dir = File::GetUserPath(D_LOGS_IDX) + "Cost/";
  File::CreateFullPath(dir);
  const std::string path = dir + "cost-" + stamp + ".txt";
  File::IOFile file(path, "wb");
  if (file && file.WriteString(text))
    NOTICE_LOG_FMT(ROLLBACK, "Cost report written: {}", path);
  else
    NOTICE_LOG_FMT(ROLLBACK, "Cost report could not be written: {}", path);

  // The next match's report starts from zero.
  s.total = {};
  s.report_loads = s_cost_counts_loads.load(std::memory_order_relaxed);
  s.report_code_kept = s_cost_code_kept.load(std::memory_order_relaxed);
  s.report_code_erased = s_cost_code_erased.load(std::memory_order_relaxed);
}

namespace
{
constexpr int WATCH_REPORTS = 8;
constexpr int WATCH_SECONDS = 3;

struct CrumbSlot
{
  std::atomic<const char*> where{"nothing yet"};
  std::atomic<s64> at_ms{0};
};
std::array<CrumbSlot, 2> s_crumbs;

s64 CrumbClockMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}

bool CrumbsOn()
{
  static const bool on = [] {
    const char* test = std::getenv("ORCA_TEST_REPLAY_SKIP_DRAW");
    const char* replay = std::getenv("ORCA_REPLAY_PLAY");
    return (test && *test) || (replay && *replay);
  }();
  return on;
}

void Crumb(const char* where)
{
  if (!CrumbsOn())
    return;
  CrumbSlot* const slot =
      Core::IsCPUThread() ? &s_crumbs[0] : Core::IsGPUThread() ? &s_crumbs[1] : nullptr;
  if (!slot)
    return;
  slot->where.store(where, std::memory_order_relaxed);
  slot->at_ms.store(CrumbClockMs(), std::memory_order_relaxed);
}

void WatchStop()
{
  if (!CrumbsOn())
    return;
  static std::atomic<bool> s_started{false};
  if (s_started.exchange(true))
    return;
  std::thread([] {
    for (int report = 1; report <= WATCH_REPORTS; ++report)
    {
      std::this_thread::sleep_for(std::chrono::seconds(WATCH_SECONDS));
      const s64 now = CrumbClockMs();
      NOTICE_LOG_FMT(ROLLBACK,
                     "Stop watch: {} s after the stop was asked: CPU thread last at \"{}\" "
                     "{} ms ago; video thread last at \"{}\" {} ms ago",
                     report * WATCH_SECONDS, s_crumbs[0].where.load(std::memory_order_relaxed),
                     now - s_crumbs[0].at_ms.load(std::memory_order_relaxed),
                     s_crumbs[1].where.load(std::memory_order_relaxed),
                     now - s_crumbs[1].at_ms.load(std::memory_order_relaxed));
    }
  }).detach();
}
}
