// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Diag.h"

#include <algorithm>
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
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#if defined(_M_X86_64)
#include <emmintrin.h>
#endif

#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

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
