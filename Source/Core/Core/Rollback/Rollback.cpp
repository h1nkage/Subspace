// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Rollback.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <cstdio>
#include <utility>

#include <fmt/ranges.h>
#include <xxh3.h>

#if defined(_M_X86_64) || defined(__x86_64__)
#include <xmmintrin.h>
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
#include <intrin.h>
#endif

#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DSP.h"
#include "Core/HW/DSPHLE/DSPHLE.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/IOS/IOS.h"
#include "Core/Orca/Activity.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/HitboxView.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/HostMusic.h"
#include "Core/Orca/JitWarm.h"
#include "Core/Orca/Perf.h"
#include "Core/Rollback/ChunkChecksum.h"
#include "Core/Rollback/InputAge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/OverlayKey.h"
#include "Core/Orca/UX/Rumble.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/BenchRollback.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/InputGate.h"
#include "Core/Rollback/LoopTop.h"
#include "Core/Rollback/MatchSync.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/Rollback/SoundDiag.h"
#include "Core/Rollback/Step5Log.h"
#include "Core/Rollback/WriteMarks.h"
#include "Core/State.h"
#include "Core/System.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/GCAdapter.h"
#include "InputCommon/LocalInput.h"
#include "VideoCommon/GpuWorkProbe.h"
#include "VideoCommon/VideoState.h"

namespace Rollback
{
namespace
{
std::atomic<bool> s_in_snapshot{false};
std::atomic<bool> s_resimulating{false};
std::atomic<bool> s_load_wait{false};
std::atomic<s64> s_load_wait_set_ns{0};
constexpr s64 LOAD_WAIT_STALE_MS = 1000;
std::atomic<bool> s_final_resim_frame{false};
std::atomic<bool> s_scene_hidden{false};
u64 s_rerun_boundaries = 0;
u64 s_live_boundaries = 0;
std::atomic<int> s_section_mode{0};
thread_local bool t_section_thread = false;
std::chrono::steady_clock::time_point s_section_last;
std::map<std::string, double> s_save_section_ms;
std::map<std::string, double> s_load_section_ms;
u64 s_section_saves = 0;
u64 s_section_loads = 0;
double s_save_wait_ms = 0;
double s_save_setup_ms = 0;
double s_save_state_ms = 0;
double s_save_memory_ms = 0;
double s_save_cache_ms = 0;
double s_save_finish_ms = 0;
u64 s_timed_saves = 0;
double s_kind_wait_ms[2] = {};
double s_kind_state_ms[2] = {};
double s_kind_memory_ms[2] = {};
double s_kind_total_ms[2] = {};
u64 s_kind_saves[2] = {};

void BeginStateSections(int mode)
{
  s_section_last = std::chrono::steady_clock::now();
  t_section_thread = true;
  s_section_mode.store(mode, std::memory_order_release);
}

void EndStateSections()
{
  s_section_mode.store(0, std::memory_order_release);
  t_section_thread = false;
}

std::string DescribeStateSections(const std::map<std::string, double>& sections, u64 count)
{
  std::vector<std::pair<double, std::string>> sorted;
  for (const auto& [name, total] : sections)
    sorted.emplace_back(total / static_cast<double>(std::max<u64>(count, 1)), name);
  std::sort(sorted.rbegin(), sorted.rend());
  std::string out;
  for (const auto& [each, name] : sorted)
  {
    if (each < 0.005)
      break;
    out += fmt::format("{}{} {:.3f}", out.empty() ? "" : ", ", name, each);
  }
  return out.empty() ? "none over 0.005" : out;
}
bool s_frame_shown = true;
u64 s_frame_start_ticks = 0;
u64 s_frame_start_idle = 0;
bool s_frame_in_match = false;
std::chrono::steady_clock::time_point s_frame_start_wall{};
double s_frame_held_ms = 0;
int s_frame_held_frames = 0;
double s_frame_held_carry = 0;

void TimeEndedFrame(Core::System& system)
{
  s_frame_held_ms = 0;
  s_frame_held_frames = 0;
  const u64 ticks = system.GetCoreTiming().GetTicks();
  if (!s_frame_shown || s_frame_start_ticks == 0 || ticks <= s_frame_start_ticks)
    return;
  // Emulated cycles of a shown in-match frame, busy (not idle-skipped) and in all. Both PCs run
  // the same frames, so their per-match averages should agree; a gap means emulated timing
  // differs (e.g. host memory functions on one PC only).
  if (s_frame_in_match)
  {
    const u64 idle = system.GetCoreTiming().GetIdleTicks();
    const u64 total = ticks - s_frame_start_ticks;
    const u64 idled = idle >= s_frame_start_idle ? idle - s_frame_start_idle : 0;
    Diag::NoteShownFrameCycles(total > idled ? total - idled : 0, total);
  }
  const double rate = system.GetVideoInterface().GetTargetRefreshRate();
  const double frame_ms = 1000 / (rate > 0 ? rate : 59.94);
  const double emulated_ms = static_cast<double>(ticks - s_frame_start_ticks) * 1000 /
                             system.GetSystemTimers().GetTicksPerSecond();
  const double wall_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - s_frame_start_wall)
                             .count();
  s_frame_held_ms = Orca::Events::GameHeldMs(emulated_ms, wall_ms, frame_ms);
  s_frame_held_frames = Orca::Events::GameHeldFrames(s_frame_held_ms, frame_ms, s_frame_held_carry);
}

constexpr std::size_t RESTORE_PAGE = 4096;
constexpr u32 MEM1_VIRTUAL = 0x80000000u;
constexpr u32 MEM2_VIRTUAL = 0x90000000u;
constexpr u32 PHYSICAL_MASK = 0x1FFFFFFFu;

// Copies back the pages that differ and records them (physical); compiled code on them is dealt
// with afterwards by InvalidateRestoredCode, once every page is restored.
void RestoreRam(u8* live, const std::vector<u8>& saved, u32 virtual_base,
                std::unordered_set<u32>* changed_pages)
{
  const std::size_t size = saved.size();
  for (std::size_t offset = 0; offset < size; offset += RESTORE_PAGE)
  {
    const std::size_t length = std::min(RESTORE_PAGE, size - offset);
    if (std::memcmp(live + offset, saved.data() + offset, length) == 0)
      continue;
    std::memcpy(live + offset, saved.data() + offset, length);
    const u32 address = virtual_base + static_cast<u32>(offset);
    WriteMarks::MarkRange(address & PHYSICAL_MASK, length);
    changed_pages->insert(address & PHYSICAL_MASK);
  }
}

// Drops compiled code on the restored pages. Must run once RAM holds its final bytes. By default
// it keeps every block whose code bytes are unchanged since it was compiled (most bytes that
// change on a code page are data, and recompiling such blocks costs 3-10 ms per
// rollback); ORCA_TEST_JIT_ERASE_ON_LOAD=1 erases every block on a changed page,
// the old behaviour, for comparison. A RESTORE_PAGE page never crosses a guest MMU page, so
// physical | 0x80000000 is its effective address in both MEM1 (0x80..) and MEM2 (0x90..).
void InvalidateRestoredCode(Core::System& system, const std::unordered_set<u32>& changed_pages)
{
  static const bool erase_all = Orca::GetEnv("ORCA_TEST_JIT_ERASE_ON_LOAD") == "1";
  auto& jit = system.GetJitInterface();
  u64 kept = 0, erased = 0;
  for (const u32 physical : changed_pages)
  {
    const u32 address = physical | MEM1_VIRTUAL;
    if (erase_all)
    {
      jit.InvalidateICache(address, static_cast<u32>(RESTORE_PAGE), true);
      continue;
    }
    const auto [page_kept, page_erased] =
        jit.InvalidateRestoredCode(address, static_cast<u32>(RESTORE_PAGE));
    kept += page_kept;
    erased += page_erased;
  }
  Diag::CostNoteRestoredCode(kept, erased);
}

void ForgetLearnedJitAddresses(Core::System& system, const std::unordered_set<u32>& changed_pages)
{
  auto* jit = static_cast<JitBase*>(system.GetJitInterface().GetCore());
  if (!jit || changed_pages.empty())
    return;
  const auto in_changed_page = [&changed_pages](u32 address) {
    return changed_pages.contains(address & PHYSICAL_MASK & ~static_cast<u32>(RESTORE_PAGE - 1));
  };
  std::erase_if(jit->js.fifoWriteAddresses, in_changed_page);
  std::erase_if(jit->js.pairedQuantizeAddresses, in_changed_page);
  std::erase_if(jit->js.noSpeculativeConstantsAddresses, in_changed_page);
}

IOS::HLE::FS::HostFileSystem* HostNand(Core::System& system)
{
  IOS::HLE::EmulationKernel* ios = system.GetIOS();
  return ios ? static_cast<IOS::HLE::FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
}
}

u64 RamChecksum(std::span<const u8> mem1, std::span<const u8> mem2)
{
  constexpr u32 mem2_physical = 0x10000000u;
  return ChunkSum(0, mem1.data(), mem1.size()) + ChunkSum(mem2_physical, mem2.data(), mem2.size());
}

bool InSnapshotDoState()
{
  return s_in_snapshot.load(std::memory_order_relaxed);
}

bool IsResimulating()
{
  return s_resimulating.load(std::memory_order_relaxed);
}

namespace
{
s64 LoadWaitNowNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

bool IsLoadWait()
{
  if (!s_load_wait.load(std::memory_order_relaxed))
    return false;
  // A flag no wait step has set for a second is stale (the wait's loop top stopped coming: the
  // game was stopped or reset mid-wait). It must not leave the game unthrottled and silent.
  const s64 age_ns = LoadWaitNowNs() - s_load_wait_set_ns.load(std::memory_order_relaxed);
  if (age_ns <= LOAD_WAIT_STALE_MS * 1'000'000)
    return true;
  if (s_load_wait.exchange(false, std::memory_order_relaxed))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: WARNING: the unthrottled load wait was left on for "
                   "{} ms with no wait step; turned off",
                   age_ns / 1'000'000);
  }
  return false;
}

void SetLoadWait(bool load_wait)
{
  if (load_wait)
    s_load_wait_set_ns.store(LoadWaitNowNs(), std::memory_order_relaxed);
  s_load_wait.store(load_wait, std::memory_order_relaxed);
}

// Read-gap accounting (Rollback.h, GapCause). Log only: nothing here is read by the game or by
// any wait.
namespace
{
using GapClock = std::chrono::steady_clock;

// A cause whose time runs across frame boundaries (a rollback's re-run, the file IO wait): from
// its start to its end, less the time counted under the other causes meanwhile (the waits counted
// on their own, the frame boundary code's own time, the limiter's sleep). Each stretch of wall
// time is meant to land under one cause only.
struct GapSpan
{
  bool open = false;
  GapClock::time_point from{};
  double known_at = 0;
  double slept_at = 0;
};

struct GapAccount
{
  bool on = false;
  GapClock::time_point last_read{};
  // Since the newest live read.
  std::array<double, GAP_CAUSES> ms{};
  double throttle_at_read = 0;
  // The frame boundary code's own time (less the waits counted on their own and the limiter's
  // sleep inside it) in the boundaries already left; those waits' time in the boundary now open,
  // and the limiter's sleep count when it opened.
  double boundary_ms = 0;
  double boundary_inside_ms = 0;
  double boundary_slept_at = 0;
  int boundary_depth = 0;
  bool boundary_open = false;
  GapClock::time_point boundary_from{};
  GapSpan rerun;
  GapSpan io;
  // The fight's state as of the newest live frame boundary.
  bool in_play = false;
  bool in_play_at_read = false;
  u32 game_frame = 0;
  u32 fight_clock = 0;
  u32 gaps_logged = 0;  // this fight's "where the time went" lines
};
GapAccount s_gap;
ReadGapInfo s_last_read_gap;

double GapMs(GapClock::duration time)
{
  return std::chrono::duration<double, std::milli>(time).count();
}

double GapThrottleSleptMs()
{
  return Core::System::GetInstance().GetCoreTiming().ThrottleSleptMs();
}

// The open frame boundary's own time up to `now`: less the waits counted on their own inside it,
// and less the limiter's sleep inside it (that is throttle sleep's).
double GapOpenBoundaryMs(GapClock::time_point now)
{
  if (!s_gap.boundary_open)
    return 0;
  const double slept_ms = std::max(0.0, GapThrottleSleptMs() - s_gap.boundary_slept_at);
  return std::max(0.0,
                  GapMs(now - s_gap.boundary_from) - s_gap.boundary_inside_ms - slept_ms);
}

// All the time counted so far under a cause other than the limiter's sleep, the boundary still
// open included.
double GapKnownMs(GapClock::time_point now)
{
  double known = s_gap.boundary_ms + GapOpenBoundaryMs(now);
  for (const double each : s_gap.ms)
    known += each;
  return known;
}

void GapSpanBegin(GapSpan& span)
{
  if (!s_gap.on || span.open)
    return;
  const GapClock::time_point now = GapClock::now();
  span.open = true;
  span.from = now;
  span.known_at = GapKnownMs(now);
  span.slept_at = GapThrottleSleptMs();
}

// The span's own time up to `now`: less the other causes' time meanwhile (the boundary now open
// too, so a span that ends inside one does not take the boundary's time), and less the limiter's
// sleep meanwhile, which stays under throttle sleep.
double GapSpanSoFar(const GapSpan& span, GapClock::time_point now)
{
  const double nested = std::max(0.0, GapKnownMs(now) - span.known_at);
  const double slept_ms = std::max(0.0, GapThrottleSleptMs() - span.slept_at);
  return std::max(0.0, GapMs(now - span.from) - nested - slept_ms);
}

void GapSpanEnd(GapSpan& span, GapCause cause, GapClock::time_point now)
{
  if (!span.open)
    return;
  span.open = false;
  if (!s_gap.on)
    return;
  s_gap.ms[static_cast<std::size_t>(cause)] += GapSpanSoFar(span, now);
}

void GapNoteResimulating(bool resimulating)
{
  if (resimulating)
  {
    GapSpanBegin(s_gap.rerun);
    return;
  }
  if (!s_gap.rerun.open)
    return;
  const GapClock::time_point now = GapClock::now();
  GapSpanEnd(s_gap.rerun, GapCause::RollbackRerun, now);
  // The boundary that ends a re-run was entered re-running: its live part counts from here.
  if (s_gap.boundary_depth > 0 && !s_gap.boundary_open)
  {
    s_gap.boundary_open = true;
    s_gap.boundary_from = now;
    s_gap.boundary_inside_ms = 0;
    s_gap.boundary_slept_at = GapThrottleSleptMs();
  }
}

// The frame boundary code, entered live (ProcessBoundary, and the gameplay loop top around it).
class GapBoundaryScope
{
public:
  GapBoundaryScope()
  {
    if (s_gap.boundary_depth++ == 0 && s_gap.on && !IsResimulating())
    {
      s_gap.boundary_open = true;
      s_gap.boundary_from = GapClock::now();
      s_gap.boundary_inside_ms = 0;
      s_gap.boundary_slept_at = GapThrottleSleptMs();
    }
  }
  ~GapBoundaryScope()
  {
    if (--s_gap.boundary_depth != 0 || !s_gap.boundary_open)
      return;
    if (!s_gap.on)
    {
      s_gap.boundary_open = false;
      return;
    }
    const GapClock::time_point now = GapClock::now();
    const GapClock::time_point from = s_gap.boundary_from;
    const double own_ms = GapOpenBoundaryMs(now);
    s_gap.boundary_open = false;
    s_gap.boundary_ms += own_ms;
    s_gap.boundary_inside_ms = 0;
    // A re-run or an IO wait that began inside this boundary is counted from the boundary's end.
    const double slept_now = GapThrottleSleptMs();
    for (GapSpan* span : {&s_gap.rerun, &s_gap.io})
    {
      if (span->open && span->from >= from)
      {
        span->from = now;
        span->known_at = GapKnownMs(now);
        span->slept_at = slept_now;
      }
    }
  }
  GapBoundaryScope(const GapBoundaryScope&) = delete;
  GapBoundaryScope& operator=(const GapBoundaryScope&) = delete;
};

// A live read at `read_time` ends a gap: the sums start over.
void GapStartOver(GapClock::time_point read_time)
{
  if (!s_gap.on)
    s_gap.gaps_logged = 0;
  s_gap.on = true;
  s_gap.last_read = read_time;
  s_gap.ms.fill(0.0);
  s_gap.throttle_at_read = GapThrottleSleptMs();
  s_gap.boundary_ms = 0;
  s_gap.boundary_inside_ms = 0;
  s_gap.boundary_slept_at = s_gap.throttle_at_read;
  if (s_gap.boundary_open)
    s_gap.boundary_from = read_time;
  for (GapSpan* span : {&s_gap.rerun, &s_gap.io})
  {
    if (!span->open)
      continue;
    span->from = read_time;
    span->known_at = 0;
    span->slept_at = s_gap.throttle_at_read;
  }
  s_gap.in_play_at_read = s_gap.in_play;
}

// Outside an online fight: nothing is counted.
void GapTurnOff()
{
  if (!s_gap.on)
    return;
  s_gap.on = false;
  s_gap.boundary_open = false;
  s_gap.rerun.open = false;
  s_gap.io.open = false;
  s_gap.in_play = false;
  s_gap.in_play_at_read = false;
  s_last_read_gap = ReadGapInfo{};
}
}  // namespace

const char* GapCauseName(GapCause cause)
{
  switch (cause)
  {
  case GapCause::PeerInput:
    return "waiting for the other player's input (stall)";
  case GapCause::TimeSync:
    return "waiting for the other player's game to catch up (time sync)";
  case GapCause::FightBarrier:
    return "waiting at the fight's start barrier";
  case GapCause::RollbackLoad:
    return "rollback load";
  case GapCause::RollbackRerun:
    return "rollback re-run";
  case GapCause::SnapshotSave:
    return "saving the frame for rollback";
  case GapCause::IoWait:
    return "waiting for file and sound loads";
  case GapCause::OtherWait:
    return "other known waits";
  case GapCause::TestHitch:
    return "forced test hitch";
  case GapCause::Throttle:
    return "throttle sleep";
  case GapCause::BoundaryWork:
    return "other frame boundary work";
  case GapCause::Unexplained:
    return "unexplained (running the game: emulation, graphics, disc)";
  case GapCause::Count:
    break;
  }
  return "?";
}

bool GapTimeOn()
{
  return s_gap.on;
}

void GapAddMs(GapCause cause, double ms)
{
  if (!s_gap.on || !(ms > 0) || cause >= GapCause::Throttle)
    return;
  s_gap.ms[static_cast<std::size_t>(cause)] += ms;
  if (s_gap.boundary_open)
    s_gap.boundary_inside_ms += ms;
}

ReadGapInfo ReadGapAt(std::chrono::steady_clock::time_point at)
{
  ReadGapInfo info;
  if (!s_gap.on)
    return info;
  info.known = true;
  info.in_play = ReadGapInPlay();
  info.gap_ms = std::max(0.0, GapMs(at - s_gap.last_read));
  info.ms = s_gap.ms;
  const auto add_open = [&info, at](const GapSpan& span, GapCause cause) {
    if (span.open)
      info.ms[static_cast<std::size_t>(cause)] += GapSpanSoFar(span, at);
  };
  add_open(s_gap.rerun, GapCause::RollbackRerun);
  add_open(s_gap.io, GapCause::IoWait);
  // All of the limiter's sleep in the gap: the spans and the boundaries leave theirs out.
  info.ms[static_cast<std::size_t>(GapCause::Throttle)] =
      std::max(0.0, GapThrottleSleptMs() - s_gap.throttle_at_read);
  info.ms[static_cast<std::size_t>(GapCause::BoundaryWork)] =
      s_gap.boundary_ms + GapOpenBoundaryMs(at);
  double known_ms = 0;
  for (std::size_t cause = 0; cause < static_cast<std::size_t>(GapCause::Unexplained); ++cause)
    known_ms += info.ms[cause];
  info.ms[static_cast<std::size_t>(GapCause::Unexplained)] =
      std::max(0.0, info.gap_ms - known_ms);
  info.over_ms = std::max(0.0, known_ms - info.gap_ms);
  std::size_t most = static_cast<std::size_t>(GapCause::Unexplained);
  for (std::size_t cause = 0; cause < GAP_CAUSES; ++cause)
  {
    if (info.ms[cause] > info.ms[most])
      most = cause;
  }
  info.dominant = static_cast<GapCause>(most);
  return info;
}

const ReadGapInfo& LastReadGapInfo()
{
  return s_last_read_gap;
}

std::string DescribeReadGap(const ReadGapInfo& gap)
{
  if (!gap.known)
    return "not known (no earlier controller read in this fight)";
  std::string text;
  for (std::size_t cause = 0; cause < GAP_CAUSES; ++cause)
  {
    if (gap.ms[cause] < 0.5)
      continue;
    text += fmt::format("{}{} {:.1f} ms", text.empty() ? "" : ", ",
                        GapCauseName(static_cast<GapCause>(cause)), gap.ms[cause]);
  }
  if (text.empty())
    text = "nothing of 0.5 ms or more";
  if (gap.over_ms >= 0.5)
  {
    text += fmt::format("; COUNTED {:.1f} ms MORE than the gap lasted (causes overlap)",
                        gap.over_ms);
  }
  return text;
}

bool FightInPlay()
{
  return s_gap.on && s_gap.in_play;
}

bool ReadGapInPlay()
{
  return s_gap.on && s_gap.in_play && s_gap.in_play_at_read;
}

void SetResimulating(bool resimulating)
{
  const bool before = s_resimulating.load(std::memory_order_relaxed);
  s_resimulating.store(resimulating, std::memory_order_relaxed);
  if (s_gap.on && before != resimulating)
    GapNoteResimulating(resimulating);
}

namespace
{
// The effect memory as the first load of a rollback found it, written back at the first live
// audio frame after the re-run (CPU thread: loads and AXWii's HLE both run there).
// With it, each effect bus's hand-off buffers (run 230924: the effect memory written back alone
// left the effects' join after a re-run at 1240-2662 against ~150 ordinary). The game's effects
// read their input from these and leave their output there for the DSP, so after a re-run they
// held what the re-run's audio frames fed the effects and what the moved-on effects made: the
// first live frames mixed that, then the written-back state jumped back. They go back by role
// (just written, just read, the third), since the re-run turned AX's ring of three on.
struct HandOffHold
{
  std::array<u32, 3> roles{};
  std::array<std::vector<u8>, 3> copy;
};
struct EffectHold
{
  bool pending = false;
  std::vector<std::pair<u32, u32>> ranges;
  std::vector<u8> copy;
  std::array<HandOffHold, 3> handoff;
  u64 restores = 0, restores_changed = 0, bytes_changed = 0;
  // Hand-off: buffers written back, those the re-run had changed (and bytes), re-runs that left
  // any changed, re-runs that turned the ring (roles on other buffers), buffers skipped (role not
  // known at the load or now).
  u64 handoff_buffers = 0, handoff_changed = 0, handoff_bytes = 0, handoff_reruns_changed = 0;
  u64 handoff_turned = 0, handoff_skipped = 0;
};
EffectHold s_effect_hold;

void HoldHandOff(const Memory::MemoryManager& memory, EffectHold& h)
{
  for (int bus = 0; bus < 3; ++bus)
  {
    HandOffHold& held = h.handoff[bus];
    held.roles = SoundDiag::AuxHandOffRoles(bus);
    for (std::size_t r = 0; r < held.roles.size(); ++r)
    {
      held.copy[r].clear();
      if (!held.roles[r])
        continue;
      const u8* p = memory.GetPointerForRangeReadOnly(held.roles[r], SoundDiag::AUX_HANDOFF_SIZE);
      if (p)
        held.copy[r].assign(p, p + SoundDiag::AUX_HANDOFF_SIZE);
      else
        held.roles[r] = 0;
    }
  }
}

void RestoreHandOff(Memory::MemoryManager& memory, EffectHold& h)
{
  bool any_changed = false, turned = false;
  for (int bus = 0; bus < 3; ++bus)
  {
    const HandOffHold& held = h.handoff[bus];
    const std::array<u32, 3> now = SoundDiag::AuxHandOffRoles(bus);
    for (std::size_t r = 0; r < now.size(); ++r)
    {
      if (!held.roles[r] && !now[r])
        continue;
      if (!held.roles[r] || !now[r] || held.copy[r].size() != SoundDiag::AUX_HANDOFF_SIZE)
      {
        ++h.handoff_skipped;
        continue;
      }
      turned |= held.roles[r] != now[r];
      u8* const p = memory.GetPointerForRange(now[r], SoundDiag::AUX_HANDOFF_SIZE);
      if (!p)
      {
        ++h.handoff_skipped;
        continue;
      }
      ++h.handoff_buffers;
      if (std::memcmp(p, held.copy[r].data(), SoundDiag::AUX_HANDOFF_SIZE) != 0)
      {
        u64 bytes = 0;
        for (u32 i = 0; i < SoundDiag::AUX_HANDOFF_SIZE; ++i)
          bytes += p[i] != held.copy[r][i];
        std::memcpy(p, held.copy[r].data(), SoundDiag::AUX_HANDOFF_SIZE);
        ++h.handoff_changed;
        h.handoff_bytes += bytes;
        any_changed = true;
      }
    }
  }
  h.handoff_reruns_changed += any_changed;
  h.handoff_turned += turned;
}
}  // namespace

void RestoreEffectsAfterRerun(Memory::MemoryManager& memory)
{
  EffectHold& h = s_effect_hold;
  if (!h.pending)
    return;
  h.pending = false;
  RestoreHandOff(memory, h);
  u64 at = 0, changed = 0;
  for (const auto& [address, size] : h.ranges)
  {
    u8* const p = memory.GetPointerForRange(address, size);
    if (!p || at + size > h.copy.size())
      break;
    // Changed 1 KiB pieces (a cheap measure of how far the re-run moved the effects), then the
    // range back as it was.
    constexpr u32 PIECE = 1024;
    for (u32 off = 0; off < size; off += PIECE)
    {
      const u32 n = std::min(PIECE, size - off);
      if (std::memcmp(p + off, h.copy.data() + at + off, n) != 0)
      {
        changed += n;
        std::memcpy(p + off, h.copy.data() + at + off, n);
      }
    }
    at += size;
  }
  ++h.restores;
  if (changed)
  {
    ++h.restores_changed;
    h.bytes_changed += changed;
  }
}

void NoteStateSection(const char* name)
{
  if (!t_section_thread)
    return;
  const int mode = s_section_mode.load(std::memory_order_acquire);
  if (mode == 0)
    return;
  const auto now = std::chrono::steady_clock::now();
  const double elapsed = std::chrono::duration<double, std::milli>(now - s_section_last).count();
  s_section_last = now;
  (mode == 1 ? s_save_section_ms : s_load_section_ms)[name] += elapsed;
}

void SetFinalResimFrame(bool final_frame)
{
  s_final_resim_frame.store(final_frame, std::memory_order_relaxed);
}

bool SceneHidden()
{
  return s_scene_hidden.load(std::memory_order_relaxed);
}

SnapshotScope::SnapshotScope()
{
  s_in_snapshot.store(true, std::memory_order_relaxed);
  VideoCommon_SetRollbackSnapshot(true);
}

SnapshotScope::~SnapshotScope()
{
  VideoCommon_SetRollbackSnapshot(false);
  s_in_snapshot.store(false, std::memory_order_relaxed);
}

SnapshotRing::SnapshotRing(std::size_t slots) : m_slots(std::max<std::size_t>(slots, 2))
{
}

SnapshotRing::~SnapshotRing()
{
  Cow::Disarm(this);
}

void SnapshotRing::Forget(Slot* slot)
{
  if (slot->cow_id != 0)
    Cow::Drop(slot->cow_id);
  slot->cow_id = 0;
  slot->frame = -1;
  slot->video_capture.reset();
  slot->region = false;
  slot->gameplay_sum.reset();
  slot->scene = 0;
  slot->next_scene_queued = false;
}

namespace
{
bool s_region_match_played = false;
// Returned for every checksum frame outside a match once a region match ran: both peers return
// it, so the check passes (whole-RAM checks are off, port guide G4.1).
constexpr u64 REGION_CHECKS_OFF = 0x6770726200000000ull;

// The gameplay checksum for a frame saved in a match while gameplay mode is installed; none
// outside a match, so both peers fall back to the same rule for that frame.
std::optional<u64> InMatchGameplaySum(Core::System& system)
{
  if (!LoopTop::Installed())
    return std::nullopt;
  const Core::CPUThreadGuard guard(system);
  if (!Orca::JitWarm::SceneIsMatch(guard).value_or(false))
    return std::nullopt;
  return Region::GameplayChecksum(system.GetMemory());
}
}  // namespace

bool RegionMatchPlayed()
{
  return s_region_match_played;
}

namespace
{
constexpr u32 SET_BLOCK = 64 * 1024;
constexpr std::size_t SET_FRAMES_KEPT = 30;
// The newest kept frames also keep a hash per 256 bytes (run 091901: a 64 KiB block could not
// tell sound, drawing and gameplay memory apart).
constexpr u32 SET_GRAIN = 256;
constexpr std::size_t SET_FINE_KEPT = 3;
constexpr int SET_HASH_LOGGED_EVERY = 600;
constexpr u32 MEM2_PHYSICAL = 0x10000000u;
// A piece of the set inside one 64 KiB block (physical address).
struct SetPiece
{
  u32 physical;
  u32 size;
};
struct SetFrame
{
  int frame = 0;
  u64 whole = 0;
  // In-fight frames since this side's last re-run frame (0 = saved in a re-run, -1 = none yet),
  // and its re-run frames so far.
  int quiet = -1;
  int reruns = 0;
  std::vector<u64> mem1, mem2;
  // A hash per SET_GRAIN bytes (0 = no byte of the set there); empty once the frame is old.
  std::vector<u32> fine1, fine2;
  // The bytes of the listed pieces (SetDumpAddresses), kept as long as the grain hashes.
  struct Dump
  {
    u32 address = 0;
    // The game heap allocation holding it (0 = not found) and that allocation's first bytes.
    u32 alloc = 0;
    u32 alloc_size = 0;
    std::array<u8, 32> head{};
    std::array<u8, SET_GRAIN> bytes{};
  };
  std::vector<Dump> dumps;
};
int s_set_last_rerun = -1;
int s_set_reruns = 0;
// Desync report: the gameplay checksum of every frame saved in a fight (most frames: the session
// saves all but a few), newest FRAME_SUMS_KEPT. A rollback load drops the frames after the loaded
// one, so a kept frame is of its last run.
constexpr std::size_t FRAME_SUMS_KEPT = 300;
std::deque<std::pair<int, u64>> s_frame_sums;
void DropFrameSumsFrom(s64 frame)
{
  while (!s_frame_sums.empty() && s_frame_sums.back().first >= frame)
    s_frame_sums.pop_back();
}
void NoteFrameSum(s64 frame, u64 sum)
{
  DropFrameSumsFrom(frame);
  s_frame_sums.emplace_back(static_cast<int>(frame), sum);
  while (s_frame_sums.size() > FRAME_SUMS_KEPT)
    s_frame_sums.pop_front();
}
// A rollback load was made and the first run after its re-run frames has not been saved yet. A
// frame's save runs at the loop top after the frame before it, so the save that follows the last
// re-run frame is no longer "resimulating" (run 094251 missed that frame: a depth-1 rollback
// counted as none).
bool s_set_after_load = false;

// Pieces of the set that differ between two PCs after a rollback and have no name yet (run
// 094251, 2 players): their bytes go to the blocks file with the newest frames, so the summary
// can show the words that differ and the object they are in. ORCA_SET_DUMP=hex,hex,... replaces
// the list.
const std::vector<u32>& SetDumpAddresses()
{
  static const std::vector<u32> list = [] {
    std::vector<u32> out;
    const std::string value = Orca::GetEnv("ORCA_SET_DUMP");
    if (!value.empty())
    {
      for (std::size_t at = 0; at < value.size();)
      {
        const std::size_t end = std::min(value.find(',', at), value.size());
        const u32 address =
            static_cast<u32>(std::strtoul(value.substr(at, end - at).c_str(), nullptr, 16));
        if (address != 0 && out.size() < 64)
          out.push_back(address & ~(SET_GRAIN - 1));
        at = end + 1;
      }
      return out;
    }
    return std::vector<u32>{
        // System heap (+d9a0, +f2a0, +111a0, +2dea0, +4f9a0, +586a0, +5c8a0, +5fda0)
        0x8061F900, 0x80621200, 0x80623100, 0x8063FE00, 0x80661900, 0x8066A600, 0x8066E800,
        0x80671D00,
        // StageInstance (+62ca0, +6dca0, +738a0, +7baa0)
        0x81531100, 0x8153C100, 0x81541D00, 0x81549F00,
        // OverlayCommon+516da0 (tick-derived counter 0x80B8A2BC)
        0x80B8A200,
        // Fighter1Instance (+4b3a0, +4b9a0), Fighter2Instance (+3ba0, +3ca0, +3fa0, +40a0,
        // +3b6a0, +47da0)
        0x81285F00, 0x81286500, 0x81290700, 0x81290800, 0x81290B00, 0x81290C00, 0x812C8200,
        0x812D4900,
        // Tmp+160a0, Fighter1Resoruce+e7a00 (first of 102 pieces in a row)
        0x8105FF00, 0x91607400,
        // nw4r g3d .sdata (std::sort pivot counters), the .sbss piece with lbl_805A0368
        0x8059E900, 0x805A0300,
        // Not in the set: the object serial counter 0x8059C668, the candidate
        // for the instance-heap pieces
        0x8059C600,
        // The .sbss piece with lbl_805A01D0 (pointer to the sound manager, whose slot table at
        // +0x2D4 the sound handles index) and lbl_805A01D4 (the sound handle serial): the
        // pointer's value tells which heap the table is in, so whether the set covers it
        0x805A0100};
  }();
  return list;
}

// The bytes at a guest address, or null when [address, address + size) is not all in MEM1 or MEM2.
const u8* SetDumpPointer(Memory::MemoryManager& memory, u32 address, u32 size)
{
  const u64 physical = address & 0x1FFFFFFF;
  const bool high = physical >= MEM2_PHYSICAL;
  const u64 offset = high ? physical - MEM2_PHYSICAL : physical;
  const u64 limit = high ? (memory.GetEXRAM() ? memory.GetExRamSize() : 0) : memory.GetRamSize();
  if (offset + size > limit)
    return nullptr;
  return (high ? memory.GetEXRAM() : memory.GetRAM()) + offset;
}

void RecordSetDumps(Memory::MemoryManager& memory, SetFrame& record)
{
  for (const u32 address : SetDumpAddresses())
  {
    const u8* data = SetDumpPointer(memory, address, SET_GRAIN);
    if (!data)
      continue;
    SetFrame::Dump dump;
    dump.address = address;
    std::memcpy(dump.bytes.data(), data, SET_GRAIN);
    // The allocation: the nearest block header of Brawl's heaps at or below the address whose
    // block reaches it. A header is 0x20 bytes on a 0x20 boundary (seen in run 102029's dumps,
    // e.g. 81290700: 8128cb60 000000a0 0 0 0 81290700): +0 the heap's start, +4 the block's
    // size with the header, +0x14 the header's own address; the data follows at +0x20.
    const auto be32 = [](const u8* p) {
      return (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | u32{p[3]};
    };
    for (u32 back = 0; back <= 0x40000; back += 0x20)
    {
      const u32 header = address - back;
      const u8* h = SetDumpPointer(memory, header, 0x20 + 32);
      if (!h)
        break;
      if (be32(h + 0x14) != header)
        continue;
      const u32 heap = be32(h);
      const u32 size = be32(h + 4);
      if (heap < 0x80000000 || heap > header || size < 0x20 || size > 0x4000000 ||
          u64{header} + size <= address)
      {
        continue;
      }
      dump.alloc = header + 0x20;
      dump.alloc_size = size - 0x20;
      std::memcpy(dump.head.data(), h + 0x20, dump.head.size());
      break;
    }
    record.dumps.push_back(dump);
  }
}
// The set's ranges with their names, for the blocks file (memory outside the heaps gets a name).
std::vector<Region::Range> s_set_named;
std::vector<SetPiece> s_set_pieces;
u64 s_set_piece_bytes = 0;
std::deque<SetFrame> s_set_frames;
int s_set_records = 0;
double s_set_ms = 0;
double s_set_max_ms = 0;

int SetHashEvery()
{
  static const int every = [] {
    const std::string value = Orca::GetEnv("ORCA_SET_HASH_EVERY");
    // Off unless a test asks for the blocks file: a record cost about 6 ms (run 085702), which
    // ordinary play should not pay once a second.
    if (value.empty())
      return Orca::GetEnv("ORCA_DESYNC_BLOCKS").empty() ? 0 : 60;
    return std::clamp(std::atoi(value.c_str()), 0, 36000);
  }();
  return every;
}

// The set's bytes as pieces: its ranges less the ranges a load never writes, cut at 64 KiB.
void BuildSetPieces(const Region::Resolved& set)
{
  const auto merged = [](const std::vector<Region::Range>& ranges) {
    std::vector<std::pair<u64, u64>> spans;
    for (const Region::Range& r : ranges)
    {
      if (r.size != 0)
        spans.emplace_back(r.address & 0x1FFFFFFF, u64{r.address & 0x1FFFFFFF} + r.size);
    }
    std::sort(spans.begin(), spans.end());
    std::vector<std::pair<u64, u64>> out;
    for (const auto& span : spans)
    {
      if (!out.empty() && span.first <= out.back().second)
        out.back().second = std::max(out.back().second, span.second);
      else
        out.push_back(span);
    }
    return out;
  };
  const auto in = merged(set.ranges);
  const auto left_out = merged(set.exclude);
  s_set_pieces.clear();
  s_set_piece_bytes = 0;
  s_set_named = set.ranges;
  const auto add = [](u64 from, u64 to) {
    while (from < to)
    {
      const u64 end = std::min(to, (from / SET_BLOCK + 1) * SET_BLOCK);
      s_set_pieces.push_back({static_cast<u32>(from), static_cast<u32>(end - from)});
      s_set_piece_bytes += end - from;
      from = end;
    }
  };
  for (const auto& [begin, end] : in)
  {
    u64 at = begin;
    for (const auto& [out_begin, out_end] : left_out)
    {
      if (out_end <= at || out_begin >= end)
        continue;
      if (out_begin > at)
        add(at, out_begin);
      at = std::max(at, out_end);
    }
    if (at < end)
      add(at, end);
  }
}

// The set trace (ORCA_SET_TRACE=<file>; the misprediction test, PORT_GUIDE roadmap step 2): a line
// for every set record, so two copies' files can be compared frame by frame from the fight's first
// record on (the blocks file keeps only the newest records). A frame saved again in a re-run
// writes a new line; the last final line of a frame is the one that counts.
//   settrace 2 bucket <bytes> mem1 <buckets> mem2 <buckets>
//   t <frame> <game frame> <1 if saved in a re-run> <1 if final> <1 from game set or a quit on>
//     <whole set hash> <gameplay checksum> <pads of the frame before, a seat, or ->
//     <mem1 buckets> | <mem2 buckets>      (the buckets only on a final line)
// Final: every input up to the frame before was confirmed when that frame ran, so this record is
// not of a guess. A frame guessed wrong is re-run, but saved again only if the session wants a
// snapshot of it, so a record that is not final may be the last one of its frame: compare final
// records only.
// A bucket is one 64 KiB block, as in the blocks file: its hash folded to 32 bits, 0 where the set
// has no bytes there. (At 1 MiB the values that differ on every frame, such as
// 0x80B8A2BC and the .sbss sum at 0x805A0368, would have hidden their neighbours.)
// Frames after game set can't be kept the same, hence the mark.
constexpr u64 SET_TRACE_BUCKET = SET_BLOCK;

void WriteSetTrace(Memory::MemoryManager& memory, const SetFrame& record)
{
  static std::FILE* const file = [] {
    const std::string path = Orca::GetEnv("ORCA_SET_TRACE");
    std::FILE* opened = path.empty() ? nullptr : std::fopen(path.c_str(), "w");
    if (!path.empty())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Set trace: {} {}; a line a set record (every {} frames)",
                     opened ? "writing" : "CANNOT OPEN", path, SetHashEvery());
    }
    return opened;
  }();
  if (!file)
    return;
  const std::size_t per_bucket = SET_TRACE_BUCKET / SET_BLOCK;
  static bool s_header = false;
  if (!std::exchange(s_header, true))
  {
    std::fprintf(file, "settrace 2 bucket %llu mem1 %zu mem2 %zu\n",
                 static_cast<unsigned long long>(SET_TRACE_BUCKET),
                 (record.mem1.size() + per_bucket - 1) / per_bucket,
                 (record.mem2.size() + per_bucket - 1) / per_bucket);
  }
  // The save notes the frame's gameplay checksum just before it records the set.
  const u64 gameplay_sum = !s_frame_sums.empty() && s_frame_sums.back().first == record.frame ?
                               s_frame_sums.back().second :
                               0;
  const Region::MatchEndSignals match_end = Region::ReadMatchEnd(memory);
  const bool final_record = Orca::Net::UsedPadsConfirmed() >= record.frame - 1;
  std::string line = fmt::format("t {} {} {} {} {} {:016x} {:016x} ", record.frame,
                                 match_end.game_frame, IsResimulating() ? 1 : 0,
                                 final_record ? 1 : 0, match_end.Ending() ? 1 : 0, record.whole,
                                 gameplay_sum);
  if (const auto pads = Orca::Net::UsedPadsOf(record.frame - 1))
  {
    for (std::size_t seat = 0; seat < 2; ++seat)
    {
      for (const u8 byte : (*pads)[seat])
        line += fmt::format("{:02x}", byte);
      line += seat == 0 ? "," : "";
    }
  }
  else
  {
    line += '-';
  }
  for (const std::vector<u64>* blocks : {&record.mem1, &record.mem2})
  {
    if (!final_record)
      break;
    line += blocks == &record.mem1 ? "" : " |";
    for (std::size_t first = 0; first < blocks->size(); first += per_bucket)
    {
      u64 fold = 0;
      for (std::size_t b = first; b < std::min(first + per_bucket, blocks->size()); ++b)
      {
        if ((*blocks)[b] != 0)
          fold = (fold ^ (*blocks)[b]) * 0x100000001b3ull + (b - first + 1);
      }
      if (fold == 0)
        line += " 0";
      else
        line += fmt::format(" {:08x}", static_cast<u32>(fold ^ (fold >> 32)) | 1u);
    }
  }
  line += '\n';
  std::fputs(line.c_str(), file);
  std::fflush(file);
}

void RecordSetBlocks(Memory::MemoryManager& memory, int frame)
{
  const int every = SetHashEvery();
  if (every <= 0 || s_set_pieces.empty())
    return;
  // The frame before this save was a re-run frame: every save after a load, up to and with the
  // first that is not itself in the re-run.
  const bool after_rerun = s_set_after_load || IsResimulating();
  if (!IsResimulating())
    s_set_after_load = false;
  if (after_rerun)
  {
    s_set_last_rerun = frame;
    ++s_set_reruns;
  }
  if (frame % every != 0)
    return;
  const auto start = std::chrono::steady_clock::now();
  while (!s_set_frames.empty() && s_set_frames.back().frame >= frame)
    s_set_frames.pop_back();
  const u64 mem1_size = memory.GetRamSize();
  const u64 mem2_size = memory.GetEXRAM() ? memory.GetExRamSize() : 0;
  SetFrame record;
  record.frame = frame;
  record.mem1.assign((mem1_size + SET_BLOCK - 1) / SET_BLOCK, 0);
  record.mem2.assign((mem2_size + SET_BLOCK - 1) / SET_BLOCK, 0);
  record.fine1.assign((mem1_size + SET_GRAIN - 1) / SET_GRAIN, 0);
  record.fine2.assign((mem2_size + SET_GRAIN - 1) / SET_GRAIN, 0);
  record.quiet = s_set_last_rerun < 0 ? -1 : std::max(0, frame - s_set_last_rerun);
  record.reruns = s_set_reruns;
  for (const SetPiece& piece : s_set_pieces)
  {
    const bool high = piece.physical >= MEM2_PHYSICAL;
    const u64 offset = high ? piece.physical - MEM2_PHYSICAL : piece.physical;
    if (offset + piece.size > (high ? mem2_size : mem1_size))
      continue;
    const u8* data = (high ? memory.GetEXRAM() : memory.GetRAM()) + offset;
    u64& block = (high ? record.mem2 : record.mem1)[offset / SET_BLOCK];
    std::vector<u32>& fine = high ? record.fine2 : record.fine1;
    // One pass: each 256-byte grain hashed, and the block's hash made from its grains'.
    for (u64 at = offset, end = offset + piece.size; at < end;)
    {
      const u64 grain_end = std::min(end, (at / SET_GRAIN + 1) * SET_GRAIN);
      const u64 h = XXH3_64bits(data + (at - offset), grain_end - at);
      u32& grain = fine[at / SET_GRAIN];
      grain = (grain ^ static_cast<u32>(h ^ (h >> 32))) * 16777619u + 1u;
      block = (block ^ h) * 0x100000001b3ull + 0x9e3779b97f4a7c15ull;
      at = grain_end;
    }
  }
  record.whole = XXH3_64bits(record.mem1.data(), record.mem1.size() * sizeof(u64)) ^
                 (XXH3_64bits(record.mem2.data(), record.mem2.size() * sizeof(u64)) *
                  0x100000001b3ull);
  const u64 whole = record.whole;
  WriteSetTrace(memory, record);
  RecordSetDumps(memory, record);
  s_set_frames.push_back(std::move(record));
  while (s_set_frames.size() > SET_FRAMES_KEPT)
    s_set_frames.pop_front();
  if (s_set_frames.size() > SET_FINE_KEPT)
  {
    SetFrame& old = s_set_frames[s_set_frames.size() - SET_FINE_KEPT - 1];
    std::vector<u32>().swap(old.fine1);
    std::vector<u32>().swap(old.fine2);
    std::vector<SetFrame::Dump>().swap(old.dumps);
  }
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  ++s_set_records;
  s_set_ms += ms;
  s_set_max_ms = std::max(s_set_max_ms, ms);
  if (frame % SET_HASH_LOGGED_EVERY == 0)
  {
    // Logged again if a re-run saves the frame again: the last line for a frame is the one that
    // counts (the summary script takes it).
    NOTICE_LOG_FMT(ROLLBACK,
                   "Set hash: frame {}: {:016x} ({} bytes in {} pieces, {:.2f} ms{})", frame,
                   whole, s_set_piece_bytes, s_set_pieces.size(), ms,
                   IsResimulating() ? ", in a re-run" : "");
  }
}
}  // namespace

std::string SetBlocksText()
{
  std::string text;
  // "sum <frame> <gameplay checksum>": the saved frames of the last seconds, each of its last
  // run. "pads ...": the pads the session handed the game for the last frames.
  for (const auto& [frame, sum] : s_frame_sums)
    text += fmt::format("sum {} {:016x}\n", frame, sum);
  text += Orca::Net::RecentUsedPadsText();
  static constexpr char HEX[] = "0123456789abcdef";
  for (const Region::Range& r : s_set_named)
  {
    if (r.size != 0)
      text += fmt::format("setrange {:08x} {:x} {}\n", r.address | 0x80000000u, r.size, r.label);
  }
  for (const SetFrame& f : s_set_frames)
  {
    // "setframe" marks a frame of the set (the lines before a fight are of all memory).
    text += fmt::format("setframe {} quiet {} reruns {} grain {}\n", f.frame, f.quiet, f.reruns,
                        f.fine1.empty() ? 0u : SET_GRAIN);
    for (const auto& [name, hashes] : {std::pair{"mem1", &f.mem1}, std::pair{"mem2", &f.mem2}})
    {
      text += fmt::format("frame {} {}", f.frame, name);
      for (const u64 h : *hashes)
        text += fmt::format(" {:016x}", h);
      text += '\n';
    }
    // The newest frames: a line per 64 KiB block with bytes of the set, 8 hex digits a grain.
    for (const auto& [name, blocks, fine] :
         {std::tuple{"mem1", &f.mem1, &f.fine1}, std::tuple{"mem2", &f.mem2, &f.fine2}})
    {
      const std::size_t per_block = SET_BLOCK / SET_GRAIN;
      for (std::size_t b = 0; b < blocks->size() && !fine->empty(); ++b)
      {
        if ((*blocks)[b] == 0)
          continue;
        text += fmt::format("fine {} {} {:x} ", f.frame, name, b);
        for (std::size_t g = b * per_block; g < std::min((b + 1) * per_block, fine->size()); ++g)
        {
          const u32 v = (*fine)[g];
          for (int shift = 28; shift >= 0; shift -= 4)
            text += HEX[(v >> shift) & 0xF];
        }
        text += '\n';
      }
    }
    // "dump <frame> <address> alloc <start> <size> head <32 bytes> bytes <256 bytes>".
    for (const SetFrame::Dump& d : f.dumps)
    {
      text += fmt::format("dump {} {:08x} alloc {:08x} {:x} head ", f.frame, d.address, d.alloc,
                          d.alloc_size);
      for (const u8 b : d.head)
      {
        text += HEX[b >> 4];
        text += HEX[b & 0xF];
      }
      text += " bytes ";
      for (const u8 b : d.bytes)
      {
        text += HEX[b >> 4];
        text += HEX[b & 0xF];
      }
      text += '\n';
    }
  }
  return text;
}

int SetBlockFrames()
{
  return static_cast<int>(s_set_frames.size());
}

void SnapshotRing::NoteMatchFrame(const Slot& slot)
{
  if (slot.gameplay_sum && (!m_first_match_frame || slot.frame < *m_first_match_frame))
    m_first_match_frame = slot.frame;
}

bool SnapshotRing::BeginRegionMode(Core::System& system)
{
  if (m_region)
    return true;
  bool armed_now;
  if (!UseCow(system, &armed_now))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: needs copy-on-write snapshots; staying with "
                           "whole-machine snapshots");
    return false;
  }
  m_region_set.reset();
  m_sound_physical.clear();
  if (!BuildRegionMask(system, true))
    return false;
  m_region = true;
  s_region_match_played = true;
  m_region_frames = 0;
  m_sound_restored_bytes = m_other_restored_bytes = 0;
  m_sound_restored_pages = m_other_restored_pages = 0;
  m_wait_changes = m_lock_findings = 0;
  m_coverage_checks = m_coverage_outside = m_coverage_most_voices = 0;
  m_effect_loads_checked = m_effect_loads_changed = m_effect_bytes_changed = 0;
  s_effect_hold = {};
  m_counters_at_begin = Cow::GetCounters();
  SoundDiag::SetRegion(true);
  return true;
}

bool SnapshotRing::BuildRegionMask(Core::System& system, bool first)
{
  auto& memory = system.GetMemory();
  Region::Resolved now = Region::ResolveVanilla(memory);
  // Sound rollback: the sound engine joins the set, so a rollback rewinds the sounds with the
  // match instead of starting the re-run's sounds a second time.
  std::string sound_text;
  if (Orca::SoundRollbackOn())
  {
    std::vector<Region::Range> sound_ranges, effect_ranges;
    sound_text = Region::AddSoundEngine(memory, now, &sound_ranges, &effect_ranges);
    m_effect_ranges.clear();
    for (const Region::Range& r : effect_ranges)
      m_effect_ranges.emplace_back(r.address, r.size);
    // Check 3: the cost split follows every sound range seen this match.
    for (const Region::Range& r : sound_ranges)
      m_sound_physical.emplace_back(r.address & 0x1FFFFFFF, r.size);
    std::sort(m_sound_physical.begin(), m_sound_physical.end());
    std::vector<std::pair<u32, u32>> merged_sound;
    for (const auto& [address, size] : m_sound_physical)
    {
      if (!merged_sound.empty() &&
          address <= u64{merged_sound.back().first} + merged_sound.back().second)
      {
        const u64 end = std::max<u64>(u64{merged_sound.back().first} + merged_sound.back().second,
                                      u64{address} + size);
        merged_sound.back().second = static_cast<u32>(end - merged_sound.back().first);
      }
      else
      {
        merged_sound.emplace_back(address, size);
      }
    }
    m_sound_physical = std::move(merged_sound);
    // Check 3, save side: faulted and saved pages in the sound ranges.
    Cow::SetTallyRanges(m_sound_physical);
  }
  const u64 signature = Region::LayoutSignature(memory);
  // The union with the set so far: a heap removed in a frame that is later rolled back must still
  // be written back.
  auto merged = std::make_shared<Region::Resolved>(now);
  if (m_region_set)
  {
    merged->ranges.insert(merged->ranges.end(), m_region_set->ranges.begin(),
                          m_region_set->ranges.end());
    merged->exclude.insert(merged->exclude.end(), m_region_set->exclude.begin(),
                           m_region_set->exclude.end());
  }
  auto mask = std::make_shared<Region::Mask>();
  mask->Build(*merged, memory.GetRamSize(), memory.GetEXRAM() ? memory.GetExRamSize() : 0);
  if (first)
  {
    if (!Cow::SetRegion(mask.get()))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: the snapshot engine takes no region (test "
                             "engine?); staying with whole-machine snapshots");
      return false;
    }
    Cow::SetRegion(nullptr);
  }
  const u64 granules_before = m_region_mask ? m_region_mask->GranulesInSet() : 0;
  m_region_mask = std::move(mask);
  m_region_set = std::move(merged);
  m_layout_signature = signature;
  BuildSetPieces(*m_region_set);
  if (first)
  {
    s_set_frames.clear();
    s_frame_sums.clear();
    s_set_last_rerun = -1;
    s_set_reruns = 0;
    s_set_after_load = false;
    s_set_records = 0;
    s_set_ms = 0;
    s_set_max_ms = 0;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Gameplay-only rollback: {}, set {} ({} ranges now, {:.2f} MiB now; {} granules "
                 "in use{}, {} partly kept){}{}",
                 first ? "region snapshots on" : "heaps or modules changed, set resolved again",
                 now.name, now.ranges.size(), now.bytes / 1048576.0,
                 m_region_mask->GranulesInSet(),
                 first ? std::string() :
                         fmt::format(", was {}", granules_before),
                 m_region_mask->PartialGranules(), now.notes.empty() ? "" : "; not found: ",
                 fmt::join(now.notes, ", "));
  {
    // Two-PC check: the same set on both PCs gives the same hash.
    u64 list_hash = 0xcbf29ce484222325ull;
    const auto mix = [&list_hash](u32 value) {
      list_hash = (list_hash ^ value) * 0x100000001b3ull;
    };
    for (const Region::Range& r : now.ranges)
    {
      mix(r.address);
      mix(r.size);
    }
    mix(0xFFFFFFFF);
    for (const Region::Range& r : now.exclude)
    {
      mix(r.address);
      mix(r.size);
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: set list hash {:016x} ({} ranges, {} bytes, {} "
                   "left-out ranges, layout signature {:016x})",
                   list_hash, now.ranges.size(), now.bytes, now.exclude.size(), signature);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: Havok allocator: {}",
                 Region::DescribeHavokCoverage(memory, *m_region_mask));
  if (!sound_text.empty())
    NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: {}", sound_text);
  // The effects must be out of the set: count what it still keeps of them (0 expected).
  if (Orca::SoundRollbackOn())
  {
    m_effect_bytes = m_effect_bytes_in_set = 0;
    for (const auto& [address, size] : m_effect_ranges)
    {
      m_effect_bytes += size;
      m_effect_bytes_in_set += Region::BytesInSet(*m_region_mask, address, size);
    }
    if (m_effect_bytes_in_set != 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: effects left out: {} ranges, {:.1f} KiB, {} bytes "
                   "still in the set (WARNING: they will still be rewound)",
                   m_effect_ranges.size(), m_effect_bytes / 1024.0, m_effect_bytes_in_set);
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: effects left out: {} ranges, {:.1f} KiB, 0 bytes "
                     "still in the set",
                     m_effect_ranges.size(), m_effect_bytes / 1024.0);
    }
  }
  return true;
}

void SnapshotRing::RefreshRegion(Core::System& system)
{
  if (!m_region)
    return;
  // Check 4: every ten seconds with sound rollback on; the first in full, later ones only when
  // something is outside the set; the busiest at match end.
  if (++m_region_frames % 600 == 0 && Orca::SoundRollbackOn() && m_region_mask)
  {
    const Region::Coverage c = Region::CheckSoundCoverage(system.GetMemory(), *m_region_mask);
    ++m_coverage_checks;
    m_coverage_most_voices = std::max<u64>(m_coverage_most_voices, c.voices);
    if (c.outside > 0)
      ++m_coverage_outside;
    if (m_coverage_checks == 1 || (c.outside > 0 && m_coverage_outside <= 10))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: sound set coverage{}: {}",
                     c.outside > 0 ? " (WARNING: outside the set)" : "", c.text);
    }
  }
  if (Region::LayoutSignature(system.GetMemory()) == m_layout_signature)
    return;
  BuildRegionMask(system, false);
}

void SnapshotRing::EndRegionMode()
{
  if (!m_region)
    return;
  m_region = false;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Set hash, match end: every {} frames, {} records, {:.2f} ms each ({:.2f} "
                 "most), {} bytes in {} pieces, {} frames kept",
                 SetHashEvery(), s_set_records, s_set_records ? s_set_ms / s_set_records : 0.0,
                 s_set_max_ms, s_set_piece_bytes, s_set_pieces.size(), s_set_frames.size());
  const Cow::Counters counters = Cow::GetCounters();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Gameplay-only rollback: region snapshots off (match over); {} granules restored, "
                 "{} 4 KiB blocks skipped outside the set{}",
                 counters.region_granules_restored, counters.region_blocks_skipped,
                 m_sound_loads ? fmt::format("; sound rollback: {} loads rewound the sound engine, "
                                             "{} with the DSP not idle",
                                             m_sound_loads, m_sound_busy_loads) :
                                 std::string());
  if (m_sound_loads)
  {
    const auto per = [this](u64 n) { return static_cast<double>(n) / m_sound_loads; };
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: sound rollback cost: per load {:.1f} KiB in {:.1f} "
                   "blocks restored in the sound ranges, {:.1f} KiB in {:.1f} blocks elsewhere "
                   "({:.1f}% sound); after loads, {} thread waits changed, {} lock findings",
                   per(m_sound_restored_bytes) / 1024, per(m_sound_restored_pages),
                   per(m_other_restored_bytes) / 1024, per(m_other_restored_pages),
                   m_sound_restored_bytes + m_other_restored_bytes ?
                       100.0 * m_sound_restored_bytes /
                           (m_sound_restored_bytes + m_other_restored_bytes) :
                       0.0,
                   m_wait_changes, m_lock_findings);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: effects left out: {} of {} loads changed them ({} "
                   "bytes; 0 expected), {} bytes still in the set at the last build; written back "
                   "after {} re-runs, {} of them moved on by the re-run ({:.1f} KiB per re-run "
                   "in 1 KiB pieces)",
                   m_effect_loads_changed, m_effect_loads_checked, m_effect_bytes_changed,
                   m_effect_bytes_in_set, s_effect_hold.restores, s_effect_hold.restores_changed,
                   s_effect_hold.restores ?
                       s_effect_hold.bytes_changed / 1024.0 / s_effect_hold.restores :
                       0.0);
    const EffectHold& h = s_effect_hold;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: effect hand-off written back: {} buffers after {} "
                   "re-runs, {} changed by the re-run ({:.0f} bytes each), {} re-runs left any "
                   "changed, {} turned the ring, {} skipped (role not known)",
                   h.handoff_buffers, h.restores, h.handoff_changed,
                   h.handoff_changed ? double(h.handoff_bytes) / h.handoff_changed : 0.0,
                   h.handoff_reruns_changed, h.handoff_turned, h.handoff_skipped);
  }
  s_effect_hold = {};
  if (Orca::SoundRollbackOn())
  {
    const Cow::Counters& b = m_counters_at_begin;
    const u64 recorded = counters.pages_recorded - b.pages_recorded;
    const u64 copied = counters.pages_copied - b.pages_copied;
    const u64 sound_recorded = counters.tally_pages_recorded - b.tally_pages_recorded;
    const u64 sound_copied = counters.tally_pages_copied - b.tally_pages_copied;
    const auto pct = [](u64 part, u64 all) { return all ? 100.0 * part / all : 0.0; };
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: sound rollback save side: {} of {} pages recorded by "
                   "a fault in the sound ranges ({:.1f}%), {} of {} pages copied at saves "
                   "({:.1f}%); sound set coverage: {} checks, {} with something outside the set, "
                   "busiest {} voices",
                   sound_recorded, recorded, pct(sound_recorded, recorded), sound_copied, copied,
                   pct(sound_copied, copied), m_coverage_checks, m_coverage_outside,
                   m_coverage_most_voices);
  }
  Cow::SetTallyRanges({});
  m_sound_loads = 0;
  m_sound_busy_loads = 0;
  SoundDiag::SetRegion(false);
}

bool SnapshotRing::LoadRegionSlot(Core::System& system, Slot* slot, s64 frame)
{
  if (slot->cow_id == 0 || !slot->cpu || !m_region_mask)
  {
    ERROR_LOG_FMT(CORE, "Rollback: the region snapshot for frame {} is incomplete", frame);
    return false;
  }
  const auto start = std::chrono::steady_clock::now();
  // Step 5 measurement (2026-12-24, findings 7.4; LOG ONLY): where the fight load's time goes.
  // Ten clock reads per load, taken only with the cost profile on and an S5 fight open; the
  // stamps are read by nothing but the Step5::AddPart calls at this function's end.
  const bool s5_open = Step5::PartsOpen();
  const bool s5_timed = s5_open && Diag::CostProfile();
  const auto s5_now = [s5_timed] {
    return s5_timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  };
  // Sound rollback rewinds AX's voices: the DSP must be idle (no mix in flight), as every loop top
  // in runs 130153-200949 found it.
  if (Orca::SoundRollbackOn())
  {
    ++m_sound_loads;
    const Region::SoundCheck sc = Region::ReadSoundAtLoopTop(system.GetMemory());
    if (sc.dsp_ready != 1 && ++m_sound_busy_loads <= 10)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: sound rollback load for frame {} with the DSP not "
                   "idle (__AXOutDspReady {}); the voices may click ({} such loads)",
                   frame, sc.dsp_ready, m_sound_busy_loads);
    }
  }
  // Sound rollback checks: the voices and music fields before the load (1, 7, 8) and every
  // thread's wait (5).
  auto& memory = system.GetMemory();
  SoundDiag::BeforeLoad(memory);
  const bool sound_rb = Orca::SoundRollbackOn();
  std::vector<Region::ThreadWait> waits_before;
  if (sound_rb)
    waits_before = Region::ReadThreadWaits(memory);
  const auto s5_t1 = s5_now();
  // The graphics thread reads guest memory; settle it before memory changes under it.
  VideoCommon_SyncGpu();
  const auto s5_t2 = s5_now();
  // The effects left out of the set: a copy before the restore, compared after (they must not
  // change).
  m_effect_copy.clear();
  if (sound_rb)
  {
    for (const auto& [address, size] : m_effect_ranges)
    {
      if (const u8* p = memory.GetPointerForRange(address, size))
        m_effect_copy.insert(m_effect_copy.end(), p, p + size);
    }
  }
  const auto s5_t3 = s5_now();
  s_set_after_load = true;
  DropFrameSumsFrom(frame + 1);
  std::unordered_set<u32> changed_pages;
  u64 sound_bytes = 0, other_bytes = 0;
  Cow::LoadProbe s5_probe;
  const auto s5_t4 = s5_now();
  Cow::SetRegion(m_region_mask.get());
  const bool restored = Cow::Restore(slot->cow_id, [&](u32 physical, u32 length) {
    const u32 first = physical & ~static_cast<u32>(RESTORE_PAGE - 1);
    const u32 step = static_cast<u32>(RESTORE_PAGE);
    for (u32 block = first; block < physical + length; block += step)
      changed_pages.insert(block);
    // Check 3: how much of the restore lands in the sound ranges.
    if (sound_rb)
    {
      u64 in_sound = 0;
      const u64 end = u64{physical} + length;
      for (const auto& [address, size] : m_sound_physical)
      {
        const u64 lo = std::max<u64>(physical, address);
        const u64 hi = std::min<u64>(end, u64{address} + size);
        if (lo < hi)
          in_sound += hi - lo;
      }
      sound_bytes += in_sound;
      other_bytes += length - std::min<u64>(in_sound, length);
    }
  }, s5_open ? &s5_probe : nullptr);
  Cow::SetRegion(nullptr);
  const auto s5_t5 = s5_now();
  if (!restored)
  {
    ERROR_LOG_FMT(CORE, "Rollback: the copy-on-write snapshot for frame {} is gone", frame);
    return false;
  }
  SoundDiag::AfterLoad(memory);
  const auto s5_t6 = s5_now();
  if (sound_rb && !m_effect_copy.empty())
  {
    // A block compare first (nearly free); bytes counted only when a range differs.
    u64 at = 0, changed_bytes = 0;
    for (const auto& [address, size] : m_effect_ranges)
    {
      const u8* p = memory.GetPointerForRange(address, size);
      if (!p || at + size > m_effect_copy.size())
        break;
      if (std::memcmp(p, m_effect_copy.data() + at, size) != 0)
      {
        for (u32 i = 0; i < size; ++i)
          changed_bytes += p[i] != m_effect_copy[at + i];
      }
      at += size;
    }
    ++m_effect_loads_checked;
    if (changed_bytes)
    {
      ++m_effect_loads_changed;
      m_effect_bytes_changed += changed_bytes;
    }
    // Hold the effects as the first load of this rollback found them (live play's state); a
    // nested load keeps the held copy.
    if (!s_effect_hold.pending)
    {
      s_effect_hold.pending = true;
      s_effect_hold.ranges = m_effect_ranges;
      s_effect_hold.copy.swap(m_effect_copy);
      HoldHandOff(memory, s_effect_hold);
    }
  }
  const auto s5_t7 = s5_now();
  if (sound_rb)
  {
    m_sound_restored_bytes += sound_bytes;
    m_other_restored_bytes += other_bytes;
    for (const u32 block : changed_pages)
    {
      const bool in_sound = std::any_of(
          m_sound_physical.begin(), m_sound_physical.end(), [block](const auto& r) {
            return u64{block} < u64{r.first} + r.second && block + RESTORE_PAGE > r.first;
          });
      ++(in_sound ? m_sound_restored_pages : m_other_restored_pages);
    }
    // Check 5: a load must leave every thread waiting where it was, and no lock rewound.
    const std::vector<Region::ThreadWait> waits_after = Region::ReadThreadWaits(memory);
    if (waits_after != waits_before && ++m_wait_changes <= 10)
    {
      std::string text;
      for (std::size_t i = 0; i < std::max(waits_before.size(), waits_after.size()); ++i)
      {
        const auto show = [](const std::vector<Region::ThreadWait>& v, std::size_t k) {
          return k < v.size() ? fmt::format("{:08x} state {} queue {:08x} pc {:08x}", v[k].thread,
                                            v[k].state, v[k].queue, v[k].pc) :
                                std::string("none");
        };
        if (i >= waits_before.size() || i >= waits_after.size() ||
            !(waits_before[i] == waits_after[i]))
        {
          text += fmt::format("{}[{}] {} -> {}", text.empty() ? "" : "; ", i,
                              show(waits_before, i), show(waits_after, i));
        }
      }
      NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: sound rollback load for frame {} changed thread "
                   "waits ({} such loads): {}",
                   frame, m_wait_changes, text);
    }
    if (const std::string locks = Region::CheckLocks(memory, *m_region_mask); !locks.empty())
    {
      if (++m_lock_findings <= 10)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: sound rollback load for frame {}: a lock the load "
                     "may have rewound ({} such loads): {}",
                     frame, m_lock_findings, locks);
      }
    }
  }
  const auto s5_t8 = s5_now();
  InvalidateRestoredCode(system, changed_pages);
  ForgetLearnedJitAddresses(system, changed_pages);
  const auto s5_t9 = s5_now();
  LoopTop::RestoreGuestRegs(system.GetPPCState(), *slot->cpu);
  VideoCommon_ResetSkipForLoad();
  for (Slot& other : m_slots)
  {
    if (other.frame > frame || (other.cow_id != 0 && !Cow::Has(other.cow_id)))
      Forget(&other);
  }
  m_next = (static_cast<std::size_t>(slot - m_slots.data()) + 1) % m_slots.size();
  if (Diag::SnapTime())
  {
    Diag::AddRingLoad(std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - start)
                          .count(),
                      changed_pages.size());
  }
  if (s5_timed)
  {
    // Step 5 measurement (log only). The seven parts add up to this function's time from `start`
    // to here (a failed load adds nothing). `load` of the S5 lines also holds LoadSlot's scene
    // check before this function. load_restore = SetRegion + Cow::Restore + SetRegion less the
    // hot-page copy inside it: the walk that writes memory back (with this function's `changed`
    // calls), the log rewind and the write-protecting of cold pages.
    const auto s5_end = std::chrono::steady_clock::now();
    const auto s5_ns = [](std::chrono::steady_clock::time_point from,
                          std::chrono::steady_clock::time_point to) {
      return to > from ? static_cast<u64>(
                             std::chrono::duration_cast<std::chrono::nanoseconds>(to - from)
                                 .count()) :
                         u64{0};
    };
    const u64 s5_restore_all = s5_ns(s5_t4, s5_t5);
    const u64 s5_hot = std::min(s5_probe.hot_copy_ns, s5_restore_all);
    Step5::AddPart(Step5::LoadSoundCheck,
                   s5_ns(start, s5_t1) + s5_ns(s5_t5, s5_t6) + s5_ns(s5_t7, s5_t8));
    Step5::AddPart(Step5::LoadVideoWait, s5_ns(s5_t1, s5_t2));
    Step5::AddPart(Step5::LoadEffects, s5_ns(s5_t2, s5_t3) + s5_ns(s5_t6, s5_t7));
    Step5::AddPart(Step5::LoadRestore, s5_restore_all - s5_hot);
    Step5::AddPart(Step5::LoadHotCopy, s5_hot);
    Step5::AddPart(Step5::LoadCodeCheck, s5_ns(s5_t8, s5_t9));
    Step5::AddPart(Step5::LoadOther, s5_ns(s5_t3, s5_t4) + s5_ns(s5_t9, s5_end));
  }
  return true;
}

bool SnapshotRing::UseCow(Core::System& system, bool* armed_now)
{
  *armed_now = false;
  if (m_cow.value_or(false) && !Cow::IsArmedFor(this))
  {
    for (Slot& slot : m_slots)
    {
      if (slot.cow_id != 0)
      {
        slot.cow_id = 0;
        slot.frame = -1;
      }
    }
    m_cow.reset();
  }
  if (!m_cow)
  {
    m_cow = Orca::SessionActive() && !Orca::TestFullSnapshots() && Cow::ArmForSystem(system, this);
    *armed_now = *m_cow;
  }
  return *m_cow;
}

SnapshotRing::Slot* SnapshotRing::Find(s64 frame)
{
  for (Slot& slot : m_slots)
  {
    if (slot.frame == frame)
      return &slot;
  }
  return nullptr;
}

const SnapshotRing::Slot* SnapshotRing::Find(s64 frame) const
{
  for (const Slot& slot : m_slots)
  {
    if (slot.frame == frame)
      return &slot;
  }
  return nullptr;
}

bool SnapshotRing::Has(s64 frame) const
{
  const Slot* slot = Find(frame);
  return slot && (slot->cow_id == 0 || Cow::Has(slot->cow_id));
}

void SnapshotRing::Reset(Core::System& system)
{
  for (Slot& slot : m_slots)
  {
    slot.frame = -1;
    slot.cow_id = 0;
  }
  Cow::Disarm(this);
  m_cow.reset();
  m_region = false;
  m_region_mask.reset();
  m_region_set.reset();
  m_first_match_frame.reset();
  m_next = 0;
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
    nand->JournalStop();
}

namespace
{
double s_probe_save_ms = 0;
u64 s_probe_saves = 0;
}

bool SnapshotRing::Save(Core::System& system, s64 frame)
{
  const Diag::CostTimer cost_timer(Diag::CostPart::Save);
  const auto save_entry = std::chrono::steady_clock::now();
  if (!m_region)
    VideoCommon_SyncForSave();
  const auto probe_start = std::chrono::steady_clock::now();
  struct ProbeTimer
  {
    std::chrono::steady_clock::time_point start;
    ~ProbeTimer()
    {
      s_probe_save_ms +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      ++s_probe_saves;
    }
  } probe_timer{probe_start};
  Slot* slot = Find(frame);
  if (!slot)
  {
    slot = &m_slots[m_next];
    m_next = (m_next + 1) % m_slots.size();
  }
  m_last = static_cast<std::size_t>(slot - m_slots.data());
  Forget(slot);
  bool armed_now;
  const bool cow = UseCow(system, &armed_now);
  const auto buffers = [slot] {
    return std::tuple{slot->state.data(), slot->mem1.capacity(), slot->mem2.capacity()};
  };
  const auto buffers_before = buffers();

  if (m_region && (!cow || armed_now))
  {
    // Copy-on-write was lost or re-armed (the region mask with it): whole-machine from here.
    ERROR_LOG_FMT(ROLLBACK, "Gameplay-only rollback: copy-on-write {} at frame {}; region "
                            "snapshots off",
                  cow ? "re-armed" : "lost", frame);
    m_region = false;
    VideoCommon_SyncForSave();
  }
  if (m_region)
  {
    // Port guide G2.5: memory by copy-on-write, the registers at the loop top, nothing else.
    // Step 5 measurement (2026-12-24, findings 7.4; LOG ONLY): where the fight save's time
    // goes. The probe is given only while an S5 fight is open; clock reads (in Cow::Snapshot and
    // the three here) only with the cost profile on as well. Nothing reads them but AddPart.
    const bool s5_open = Step5::PartsOpen();
    const bool s5_timed = s5_open && Diag::CostProfile();
    const auto s5_now = [s5_timed] {
      return s5_timed ? std::chrono::steady_clock::now() :
                        std::chrono::steady_clock::time_point{};
    };
    Cow::SaveProbe s5_probe;
    s5_probe.timed = s5_timed;
    s5_probe.mask = m_region_mask.get();
    slot->cow_id = Cow::Snapshot(s5_open ? &s5_probe : nullptr);
    if (slot->cow_id != 0)
    {
      slot->region = true;
      slot->state_size = 0;
      slot->l1_cache.clear();
      if (!slot->cpu)
        slot->cpu = std::make_shared<LoopTop::GuestRegs>();
      *slot->cpu = LoopTop::SaveGuestRegs(system.GetPPCState());
      const auto s5_hash_start = s5_now();
      slot->gameplay_sum = InMatchGameplaySum(system);
      if (slot->gameplay_sum)
      {
        NoteFrameSum(frame, *slot->gameplay_sum);
        RecordSetBlocks(system.GetMemory(), frame);
      }
      const auto s5_hash_end = s5_now();
      const Region::SceneState scene = Region::ReadSceneState(system.GetMemory());
      slot->scene = scene.current;
      slot->next_scene_queued = scene.next_queued;
      if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
        slot->nand_journal_mark = nand->LastJournalMark();
      slot->frame = frame;
      NoteMatchFrame(*slot);
      if (s5_timed)
      {
        // Step 5 measurement (log only). The five parts add up to this save from `save_entry`
        // (this function's first clock read) to here. save_compare, save_protect and save_copy
        // are inside Cow::Snapshot; save_hash is the gameplay sum and the set hash record here
        // (plus the checksum terms inside Cow::Snapshot, which do not run in region mode).
        const auto s5_ns = [](std::chrono::steady_clock::time_point from,
                              std::chrono::steady_clock::time_point to) {
          return to > from ? static_cast<u64>(
                                 std::chrono::duration_cast<std::chrono::nanoseconds>(to - from)
                                     .count()) :
                             u64{0};
        };
        const u64 s5_hash = s5_probe.hash_ns + s5_ns(s5_hash_start, s5_hash_end);
        const u64 s5_named =
            s5_probe.compare_ns + s5_probe.protect_ns + s5_probe.copy_ns + s5_hash;
        const u64 s5_total = s5_ns(save_entry, std::chrono::steady_clock::now());
        Step5::AddPart(Step5::SaveCompare, s5_probe.compare_ns);
        Step5::AddPart(Step5::SaveHash, s5_hash);
        Step5::AddPart(Step5::SaveCopy, s5_probe.copy_ns);
        Step5::AddPart(Step5::SaveProtect, s5_probe.protect_ns);
        Step5::AddPart(Step5::SaveOther, s5_total > s5_named ? s5_total - s5_named : 0);
      }
      return armed_now;
    }
    ERROR_LOG_FMT(ROLLBACK, "Gameplay-only rollback: no copy-on-write snapshot at frame {}; "
                            "region snapshots off",
                  frame);
    m_region = false;
    VideoCommon_SyncForSave();
  }

  const auto t0 = std::chrono::steady_clock::now();
  const bool timed = Diag::SnapTime();
  {
    SnapshotScope scope;
    if (timed)
      BeginStateSections(1);
    if (VideoCommon_UsesQueuedCapture())
    {
      slot->video_capture = std::make_shared<RollbackVideoCapture>();
      VideoCommon_SetSaveCapture(slot->video_capture);
    }
    else
    {
      VideoCommon_SetRollbackTmem(&slot->tmem);
    }
    slot->state_size = State::SaveToBufferForRollback(system, slot->state);
    VideoCommon_SetRollbackTmem(nullptr);
    VideoCommon_SetSaveCapture(nullptr);
    slot->tmem_in_state = false;
    if (timed)
    {
      EndStateSections();
      ++s_section_saves;
    }
  }
  const auto t1 = std::chrono::steady_clock::now();
  const auto ms = [](auto from, auto to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
  };

  auto& memory = system.GetMemory();
  if (cow)
    slot->cow_id = Cow::Snapshot();
  if (slot->cow_id != 0)
  {
    if (Diag::SnapTime())
      Diag::AddCowSave(ms(t0, t1), ms(t1, std::chrono::steady_clock::now()));
  }
  else
  {
    Diag::CopyRam(&slot->mem1, memory.GetRAM(), memory.GetRamSize());
    const auto t2 = std::chrono::steady_clock::now();
    if (memory.GetEXRAM())
      Diag::CopyRam(&slot->mem2, memory.GetEXRAM(), memory.GetExRamSize());
    else
      slot->mem2.clear();
    if (Diag::SnapTime())
      Diag::AddSnapshotSave(ms(t0, t1), ms(t1, t2), ms(t2, std::chrono::steady_clock::now()));
  }
  const auto memory_end = std::chrono::steady_clock::now();
  slot->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
  const auto cache_end = std::chrono::steady_clock::now();
  slot->frame = frame;
  slot->gameplay_sum = InMatchGameplaySum(system);
  NoteMatchFrame(*slot);

  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
  {
    slot->nand_journal_mark = nand->LastJournalMark();
    u64 oldest = slot->nand_journal_mark;
    for (const Slot& other : m_slots)
    {
      if (other.frame >= 0)
        oldest = std::min(oldest, other.nand_journal_mark);
    }
    nand->JournalTrim(oldest);
  }
  if (timed)
  {
    s_save_wait_ms += ms(save_entry, probe_start);
    s_save_setup_ms += ms(probe_start, t0);
    s_save_state_ms += ms(t0, t1);
    s_save_memory_ms += ms(t1, memory_end);
    s_save_cache_ms += ms(memory_end, cache_end);
    const auto save_end = std::chrono::steady_clock::now();
    s_save_finish_ms += ms(cache_end, save_end);
    ++s_timed_saves;
    const int kind = IsResimulating() ? 1 : 0;
    s_kind_wait_ms[kind] += ms(save_entry, probe_start);
    s_kind_state_ms[kind] += ms(t0, t1);
    s_kind_memory_ms[kind] += ms(t1, memory_end);
    s_kind_total_ms[kind] += ms(save_entry, save_end);
    ++s_kind_saves[kind];
  }
  return armed_now || buffers() != buffers_before;
}

bool SnapshotRing::Load(Core::System& system, s64 frame)
{
  const Diag::CostTimer cost_timer(Diag::CostPart::Load);
  return LoadSlot(system, frame, false);
}

namespace
{
struct LoadDrainStats
{
  u64 loads = 0;
  double total_ms = 0.0;
  double max_ms = 0.0;
  u64 aborted = 0;
  double memory_ms = 0.0;
  double code_ms = 0.0;
  double state_ms = 0.0;
  double graphics_ms = 0.0;
  double rest_ms = 0.0;
};
LoadDrainStats s_load_drain;

struct KeptRange
{
  u32 address;
  u32 size;
};

const std::vector<KeptRange>& KeptRanges()
{
  static const std::vector<KeptRange> ranges = [] {
    std::vector<KeptRange> out;
    const std::string text = Orca::GetEnv("ORCA_TEST_KEEP_RANGES");
    std::size_t at = 0;
    while (at < text.size())
    {
      std::size_t comma = text.find(',', at);
      if (comma == std::string::npos)
        comma = text.size();
      const std::string part = text.substr(at, comma - at);
      at = comma + 1;
      const std::size_t dash = part.find('-');
      if (dash == std::string::npos)
        continue;
      const u32 start = static_cast<u32>(std::strtoul(part.substr(0, dash).c_str(), nullptr, 16));
      const u32 end = static_cast<u32>(std::strtoul(part.substr(dash + 1).c_str(), nullptr, 16));
      if (end > start)
        out.push_back(KeptRange{start, end - start});
    }
    for (const KeptRange& range : out)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Test: snapshot loads keep {:08x}-{:08x} as it is",
                     range.address, range.address + range.size);
    }
    return out;
  }();
  return ranges;
}

u8* KeptHost(Memory::MemoryManager& memory, const KeptRange& range)
{
  const u32 physical = range.address & 0x1FFFFFFF;
  if (physical + u64{range.size} <= memory.GetRamSize())
    return memory.GetRAM() + physical;
  constexpr u32 EXRAM_PHYSICAL = 0x10000000;
  if (memory.GetEXRAM() && physical >= EXRAM_PHYSICAL &&
      physical - EXRAM_PHYSICAL + u64{range.size} <= memory.GetExRamSize())
  {
    return memory.GetEXRAM() + (physical - EXRAM_PHYSICAL);
  }
  return nullptr;
}
}  // namespace

bool SnapshotRing::LoadSlot(Core::System& system, s64 frame, bool redisplay)
{
  Slot* slot = Find(frame);
  m_last_load_region = slot && slot->region;
  if (m_last_load_region)
  {
    // Diagnostic (runs 091524, 094239): a region load from before a scene change, or from before
    // the next scene was queued, rolls back across Brawl's teardown, which the set can't undo.
    constexpr int MOST_CROSSING_NOTES = 200;
    static int s_crossing_notes = 0;
    const Region::SceneState live = Region::ReadSceneState(system.GetMemory());
    const bool scene_changed = live.current != slot->scene;
    const bool queued_since = live.next_queued && !slot->next_scene_queued;
    if ((scene_changed || queued_since) && s_crossing_notes < MOST_CROSSING_NOTES)
    {
      ++s_crossing_notes;
      NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: rollback across {}: loading frame {} (newest saved {}); "
                   "scene then {:08x}{}, now {:08x} {}{}",
                   scene_changed ? "a scene change" : "a queued scene change", frame,
                   m_slots[m_last].frame, slot->scene,
                   slot->next_scene_queued ? " (next queued)" : "", live.current,
                   live.name.empty() ? "?" : live.name, live.next_queued ? " (next queued)" : "");
    }
    return LoadRegionSlot(system, slot, frame);
  }
  if (!slot || slot->state_size == 0)
  {
    ERROR_LOG_FMT(CORE, "Rollback: no snapshot for frame {}", frame);
    return false;
  }
  const auto drain_start = std::chrono::steady_clock::now();
  const bool target_captured =
      slot->video_capture && slot->video_capture->state.load(std::memory_order_acquire) ==
                                 RollbackVideoCapture::READY;
  const bool aborted = VideoCommon_DrainForLoad(target_captured);

  const auto start = std::chrono::steady_clock::now();
  if (Orca::Online::Enabled())
  {
    const double drain_ms = std::chrono::duration<double, std::milli>(start - drain_start).count();
    ++s_load_drain.loads;
    if (aborted)
      ++s_load_drain.aborted;
    s_load_drain.total_ms += drain_ms;
    s_load_drain.max_ms = std::max(s_load_drain.max_ms, drain_ms);
  }
  auto& memory = system.GetMemory();
  std::vector<std::vector<u8>> kept;
  for (const KeptRange& range : KeptRanges())
  {
    const u8* const host = KeptHost(memory, range);
    kept.emplace_back(host ? std::vector<u8>(host, host + range.size) : std::vector<u8>());
  }
  std::unordered_set<u32> changed_pages;
  auto memory_done = start;
  if (slot->cow_id != 0)
  {
    if (!Cow::Restore(slot->cow_id, [&changed_pages](u32 physical, u32 length) {
          const u32 first = physical & ~static_cast<u32>(RESTORE_PAGE - 1);
          const u32 step = static_cast<u32>(RESTORE_PAGE);
          for (u32 block = first; block < physical + length; block += step)
            changed_pages.insert(block);
        }))
    {
      ERROR_LOG_FMT(CORE, "Rollback: the copy-on-write snapshot for frame {} is gone", frame);
      return false;
    }
    memory_done = std::chrono::steady_clock::now();
  }
  else
  {
    RestoreRam(memory.GetRAM(), slot->mem1, MEM1_VIRTUAL, &changed_pages);
    if (memory.GetEXRAM() && !slot->mem2.empty())
      RestoreRam(memory.GetEXRAM(), slot->mem2, MEM2_VIRTUAL, &changed_pages);
  }
  for (std::size_t i = 0; i < kept.size(); ++i)
  {
    u8* const host = KeptHost(memory, KeptRanges()[i]);
    if (!host || kept[i].empty())
      continue;
    Cow::PrepareHostWrite(host, kept[i].size());
    std::memcpy(host, kept[i].data(), kept[i].size());
  }
  // After the kept ranges are back, so the code hashes see RAM's final bytes.
  InvalidateRestoredCode(system, changed_pages);
  std::memcpy(memory.GetL1Cache(), slot->l1_cache.data(), slot->l1_cache.size());
  ForgetLearnedJitAddresses(system, changed_pages);
  const auto jit_done = std::chrono::steady_clock::now();

  bool ok;
  {
    SnapshotScope scope;
    VideoCommon_SetSnapshotRedisplays(redisplay);
    const bool timed_load = Diag::SnapTime();
    if (timed_load)
      BeginStateSections(2);
    if (slot->video_capture)
      VideoCommon_SetLoadCapture(slot->video_capture);
    else
      VideoCommon_SetRollbackTmem(slot->tmem_in_state ? nullptr : &slot->tmem);
    ok = State::LoadFromBufferForRollback(
        system, std::span<u8>(slot->state.data(), slot->state_size));
    VideoCommon_SetRollbackTmem(nullptr);
    VideoCommon_SetLoadCapture(nullptr);
    if (timed_load)
    {
      EndStateSections();
      ++s_section_loads;
    }
    VideoCommon_SetSnapshotRedisplays(false);
  }
  const auto state_done = std::chrono::steady_clock::now();
  if (!ok)
  {
    ERROR_LOG_FMT(CORE, "Rollback: snapshot for frame {} did not load", frame);
    return false;
  }
  VideoCommon_ResetSkipForLoad();
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system); nand && nand->TakeJournalError())
  {
    ERROR_LOG_FMT(CORE, "Rollback: the NAND could not be restored to frame {}", frame);
    return false;
  }

  for (Slot& other : m_slots)
  {
    if (other.frame > frame || (other.cow_id != 0 && !Cow::Has(other.cow_id)))
      Forget(&other);
  }
  m_next = (static_cast<std::size_t>(slot - m_slots.data()) + 1) % m_slots.size();
  const double graphics_restore_ms = VideoCommon_TakeQueuedLoadMs();
  if (Orca::Online::Enabled())
  {
    const auto part_ms = [](auto from, auto to) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    };
    s_load_drain.memory_ms += part_ms(start, memory_done);
    s_load_drain.code_ms += part_ms(memory_done, jit_done);
    s_load_drain.state_ms += part_ms(jit_done, state_done) - graphics_restore_ms;
    s_load_drain.graphics_ms += graphics_restore_ms;
    s_load_drain.rest_ms += part_ms(state_done, std::chrono::steady_clock::now());
  }
  if (Diag::SnapTime())
  {
    const auto load_done = std::chrono::steady_clock::now();
    const auto elapsed_ms = [](auto from, auto to) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    };
    Diag::AddRingLoad(elapsed_ms(start, load_done), changed_pages.size());

    static double s_drain_ms = 0, s_memory_ms = 0, s_jit_ms = 0, s_state_ms = 0, s_finish_ms = 0;
    static u64 s_timed_loads = 0;
    static Cow::Counters s_logged_counters;
    s_drain_ms += elapsed_ms(drain_start, start);
    s_memory_ms += elapsed_ms(start, memory_done);
    s_jit_ms += elapsed_ms(memory_done, jit_done);
    s_state_ms += elapsed_ms(jit_done, state_done);
    s_finish_ms += elapsed_ms(state_done, load_done);
    if (++s_timed_loads % 20 == 0)
    {
      const Cow::Counters now = Cow::GetCounters();
      const Cow::Counters& before = s_logged_counters;
      const double saves = static_cast<double>(std::max<u64>(now.saves - before.saves, 1));
      const double loads = static_cast<double>(std::max<u64>(now.loads - before.loads, 1));
      NOTICE_LOG_FMT(ROLLBACK,
                     "Load parts over 20 loads, ms each: graphics drain {:.3f}, memory {:.3f} "
                     "(restore {:.3f}, settle {:.3f}, hot page copy {:.3f}, {:.0f} hot pages "
                     "kept instead of copied), compiled code {:.3f}, device state {:.3f}, "
                     "finish {:.3f}",
                     s_drain_ms / 20, s_memory_ms / 20,
                     (now.load_restore_ns - before.load_restore_ns) / loads / 1e6,
                     (now.load_settle_ns - before.load_settle_ns) / loads / 1e6,
                     (now.load_copy_ns - before.load_copy_ns) / loads / 1e6,
                     (now.pages_shared_on_load - before.pages_shared_on_load) / loads,
                     s_jit_ms / 20, s_state_ms / 20, s_finish_ms / 20);
      NOTICE_LOG_FMT(ROLLBACK,
                     "Save parts over {:.0f} saves, each: compare pass {:.3f} ms, copy pass "
                     "{:.3f} ms, {:.0f} hot pages, {:.0f} compared, {:.0f} changed, {:.0f} "
                     "skipped by write marks, {:.0f} spot-checked; {} changes without a mark "
                     "in total",
                     saves, (now.save_settle_ns - before.save_settle_ns) / saves / 1e6,
                     (now.save_copy_ns - before.save_copy_ns) / saves / 1e6,
                     (now.hot_pages_at_save - before.hot_pages_at_save) / saves,
                     (now.hot_pages_compared - before.hot_pages_compared) / saves,
                     (now.hot_pages_changed - before.hot_pages_changed) / saves,
                     (now.hot_pages_skipped - before.hot_pages_skipped) / saves,
                     (now.hot_pages_spot_checked - before.hot_pages_spot_checked) / saves,
                     now.changes_without_mark);
      static u64 s_logged_rerun_boundaries = 0, s_logged_live_boundaries = 0;
      u64 skipping_ns = 0, drawing_ns = 0;
      VideoCommon_TakeMainThreadCommandTime(&skipping_ns, &drawing_ns);
      const u64 rerun_frames = s_rerun_boundaries - s_logged_rerun_boundaries;
      const u64 live_frames = s_live_boundaries - s_logged_live_boundaries;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Command reading on the main thread: {:.3f} ms per frame while not drawing "
                     "({} frames), {:.3f} ms per frame while drawing ({} frames)",
                     skipping_ns / 1e6 / static_cast<double>(std::max<u64>(rerun_frames, 1)),
                     rerun_frames,
                     drawing_ns / 1e6 / static_cast<double>(std::max<u64>(live_frames, 1)),
                     live_frames);
      const RollbackTmemCounts tmem = TexDecoder_TakeTmemCounts();
      const double frames = static_cast<double>(std::max<u64>(rerun_frames + live_frames, 1));
      NOTICE_LOG_FMT(ROLLBACK,
                     "Texture memory: {:.2f} palette loads and {:.2f} preloads per frame, {:.2f} "
                     "pages copied per save, {:.2f} pages put back per load",
                     tmem.palette_loads / frames, tmem.preloads / frames,
                     tmem.pages_copied_on_save / saves, tmem.pages_put_back_on_load / 20.0);
      const double saves_timed = static_cast<double>(std::max<u64>(s_timed_saves, 1));
      NOTICE_LOG_FMT(ROLLBACK,
                     "Save whole over {} saves, ms each: graphics wait {:.3f}, setup {:.3f}, "
                     "device state {:.3f}, memory {:.3f}, cache copy {:.3f}, finish {:.3f}, "
                     "{:.0f} pages shared instead of copied",
                     s_timed_saves, s_save_wait_ms / saves_timed, s_save_setup_ms / saves_timed,
                     s_save_state_ms / saves_timed, s_save_memory_ms / saves_timed,
                     s_save_cache_ms / saves_timed, s_save_finish_ms / saves_timed,
                     (now.pages_shared - before.pages_shared) / saves);
      const auto kind_each = [](const double* totals, int kind) {
        return totals[kind] / static_cast<double>(std::max<u64>(s_kind_saves[kind], 1));
      };
      NOTICE_LOG_FMT(ROLLBACK,
                     "Saves by kind, ms each: normal frames ({}) total {:.3f}, graphics wait "
                     "{:.3f}, device state {:.3f}, memory {:.3f}; re-run frames ({}) total {:.3f}, "
                     "graphics wait {:.3f}, device state {:.3f}, memory {:.3f}",
                     s_kind_saves[0], kind_each(s_kind_total_ms, 0), kind_each(s_kind_wait_ms, 0),
                     kind_each(s_kind_state_ms, 0), kind_each(s_kind_memory_ms, 0),
                     s_kind_saves[1], kind_each(s_kind_total_ms, 1), kind_each(s_kind_wait_ms, 1),
                     kind_each(s_kind_state_ms, 1), kind_each(s_kind_memory_ms, 1));
      for (int kind = 0; kind < 2; ++kind)
      {
        s_kind_wait_ms[kind] = s_kind_state_ms[kind] = s_kind_memory_ms[kind] =
            s_kind_total_ms[kind] = 0;
        s_kind_saves[kind] = 0;
      }
      NOTICE_LOG_FMT(ROLLBACK, "Save device-state sections, ms each: {}",
                     DescribeStateSections(s_save_section_ms, s_section_saves));
      NOTICE_LOG_FMT(ROLLBACK, "Load device-state sections, ms each: {}",
                     DescribeStateSections(s_load_section_ms, s_section_loads));
      s_save_wait_ms = s_save_setup_ms = s_save_state_ms = s_save_memory_ms = s_save_cache_ms =
          s_save_finish_ms = 0;
      s_timed_saves = 0;
      s_save_section_ms.clear();
      s_load_section_ms.clear();
      s_section_saves = s_section_loads = 0;
      s_logged_rerun_boundaries = s_rerun_boundaries;
      s_logged_live_boundaries = s_live_boundaries;
      s_logged_counters = now;
      s_drain_ms = s_memory_ms = s_jit_ms = s_state_ms = s_finish_ms = 0;
    }
  }
  return true;
}

bool SnapshotRing::Capture(Core::System& system, MachineImage* image, bool stop_journal)
{
  Common::UniqueBuffer<u8> state;
  std::size_t state_size;
  VideoCommon_SyncGpu();
  {
    SnapshotScope scope;
    state_size = State::SaveToBufferForRollback(system, state);
  }
  if (state_size == 0)
    return false;
  image->state.assign(state.data(), state.data() + state_size);
  auto& memory = system.GetMemory();
  image->mem1.assign(memory.GetRAM(), memory.GetRAM() + memory.GetRamSize());
  if (memory.GetEXRAM())
    image->mem2.assign(memory.GetEXRAM(), memory.GetEXRAM() + memory.GetExRamSize());
  else
    image->mem2.clear();
  image->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
  if (stop_journal)
  {
    if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
      nand->JournalStop();
  }
  return true;
}

bool SnapshotRing::LoadMachineImage(Core::System& system, MachineImage image, s64 frame)
{
  auto& memory = system.GetMemory();
  if (image.state.empty() || image.mem1.size() != memory.GetRamSize() ||
      image.mem2.size() != (memory.GetEXRAM() ? memory.GetExRamSize() : 0) ||
      image.l1_cache.size() != memory.GetL1CacheSize())
  {
    ERROR_LOG_FMT(CORE, "Rollback: a keyframe for frame {} doesn't fit this machine", frame);
    return false;
  }
  Slot* slot = Find(frame);
  if (!slot)
  {
    slot = &m_slots[m_next];
    m_next = (m_next + 1) % m_slots.size();
  }
  Forget(slot);
  slot->state.reset(image.state.size());
  std::memcpy(slot->state.data(), image.state.data(), image.state.size());
  slot->state_size = image.state.size();
  slot->mem1 = std::move(image.mem1);
  slot->mem2 = std::move(image.mem2);
  slot->l1_cache = std::move(image.l1_cache);
  slot->frame = frame;
  slot->nand_journal_mark = 0;
  slot->tmem_in_state = true;
  return LoadSlot(system, frame, true);
}

std::optional<u64> SnapshotRing::RamChecksum(s64 frame) const
{
  const Slot* slot = Find(frame);
  if (!slot)
    return std::nullopt;
  // Gameplay mode (port guide G5.1): an in-match frame is checked by its gameplay checksum; once
  // a region match ran, every other frame by a constant.
  if (slot->gameplay_sum)
    return slot->gameplay_sum;
  // Run 094239: keying this on the local switch gave a false desync at 60 ms (one peer had
  // switched, the other still checked a pre-match frame by RAM). The first match frame is the
  // same on both peers.
  if (AfterFirstMatchFrame(frame))
    return REGION_CHECKS_OFF;
  if (slot->state_size == 0)
    return std::nullopt;
  if (slot->cow_id != 0)
    return Cow::Checksum(slot->cow_id);
  constexpr u32 mem2_physical = 0x10000000u;
  return ChunkSum(0, slot->mem1.data(), slot->mem1.size()) +
         ChunkSum(mem2_physical, slot->mem2.data(), slot->mem2.size());
}

std::span<const u8> SnapshotRing::LastState() const
{
  const Slot& slot = m_slots[m_last];
  return {slot.state.data(), slot.state_size};
}

std::optional<GCPadStatus> InputOverride(int port)
{
  if (const auto pad = RawInputOverride(port))
    return InputGate::GatePad(port, *pad);
  return std::nullopt;
}

std::optional<GCPadStatus> RawInputOverride(int port)
{
  if (const RingPort* session_port = RingPort::Active())
    return session_port->Pad(port);
  if (auto pad = Harness::InputOverride(port))
    return pad;
  if (auto pad = Orca::UX::ReplayPlayback::PadOverride(port))
    return pad;
  if (Orca::SessionActive())
    return Orca::Net::DecodePad(Orca::Net::Pad{});
  return std::nullopt;
}

namespace
{
u64 HostFloatControl()
{
#if defined(_M_X86_64) || defined(__x86_64__)
  return _mm_getcsr();
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
  return _ReadStatusReg(ARM64_FPCR);
#elif defined(__aarch64__)
  u64 fpcr;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
  return fpcr;
#else
  return 0;
#endif
}

class HostFloatScope
{
public:
  explicit HostFloatScope(PowerPC::PowerPCState& ppc_state) : m_ppc_state(ppc_state)
  {
    const u64 guest = HostFloatControl();
    Common::FPU::LoadDefaultSIMDState();
    static bool s_logged = false;
    if (!s_logged && guest != HostFloatControl())
    {
      s_logged = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Frame hook: the CPU thread arrived in the guest's floating-point mode "
                     "({:#x}); the hook runs in the host's ({:#x})",
                     guest, HostFloatControl());
    }
  }
  ~HostFloatScope() { PowerPC::RoundingModeUpdated(m_ppc_state); }
  HostFloatScope(const HostFloatScope&) = delete;
  HostFloatScope& operator=(const HostFloatScope&) = delete;

private:
  PowerPC::PowerPCState& m_ppc_state;
};
}

namespace
{
// Input check (2026-12-21, log only): this player's button presses as read from the controller in
// a fight, against the presses the game's own pad slot showed at its logic steps, and whether the
// game's pad queue is out of the path. A press the controller read and the logic never saw is a
// dropped input.
struct PadEdgeStats
{
  u64 controller_reads = 0;
  u64 controller_presses = 0;
  u64 controller_unchanged = 0;
  std::array<u64, 4> game_presses{};
  u64 game_steps = 0;
  u64 game_unchanged = 0;
  u64 queue_flag_steps = 0;
  u64 queue_taken_steps = 0;
  u64 queue_filled_steps = 0;
  int queue_most_waiting = 0;
  int port = -1;
  // Presses by button bit, and the first presses of each side with the logic step they came at.
  std::array<u32, 16> controller_by_button{};
  std::array<u32, 16> game_by_button{};
  u32 controller_logged = 0;
  u32 game_logged = 0;
  // Hitch check (2026-12-22, log only): the wall-clock time between two reads of the controller
  // in a fight. A press shorter than a gap can fall wholly inside it.
  u64 read_gaps = 0;
  double read_gap_longest_ms = 0;
  std::array<u64, 7> read_gap_buckets{};
  // Read gaps by cause (2026-12-22, log only; GapCause in Rollback.h), and the presses, apart for
  // the fight in play ([0]: after GO, before GAME) and not in play ([1]: load, countdown, end).
  struct GapSide
  {
    u64 reads = 0;
    u64 presses = 0;
    u64 logic_steps = 0;
    u64 logic_presses = 0;
    double seconds = 0;
    double longest_ms = 0;
    std::array<u64, 7> buckets{};
    // The four buckets from 34 ms up: each cause's time in them, and the gaps it had the largest
    // share of; the split gaps' real lengths, and the time the causes were counted over them.
    std::array<std::array<double, GAP_CAUSES>, 4> cause_ms{};
    std::array<std::array<u32, GAP_CAUSES>, 4> cause_most{};
    std::array<double, 4> gap_ms{};
    std::array<double, 4> over_ms{};
  };
  std::array<GapSide, 2> gap_sides{};
  // Where the lead pad of each read came from (LeadPadPath), and, where that source runs on its
  // own clock (Dolphin's own GameCube adapter thread), what it saw between the reads.
  std::array<u64, 5> reads_by_path{};
  u64 source_reads = 0;
  u64 source_updates = 0;
  double source_seconds = 0;
  u64 source_presses = 0;
  u64 source_unread = 0;
  double source_shortest_held_ms = -1;
  int source_port = -1;
  std::array<u32, 16> source_by_button{};
  std::array<u32, 16> source_unread_by_button{};
  u32 source_unread_logged = 0;
};
constexpr u32 PAD_EDGE_LOG_LIMIT = 120;
constexpr u32 READ_GAP_LOG_LIMIT = 80;  // per fight
constexpr u32 SOURCE_UNREAD_LOG_LIMIT = 60;
constexpr double READ_GAP_LOG_MS = 50.0;
// The first of the read gap buckets whose time is split by cause (34 ms and up).
constexpr std::size_t READ_GAP_CAUSE_BUCKET = 3;
// Upper edges of the read gap buckets; the seventh bucket is everything above the last.
constexpr std::array<double, 6> READ_GAP_EDGES_MS = {12.0, 20.0, 34.0, 50.0, 100.0, 250.0};
PadEdgeStats s_pad_edges;
constexpr u16 PAD_EDGE_BUTTONS = 0x1F7F;
bool s_controller_edge_live = false;
u16 s_controller_edge_buttons = 0;
std::chrono::steady_clock::time_point s_controller_edge_time{};

// Which branch of ReadLocalPadInner gave the lead seat its pad at the newest read.
enum class LeadPadPath : u8
{
  None,
  Script,
  App,
  Adapter,
  Mapping,
};
LeadPadPath s_lead_pad_path = LeadPadPath::None;

// The adapter thread's press watch as of the read before, and per button bit the running sums
// that turn it into "presses the game never read".
struct SourceWatch
{
  bool live = false;
  int chan = -1;
  GCAdapter::PressWatch last;
  std::array<s64, 16> base{};
  std::array<s64, 16> seen{};
  std::array<s64, 16> reported{};
};
SourceWatch s_source_watch;

// Called at each read NoteControllerButtons counts. `gap_ms` is the time since the read before,
// below zero at a fight's first read. Presses are counted where the controller's state is made
// on a clock of its own: the GameCube adapter's read thread, when Dolphin itself holds the
// adapter. The other sources are not watched: the app's controller stream arrives on its own
// thread in Orca/UX/ControllerSource.cpp, and XInput, SDL, DirectInput, WGInput and the keyboard
// are sampled by ControllerInterface::UpdateInput only when the game asks.
//
// Per button, with P the adapter thread's presses and R the buttons GCAdapter::Input returned at
// each read: a press is read when R goes from up to down between two reads, is still on its way
// when the adapter has it down and R does not yet, and was never read otherwise.
void NoteSourcePresses(double gap_ms)
{
  SourceWatch& sw = s_source_watch;
  ++s_pad_edges.reads_by_path[static_cast<std::size_t>(s_lead_pad_path)];
  const std::optional<int> chan = s_lead_pad_path == LeadPadPath::Adapter ?
                                      Orca::UX::OwnAdapterChannel() :
                                      std::nullopt;
  if (!chan)
  {
    sw.live = false;
    return;
  }
  const GCAdapter::PressWatch now = GCAdapter::GetPressWatch(*chan);
  const bool resume =
      sw.live && sw.chan == *chan && gap_ms >= 0 && now.updates >= sw.last.updates;
  if (resume)
  {
    ++s_pad_edges.source_reads;
    s_pad_edges.source_updates += now.updates - sw.last.updates;
    s_pad_edges.source_seconds += gap_ms / 1000.0;
    s_pad_edges.source_port = *chan;
  }
  for (int bit = 0; bit < 16; ++bit)
  {
    const u16 mask = static_cast<u16>(1u << bit);
    if (!(PAD_EDGE_BUTTONS & mask))
      continue;
    const s64 on_its_way = (now.source_buttons & mask) && !(now.read_buttons & mask) ? 1 : 0;
    if (!resume)
    {
      sw.base[bit] = static_cast<s64>(now.presses[bit]) - on_its_way;
      sw.seen[bit] = 0;
      sw.reported[bit] = 0;
      continue;
    }
    const u32 pressed = now.presses[bit] - sw.last.presses[bit];
    s_pad_edges.source_presses += pressed;
    s_pad_edges.source_by_button[bit] += pressed;
    if (now.last_release_ns[bit] != sw.last.last_release_ns[bit] && now.last_held_ns[bit] > 0)
    {
      const double held_ms = static_cast<double>(now.last_held_ns[bit]) / 1e6;
      if (s_pad_edges.source_shortest_held_ms < 0 ||
          held_ms < s_pad_edges.source_shortest_held_ms)
      {
        s_pad_edges.source_shortest_held_ms = held_ms;
      }
    }
    const bool read_before = (sw.last.read_buttons & mask) != 0;
    const bool read_now = (now.read_buttons & mask) != 0;
    if (read_now && !read_before)
      ++sw.seen[bit];
    s64 unread = static_cast<s64>(now.presses[bit]) - sw.base[bit] - sw.seen[bit] - on_its_way;
    if (unread < sw.reported[bit])
    {
      // The reads showed a press the thread did not count (the pad a new connection starts
      // with): leave the sums where they were.
      sw.base[bit] -= sw.reported[bit] - unread;
      unread = sw.reported[bit];
    }
    if (unread > sw.reported[bit])
    {
      const u32 fresh = static_cast<u32>(unread - sw.reported[bit]);
      sw.reported[bit] = unread;
      s_pad_edges.source_unread += fresh;
      s_pad_edges.source_unread_by_button[bit] += fresh;
      if (s_pad_edges.source_unread_logged++ < SOURCE_UNREAD_LOG_LIMIT)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Input check: A PRESS THE GAME NEVER READ: adapter button {:04x} {} "
                       "between two reads ({} such press{}); the press that last ended was held "
                       "{:.1f} ms; the read gap it fell into was {:.1f} ms, with {} adapter "
                       "reports in it; the reads took {:04x} then {:04x} from the adapter; read "
                       "{}, after logic step {}",
                       mask,
                       read_before && read_now ? "was let go and pressed again" :
                                                 "went down and up again",
                       fresh, fresh == 1 ? "" : "es",
                       static_cast<double>(now.last_held_ns[bit]) / 1e6, gap_ms,
                       now.updates - sw.last.updates, sw.last.read_buttons, now.read_buttons,
                       s_pad_edges.controller_reads, s_pad_edges.game_steps);
      }
    }
  }
  sw.live = true;
  sw.chan = *chan;
  sw.last = now;
}

// The fight's state for the read gaps, at each live frame boundary of the fight scene (before the
// boundary's controller read). In play: the fight's clock (the rule's count of frames run, 0
// through the load and the countdown) has started and the game is not set, quit or leaving.
void GapNoteFightState(const Core::CPUThreadGuard& guard)
{
  if (!s_gap.on)
    return;
  const Region::MatchEndSignals end = Region::ReadMatchEnd(guard.GetSystem().GetMemory());
  const Orca::UX::GuardMemory memory(guard);
  const u32 clock = Orca::UX::RankedSet::ReadFightClock(memory).value_or(0);
  const bool in_play =
      clock > 0 && end.game_frame >= Region::COUNTDOWN_LOADS_DONE && !end.Ending();
  s_gap.game_frame = end.game_frame;
  s_gap.fight_clock = clock;
  if (in_play == s_gap.in_play)
    return;
  s_gap.in_play = in_play;
  static u32 s_logged = 0;
  if (s_logged++ < 60)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read gaps: the fight is {} from here: game frame {}, fight clock {}{}{}{}",
                   in_play ? "IN PLAY (its clock runs: GO has been given)" :
                             "NOT IN PLAY (load, countdown or end)",
                   end.game_frame, clock, end.game_set ? ", game set" : "",
                   end.quit ? ", quit" : "", end.next_scene ? ", next scene queued" : "");
  }
}

std::string DescribeGapSide(const PadEdgeStats::GapSide& side)
{
  std::string text = fmt::format(
      "{} reads over {:.1f} s, longest gap {:.1f} ms; under 12 ms {}, 12-20 {}, 20-34 {}, 34-50 "
      "{}, 50-100 {}, 100-250 {}, over 250 {}",
      side.reads, side.seconds, side.longest_ms, side.buckets[0], side.buckets[1],
      side.buckets[2], side.buckets[3], side.buckets[4], side.buckets[5], side.buckets[6]);
  static constexpr std::array<const char*, 4> names = {"34-50 ms", "50-100 ms", "100-250 ms",
                                                       "over 250 ms"};
  for (std::size_t slot = 0; slot < names.size(); ++slot)
  {
    const u64 gaps = side.buckets[READ_GAP_CAUSE_BUCKET + slot];
    if (gaps == 0)
      continue;
    // The gaps' real lengths beside the causes' sum: the two differ only by time counted twice.
    double causes_ms = 0;
    for (const double each : side.cause_ms[slot])
      causes_ms += each;
    text += fmt::format("; the {} gaps of {} ({:.0f} ms in all; the causes below add up to "
                        "{:.0f} ms{}) went on:",
                        gaps, names[slot], side.gap_ms[slot], causes_ms,
                        side.over_ms[slot] >= 0.5 ?
                            fmt::format(": COUNTED {:.0f} ms MORE than the gaps lasted",
                                        side.over_ms[slot]) :
                            std::string());
    for (std::size_t cause = 0; cause < GAP_CAUSES; ++cause)
    {
      if (side.cause_ms[slot][cause] < 0.5 && side.cause_most[slot][cause] == 0)
        continue;
      text += fmt::format(" {} {:.0f} ms (the largest share in {} gaps),",
                          GapCauseName(static_cast<GapCause>(cause)), side.cause_ms[slot][cause],
                          side.cause_most[slot][cause]);
    }
  }
  return text;
}

void NoteControllerButtons(const Orca::Net::Pad& pad)
{
  if (!s_frame_in_match)
  {
    s_controller_edge_live = false;
    s_source_watch.live = false;
    GapTurnOff();
    return;
  }
  if (Orca::Net::IsUnplugged(pad))
    return;
  const auto read_time = std::chrono::steady_clock::now();
  const u16 buttons = static_cast<u16>((u16{pad[0]} << 8 | pad[1]) & PAD_EDGE_BUTTONS);
  double gap_ms = -1.0;
  // Step 5 (log only): the gap's dominant cause when it was 34 ms or more and known, else -1.
  int step5_gap_cause = -1;
  if (s_controller_edge_live)
  {
    ++s_pad_edges.controller_reads;
    gap_ms =
        std::chrono::duration<double, std::milli>(read_time - s_controller_edge_time).count();
    ++s_pad_edges.read_gaps;
    s_pad_edges.read_gap_longest_ms = std::max(s_pad_edges.read_gap_longest_ms, gap_ms);
    std::size_t bucket = 0;
    while (bucket < READ_GAP_EDGES_MS.size() && gap_ms >= READ_GAP_EDGES_MS[bucket])
      ++bucket;
    ++s_pad_edges.read_gap_buckets[bucket];
    // Where the gap's time went (the sums are started over below, at this read).
    // Only a gap of 34 ms or more is split; a shorter one keeps its length and the fight's state.
    ReadGapInfo cause;
    if (bucket >= READ_GAP_CAUSE_BUCKET)
    {
      cause = ReadGapAt(read_time);
    }
    else
    {
      cause.gap_ms = gap_ms;
      cause.in_play = ReadGapInPlay();
    }
    s_last_read_gap = cause;
    if (bucket >= READ_GAP_CAUSE_BUCKET && cause.known)
      step5_gap_cause = static_cast<int>(cause.dominant);
    PadEdgeStats::GapSide& side = s_pad_edges.gap_sides[cause.in_play ? 0 : 1];
    ++side.reads;
    side.seconds += gap_ms / 1000.0;
    side.longest_ms = std::max(side.longest_ms, gap_ms);
    ++side.buckets[bucket];
    if (bucket >= READ_GAP_CAUSE_BUCKET && cause.known)
    {
      const std::size_t slot = bucket - READ_GAP_CAUSE_BUCKET;
      for (std::size_t each = 0; each < GAP_CAUSES; ++each)
        side.cause_ms[slot][each] += cause.ms[each];
      ++side.cause_most[slot][static_cast<std::size_t>(cause.dominant)];
      side.gap_ms[slot] += cause.gap_ms;
      side.over_ms[slot] += cause.over_ms;
    }
    if (gap_ms > READ_GAP_LOG_MS && s_gap.gaps_logged++ < READ_GAP_LOG_LIMIT)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Input check: {:.1f} ms between two controller reads (read {}, after logic "
                     "step {}, game frame {}, fight {}): buttons {:04x} before, {:04x} after; "
                     "where the time went: {}; mostly: {}",
                     gap_ms, s_pad_edges.controller_reads, s_pad_edges.game_steps,
                     s_gap.game_frame,
                     cause.in_play ? "IN PLAY" : "not in play (load, countdown or end)",
                     s_controller_edge_buttons, buttons, DescribeReadGap(cause),
                     GapCauseName(cause.dominant));
    }
    const u16 pressed = static_cast<u16>(buttons & ~s_controller_edge_buttons);
    s_pad_edges.controller_presses += static_cast<u64>(std::popcount(static_cast<unsigned>(pressed)));
    side.presses += static_cast<u64>(std::popcount(static_cast<unsigned>(pressed)));
    for (int bit = 0; bit < 16; ++bit)
    {
      if (pressed & (1 << bit))
        ++s_pad_edges.controller_by_button[bit];
    }
    if (pressed != 0 && s_pad_edges.controller_logged++ < PAD_EDGE_LOG_LIMIT)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Input check: controller press {:04x} (buttons {:04x}) at read {}, after "
                     "logic step {}",
                     pressed, buttons, s_pad_edges.controller_reads, s_pad_edges.game_steps);
    }
    if (buttons == s_controller_edge_buttons)
      ++s_pad_edges.controller_unchanged;
  }
  else
  {
    s_last_read_gap = ReadGapInfo{};
  }
  NoteSourcePresses(gap_ms);
  // Step 5 (log only; after the read, changes nothing the read returned).
  Step5::NoteRead(read_time, pad, s_source_watch.live ? &s_source_watch.last : nullptr,
                  static_cast<int>(s_lead_pad_path), gap_ms, step5_gap_cause, FightInPlay());
  s_controller_edge_live = true;
  s_controller_edge_buttons = buttons;
  s_controller_edge_time = read_time;
  GapStartOver(read_time);
}

Orca::Net::Pad ReadLocalPadInner(int local_seat);

Orca::Net::Pad ReadLocalPad(int local_seat)
{
  const Orca::Net::Pad pad = ReadLocalPadInner(local_seat);
  if (local_seat == OnlineMatch::LocalSeat() && !IsResimulating())
    NoteControllerButtons(pad);
  return pad;
}

Orca::Net::Pad ReadLocalPadInner(int local_seat)
{
  const bool lead = local_seat == OnlineMatch::LocalSeat();
  int ordinal = lead ? 0 : Orca::Online::LocalIndex(local_seat);
  if (!lead && ordinal < 0 && !Orca::Online::InRoom())
    ordinal = OnlineMatch::LocalOrdinal(local_seat);
  if (ordinal < 0)
    return Orca::Net::EncodePad(Orca::UX::NeutralPad());
  static std::array<Orca::UX::OrbCombo, Orca::UX::MAX_LOCAL> co_combos{};
  const auto filter = [&](GCPadStatus pad, bool first, bool live) {
    return lead ? Orca::UX::FilterLocalPad(pad, first, live) :
        Orca::UX::FilterCoSeatPad(pad, co_combos[std::min(ordinal, Orca::UX::MAX_LOCAL - 1)],
                                first, live);
  };
  const RingPort* const ring = RingPort::Active();
  const bool first_run = ring ? !ring->Resimulating() : !IsResimulating();
  if (const auto scripted = Harness::InputOverride(local_seat))
  {
    if (lead)
      s_lead_pad_path = LeadPadPath::Script;
    if (!IsResimulating())
      Orca::Activity::NoteLocalPad(
          Orca::Activity::PAD_SCRIPT | static_cast<u32>(local_seat), *scripted);
    return Orca::Net::EncodePad(filter(*scripted, first_run, true));
  }
  const bool live = ControlReference::GetInputGate();
  if (const auto from_app = Orca::Events::LocalPad(ordinal, !IsResimulating()))
  {
    if (lead)
      s_lead_pad_path = LeadPadPath::App;
    return Orca::Net::EncodePad(filter(
        *from_app, first_run, live || InputCommon::VirtualPadOnly()));
  }
  if (!lead)
    return Orca::Net::EncodePad(Orca::UX::NeutralPad());
  if (const auto adapter = Orca::UX::OwnAdapterPad())
  {
    s_lead_pad_path = LeadPadPath::Adapter;
    if (!IsResimulating())
      Orca::Activity::NoteLocalPad(Orca::Activity::PAD_DOLPHIN, *adapter);
    return Orca::Net::EncodePad(filter(*adapter, first_run, true));
  }
  s_lead_pad_path = LeadPadPath::Mapping;
  g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
  g_controller_interface.UpdateInput();
  const GCPadStatus pad = Pad::GetStatus(0);
  if (!IsResimulating())
    Orca::Activity::NoteLocalPad(Orca::Activity::PAD_DOLPHIN, pad);
  return Orca::Net::EncodePad(filter(pad, first_run, live));
}
}

u64 HostFloatControlForTests()
{
  return HostFloatControl();
}

double LastFrameHeldMs()
{
  return s_frame_held_ms;
}

int LastFrameHeldFrames()
{
  return s_frame_held_frames;
}

namespace
{
std::atomic<bool> s_vi_pending{false};
std::atomic<bool> s_vi_tail{false};
std::atomic<bool> s_vi_guard_requested{false};
bool s_hook_seen = false;
u64 s_hook_hits = 0;
u64 s_tail_steps = 0;

struct ViWindow
{
  u64 fields = 0;
  u64 hooks = 0;
  u64 tail_steps = 0;
  double throttle_ms = 0;
  double step_ms = 0;
  double max_step_ms = 0;
  double slept_ms = 0;
  std::chrono::steady_clock::time_point start{};
};
ViWindow s_vi_window;

constexpr double FRAME_BUDGET_MS = 1000.0 / 59.94;
constexpr std::size_t FRAME_WORK_DEPTHS = 5;

struct FrameWorkByDepth
{
  u64 frames = 0;
  u64 over_budget = 0;
  double total_ms = 0;
  double max_ms = 0;
};

struct FrameWork
{
  std::array<FrameWorkByDepth, FRAME_WORK_DEPTHS> in_fights{};
  FrameWorkByDepth outside_fights{};
};

FrameWork s_frame_work;
struct IdleCounts
{
  u64 started = 0;
  u64 finished = 0;
  u64 in_time = 0;
  std::array<u64, 3> finished_by_depth{};
  std::array<u64, 3> in_time_by_depth{};
  std::array<double, 3> margin_ms_by_depth{};
  u64 missed_late_start = 0;
  double late_start_room_ms = 0.0;
  double late_start_needed_ms = 0.0;
  u64 missed_slow = 0;
  double slow_predicted_ms = 0.0;
  double slow_took_ms = 0.0;
};
IdleCounts s_idle;
double s_idle_room_ms = 0.0;
double s_idle_predicted_ms = 0.0;
bool s_idle_step = false;
TimePoint s_idle_deadline{};
TimePoint s_idle_started_at{};
int s_idle_depth = 0;
double s_idle_load_now_ms = 0;
double s_idle_load_ms = 3.0;
double s_idle_rerun_ms = 5.0;
constexpr double IDLE_AVERAGE_WEIGHT = 0.25;
constexpr double IDLE_MARGIN_MS = 1.0;
std::chrono::steady_clock::time_point s_work_start{};
u64 s_work_rerun_stops_at_start = 0;
std::chrono::nanoseconds s_boundary_waited{};
std::chrono::nanoseconds s_work_waited_at_start{};
double s_work_slept_at_start = 0.0;
bool s_boundary_in_fight = false;
struct LogicStepCounts
{
  u64 one = 0;
  u64 none = 0;
  u64 several = 0;
};
LogicStepCounts s_logic_steps_in_fights;
u32 s_logic_steps_this_field = 0;
bool s_logic_field_counted = false;
bool s_logic_field_in_match = false;
u64 s_fight_frames = 0;

void TallyLogicSteps()
{
  if (!s_logic_field_in_match)
  {
    s_fight_frames = 0;
    return;
  }
  if (!s_logic_field_counted)
    return;
  ++s_fight_frames;
  if (s_logic_steps_this_field == 1)
  {
    ++s_logic_steps_in_fights.one;
    return;
  }
  ++(s_logic_steps_this_field == 0 ? s_logic_steps_in_fights.none :
                                     s_logic_steps_in_fights.several);
  static u64 s_uneven_fields = 0;
  if (++s_uneven_fields <= 20 || s_uneven_fields % 100 == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Logic steps: a fight frame ran {} logic steps ({} frames into the "
                             "fight; so far {} with none, {} with two or more)",
                   s_logic_steps_this_field, s_fight_frames, s_logic_steps_in_fights.none,
                   s_logic_steps_in_fights.several);
  }
}
bool s_drawing_skipped = false;
bool s_work_in_fight = false;

void AddFrameWork(FrameWorkByDepth& bucket, double work_ms)
{
  ++bucket.frames;
  if (work_ms > FRAME_BUDGET_MS)
    ++bucket.over_budget;
  bucket.total_ms += work_ms;
  bucket.max_ms = std::max(bucket.max_ms, work_ms);
}

void NoteFrameWork(std::chrono::steady_clock::time_point work_end, u64 rerun_stops,
                   double slept_ms)
{
  if (s_work_start != std::chrono::steady_clock::time_point{} && Orca::Online::Enabled())
  {
    const double waited_ms =
        std::chrono::duration<double, std::milli>(s_boundary_waited - s_work_waited_at_start)
            .count();
    const double throttled_ms = std::max(0.0, slept_ms - s_work_slept_at_start);
    const double work_ms =
        std::chrono::duration<double, std::milli>(work_end - s_work_start).count() - waited_ms -
        throttled_ms;
    const u64 depth = rerun_stops - s_work_rerun_stops_at_start;
    if (s_work_in_fight)
    {
      AddFrameWork(s_frame_work.in_fights[std::min<u64>(depth, FRAME_WORK_DEPTHS - 1)],
                   work_ms);
    }
    else
    {
      AddFrameWork(s_frame_work.outside_fights, work_ms);
    }
  }
}

std::string DescribeFrameWorkBucket(const FrameWorkByDepth& bucket)
{
  if (bucket.frames == 0)
    return "none";
  return fmt::format("{} frames, {:.2f} ms avg, {:.2f} max, {} over {:.1f} ms ({:.2f}%)",
                     bucket.frames, bucket.total_ms / bucket.frames, bucket.max_ms,
                     bucket.over_budget, FRAME_BUDGET_MS,
                     100.0 * bucket.over_budget / bucket.frames);
}

bool EnvOff(const char* name)
{
  const char* env = std::getenv(name);
  return env && *env == '0';
}

bool ViBoundaryEnabled()
{
  static const bool on = [] {
    const char* env = std::getenv("ORCA_VI_BOUNDARY");
    return !(env && *env == '0');
  }();
  static const bool test_offline = [] {
    const char* env = std::getenv("ORCA_TEST_VI_BOUNDARY");
    return env && *env == '1' && Orca::SessionActive();
  }();
  // Gameplay mode (G1.1): a region-plus-registers restore is only valid at the instruction it was
  // saved at, and the VI tick lands at any instruction. The loop-top hook is the boundary instead.
  if (LoopTop::Installed())
    return false;
  return on && (Orca::Online::Enabled() || test_offline);
}
void ProcessBoundary(const Core::CPUThreadGuard& guard, bool at_vi);
}

namespace
{
// Match-end guard cost (diagnostic): while the guard holds the session to confirmed input, how
// long the boundary waited for remote input. One window per stretch of the guard and its reason
// (countdown loads, or the match end); logged when it closes.
struct GuardWindow
{
  bool on = false;
  bool countdown = false;
  u32 from_frame = 0;
  u32 to_frame = 0;
  u64 live_frames = 0;
  u64 waits = 0;
  std::chrono::nanoseconds waited{0};
  std::chrono::nanoseconds longest{0};
  int top_delay = 0;  // the highest input delay in use in the window (the guard delay)
};
GuardWindow s_guard_window;

void CloseGuardWindow(const char* why)
{
  GuardWindow& w = s_guard_window;
  if (!w.on)
    return;
  const double ms = std::chrono::duration<double, std::milli>(w.waited).count();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Gameplay-only rollback: guard window ({}, game frames {}-{}, closed by {}): {} "
                 "live frames on confirmed input only; waited {:.1f} ms in all for remote input "
                 "({:.2f} ms per frame, {} waits, longest {:.2f} ms); input delay up to {}",
                 w.countdown ? "countdown loads" : "match end", w.from_frame, w.to_frame, why,
                 w.live_frames, ms, w.live_frames ? ms / w.live_frames : 0.0, w.waits,
                 std::chrono::duration<double, std::milli>(w.longest).count(), w.top_delay);
  w = GuardWindow{};
}

// Called on every live in-match loop top while region mode is on, with the guard's state.
void UpdateGuardWindow(bool on, bool countdown, u32 game_frame)
{
  GuardWindow& w = s_guard_window;
  if (w.on && (!on || w.countdown != countdown))
    CloseGuardWindow(on ? "a change of reason" : "the guard turning off");
  if (!on)
    return;
  if (!w.on)
  {
    w.on = true;
    w.countdown = countdown;
    w.from_frame = game_frame;
  }
  w.to_frame = game_frame;
  ++w.live_frames;
  w.top_delay = std::max(w.top_delay, OnlineMatch::CurrentDelay());
}
}  // namespace

void NoteBoundaryWait(std::chrono::nanoseconds waited)
{
  if (Diag::CostProfile() && waited.count() > 0)
    Diag::CostAdd(Diag::CostPart::InputWait, static_cast<u64>(waited.count()));
  s_boundary_waited += waited;
  if (s_guard_window.on && waited.count() > 0)
  {
    ++s_guard_window.waits;
    s_guard_window.waited += waited;
    s_guard_window.longest = std::max(s_guard_window.longest, waited);
  }
}

void SlowFrameShare(u64* frames, u64* over_budget)
{
  *frames = s_frame_work.in_fights[1].frames + s_frame_work.in_fights[2].frames;
  *over_budget = s_frame_work.in_fights[1].over_budget + s_frame_work.in_fights[2].over_budget;
}

std::string DescribeFrameWork()
{
  static constexpr std::array<const char*, FRAME_WORK_DEPTHS> names = {
      "no rollback", "1-frame rollbacks", "2-frame rollbacks", "3-frame rollbacks",
      "4 or more frames"};
  std::string text = "frame work in fights:";
  for (std::size_t depth = 0; depth < FRAME_WORK_DEPTHS; ++depth)
  {
    text += fmt::format(" {}: {};", names[depth],
                        DescribeFrameWorkBucket(s_frame_work.in_fights[depth]));
  }
  text += fmt::format(" outside fights: {}", DescribeFrameWorkBucket(s_frame_work.outside_fights));
  if (s_load_drain.loads == 0)
  {
    text += "; rollback loads: none";
  }
  else
  {
    text += fmt::format("; rollback loads: {} ({} dropped the queued drawing), waited for the "
                        "graphics thread {:.2f} ms avg, {:.2f} max",
                        s_load_drain.loads, s_load_drain.aborted,
                        s_load_drain.total_ms / s_load_drain.loads, s_load_drain.max_ms);
    text += fmt::format("; inside a load after that wait: memory {:.2f} ms, code cache {:.2f}, "
                        "graphics state {:.2f}, other state {:.2f}, rest {:.2f} (averages)",
                        s_load_drain.memory_ms / s_load_drain.loads,
                        s_load_drain.code_ms / s_load_drain.loads,
                        s_load_drain.graphics_ms / s_load_drain.loads,
                        s_load_drain.state_ms / s_load_drain.loads,
                        s_load_drain.rest_ms / s_load_drain.loads);
    if (s_load_drain.aborted != 0)
    {
      text += fmt::format("; graphics thread when the drop was asked: {}",
                          VideoCommon_DescribeAbortWaits());
    }
  }
  text += fmt::format("; fight frames by logic steps: one {}, none {}, two or more {}",
                      s_logic_steps_in_fights.one, s_logic_steps_in_fights.none,
                      s_logic_steps_in_fights.several);
  if (s_pad_edges.game_steps != 0 || s_pad_edges.controller_reads != 0)
  {
    const u64 game = s_pad_edges.port >= 0 ? s_pad_edges.game_presses[s_pad_edges.port] : 0;
    text += fmt::format(
        "; button presses in fights: the controller's reads showed {} ({} reads), the game's "
        "logic saw {} on port {} ({} steps){}; other ports' presses at the logic: {} {} {} {}; "
        "the game's pad queue: in use at {} steps, the game took from it between {} steps, "
        "the interrupt filled it between {}, most waiting {}; by button bit "
        "(controller/logic): {}",
        s_pad_edges.controller_presses, s_pad_edges.controller_reads, game, s_pad_edges.port + 1,
        s_pad_edges.game_steps,
        s_pad_edges.controller_presses > game ?
            fmt::format(": {} PRESSES NEVER REACHED THE LOGIC",
                        s_pad_edges.controller_presses - game) :
            std::string(": none missing"),
        s_pad_edges.game_presses[0], s_pad_edges.game_presses[1], s_pad_edges.game_presses[2],
        s_pad_edges.game_presses[3], s_pad_edges.queue_flag_steps, s_pad_edges.queue_taken_steps,
        s_pad_edges.queue_filled_steps, s_pad_edges.queue_most_waiting, [] {
          std::string each;
          for (int bit = 0; bit < 16; ++bit)
          {
            if (s_pad_edges.controller_by_button[bit] != 0 || s_pad_edges.game_by_button[bit] != 0)
            {
              each += fmt::format("{:04x} {}/{}, ", 1 << bit, s_pad_edges.controller_by_button[bit],
                                  s_pad_edges.game_by_button[bit]);
            }
          }
          return each;
        }());
    {
      const PadEdgeStats::GapSide& play = s_pad_edges.gap_sides[0];
      const PadEdgeStats::GapSide& rest = s_pad_edges.gap_sides[1];
      const auto missing = [](const PadEdgeStats::GapSide& side) {
        return side.presses > side.logic_presses ?
                   fmt::format("{} NEVER REACHED THE LOGIC", side.presses - side.logic_presses) :
                   std::string("none missing");
      };
      text += fmt::format(
          "; of those presses, with the fight IN PLAY (after GO, before GAME): the controller's "
          "reads showed {} ({} reads), the logic saw {} ({} steps): {}; with the fight not in "
          "play (load, countdown, end): the controller's reads showed {} ({} reads), the logic "
          "saw {} ({} steps): {}",
          play.presses, play.reads, play.logic_presses, play.logic_steps, missing(play),
          rest.presses, rest.reads, rest.logic_presses, rest.logic_steps, missing(rest));
    }
    text += fmt::format(
        "; time between controller reads in fights: {} gaps, longest {:.1f} ms; under 12 ms {}, "
        "12-20 {}, 20-34 {}, 34-50 {}, 50-100 {}, 100-250 {}, over 250 {}",
        s_pad_edges.read_gaps, s_pad_edges.read_gap_longest_ms, s_pad_edges.read_gap_buckets[0],
        s_pad_edges.read_gap_buckets[1], s_pad_edges.read_gap_buckets[2],
        s_pad_edges.read_gap_buckets[3], s_pad_edges.read_gap_buckets[4],
        s_pad_edges.read_gap_buckets[5], s_pad_edges.read_gap_buckets[6]);
    text += fmt::format(
        "; read gaps with the fight IN PLAY (after GO, before GAME): {}; read gaps with the fight "
        "not in play (load, countdown, end): {}",
        DescribeGapSide(s_pad_edges.gap_sides[0]), DescribeGapSide(s_pad_edges.gap_sides[1]));
    text += fmt::format(
        "; this player's pad came from: the app's controller stream at {} reads, Dolphin's own "
        "GameCube adapter at {}, Dolphin's controller mapping at {}, a script at {}",
        s_pad_edges.reads_by_path[static_cast<std::size_t>(LeadPadPath::App)],
        s_pad_edges.reads_by_path[static_cast<std::size_t>(LeadPadPath::Adapter)],
        s_pad_edges.reads_by_path[static_cast<std::size_t>(LeadPadPath::Mapping)],
        s_pad_edges.reads_by_path[static_cast<std::size_t>(LeadPadPath::Script)]);
    if (s_pad_edges.source_reads != 0)
    {
      text += fmt::format(
          "; at the adapter's own read thread (port {}, {} reads compared): {} presses, {}, "
          "shortest held press {}, {:.0f} updates/s; by button bit (adapter presses/never "
          "read): {}",
          s_pad_edges.source_port + 1, s_pad_edges.source_reads, s_pad_edges.source_presses,
          s_pad_edges.source_unread != 0 ?
              fmt::format("{} PRESSES THE GAME NEVER READ", s_pad_edges.source_unread) :
              std::string("none the game never read"),
          s_pad_edges.source_shortest_held_ms >= 0 ?
              fmt::format("{:.1f} ms", s_pad_edges.source_shortest_held_ms) :
              std::string("not seen"),
          s_pad_edges.source_seconds > 0 ?
              static_cast<double>(s_pad_edges.source_updates) / s_pad_edges.source_seconds :
              0.0,
          [] {
            std::string each;
            for (int bit = 0; bit < 16; ++bit)
            {
              if (s_pad_edges.source_by_button[bit] != 0 ||
                  s_pad_edges.source_unread_by_button[bit] != 0)
              {
                each += fmt::format("{:04x} {}/{}, ", 1 << bit, s_pad_edges.source_by_button[bit],
                                    s_pad_edges.source_unread_by_button[bit]);
              }
            }
            return each;
          }());
    }
    else
    {
      text += "; presses at the controller's source were not watched: only Dolphin's own "
              "GameCube adapter thread is, and this player's pad did not come from it";
    }
  }
  if (s_idle.started != 0)
  {
    text += fmt::format("; idle rollbacks: {} started, {} finished, {} of them before the deadline",
                        s_idle.started, s_idle.finished, s_idle.in_time);
    static constexpr std::array<const char*, 3> depth_names = {"1 frame", "2 frames",
                                                               "3 or more"};
    for (std::size_t bucket = 0; bucket < depth_names.size(); ++bucket)
    {
      const u64 finished = s_idle.finished_by_depth[bucket];
      if (finished == 0)
        continue;
      const double margin = s_idle.margin_ms_by_depth[bucket] / finished;
      text += fmt::format(", {}: {} of {} in time, ended {:.1f} ms {} the deadline on average",
                          depth_names[bucket], s_idle.in_time_by_depth[bucket], finished,
                          std::abs(margin), margin >= 0.0 ? "before" : "after");
    }
  }
  if (s_idle.missed_late_start != 0)
  {
    text += fmt::format("; idle rollbacks that missed because they started with too little time: "
                        "{} ({:.1f} ms left, {:.1f} needed, averages)",
                        s_idle.missed_late_start,
                        s_idle.late_start_room_ms / s_idle.missed_late_start,
                        s_idle.late_start_needed_ms / s_idle.missed_late_start);
  }
  if (s_idle.missed_slow != 0)
  {
    text += fmt::format("; idle rollbacks that missed because they took longer than predicted: "
                        "{} ({:.1f} ms predicted, {:.1f} taken, averages)",
                        s_idle.missed_slow, s_idle.slow_predicted_ms / s_idle.missed_slow,
                        s_idle.slow_took_ms / s_idle.missed_slow);
  }
  text += fmt::format("; pictures: {}", VideoCommon_DescribePictures());
  return text;
}

bool TakeIdleStep()
{
  return std::exchange(s_idle_step, false);
}

void FinishIdleWait()
{
  auto& timing = Core::System::GetInstance().GetCoreTiming();
  if (s_idle_deadline != TimePoint{})
  {
    const TimePoint now = Clock::now();
    ++s_idle.finished;
    if (now <= s_idle_deadline)
      ++s_idle.in_time;
    const std::size_t depth_bucket = static_cast<std::size_t>(std::clamp(s_idle_depth, 1, 3) - 1);
    ++s_idle.finished_by_depth[depth_bucket];
    if (now <= s_idle_deadline)
      ++s_idle.in_time_by_depth[depth_bucket];
    s_idle.margin_ms_by_depth[depth_bucket] +=
        std::chrono::duration<double, std::milli>(s_idle_deadline - now).count();
    const double total_ms =
        std::chrono::duration<double, std::milli>(now - s_idle_started_at).count();
    if (now > s_idle_deadline)
    {
      if (s_idle_room_ms < s_idle_predicted_ms)
      {
        ++s_idle.missed_late_start;
        s_idle.late_start_room_ms += s_idle_room_ms;
        s_idle.late_start_needed_ms += s_idle_predicted_ms;
      }
      else
      {
        ++s_idle.missed_slow;
        s_idle.slow_predicted_ms += s_idle_predicted_ms;
        s_idle.slow_took_ms += total_ms;
      }
    }
    const double rerun_ms = (total_ms - s_idle_load_now_ms) / std::max(s_idle_depth, 1);
    s_idle_rerun_ms += (rerun_ms - s_idle_rerun_ms) * IDLE_AVERAGE_WEIGHT;
    if (s_idle.finished <= 10 || s_idle.finished % 200 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Idle rollback {}: {} frames back took {:.1f} ms (load {:.1f}), ended "
                     "{:.1f} ms {} the deadline; averages: load {:.1f} ms, {:.1f} ms a frame",
                     s_idle.finished, s_idle_depth, total_ms, s_idle_load_now_ms,
                     std::abs(std::chrono::duration<double, std::milli>(now - s_idle_deadline)
                                  .count()),
                     now <= s_idle_deadline ? "before" : "after", s_idle_load_ms,
                     s_idle_rerun_ms);
    }
    s_idle_deadline = TimePoint{};
  }
  if (!EnvOff("ORCA_VI_THROTTLE"))
    timing.ThrottleForBoundary(static_cast<s64>(timing.GetTicks()));
}

bool BoundaryInFight()
{
  return s_boundary_in_fight;
}

bool DrawingSkipped()
{
  return s_drawing_skipped;
}

void NoteLogicStep()
{
  ++s_logic_steps_this_field;
  Region::NoteIoProbeLogicStep();  // a host counter for the IO probe's log
}

void ResetFrameWork()
{
  s_idle = IdleCounts{};
  s_frame_work = FrameWork{};
  s_work_start = std::chrono::steady_clock::time_point{};
  s_load_drain = LoadDrainStats{};
  VideoCommon_ResetAbortWaits();
  VideoCommon_ResetPictures();
  s_logic_steps_in_fights = LogicStepCounts{};
  s_pad_edges = PadEdgeStats{};
  // Read gaps: the room is over; nothing is counted until the next fight's first read.
  GapTurnOff();
}

bool ViBoundaryActive()
{
  return ViBoundaryEnabled();
}

bool GameplayLoopTop()
{
  return LoopTop::Installed();
}

bool ViBoundaryRunning()
{
  return s_hook_seen && ViBoundaryEnabled();
}

void NoteViTailSteps(u64 steps)
{
  s_tail_steps += steps;
}

void SignalViBoundary()
{
  if (!ViBoundaryEnabled() || !s_hook_seen)
    return;
  s_vi_tail.store(false, std::memory_order_release);
  s_vi_pending.store(true, std::memory_order_release);
}

bool IsViBoundaryPending()
{
  return s_vi_pending.load(std::memory_order_acquire);
}

void UpdatePreciseViTailArm(bool next_is_boundary)
{
  s_vi_tail.store(false, std::memory_order_release);
  s_vi_guard_requested.store(next_is_boundary && ViBoundaryRunning(),
                             std::memory_order_release);
}

bool ConsumePreciseViGuardRequest()
{
  return s_vi_guard_requested.exchange(false, std::memory_order_acq_rel);
}

void ArmPreciseViTailFromGuard()
{
  if (ViBoundaryEnabled())
    s_vi_tail.store(true, std::memory_order_release);
}

bool IsPreciseViTailArmed()
{
  return s_vi_tail.load(std::memory_order_acquire);
}

namespace
{
bool StageDiscReal()
{
  static const bool on = [] {
    const char* value = std::getenv("ORCA_STAGE_DISC");
    return !value || std::string_view(value) != "fast";
  }();
  if (!on || !Orca::Online::Enabled() || !Core::IsCPUThread())
    return false;
  const Core::CPUThreadGuard guard(Core::System::GetInstance());
  const std::optional<Orca::JitWarm::Scene> scene = Orca::JitWarm::CurrentScene(guard);
  return scene && Orca::JitWarm::SceneName(guard, scene->name) == "scMelee";
}

struct LoadProbe
{
  std::chrono::steady_clock::time_point last_end{};
  u64 resim_stops = 0;
  Cow::Counters cow{};
  GpuWorkProbe::Totals gpu{};
  int lines = 0;
};
LoadProbe s_load_probe;
constexpr double LOAD_PROBE_SLOW_MS = 20;
constexpr int LOAD_PROBE_MAX_LINES = 400;

void ProbeField(Core::System& system, std::chrono::steady_clock::time_point throttle_start,
                std::chrono::steady_clock::time_point step_start,
                std::chrono::steady_clock::time_point step_end, u64 resim_stops, u64 field)
{
  LoadProbe& p = s_load_probe;
  const Cow::Counters cow = Cow::GetCounters();
  const GpuWorkProbe::Totals gpu = GpuWorkProbe::Read();
  const double save_ms = std::exchange(s_probe_save_ms, 0.0);
  const u64 saves = std::exchange(s_probe_saves, 0);
  if (p.last_end != std::chrono::steady_clock::time_point{} && p.lines < LOAD_PROBE_MAX_LINES)
  {
    const auto ms = [](auto from, auto to) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    };
    const double emulate_ms = ms(p.last_end, throttle_start);
    const double boundary_ms = ms(step_start, step_end);
    if (emulate_ms + boundary_ms > LOAD_PROBE_SLOW_MS)
    {
      std::string scene = "?";
      {
        const Core::CPUThreadGuard guard(system);
        if (const auto now = Orca::JitWarm::CurrentScene(guard))
          scene = Orca::JitWarm::SceneName(guard, now->name);
      }
      ++p.lines;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Load probe: field {} in {}: {:.1f} ms total, emulation {:.1f} ms, boundary "
                     "{:.1f} ms, snapshot saves {:.1f} ms ({} saves), {} frames resimulated, "
                     "{} write faults, {} pages copied{}; {}",
                     field, scene.empty() ? "?" : scene, emulate_ms + boundary_ms, emulate_ms,
                     boundary_ms, save_ms, saves, resim_stops - p.resim_stops,
                     cow.faults - p.cow.faults, cow.pages_copied - p.cow.pages_copied,
                     StageDiscReal() ? ", real disc speed" : "",
                     GpuWorkProbe::Describe(p.gpu, gpu));
    }
  }
  p.last_end = step_end;
  p.resim_stops = resim_stops;
  p.cow = cow;
  p.gpu = gpu;
}
}

namespace
{
bool s_early_armed = false;
std::chrono::steady_clock::time_point s_early_frame_start{};
std::chrono::steady_clock::time_point s_early_due{};

std::chrono::microseconds EarlyReadOffset()
{
  static const std::chrono::microseconds offset = [] {
    const char* env = std::getenv("ORCA_EARLY_READ_MS");
    const double ms = env && *env ? std::clamp(std::atof(env), 0.0, 15.0) : 5.0;
    return std::chrono::microseconds(static_cast<s64>(ms * 1000));
  }();
  return offset;
}

// Gameplay-only rollback: the early read is due a fixed time after the frame's boundary BEGAN
// (`frame_began`), not after it ended. A frame that re-ran frames first ends its boundary that
// much later, and a read timed from the end came late by the whole re-run (run 142330: 3.5-6.9%
// of pads a frame late against 1.4-3.3% with the screen-refresh boundary). A due time already
// past is read at once. ORCA_EARLY_READ_FROM_START=0: timed from the end, as before.
bool EarlyReadFromStart()
{
  static const bool on = Orca::GetEnv("ORCA_EARLY_READ_FROM_START") != "0";
  return on;
}

void ArmEarlyRead(std::optional<std::chrono::steady_clock::time_point> frame_began = std::nullopt)
{
  s_early_armed = OnlineMatch::EarlyReadWanted();
  if (!s_early_armed)
    return;
  const auto now = std::chrono::steady_clock::now();
  // A boundary that took longer than this was a wait (the other player, a file load), not
  // re-runs: the schedule starts over from now.
  constexpr auto MOST_BOUNDARY = std::chrono::milliseconds(100);
  const bool from_start = frame_began && now - *frame_began <= MOST_BOUNDARY;
  s_early_frame_start = from_start ? *frame_began : now;
  s_early_due = std::max(now, s_early_frame_start + EarlyReadOffset());
  if (!frame_began)
    return;
  // What the rule did, every 1800 armed frames and whenever the mode is first used.
  struct Counts
  {
    u64 armed = 0, on_time = 0, past_due = 0, restarted = 0;
    double boundary_ms = 0, late_ms = 0, most_late_ms = 0;
  };
  static Counts s_counts;
  static bool s_said = false;
  if (!std::exchange(s_said, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Early read: gameplay-only rollback times it {} ({:.1f} ms; "
                   "ORCA_EARLY_READ_FROM_START)",
                   EarlyReadFromStart() ? "from the frame's start: a frame that re-ran frames "
                                          "reads when its boundary ends" :
                                          "from the boundary's end, as before",
                   std::chrono::duration<double, std::milli>(EarlyReadOffset()).count());
  }
  const double boundary_ms = std::chrono::duration<double, std::milli>(now - *frame_began).count();
  const double offset_ms = std::chrono::duration<double, std::milli>(EarlyReadOffset()).count();
  ++s_counts.armed;
  s_counts.boundary_ms += boundary_ms;
  if (!from_start)
  {
    ++s_counts.restarted;
  }
  else if (boundary_ms > offset_ms)
  {
    ++s_counts.past_due;
    s_counts.late_ms += boundary_ms - offset_ms;
    s_counts.most_late_ms = std::max(s_counts.most_late_ms, boundary_ms - offset_ms);
  }
  else
  {
    ++s_counts.on_time;
  }
  if (s_counts.armed % 1800 == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Early read: last 1800 frames: {} read on time ({:.1f} ms after the frame's "
                   "start), {} read at the boundary's end because that was already past ({:.2f} "
                   "ms late on average, {:.2f} most), {} started over after a boundary over 100 "
                   "ms; boundary {:.2f} ms on average",
                   s_counts.on_time, offset_ms, s_counts.past_due,
                   s_counts.past_due ? s_counts.late_ms / s_counts.past_due : 0.0,
                   s_counts.most_late_ms, s_counts.restarted,
                   s_counts.boundary_ms / s_counts.armed);
    s_counts = Counts{};
  }
}

void FireEarlyRead(std::chrono::steady_clock::time_point now)
{
  s_early_armed = false;
  if (IsResimulating())
    return;
  HostFloatScope host_float(Core::System::GetInstance().GetPPCState());
  OnlineMatch::OnEarlyRead(ReadLocalPad,
                           std::chrono::duration<double, std::milli>(now - s_early_frame_start)
                               .count());
}

void EarlyReadBeforeBoundary(bool wait_until_due)
{
  if (!s_early_armed)
    return;
  if (wait_until_due)
  {
    const auto now = std::chrono::steady_clock::now();
    if (now < s_early_due)
    {
      const GapTime gap_time(GapCause::OtherWait);
      std::this_thread::sleep_until(s_early_due);
    }
  }
  FireEarlyRead(std::chrono::steady_clock::now());
}
}

void EarlyReadCheck()
{
  if (!s_early_armed)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (now >= s_early_due)
    FireEarlyRead(now);
}

namespace
{
bool WaitForIdleRollback(Core::System& system, u64 ticks)
{
  static const bool wanted = Orca::GetEnv("ORCA_TEST_IDLE_ROLLBACK") == "1";
  if (!wanted)
    return false;
  constexpr auto SLICE = std::chrono::milliseconds(1);
  constexpr auto STOP_BEFORE_DEADLINE = std::chrono::milliseconds(3);
  static bool s_logged = false;
  if (!s_logged)
  {
    s_logged = true;
    NOTICE_LOG_FMT(ROLLBACK, "Idle rollbacks: on (test switch)");
  }
  HostFloatScope host_float(system.GetPPCState());
  const TimePoint deadline = system.GetCoreTiming().GetTargetHostTime(static_cast<s64>(ticks));
  const TimePoint start = Clock::now();
  bool start_now = false;
  int depth = 0;
  double predicted_ms = 0.0;
  while (true)
  {
    depth = OnlineMatch::IdleDepth();
    const TimePoint now = Clock::now();
    if (depth > 0)
    {
      const double cost_ms = depth * s_idle_rerun_ms + s_idle_load_ms + IDLE_MARGIN_MS;
      predicted_ms = cost_ms - IDLE_MARGIN_MS;
      const TimePoint start_at =
          deadline - std::chrono::duration_cast<Clock::duration>(
                         std::chrono::duration<double, std::milli>(cost_ms));
      if (now + SLICE > start_at)
      {
        start_now = true;
        break;
      }
    }
    else if (deadline - now <= STOP_BEFORE_DEADLINE)
    {
      break;
    }
    std::this_thread::sleep_for(SLICE);
  }
  const auto idle_waited = Clock::now() - start;
  NoteBoundaryWait(idle_waited);
  GapAdd(GapCause::OtherWait, idle_waited);
  if (start_now)
  {
    ++s_idle.started;
    s_idle_deadline = deadline;
    s_idle_started_at = Clock::now();
    s_idle_depth = depth;
    s_idle_load_now_ms = 0;
    s_idle_predicted_ms = predicted_ms;
    s_idle_room_ms =
        std::chrono::duration<double, std::milli>(deadline - s_idle_started_at).count();
  }
  return start_now;
}
}

void RunPendingViBoundary(Core::System& system)
{
  static const bool s_disc_hook = [] {
    DVD::SetRealSpeedHook(StageDiscReal);
    return true;
  }();
  (void)s_disc_hook;
  if (!s_vi_pending.exchange(false, std::memory_order_acq_rel))
    return;
  const auto& ppc = system.GetPPCState();
  if (ppc.npc == 0)
    return;
  static u64 s_stops = 0;
  static u64 s_resim_stops = 0;
  const bool resimulating = IsResimulating();
  if (resimulating)
    ++s_resim_stops;
  else
    ++s_stops;
  const u64 ticks = system.GetCoreTiming().GetTicks();
  const u64 field_ticks = std::max<u64>(system.GetVideoInterface().GetTicksPerField(), 1);
  const u64 field = ticks / field_ticks;
  if (!resimulating && (s_stops <= 8 || field % 600 == 0))
  {
    const u64 regs = XXH3_64bits(ppc.gpr, sizeof(ppc.gpr));
    NOTICE_LOG_FMT(ROLLBACK,
                   "VI stop: field {} ticks {} pc {:08x} npc {:08x} regs {:016x} ({} stops, {} "
                   "while resimulating)",
                   field, ticks, ppc.pc, ppc.npc, regs, s_stops, s_resim_stops);
  }
  static const bool throttle_off = EnvOff("ORCA_VI_THROTTLE");
  const auto throttle_start = std::chrono::steady_clock::now();
  const double slept_before_throttle = system.GetCoreTiming().ThrottleSleptMs();
  const bool trace = !resimulating && Diag::FrameTraceOn();
  if (trace)
    Diag::TraceEvent('S', ticks, static_cast<u32>(field));
  if (!resimulating)
    EarlyReadBeforeBoundary(!throttle_off);
  s_idle_step = !resimulating && !throttle_off && WaitForIdleRollback(system, ticks);
  if (!resimulating && !throttle_off && !s_idle_step)
    system.GetCoreTiming().ThrottleForBoundary(static_cast<s64>(ticks));
  if (trace)
    Diag::TraceEvent('W', ticks, static_cast<u32>(field));
  const auto step_start = std::chrono::steady_clock::now();
  {
    const Core::CPUThreadGuard guard(system);
    ProcessBoundary(guard, true);
    if (Diag::CatchUpProfile())
    {
      const RingPort* const port = RingPort::Active();
      const bool catching = port && port->CatchingUp();
      const bool fight = catching && Orca::JitWarm::SceneIsMatch(guard).value_or(false);
      const auto boundary = std::chrono::steady_clock::now() - step_start;
      Diag::CatchUpBoundary(system, catching, fight,
                            std::chrono::duration<double, std::milli>(boundary).count());
    }
    if (Diag::CostProfile())
    {
      const bool fight = Orca::JitWarm::SceneIsMatch(guard).value_or(false);
      const auto boundary = std::chrono::steady_clock::now() - step_start;
      Diag::CostBoundary(system, fight,
                         std::chrono::duration<double, std::milli>(boundary).count(),
                         std::chrono::duration<double, std::milli>(step_start - throttle_start)
                             .count());
    }
  }
  if (trace)
    Diag::TraceEvent('B', ticks, static_cast<u32>(field));
  if (s_idle_deadline != TimePoint{} && !resimulating && s_idle_load_now_ms == 0)
  {
    s_idle_load_now_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - s_idle_started_at).count();
    s_idle_load_ms += (s_idle_load_now_ms - s_idle_load_ms) * IDLE_AVERAGE_WEIGHT;
  }
  InputAge::Resumed();
  if (IsResimulating())
    s_early_armed = false;
  else
    ArmEarlyRead();
  if (resimulating)
    return;
  const auto step_end = std::chrono::steady_clock::now();
  NoteFrameWork(throttle_start, s_resim_stops, slept_before_throttle);
  s_work_start = step_start;
  s_work_slept_at_start = system.GetCoreTiming().ThrottleSleptMs();
  s_work_rerun_stops_at_start = s_resim_stops;
  s_work_waited_at_start = s_boundary_waited;
  s_work_in_fight = s_boundary_in_fight;
  ProbeField(system, throttle_start, step_start, step_end, s_resim_stops, field);
  ViWindow& w = s_vi_window;
  if (w.fields == 0)
  {
    w = ViWindow{};
    w.start = throttle_start;
    w.hooks = s_hook_hits;
    w.tail_steps = s_tail_steps;
    w.slept_ms = system.GetCoreTiming().ThrottleSleptMs();
  }
  ++w.fields;
  w.throttle_ms += std::chrono::duration<double, std::milli>(step_start - throttle_start).count();
  const double step_ms = std::chrono::duration<double, std::milli>(step_end - step_start).count();
  w.step_ms += step_ms;
  w.max_step_ms = std::max(w.max_step_ms, step_ms);
  if (w.fields >= 601)
  {
    const double seconds = std::chrono::duration<double>(step_end - w.start).count();
    const u64 n = w.fields - 1;
    NOTICE_LOG_FMT(ROLLBACK,
                   "VI pace: {} fields in {:.2f} s ({:.1f}/s), Brawl loops {} ({:.2f} per field), "
                   "throttle sleep {:.2f} ms avg ({:.2f} ms in all throttles), boundary work "
                   "{:.2f} ms avg ({:.2f} max), interpreted {:.0f} instructions per field",
                   n, seconds, n / std::max(seconds, 0.001), s_hook_hits - w.hooks,
                   static_cast<double>(s_hook_hits - w.hooks) / n, w.throttle_ms / n,
                   (system.GetCoreTiming().ThrottleSleptMs() - w.slept_ms) / n,
                   w.step_ms / n, w.max_step_ms,
                   static_cast<double>(s_tail_steps - w.tail_steps) / n);
    w.fields = 0;
  }
}

void OnScreenRefresh()
{
  if (!Orca::Online::Enabled() || IsResimulating() || ViBoundaryEnabled() ||
      s_frame_start_wall == std::chrono::steady_clock::time_point{})
  {
    return;
  }
  HostFloatScope host_float(Core::System::GetInstance().GetPPCState());
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              s_frame_start_wall)
                        .count();
  OnlineMatch::OnScreenRefresh(ReadLocalPad, ms);
}

void OnFrameBoundary(const Core::CPUThreadGuard& guard)
{
  if (ViBoundaryEnabled())
  {
    if (!s_hook_seen)
      NOTICE_LOG_FMT(ROLLBACK, "Frame boundary: at the screen refresh from the next field");
    s_hook_seen = true;
    if (!IsResimulating())
      ++s_hook_hits;
    return;
  }
  EarlyReadBeforeBoundary(false);
  if (Diag::FrameTraceOn() && !IsResimulating())
    Diag::TraceEvent('H', guard.GetSystem().GetCoreTiming().GetTicks(), 0);
  const auto boundary_start = std::chrono::steady_clock::now();
  // Step 5 measurement logging (log only; returns at once outside an S5 fight): a raw copy of
  // the counters, no arithmetic and no line before this boundary's controller reads.
  Step5::BoundaryBegin(boundary_start);
  // The last boundary entered live: where the frame now being stepped began. The passes of a
  // rollback's re-runs come in here re-running and leave it alone.
  static std::chrono::steady_clock::time_point s_live_entry{};
  // What the boundary's time went on (run 144111: over 5 ms on a fifth of frames, far more than
  // had a rollback). Counted from the live entry to the arming of the read: the passes that came
  // in re-running, the pacing sleep taken meanwhile, the wait for the other player's input.
  static u64 s_rerun_passes = 0;
  static double s_slept_at_entry = 0;
  static std::chrono::nanoseconds s_waited_at_entry{};
  if (!IsResimulating())
  {
    // Where the frame's pacing sleep falls against the loop top (a
    // sleep that falls before the loop top on some frames and after the
    // frame was drawn on others, so the time from loop top to loop top, and the pad read with it,
    // jumped by the sleep's length). Per 1800 live loop tops.
    if (LoopTop::Installed())
    {
      struct Pace
      {
        u64 tops = 0, off_2 = 0, off_4 = 0, sleeps_0 = 0, sleeps_1 = 0, sleeps_more = 0;
        std::array<u64, 4> before{};  // the last sleep ended under 2 / 2-6 / 6-10 / over 10 ms ago
        double interval_ms = 0;
      };
      static Pace s_pace;
      static u64 s_sleeps_at_entry = 0;
      auto& timing = guard.GetSystem().GetCoreTiming();
      const double interval =
          std::chrono::duration<double, std::milli>(boundary_start - s_live_entry).count();
      const u64 sleeps = timing.LongSleeps() - s_sleeps_at_entry;
      s_sleeps_at_entry = timing.LongSleeps();
      if (s_live_entry != std::chrono::steady_clock::time_point{} && interval < 100.0)
      {
        constexpr double FIELD_MS = 1000.0 / 59.94;
        ++s_pace.tops;
        s_pace.interval_ms += interval;
        s_pace.off_2 += std::abs(interval - FIELD_MS) > 2.0;
        s_pace.off_4 += std::abs(interval - FIELD_MS) > 4.0;
        ++(sleeps == 0 ? s_pace.sleeps_0 : sleeps == 1 ? s_pace.sleeps_1 : s_pace.sleeps_more);
        if (sleeps)
        {
          const double ago = std::chrono::duration<double, std::milli>(
                                 boundary_start - timing.LastLongSleepEnd()).count();
          ++s_pace.before[ago < 2.0 ? 0 : ago < 6.0 ? 1 : ago < 10.0 ? 2 : 3];
        }
        if (s_pace.tops >= 1800)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Loop-top pacing: last {} loop tops: {:.2f} ms apart on average, {} "
                         "({:.1f}%) more than 2 ms off a field, {} ({:.1f}%) more than 4 ms; pacing "
                         "sleeps of 1 ms or more since the loop top before: none on {} frames, one "
                         "on {}, more on {}; the last one ended under 2 ms before this loop top on "
                         "{} frames, 2-6 ms on {}, 6-10 ms on {}, over 10 ms on {}",
                         s_pace.tops, s_pace.interval_ms / s_pace.tops, s_pace.off_2,
                         100.0 * s_pace.off_2 / s_pace.tops, s_pace.off_4,
                         100.0 * s_pace.off_4 / s_pace.tops, s_pace.sleeps_0, s_pace.sleeps_1,
                         s_pace.sleeps_more, s_pace.before[0], s_pace.before[1], s_pace.before[2],
                         s_pace.before[3]);
          s_pace = Pace{};
        }
      }
    }
    s_live_entry = boundary_start;
    s_rerun_passes = 0;
    s_slept_at_entry = guard.GetSystem().GetCoreTiming().ThrottleSleptMs();
    s_waited_at_entry = s_boundary_waited;
  }
  else
  {
    ++s_rerun_passes;
  }
  ProcessBoundary(guard, false);
  if (Diag::CatchUpProfile())
  {
    const RingPort* const port = RingPort::Active();
    const bool catching = port && port->CatchingUp();
    const bool fight = catching && Orca::JitWarm::SceneIsMatch(guard).value_or(false);
    const auto boundary = std::chrono::steady_clock::now() - boundary_start;
    Diag::CatchUpBoundary(guard.GetSystem(), catching, fight,
                          std::chrono::duration<double, std::milli>(boundary).count());
  }
  if (Diag::CostProfile())
  {
    const bool fight = Orca::JitWarm::SceneIsMatch(guard).value_or(false);
    const auto boundary = std::chrono::steady_clock::now() - boundary_start;
    Diag::CostBoundary(guard.GetSystem(), fight,
                       std::chrono::duration<double, std::milli>(boundary).count(), 0.0);
  }
  InputAge::Resumed();
  if (IsResimulating())
    s_early_armed = false;
  else if (LoopTop::Installed())
  {
    const auto end = std::chrono::steady_clock::now();
    struct Kind
    {
      u64 frames = 0, over_5 = 0, over_frame = 0;
      double ms = 0, most_ms = 0, slept_ms = 0, waited_ms = 0;
    };
    static Kind s_plain, s_rerun;
    static u64 s_rerun_frames = 0;
    const double ms = std::chrono::duration<double, std::milli>(end - s_live_entry).count();
    if (ms < 1000.0)
    {
      Kind& k = s_rerun_passes ? s_rerun : s_plain;
      ++k.frames;
      k.ms += ms;
      k.most_ms = std::max(k.most_ms, ms);
      k.over_5 += ms > 5.0;
      k.over_frame += ms > 16.7;
      k.slept_ms += guard.GetSystem().GetCoreTiming().ThrottleSleptMs() - s_slept_at_entry;
      k.waited_ms +=
          std::chrono::duration<double, std::milli>(s_boundary_waited - s_waited_at_entry).count();
      s_rerun_frames += s_rerun_passes;
    }
    if (s_plain.frames + s_rerun.frames >= 1800)
    {
      const auto text = [](const Kind& k) {
        const double n = static_cast<double>(std::max<u64>(k.frames, 1));
        return fmt::format("{} frames, {:.2f} ms on average ({:.1f} most), {} over 5 ms, {} over "
                           "16.7 ms; of the average, pacing sleep {:.2f} ms and waiting for the "
                           "other player's input {:.2f} ms",
                           k.frames, k.ms / n, k.most_ms, k.over_5, k.over_frame, k.slept_ms / n,
                           k.waited_ms / n);
      };
      NOTICE_LOG_FMT(ROLLBACK,
                     "Loop-top boundary: last {} frames, from the live entry to the read being "
                     "set: with no re-run: {}; with re-runs ({} re-run passes): {}; {}",
                     s_plain.frames + s_rerun.frames, text(s_plain), s_rerun_frames, text(s_rerun),
                     Orca::JitWarm::SceneIsMatch(guard).value_or(false) ? "in a fight now" :
                                                                         "outside a fight now");
      s_plain = Kind{};
      s_rerun = Kind{};
      s_rerun_frames = 0;
    }
    ArmEarlyRead(EarlyReadFromStart() ? s_live_entry : end);
  }
  else
    ArmEarlyRead();
}

namespace
{
constexpr u32 PAD_SYSTEM_POINTER = 0x805A0040;
constexpr u32 PAD_ALARM_HANDLER = 0x80028B20;
constexpr u32 ALARM_FIRE = 0x08;
constexpr u32 ALARM_PERIOD = 0x18;
constexpr u32 ALARM_START = 0x20;
constexpr u32 OS_SYSTEM_TIME_ADJUST = 0x800030D8;
constexpr u64 MICROSECONDS_PER_SECOND = 1000000;
constexpr u64 PAD_SAMPLE_TOLERANCE_US = 50;

u64 GuestU64(const Core::CPUThreadGuard& guard, u32 address)
{
  return (u64{PowerPC::MMU::HostRead<u32>(guard, address)} << 32) |
         PowerPC::MMU::HostRead<u32>(guard, address + 4);
}

void AlignPadSample(const Core::CPUThreadGuard& guard)
{
  static u64 s_alignments = 0;
  if (!Orca::SessionActive())
    return;
  const int after_poll_us = Orca::PadSampleAfterPollUs();
  if (after_poll_us <= 0)
    return;
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, pad_system) ||
      PowerPC::MMU::HostRead<u32>(guard, pad_system) != PAD_ALARM_HANDLER ||
      GuestU64(guard, pad_system + ALARM_PERIOD) == 0)
  {
    return;
  }
  auto& timers = guard.GetSystem().GetSystemTimers();
  const u64 time_base_per_second = timers.GetTicksPerSecond() / SystemTimers::TIMER_RATIO;
  const u64 start = timers.GetFakeTimeBase() + GuestU64(guard, OS_SYSTEM_TIME_ADJUST) +
                    time_base_per_second * static_cast<u64>(after_poll_us) / MICROSECONDS_PER_SECOND;
  const u64 tolerance = time_base_per_second * PAD_SAMPLE_TOLERANCE_US / MICROSECONDS_PER_SECOND;
  const u64 queued_fire = GuestU64(guard, pad_system + ALARM_FIRE);
  if (queued_fire + tolerance >= start && queued_fire <= start + tolerance)
    return;
  PowerPC::MMU::HostWrite<u32>(guard, static_cast<u32>(start >> 32), pad_system + ALARM_START);
  PowerPC::MMU::HostWrite<u32>(guard, static_cast<u32>(start), pad_system + ALARM_START + 4);
  if (s_alignments++ == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Pad sample: the pad thread's alarm moved to {} us after each field's first "
                   "controller poll ({})",
                   after_poll_us,
                   Orca::TestPadSampleAfterPoll() ? "set by a test switch" : "the default");
  }
  else if (!IsResimulating())
  {
    static u64 s_moved_again = 0;
    if (++s_moved_again <= 20 || s_moved_again % 100 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Pad sample: the pad thread's alarm moved again ({} times so far): this "
                     "field may get two controller samples or none",
                     s_moved_again);
    }
  }
}

constexpr u32 PAD_SLOTS = 0x40;
constexpr u32 PAD_SLOT_SIZE = 0x40;
constexpr u32 PAD_SLOT_ERROR = 0x38;
constexpr u32 PAD_SLOT_KIND = 0x3C;
constexpr u32 PAD_FLAGS = 0x34;
constexpr u8 PAD_USE_QUEUE = 0x08;
constexpr u32 PAD_ORIGINS = 0x804F6760;
constexpr u32 PAD_ORIGIN_SIZE = 0xC;
constexpr u32 PAD_ANALOG_MODE = 0x8059ECEC;
constexpr u32 PAD_ANALOG_MODE_MASK = 0x700;
constexpr u32 PAD_ANALOG_MODE_3 = 0x300;
constexpr u32 PAD_MAKE_STATUS = 0x8059ECF4;
constexpr u32 PAD_MAKE_STATUS_STANDARD = 0x8021658C;
constexpr int GAMECUBE_PORTS = 4;
constexpr u32 SI_ERROR_STATUS = 0x80000000;
constexpr u16 PAD_STATUS_BITS = 0x3FFF;
constexpr u16 PAD_USE_ORIGIN = 0x0080;
constexpr u16 PAD_GET_ORIGIN = 0x2000;
using PadSlot = std::array<u8, PAD_SLOT_SIZE>;

u8 ClampStick(u8 raw, u8 origin_byte)
{
  s8 value = static_cast<s8>(raw - 0x80);
  const s8 origin = static_cast<s8>(origin_byte);
  if (origin > 0)
  {
    const s8 lowest = static_cast<s8>(origin - 0x80);
    if (value < lowest)
      value = lowest;
  }
  else if (origin < 0)
  {
    const s8 highest = static_cast<s8>(origin + 0x7F);
    if (value > highest)
      value = highest;
  }
  return static_cast<u8>(value - origin);
}

u8 ClampTrigger(u8 value, u8 origin)
{
  return static_cast<u8>(std::max(value, origin) - origin);
}

std::optional<u32> PadSystemForAnchor(const Core::CPUThreadGuard& guard)
{
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, pad_system) ||
      PowerPC::MMU::HostRead<u32>(guard, pad_system) != PAD_ALARM_HANDLER)
  {
    return std::nullopt;
  }
  const bool standard_reads =
      PowerPC::MMU::HostRead<u32>(guard, PAD_MAKE_STATUS) == PAD_MAKE_STATUS_STANDARD &&
      (PowerPC::MMU::HostRead<u32>(guard, PAD_ANALOG_MODE) & PAD_ANALOG_MODE_MASK) ==
          PAD_ANALOG_MODE_3;
  if (!standard_reads)
  {
    static bool s_reported = false;
    if (!s_reported)
    {
      s_reported = true;
      NOTICE_LOG_FMT(ROLLBACK, "Pads: the game reads its controllers in an unexpected mode; "
                               "inputs are not written at the top of the frame");
    }
    return std::nullopt;
  }
  return pad_system;
}

std::optional<PadSlot> DecodeGameCubePad(const Core::CPUThreadGuard& guard, int port)
{
  auto& serial_interface = guard.GetSystem().GetSerialInterface();
  const u32 high = serial_interface.GetChannelInHi(port);
  const u32 low = serial_interface.GetChannelInLo(port);
  if (high & SI_ERROR_STATUS)
    return std::nullopt;
  const u16 status_buttons = static_cast<u16>(high >> 16) & PAD_STATUS_BITS;
  if (!(status_buttons & PAD_USE_ORIGIN) || (status_buttons & PAD_GET_ORIGIN))
    return std::nullopt;
  const u32 origin = PAD_ORIGINS + PAD_ORIGIN_SIZE * static_cast<u32>(port);
  const auto origin_byte = [&](u32 offset) {
    return PowerPC::MMU::HostRead<u8>(guard, origin + offset);
  };
  const u16 buttons = static_cast<u16>(status_buttons & ~PAD_USE_ORIGIN);
  PadSlot slot{};
  slot[2] = static_cast<u8>(buttons >> 8);
  slot[3] = static_cast<u8>(buttons);
  slot[6] = slot[2];
  slot[7] = slot[3];
  slot[0x30] = ClampStick(static_cast<u8>(high >> 8), origin_byte(2));
  slot[0x31] = ClampStick(static_cast<u8>(high), origin_byte(3));
  slot[0x32] = ClampStick(static_cast<u8>(low >> 24), origin_byte(4));
  slot[0x33] = ClampStick(static_cast<u8>(low >> 16), origin_byte(5));
  slot[0x34] = ClampTrigger(static_cast<u8>(low >> 8), origin_byte(6));
  slot[0x35] = ClampTrigger(static_cast<u8>(low), origin_byte(7));
  return slot;
}

u32 PadSlotAddress(u32 pad_system, int port)
{
  return pad_system + PAD_SLOTS + PAD_SLOT_SIZE * static_cast<u32>(port);
}

bool ResultsScreen(const Core::CPUThreadGuard& guard)
{
  static Orca::JitWarm::Scene s_scene{};
  static bool s_results = false;
  const std::optional<Orca::JitWarm::Scene> scene = Orca::JitWarm::CurrentScene(guard);
  if (!scene)
    return false;
  if (*scene != s_scene)
  {
    s_scene = *scene;
    s_results = Orca::JitWarm::SceneName(guard, scene->name) == "scVsResult";
  }
  return s_results;
}

void NoteTranslationOff(const Core::CPUThreadGuard& guard)
{
  static u64 s_translation_off = 0;
  auto& system = guard.GetSystem();
  const PowerPC::PowerPCState& ppc = system.GetPPCState();
  if (ppc.msr.DR)
    return;
  ++s_translation_off;
  if (s_translation_off > 10 && s_translation_off % 100 != 0)
    return;
  const RingPort* const port = RingPort::Active();
  const bool rerun = port ? port->Resimulating() : IsResimulating();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Frame boundary with address translation off at tick {} (pc {:08x}{}); {} so far",
                 system.GetCoreTiming().GetTicks(), ppc.pc, rerun ? ", re-run" : "",
                 s_translation_off);
}

void ProcessBoundary(const Core::CPUThreadGuard& guard, bool at_vi)
{
  const Diag::CrumbScope crumb("in the frame boundary code",
                               "running the game (after a frame boundary)");
  HostFloatScope host_float(guard.GetSystem().GetPPCState());
  const GapBoundaryScope gap_boundary;
  NoteTranslationOff(guard);
  TallyLogicSteps();
  s_logic_field_counted = false;
  s_logic_field_in_match = false;
  s_logic_steps_this_field = 0;
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      profile && !Orca::FrameHookLive(guard, *profile))
  {
    InputGate::Clear();
    s_frame_start_ticks = 0;
    s_frame_held_carry = 0;
    return;
  }
  // Read gaps: is the fight in play? Before this boundary's controller read. s_frame_in_match is
  // still the frame just ended's. Outside a session's fight the accounting goes off here, at every
  // live boundary: no controller read may come to do it (the session ended inside the fight scene,
  // menus, offline, replay playback).
  if (!IsResimulating())
  {
    if (s_frame_in_match)
    {
      GapNoteFightState(guard);
    }
    else
    {
      GapTurnOff();
      s_controller_edge_live = false;
      s_source_watch.live = false;
    }
  }
  Orca::Status::GameStarted();
  const RingPort* const port = RingPort::Active();
  if (!(port ? port->Resimulating() : IsResimulating()) && Orca::JitClearDue())
  {
    if (Diag::g_jit_code_log)
      Diag::JitCodeNote("the profile's JitClearFrame");
    guard.GetSystem().GetJitInterface().ClearSafe();
    NOTICE_LOG_FMT(ROLLBACK, "JIT cleared once: the loader's codes have landed");
  }
  TimeEndedFrame(guard.GetSystem());
  Orca::Events::NotifyBoundary(s_frame_shown, s_frame_held_ms, s_frame_held_frames);
  // The Start-hook boundary resumes at the hook's own instruction after a load. The gameplay
  // loop-top hook is a Replace hook that sets npc itself; rewriting it here would send the exit
  // back into the hook forever.
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      !at_vi && profile && profile->frame_hook && !LoopTop::Installed())
  {
    auto& ppc_state = guard.GetSystem().GetPPCState();
    ppc_state.pc = *profile->frame_hook;
    ppc_state.npc = *profile->frame_hook;
  }

  if (Orca::Online::Enabled())
  {
    const auto local_pad = [](int local_seat) { return ReadLocalPad(local_seat); };
    const auto local_pad_waiting = [](int local_seat) {
      if (!Orca::UX::OverlayKey::Pad().IsDown())
        return;
      if (Harness::InputOverride(local_seat))
        return;
      if (const auto from_app = Orca::Events::LocalPad(false))
      {
        Orca::UX::LocalPadWaiting(from_app->button);
        return;
      }
      if (const auto adapter = Orca::UX::OwnAdapterPad())
      {
        Orca::UX::LocalPadWaiting(adapter->button);
        return;
      }
      g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
      g_controller_interface.UpdateInput();
      Orca::UX::LocalPadWaiting(Pad::GetStatus(0).button);
    };
    const auto on_frame = [&guard](int frame, bool resimulating,
                                   const std::vector<Orca::Events::PortInfo>& ports, bool alone) {
      Orca::Events::NotifyFrame(guard, frame, resimulating, ports, alone);
    };
    // Step 5 measurement logging (log only): the session step's own time, less the pacing sleep
    // and the wait for the other player inside it. Two clock reads, in an S5 fight only.
    const bool s5_step = Step5::FightOpen();
    const auto s5_step_from =
        s5_step ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const double s5_slept_before =
        s5_step ? guard.GetSystem().GetCoreTiming().ThrottleSleptMs() : 0.0;
    const std::chrono::nanoseconds s5_waited_before = s_boundary_waited;
    const auto rewound_to =
        OnlineMatch::OnBoundary(guard.GetSystem(), local_pad, on_frame, local_pad_waiting);
    if (s5_step)
    {
      const s64 step_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - s5_step_from)
                              .count();
      const s64 slept_ns = static_cast<s64>(
          (guard.GetSystem().GetCoreTiming().ThrottleSleptMs() - s5_slept_before) * 1e6);
      const s64 waited_ns = (s_boundary_waited - s5_waited_before).count();
      Step5::SessionStep(step_ns - std::max<s64>(slept_ns, 0) - std::max<s64>(waited_ns, 0));
    }
    if (rewound_to)
      Harness::RewindTo(*rewound_to);
  }
  else if (Orca::UX::ReplayPlayback::Pending())
  {
    // One-copy rollback benchmark (TEST ONLY, ORCA_TEST_BENCH_ROLLBACK; BenchRollback.h): where
    // the session step runs live. With the switch off: one test of a static, nothing else.
    Bench::Step(guard);
    Orca::UX::ApplyGamePatches(guard);
    Orca::UX::ReplayPlayback::Frame(guard, Orca::UX::ReplayPlayback::Clock());
    Orca::UX::RankedSet::HudFrame(guard, false);
    Orca::UX::ApplyToggledGamePatches(guard);
    Orca::UX::ReplayPlayback::Hold(guard);
  }

  {
    const Orca::UX::GuardMemory hitbox_memory(guard);
    const bool rerun = port ? port->Resimulating() : IsResimulating();
    const bool watched_training =
        Orca::Online::Watching() && Orca::Brawl::HitboxView::InTraining(hitbox_memory);
    Orca::Brawl::HitboxView::Capture(hitbox_memory, !rerun || watched_training);
  }

  Harness::OnFrameBoundary(guard);

  InputGate::OnBoundary(guard);

  if (Orca::SessionActive())
    guard.GetSystem().GetSerialInterface().RelatchInputs();

  if (Orca::SessionActive() && Orca::Perf::Measuring() && !IsResimulating())
    Orca::Perf::NotePaceScene(guard);

  if (Orca::SessionActive() && Orca::JitWarm::ScenesReadable() && !IsResimulating() &&
      !(RingPort::Active() && RingPort::Active()->CatchingUp()))
  {
    Orca::JitWarm::OnBoundary(guard);
    if (Orca::Perf::Measuring())
      Orca::Perf::NoteScene(Orca::JitWarm::SceneIsMatch(guard));
  }

  if (at_vi)
    AlignPadSample(guard);

  if (Orca::SessionActive())
    Orca::UX::Rumble::Boundary(guard);

  const bool rerunning = IsResimulating();
  static const u64 skip_draw_to = [] {
    const char* env = std::getenv("ORCA_TEST_SKIP_DRAW_TO");
    return env && *env ? static_cast<u64>(std::strtoull(env, nullptr, 10)) : u64{0};
  }();
  const bool test_skip = Orca::TestSkipRender() || s_live_boundaries < skip_draw_to;
  static const bool results_redraw_off = Orca::GetEnv("ORCA_TEST_NO_RESULTS_REDRAW") == "1";
  const bool results_drawn = rerunning && !test_skip && !results_redraw_off &&
                             Orca::SessionActive() && ResultsScreen(guard);
  if (results_drawn)
  {
    static u64 s_results_drawn = 0;
    if (++s_results_drawn == 1 || s_results_drawn % 600 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Results screen: re-run frames are drawn ({} so far)",
                     s_results_drawn);
    }
  }
  const bool skip_drawing = (rerunning && !results_drawn) || test_skip;
  s_drawing_skipped = skip_drawing;
  const bool final_rerun = rerunning && s_final_resim_frame.load(std::memory_order_relaxed);
  // Re-run passes nobody sees hide the scene's layers: only the last re-run's picture is shown, so
  // earlier re-runs skip the layers, the shadow pass and the EFB copies. On by default in region
  // mode in a match, where the full-RAM checksum is off (the hidden frames leave render-side RAM
  // different; the gameplay checksum does not read it). Effects (bit 0x20) are still drawn:
  // nw4r::ef frees dead effects as it draws them.
  const bool hide_scene =
      rerunning && !final_rerun && !test_skip && !results_drawn &&
      !(port && port->CatchingUp()) &&
      (Orca::TestResimHide() ||
       (Orca::ResimHideOn() && port && port->RegionMode() &&
        Orca::JitWarm::SceneIsMatch(guard).value_or(false)));
  s_scene_hidden.store(hide_scene, std::memory_order_relaxed);
  if (hide_scene)
    Diag::NoteHiddenFrame();
  ++(rerunning && !final_rerun ? s_rerun_boundaries : s_live_boundaries);
  VideoCommon_RequestSkipRender(skip_drawing);
  if (final_rerun && !test_skip && !results_drawn)
    VideoCommon_ResumeAtNextFrame();
  VideoCommon_SetPresentSuppressed(rerunning || test_skip);
  s_frame_shown = !IsResimulating();
  if (Orca::Online::Enabled() && !IsResimulating())
    s_boundary_in_fight = Orca::JitWarm::SceneIsMatch(guard).value_or(false);
  if (Orca::SessionActive())
    Orca::Activity::OnBoundary(!IsResimulating());
  s_logic_field_in_match =
      Orca::SessionActive() && Orca::JitWarm::SceneIsMatch(guard).value_or(false);
  s_logic_field_counted = s_logic_field_in_match && !IsResimulating();
  s_frame_start_ticks = guard.GetSystem().GetCoreTiming().GetTicks();
  s_frame_start_idle = guard.GetSystem().GetCoreTiming().GetIdleTicks();
  s_frame_in_match = s_logic_field_in_match;
  s_frame_start_wall = std::chrono::steady_clock::now();
}
}

namespace LoopTop
{
namespace
{
bool s_installed = false;
}

bool Installed()
{
  return s_installed;
}

void SetInstalled(bool installed)
{
  s_installed = installed;
}

// One logic step per pass while an online session runs (both peers have it from the same frame).
// Offline and before the session starts, Brawl paces itself as usual.
bool DrivesLoop()
{
  return s_installed && Orca::Online::Enabled() && RingPort::Active() != nullptr;
}
}  // namespace LoopTop

// The gameplay-mode frame boundary (G1.2): the session step at the top of the main loop, then the
// pads for the pass about to run (after the step: a load rewrites the slot memory), then the
// replaced li r25,1 and on into the pass. Saves and loads all happen at this one instruction.
// Proof run for the C-stick history (PORT_GUIDE "Step 5 item 7"): at every loop top of an online
// fight, after the save or load and after AnchorPads, the game's input state outside the fighters
// is recorded per game frame and a frame that is run again is compared with its earlier run.
//  - right after a rollback's load of frame N, the state must equal what frame N's loop top had;
//  - a re-run frame that started from the same state with the same anchored input must leave the
//    same state at the next loop top;
//  - the pad system's gate bytes (+0x34 bit 0x80, counter +0x36) and the anchored ports are counted
//    for first runs and re-runs apart;
//  - every 300 frames the history hash of a frame 120 back is logged, to compare between two PCs.
// Log only; nothing is written to the game. Off with ORCA_PAD_HISTORY_PROOF=0.
static void PadHistoryProof(const Core::CPUThreadGuard& guard)
{
  static const bool s_on = Orca::GetEnv("ORCA_PAD_HISTORY_PROOF") != "0";
  if (!s_on || !Orca::Online::Enabled() || !s_logic_field_in_match)
    return;
  constexpr u32 PAD_CONFIG_POINTER = 0x805A00C8, IP_SWITCH_POINTER = 0x805A00D0;
  constexpr u32 HISTORY_OFFSET = 0xCA, HISTORY_SIZE = 0xC0, SUBSTICK_OFFSET = 0x15A - 0xCA;
  constexpr u32 GAME_FRAME_ADDRESS = 0x901812A4;
  constexpr size_t RING = 512;
  struct Entry
  {
    u32 frame = 0xFFFFFFFF;
    std::array<u8, HISTORY_SIZE> history{};
    std::array<u8, 16> pads{};
    std::array<u8, 4 * 10> input{};  // per port: slot +4..+7, +0x30..+0x35
    u8 anchored = 0;
  };
  struct Side
  {
    u64 tops = 0, bit80_clear = 0, counter_nonzero = 0, counter_most = 0, port_missing = 0;
  };
  static std::vector<Entry> s_ring(RING);
  static u32 s_last_frame = 0xFFFFFFFF, s_config_seen = 0;
  static bool s_have_last = false, s_chain_equal = false;
  static u8 s_most_anchored = 0;
  static u64 s_loads = 0, s_load_differed = 0, s_load_unknown = 0, s_rerun_compared = 0,
             s_rerun_differed = 0, s_rerun_input_changed = 0, s_logged = 0, s_tops = 0;
  static std::array<Side, 2> s_sides{};
  static Entry s_prev_earlier;

  const u32 config = PowerPC::MMU::HostRead<u32>(guard, PAD_CONFIG_POINTER);
  const u32 ip_switch = PowerPC::MMU::HostRead<u32>(guard, IP_SWITCH_POINTER);
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, config) ||
      !PowerPC::MMU::HostIsRAMAddress(guard, ip_switch) ||
      !PowerPC::MMU::HostIsRAMAddress(guard, pad_system))
  {
    return;
  }
  const u32 frame = PowerPC::MMU::HostRead<u32>(guard, GAME_FRAME_ADDRESS);
  const bool resim = IsResimulating();
  const auto summary = [&](const char* when) {
    NOTICE_LOG_FMT(
        ROLLBACK,
        "Pad history proof ({}): {} loop tops; rollback loads checked {}, state differed from "
        "the frame's earlier loop top {}, no earlier record {}; re-run frames compared (same "
        "start state, same input) {}, differed {}, not compared because the input changed {}; "
        "first runs: {} tops, read-flag 0x80 clear at {}, counter +0x36 not zero at {} (most "
        "{}), a port not anchored at {}; re-runs: {} tops, flag clear at {}, counter not zero "
        "at {} (most {}), a port not anchored at {}; most ports anchored mask {:x}",
        when, s_tops, s_loads, s_load_differed, s_load_unknown, s_rerun_compared,
        s_rerun_differed, s_rerun_input_changed, s_sides[0].tops, s_sides[0].bit80_clear,
        s_sides[0].counter_nonzero, s_sides[0].counter_most, s_sides[0].port_missing,
        s_sides[1].tops, s_sides[1].bit80_clear, s_sides[1].counter_nonzero,
        s_sides[1].counter_most, s_sides[1].port_missing, s_most_anchored);
  };
  // A new fight: the frame counter starts again.
  if (s_have_last && (config != s_config_seen || frame + 600 < s_last_frame))
  {
    summary("fight over");
    for (Entry& e : s_ring)
      e.frame = 0xFFFFFFFF;
    s_have_last = false;
    s_most_anchored = 0;
    s_loads = s_load_differed = s_load_unknown = s_rerun_compared = s_rerun_differed = 0;
    s_rerun_input_changed = s_logged = s_tops = 0;
    s_sides = {};
  }
  if (!s_have_last)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Pad history proof on: ipPadConfig at {:08x} ({}), ipSwitch at {:08x} ({}), "
                   "pad system at {:08x}; game frame {}",
                   config, config == 0x805B7480 ? "the expected address" : "NOT 805b7480",
                   ip_switch, ip_switch == 0x805BC060 ? "the expected address" : "NOT 805bc060",
                   pad_system, frame);
    s_config_seen = config;
  }

  Entry now;
  now.frame = frame;
  for (u32 i = 0; i < HISTORY_SIZE; ++i)
    now.history[i] = PowerPC::MMU::HostRead<u8>(guard, config + HISTORY_OFFSET + i);
  for (u32 i = 0; i < 16; ++i)
    now.pads[i] = PowerPC::MMU::HostRead<u8>(guard, ip_switch + 8 + i);
  for (int port = 0; port < GAMECUBE_PORTS; ++port)
  {
    const u32 slot = PadSlotAddress(pad_system, port);
    const size_t base = static_cast<size_t>(port) * 10;
    for (u32 i = 0; i < 4; ++i)
      now.input[base + i] = PowerPC::MMU::HostRead<u8>(guard, slot + 4 + i);
    for (u32 i = 0; i < 6; ++i)
      now.input[base + 4 + i] = PowerPC::MMU::HostRead<u8>(guard, slot + 0x30 + i);
    if (PowerPC::MMU::HostRead<u8>(guard, slot + PAD_SLOT_ERROR) == 0 &&
        DecodeGameCubePad(guard, port))
    {
      now.anchored = static_cast<u8>(now.anchored | (1 << port));
    }
  }
  s_most_anchored = static_cast<u8>(s_most_anchored | now.anchored);
  const u8 flags = PowerPC::MMU::HostRead<u8>(guard, pad_system + PAD_FLAGS);
  const u8 counter = PowerPC::MMU::HostRead<u8>(guard, pad_system + 0x36);
  ++s_tops;
  Side& side = s_sides[resim ? 1 : 0];
  ++side.tops;
  side.bit80_clear += (flags & 0x80) ? 0 : 1;
  side.counter_nonzero += counter != 0 ? 1 : 0;
  side.counter_most = std::max<u64>(side.counter_most, counter);
  side.port_missing += now.anchored != s_most_anchored ? 1 : 0;

  const auto describe = [&](const Entry& was) {
    std::string text;
    int shown = 0;
    for (u32 i = 0; i < HISTORY_SIZE && shown < 8; ++i)
    {
      if (was.history[i] != now.history[i])
      {
        text += fmt::format(" config+{:03x} {:02x}/{:02x}", HISTORY_OFFSET + i, was.history[i],
                            now.history[i]);
        ++shown;
      }
    }
    for (u32 i = 0; i < 16 && shown < 12; ++i)
    {
      if (was.pads[i] != now.pads[i])
      {
        text += fmt::format(" m_pads+{:x} {:02x}/{:02x}", i, was.pads[i], now.pads[i]);
        ++shown;
      }
    }
    return text;
  };
  Entry& slot_entry = s_ring[frame % RING];
  const bool seen_before = slot_entry.frame == frame;
  const bool same_state =
      seen_before && slot_entry.history == now.history && slot_entry.pads == now.pads;
  static u64 s_frame_stood = 0;
  if (s_have_last && frame == s_last_frame && !resim)
  {
    // The game's frame counter did not advance over a live pass (the slow motion at a fight's end:
    // run 042728 logged these as loads). Not a load; the input state may move on. Not compared.
    if (++s_frame_stood == 1 || s_frame_stood % 600 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Pad history proof: the game's frame counter stood at {} over a live pass "
                     "({} such passes so far); those passes are not compared",
                     frame, s_frame_stood);
    }
    s_chain_equal = false;
  }
  else if (s_have_last && frame <= s_last_frame)
  {
    // The frame counter went back: a rollback loaded this frame.
    ++s_loads;
    if (!seen_before)
    {
      ++s_load_unknown;
      s_chain_equal = false;
    }
    else
    {
      s_chain_equal = same_state;
      if (!same_state)
      {
        ++s_load_differed;
        if (s_logged++ < 30)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Pad history proof: AFTER A LOAD of game frame {} (from {}) the input "
                         "state is not what that frame's loop top had (earlier/now):{}",
                         frame, s_last_frame, describe(slot_entry));
        }
      }
    }
  }
  else if (s_have_last && frame == s_last_frame + 1 && seen_before)
  {
    // A frame run again: its result is here. Comparable when the frame before started from the
    // same state (s_chain_equal) with the same anchored input.
    const Entry& before = s_ring[(frame - 1) % RING];
    const bool input_same = s_chain_equal && before.frame == frame - 1 &&
                            s_prev_earlier.frame == frame - 1 &&
                            s_prev_earlier.input == before.input &&
                            s_prev_earlier.anchored == before.anchored;
    if (!s_chain_equal)
    {
      ++s_rerun_input_changed;
    }
    else if (!input_same)
    {
      ++s_rerun_input_changed;
      s_chain_equal = false;
    }
    else
    {
      ++s_rerun_compared;
      if (!same_state)
      {
        ++s_rerun_differed;
        s_chain_equal = false;
        if (s_logged++ < 30)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Pad history proof: RE-RUN of game frame {} with the same start state "
                         "and input left a different input state at frame {} (earlier/now):{}",
                         frame - 1, frame, describe(slot_entry));
        }
      }
    }
    // Whatever was compared, later frames are comparable again once the states agree.
    s_chain_equal = same_state;
  }
  else
  {
    s_chain_equal = false;
  }
  // The earlier run of this frame is kept for the next loop top's input comparison; the ring
  // takes this run.
  if (seen_before)
    s_prev_earlier = slot_entry;
  else
    s_prev_earlier.frame = 0xFFFFFFFF;
  slot_entry = now;
  s_last_frame = frame;
  s_have_last = true;
  if (frame >= 120 && frame % 300 == 0 && !resim)
  {
    const Entry& old = s_ring[(frame - 120) % RING];
    if (old.frame == frame - 120)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Pad history proof: game frame {} input state hash {:016x} (C-stick history "
                     "of pads 1-4: {:02x} {:02x} {:02x} {:02x}); compare with the other PC's line "
                     "for the same frame",
                     old.frame,
                     XXH3_64bits(old.history.data(), old.history.size()) ^
                         XXH3_64bits(old.pads.data(), old.pads.size()),
                     old.history[SUBSTICK_OFFSET], old.history[SUBSTICK_OFFSET + 6],
                     old.history[SUBSTICK_OFFSET + 12], old.history[SUBSTICK_OFFSET + 18]);
    }
  }
  if (s_tops % 1800 == 0)
    summary("so far");
}

// Step 5 measurement logging (Step5Log.h; log only): copies of this file's counters. Nothing is
// reset or changed, and nothing here is read by a wait, the pacing or the session.
Step5::Counters ReadStep5Counters(Core::System& system)
{
  Step5::Counters c;
  const auto& timing = system.GetCoreTiming();
  c.sleep_ns = static_cast<s64>(timing.ThrottleSleptMs() * 1e6);
  c.peerwait_ns = static_cast<s64>(s_boundary_waited.count());
  const Diag::CostTotalsNs totals = Diag::CostTotals();
  c.save_ns = static_cast<s64>(totals.save);
  c.load_ns = static_cast<s64>(totals.load);
  c.cow_ns = static_cast<s64>(totals.cow);
  c.jit_ns = static_cast<s64>(totals.jit);
  c.sound_ns = static_cast<s64>(totals.sound);
  c.gpuwait_ns = static_cast<s64>(totals.gpuwait);
  c.gpu_ns = static_cast<s64>(totals.gpu);
  c.ticks = timing.GetTicks();
  c.idle_ticks = timing.GetIdleTicks();
  c.loads = totals.loads;
  c.set_records = static_cast<u32>(std::max(s_set_records, 0));
  return c;
}

Step5::PadEdges Step5PadEdges()
{
  Step5::PadEdges edges;
  edges.game_presses = s_pad_edges.game_presses;
  edges.own_play_presses = s_pad_edges.gap_sides[0].logic_presses;
  edges.reads_by_path = s_pad_edges.reads_by_path;
  edges.port = s_pad_edges.port;
  return edges;
}

int Step5SetHashEvery()
{
  return SetHashEvery();
}

void OnGameplayLoopTop(const Core::CPUThreadGuard& guard)
{
  // Step 5 measurement logging (log only; returns at once outside an S5 fight): one clock read
  // and a copy of the counters.
  Step5::LoopTop();
  static bool s_first = true;
  if (s_first)
  {
    s_first = false;
    NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: frame boundary at the main loop's top ({:08x})",
                   LoopTop::LOOP_TOP);
  }
  const GapBoundaryScope gap_boundary;
  if (LoopTop::DrivesLoop())
  {
    // G2: region snapshots from the first live frame of the first match after boot to its first
    // live frame outside a match. Slots of both kinds load the way they were saved, so the switch
    // needs no agreement between the peers; the checksum rule follows the frame's scene, not the
    // switch (SnapshotRing::RamChecksum).
    RingPort* const port = RingPort::Active();
    const bool in_match = Orca::JitWarm::SceneIsMatch(guard).value_or(false);
    const bool live = !port->Resimulating() && !port->CatchingUp();
    // Every match of the boot, not only the first (two-PC run 2, 2026-12-20: fights 2 and 3 ran
    // on whole-machine snapshots with no IO wait, and a transformation's disc load finished a
    // frame apart on the two PCs). ORCA_REGION_EVERY_MATCH=0 is the old rule; every peer needs
    // the same value.
    static const bool s_every_match = Orca::GetEnv("ORCA_REGION_EVERY_MATCH") != "0";
    // The fight's first pass (two-PC session 2, game 4, 2026-12-20: the host crashed two frames
    // into a fight). The countdown guard below reads the game frame counter, and on scMelee's first
    // loop top that still holds the menus' count (2371 there), so the guard came on one pass late:
    // the first fight frame ran on predicted input, the prediction was wrong (209 ms ping), and the
    // rollback to it re-ran the stage module's load request. Held from here until the counter
    // shows the new match (below COUNTDOWN_LOADS_DONE).
    static bool s_entry_hold = false;
    static int s_entry_passes = 0;
    // The session frame region mode began after: a rollback's re-run that enters the fight again
    // does it at this same loop top (Region::ReadHoldRestore).
    static int s_region_began_after = -1;
    static bool s_guard_rerun_logged = false;
    static u32 s_sync_fight = 0;
    static bool s_sync_sim_logged = true;
    // Log only (2026-12-25): music calls host music left to the game's own code since boot
    // (HostMusic::GameOwnCalls), as last said here and as counted when the fight began.
    static u64 s_music_own_said = 0;
    static u64 s_music_own_at_start = 0;
    // The probe (step 3, before the barrier exists): each PC sends what it holds at the first
    // simulated frame over the room's match-sync message and says what taking the other's would
    // change. Nothing is applied. Fights are numbered per boot here, which both copies of a test
    // share; the barrier will number them per room.
    static std::map<u32, MatchSync::Snapshot> s_probe_mine;
    static std::map<u32, std::pair<int, MatchSync::Snapshot>> s_probe_theirs;
    static std::map<u32, std::chrono::steady_clock::time_point> s_probe_sent;
    // Local menus (Orca::LocalMenus() through OnlineMatch::LocalMenus(), the process's one menu
    // mode; OnlineMatch::LocalFightGate at the end of this block): the
    // barrier reads the room's match-sync messages, so the probe is off; no session exists
    // through the fight's loading and countdown, so the entry hold and the countdown guard window
    // have nothing to hold.
    static const bool s_local_menus = OnlineMatch::LocalMenus();
    static const bool s_probe_on =
        Orca::GetEnv("ORCA_TEST_NO_SYNC_PROBE") != "1" && !s_local_menus;
    if (live && in_match && !port->RegionMode() && (s_every_match || !RegionMatchPlayed()))
    {
      Region::ResetIoWait("a fight's start");
      Region::EndIoProbe("a fight's start");
      port->BeginRegionMode();
      s_region_began_after = port->PadsFrame();
      // Read hold (on unless ORCA_READ_HOLD=0): the schedule is cleared before the fight's first
      // region snapshot is saved (at the boundary below).
      if (Orca::ReadHoldOn() && port->RegionMode())
        Region::ReadHoldBegin(guard, port->RegionMask());
      // Empty unless the hold was refused, or its frame count ignored.
      if (const std::string note = Orca::ReadHoldSwitchNote(); !note.empty())
        NOTICE_LOG_FMT(ROLLBACK, "Read hold: FAIL-SAFE: {}", note);
      Diag::LogFightStart(guard.GetSystem());
      OnlineMatch::FightBegan();
      // Log only, nothing is changed by it (2026-12-25). Host music leaves a music call to the
      // game while the music handle still holds a sound; the game then streams the match song
      // itself. That is the set-up in which sound rollback crashed in the benchmark
      // (sound-crash-test.md, "Risk by reading"). A live fight has not shown it so far. Said
      // once for each new count: this block runs again while region mode has not begun.
      s_music_own_at_start = Orca::HostMusic::GameOwnCalls();
      if (s_music_own_at_start > 0 && s_music_own_at_start != s_music_own_said)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music: WARNING: a live fight begins with GameOwnCalls() == {} ({} "
                       "more than at the last warning): music calls were left to the game, which "
                       "may stream the match song itself. Sound rollback (now {}) crashed with a "
                       "game stream in the benchmark. Log only; nothing is changed",
                       s_music_own_at_start, s_music_own_at_start - s_music_own_said,
                       Orca::SoundRollbackOn() ? "on" : "off");
        s_music_own_said = s_music_own_at_start;
      }
      // Step 5 measurement logging (log only): the fight's S5 header; the accounts start here.
      // Only when region mode began: this block runs again at every live loop top while it has
      // not, and Step5::FightEnd is reached only from region mode.
      if (port->RegionMode())
        Step5::FightBegin(guard, port->PadsFrame());
      s_entry_hold = port->RegionMode() && !s_local_menus;
      s_entry_passes = 0;
      s_guard_rerun_logged = false;
      // Step 3 (local menus): what a match-start sync would have to make equal, logged on both
      // PCs at two places: here and at the first simulated frame.
      ++s_sync_fight;
      s_sync_sim_logged = false;
      MatchSync::LogSceneEntry(guard.GetSystem().GetMemory(), s_sync_fight);
    }
    if (live && in_match && port->RegionMode() && !s_sync_sim_logged &&
        MatchSync::IsSimStart(guard.GetSystem().GetMemory()))
    {
      s_sync_sim_logged = true;
      MatchSync::LogSimStart(guard.GetSystem().GetMemory(), s_sync_fight);
      // Log only (2026-12-25): the same count once the fight's own music calls are over (they
      // come while the fight loads, after the line at its start).
      if (const u64 own = Orca::HostMusic::GameOwnCalls(); own > s_music_own_at_start)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music: WARNING: fight {}: {} music calls were left to the game "
                       "while this live fight loaded (GameOwnCalls() == {}): the game may stream "
                       "the match song itself. Sound rollback (now {}) crashed with a game stream "
                       "in the benchmark. Log only; nothing is changed",
                       s_sync_fight, own - s_music_own_at_start, own,
                       Orca::SoundRollbackOn() ? "on" : "off");
        s_music_own_said = own;
      }
      if (s_probe_on)
      {
        MatchSync::Snapshot snapshot = MatchSync::TakeSnapshot(guard.GetSystem().GetMemory());
        std::string body = MatchSync::Pack(snapshot);
        const bool queued = Orca::Online::SendSync(
            {-1, static_cast<int>(s_sync_fight), "probe", body});
        NOTICE_LOG_FMT(ROLLBACK,
                       "Match sync probe: fight {}: own state {} ({} bytes: {} setup parts, {} "
                       "tasks)",
                       s_sync_fight, queued ? "queued for the other player" : "NOT SENT",
                       body.size(), snapshot.parts.size(), MatchSync::TaskCount(snapshot.order));
        s_probe_mine[s_sync_fight] = std::move(snapshot);
        s_probe_sent[s_sync_fight] = std::chrono::steady_clock::now();
      }
    }
    if (s_probe_on && live)
    {
      for (Orca::Net::SyncMessage& message : Orca::Online::TakeSyncMessages())
      {
        if (message.type != "probe")
        {
          NOTICE_LOG_FMT(ROLLBACK, "Match sync probe: unexpected message '{}' from seat {}",
                         message.type, message.seat);
          continue;
        }
        std::optional<MatchSync::Snapshot> theirs = MatchSync::UnpackSnapshot(message.body);
        if (!theirs)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Match sync probe: fight {}: WARNING: seat {}'s state could not be read "
                         "({} bytes)",
                         message.match, message.seat, message.body.size());
          continue;
        }
        s_probe_theirs[static_cast<u32>(message.match)] = {message.seat, std::move(*theirs)};
      }
      for (auto it = s_probe_mine.begin(); it != s_probe_mine.end();)
      {
        const auto theirs = s_probe_theirs.find(it->first);
        const double waited_ms = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - s_probe_sent[it->first])
                                     .count();
        if (theirs != s_probe_theirs.end())
        {
          bool same = false;
          const std::string text = MatchSync::Compare(it->second, theirs->second.second, &same);
          NOTICE_LOG_FMT(ROLLBACK,
                         "Match sync probe: fight {}: against seat {} ({:.0f} ms after sending "
                         "ours): {}: {}",
                         it->first, theirs->second.first, waited_ms,
                         same ? "ALL SAME" : "DIFFERENT", text);
          s_probe_theirs.erase(theirs);
        }
        else if (waited_ms > 10000.0)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Match sync probe: fight {}: WARNING: nothing from the other player in "
                         "10 s",
                         it->first);
        }
        else
        {
          ++it;
          continue;
        }
        s_probe_sent.erase(it->first);
        it = s_probe_mine.erase(it);
      }
    }
    // The guard windows exist so that no rollback lands in them: say so if one does.
    // Each rollback that re-runs while a window is open (2026-12-21: the warning below fires at
    // every match end; does the rollback only re-run frames from before the window, or does it
    // rewind across the moment the match was decided?). The game frame and the end signals are
    // read at its first re-run pass (the state it rewound to) and at its last.
    {
      struct GuardRerun
      {
        bool open = false;
        u32 passes = 0;
        Region::MatchEndSignals first{}, last{};
        u32 window_from = 0, window_to = 0;
        bool countdown = false;
      };
      static GuardRerun s_rerun;
      static u32 s_rerun_count = 0;
      if (!port->RegionMode())
      {
        s_rerun = GuardRerun{};
        s_rerun_count = 0;
      }
      else if (port->Resimulating() && s_guard_window.on)
      {
        const Region::MatchEndSignals now = Region::ReadMatchEnd(guard.GetSystem().GetMemory());
        if (!s_rerun.open)
        {
          s_rerun = GuardRerun{};
          s_rerun.open = true;
          s_rerun.first = now;
          s_rerun.window_from = s_guard_window.from_frame;
          s_rerun.window_to = s_guard_window.to_frame;
          s_rerun.countdown = s_guard_window.countdown;
        }
        ++s_rerun.passes;
        s_rerun.last = now;
      }
      else if (s_rerun.open && live)
      {
        const auto signals = [](const Region::MatchEndSignals& s) {
          return fmt::format("game frame {}{}{}{}{}", s.game_frame,
                             s.countdown ? ", countdown loads" : "", s.game_set ? ", game set" : "",
                             s.quit ? ", quit" : "", s.next_scene ? ", next scene queued" : "");
        };
        const GuardRerun& r = s_rerun;
        const bool before = r.first.game_frame < r.window_from;
        NOTICE_LOG_FMT(
            ROLLBACK,
            "Gameplay-only rollback: guard window re-run {} ({} window, opened at game frame {}, at "
            "{} when the rollback came): {} re-run passes; first pass at {}; last pass at {}; it "
            "rewound {} game frames before the window's first frame{}; {}",
            ++s_rerun_count, r.countdown ? "countdown loads" : "match end", r.window_from,
            r.window_to, r.passes, signals(r.first), signals(r.last),
            static_cast<s64>(r.window_from) - static_cast<s64>(r.first.game_frame),
            before ? "" : " (it started inside the window)",
            r.countdown ? "countdown window" :
            r.first.Ending() ? "the state it rewound to already showed the match's end: the end "
                               "was not re-run" :
                               "the state it rewound to did NOT show the match's end: the frame "
                               "that ended the match was run again");
        s_rerun.open = false;
      }
    }
    // Only a rollback that lands after the window's first frame (2026-12-21: all 30 logged cases
    // were on the first frame, the fight's last ordinary rollback correcting frames predicted
    // before the guard turned on; "guard window re-run" above still reports those).
    if (port->RegionMode() && port->Resimulating() && s_guard_window.on &&
        s_guard_window.to_frame > s_guard_window.from_frame &&
        !std::exchange(s_guard_rerun_logged, true))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: WARNING: a re-run pass inside a guard window ({}, game "
                     "frames {}-{}); the window is meant to keep rollbacks out",
                     s_guard_window.countdown ? "countdown loads" : "match end",
                     s_guard_window.from_frame, s_guard_window.to_frame);
    }
    else if (live && !in_match && port->RegionMode())
    {
      port->EndRegionMode();
      Region::ResetIoWait("a fight's end");
      Region::LogIoWaitTotals();
      // Step 5 measurement logging (log only): the fight's S5 lines.
      Step5::FightEnd("the fight's end");
      Region::EndIoProbe("a fight's end");
      if (Orca::ReadHoldOn())
        Region::ReadHoldEnd(guard, "a fight's end");
      // HOME-menu ban (Region::BanHomeMenu): a backstop; the match-end guard lifted it already.
      Region::BanHomeMenu(guard, false);
      OnlineMatch::FightEndBlocks(guard.GetSystem());
      // Local menus: the fight's session ends with the fight scene (after the blocks are written).
      if (s_local_menus)
        OnlineMatch::LocalFightOver();
    }
    // Heaps such as WeaponInstance appear after the switch (run 091524): follow the layout.
    port->RefreshRegion();
    // Sound rollback checks 1, 7, 8: audio frames per live frame; the comparison after a re-run.
    SoundDiag::OnLoopTop(guard.GetSystem().GetMemory(), live);
    // Match-end guard (runs
    // 091524, 094239: a rollback across Brawl's teardown crashed in hkWorld's destructor or hung
    // at the results screen). From the first live frame showing game set or a quit, play on
    // confirmed input only; off if a rollback undid it (a sudden death clears the game set flag
    // too), and when region mode ends.
    static bool s_ending_logged = false;
    // HOME-menu ban (Region::BanHomeMenu; rep1223 pc-x-final.md, Fix 2): what the fight's last
    // live pass asked for. On while the fight is in play; off wherever the match-end guard is on
    // or would be (the fight's first pass, the countdown's loads, game set, a quit), so the game's
    // own HOME file load at the fight's end still runs, under confirmed input. Passes that are not
    // live (re-run, catch-up) do not use this: they read the same signals themselves, at the loop
    // top's IO probe block below. Live fights only: replay playback does not drive this block.
    static bool s_home_ban = false;
    // Thread check (sound design diagnostic, Region::CheckThreadsAtLoopTop): checked on every
    // frame in region mode, the list logged once per match.
    static u64 s_thread_checks = 0, s_thread_violations = 0;
    static bool s_threads_listed = false;
    constexpr u64 MOST_THREAD_NOTES = 30;
    if (port->RegionMode())
    {
      const Region::ThreadCheck threads =
          Region::CheckThreadsAtLoopTop(guard.GetSystem().GetMemory(), !s_threads_listed);
      ++s_thread_checks;
      if (!s_threads_listed)
      {
        s_threads_listed = true;
        NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: threads at the loop top ({}): {}",
                       threads.threads, threads.text);
      }
      if (threads.ready_higher > 0 && s_thread_violations++ < MOST_THREAD_NOTES)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: {} thread(s) of higher priority than the main "
                     "thread's {} were ready at the loop top{}: {}",
                     threads.ready_higher, threads.current_priority,
                     live ? "" : " (re-run)",
                     Region::CheckThreadsAtLoopTop(guard.GetSystem().GetMemory(), true).text);
      }
    }
    else if (s_thread_checks > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: thread check: {} loop tops, {} with a ready thread "
                     "of higher priority than the main thread",
                     s_thread_checks, s_thread_violations);
      s_thread_checks = 0;
      s_thread_violations = 0;
      s_threads_listed = false;
    }
    // Sound checks (port guide, "Decomp research for the next logs"), every region-mode loop top:
    // 1. Is the DSP mid-mix? The guest's __AXOutDspReady, Dolphin's DSP-HLE mail queue and the
    //    pending INT_DSP bit. A sound-effect restore must not land mid-mix.
    // 3. Is the sound thread always blocked on its own message queue at the same instruction?
    struct SoundStats
    {
      u64 checks = 0;
      std::array<u64, 4> dsp_ready{};  // 0, 1, 2, other
      u64 mail_pending = 0, int_pending = 0, busy = 0, busy_notes = 0;
      bool thread_seen = false;
      u64 thread_found = 0, thread_moved = 0, thread_notes = 0;
      Region::SoundCheck first;
    };
    static SoundStats s_sound;
    constexpr u64 MOST_SOUND_NOTES = 10;
    if (port->RegionMode())
    {
      Core::System& system = guard.GetSystem();
      const Region::SoundCheck sound = Region::ReadSoundAtLoopTop(system.GetMemory());
      DSP::DSPManager& dsp = system.GetDSP();
      DSPEmulator* const emulator = dsp.GetDSPEmulator();
      const bool mail = emulator && !emulator->IsLLE() &&
                        static_cast<DSP::HLE::DSPHLE*>(emulator)->AccessMailHandler().HasPending();
      const bool int_pending = (dsp.ControlHex() & DSP::INT_DSP) != 0;
      ++s_sound.checks;
      ++s_sound.dsp_ready[std::min<u32>(sound.dsp_ready, 3)];
      s_sound.mail_pending += mail;
      s_sound.int_pending += int_pending;
      if (sound.dsp_ready != 1 || mail || int_pending)
      {
        ++s_sound.busy;
        if (s_sound.busy_notes++ < MOST_SOUND_NOTES)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                       "Gameplay-only rollback: DSP busy at the loop top{}: __AXOutDspReady {}, "
                       "__AXDSPDoneFlag {}, DSP-HLE mail pending {}, INT_DSP pending {} "
                       "(DSP_CONTROL {:04x})",
                       live ? "" : " (re-run)", sound.dsp_ready, sound.dsp_done, mail,
                       int_pending, dsp.ControlHex());
        }
      }
      if (sound.instance != 0)
      {
        ++s_sound.thread_found;
        if (!s_sound.thread_seen)
        {
          s_sound.thread_seen = true;
          s_sound.first = sound;
          NOTICE_LOG_FMT(ROLLBACK,
                         "Gameplay-only rollback: sound thread {:08x} (prio {}, state {}) at the "
                         "loop top: waiting on {:08x} (its message queue's: {:08x}{}), pc {:08x}",
                         sound.instance, sound.priority, sound.state, sound.queue,
                         sound.expected_queue,
                         sound.queue == sound.expected_queue ? ", as expected" : ", DIFFERENT",
                         sound.pc);
        }
        else if (sound.queue != s_sound.first.queue || sound.pc != s_sound.first.pc ||
                 sound.state != s_sound.first.state)
        {
          ++s_sound.thread_moved;
          if (s_sound.thread_notes++ < MOST_SOUND_NOTES)
          {
            NOTICE_LOG_FMT(ROLLBACK,
                         "Gameplay-only rollback: sound thread not where it waited before{}: "
                         "state {} (was {}), queue {:08x} (was {:08x}), pc {:08x} (was {:08x})",
                         live ? "" : " (re-run)", sound.state, s_sound.first.state, sound.queue,
                         s_sound.first.queue, sound.pc, s_sound.first.pc);
          }
        }
      }
    }
    else if (s_sound.checks > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: sound check: {} loop tops; __AXOutDspReady 0 (mix "
                     "in flight) {}, 1 (idle) {}, 2 (overrun) {}, other {}; DSP-HLE mail pending "
                     "{}; INT_DSP pending {}; busy in all {}. Sound thread found at {} loop tops, "
                     "not at its first wait place at {}",
                     s_sound.checks, s_sound.dsp_ready[0], s_sound.dsp_ready[1],
                     s_sound.dsp_ready[2], s_sound.dsp_ready[3], s_sound.mail_pending,
                     s_sound.int_pending, s_sound.busy, s_sound.thread_found,
                     s_sound.thread_moved);
      s_sound = SoundStats{};
    }
    // The music voice map, once per match, 3 s into the match (the stream has started by then).
    constexpr u32 MUSIC_MAP_FRAME = 180;
    static bool s_music_mapped = false;
    if (!port->RegionMode())
    {
      s_music_mapped = false;
      CloseGuardWindow("region mode ending");
      s_ending_logged = false;
      s_entry_hold = false;
      s_home_ban = false;  // HOME-menu ban: nothing to set outside a region-mode fight
      // Scene-change guard: scMemoryChange is the one pass between two scenes (it precedes every
      // scMelee). Confirmed input there settles every open prediction before the fight's first
      // pass, so no rollback reaches back across the switch to region snapshots.
      // On re-run passes too (2026-12-26, Region::GuardFor): the loop top a rollback ends at is
      // the last one before that pass runs live, and it used to clear the guard.
      const Region::SceneState scene = Region::ReadSceneState(guard.GetSystem().GetMemory());
      Region::GuardPass pass;
      pass.enabled = Region::MatchEndGuardEnabled();
      pass.live = live;
      pass.scene_change = scene.name == "scMemoryChange";
      if ((Region::TestOldFightStart() & 1) != 0)
        pass.scene_change = pass.scene_change && live;
      const bool changing = Region::GuardFor(pass) == Region::GuardSet::On;
      if (OnlineMatch::SetConfirmedOnly(changing))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Gameplay-only rollback: {} (region mode off; scene {}, next scene {}){}",
                       changing ? "scene-change guard on: confirmed input only" : "guard off",
                       scene.name, scene.next_queued ? "queued" : "not queued",
                       live ? "" : " (re-run)");
      }
      const int guard_delay = OnlineMatch::CurrentDelay();
      if (OnlineMatch::SetGuardDelay(std::nullopt))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Gameplay-only rollback: guard delay off (region mode off): input delay "
                       "{} -> {} ({}); the next {} frames' local presses are dropped",
                       guard_delay, OnlineMatch::CurrentDelay(), OnlineMatch::DelaySource(),
                       std::max(guard_delay - OnlineMatch::CurrentDelay(), 0));
      }
    }
    else if (live && in_match)
    {
      // Also the countdown, until the loader thread is done with the set (COUNTDOWN_LOADS_DONE).
      const Region::MatchEndSignals end = Region::ReadMatchEnd(guard.GetSystem().GetMemory());
      // The hold ends when the counter shows the new match; never longer than 5 s of passes.
      constexpr int ENTRY_HOLD_MOST = 300;
      if (s_entry_hold && (end.countdown || ++s_entry_passes > ENTRY_HOLD_MOST))
      {
        if (!end.countdown)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Gameplay-only rollback: WARNING: the game frame counter never showed the "
                         "new match in {} passes (game frame {}); fight-entry hold ends",
                         ENTRY_HOLD_MOST, end.game_frame);
        }
        s_entry_hold = false;
      }
      // Local menus: the session starts after the countdown's loads (game frame 120), so only
      // the match's end is guarded.
      const bool ending = s_local_menus ? end.Ending() : end.Hold() || s_entry_hold;
      // HOME-menu ban: lifted here, in the pass that turns the match-end guard on (the same
      // `ending`); set again at the loop tops below once the fight is in play.
      s_home_ban = !ending;
      if (ending)
        Region::BanHomeMenu(guard, false);
      if (!s_music_mapped && !s_entry_hold && end.game_frame >= MUSIC_MAP_FRAME)
      {
        s_music_mapped = true;
        NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: music voice map at game frame {}: {}",
                       end.game_frame,
                       Region::DescribeMusicVoices(guard.GetSystem().GetMemory()));
      }
      UpdateGuardWindow(ending && Region::MatchEndGuardEnabled(),
                        (end.countdown || s_entry_hold) && !end.Ending() && !s_local_menus,
                        s_entry_hold ? 0 : end.game_frame);
      const auto why = [&end] {
        return fmt::format("{}{}{}{}{}(game frame {})", s_entry_hold ? "fight's first pass " : "",
                           end.countdown ? "countdown loads " : "", end.game_set ? "game set " : "",
                           end.quit ? "quit " : "", end.next_scene ? "next scene queued " : "",
                           end.game_frame);
      };
      if (!Region::MatchEndGuardEnabled())
      {
        // A/B test: log where the guard would turn on, and leave the session predicting.
        if (ending != s_ending_logged)
        {
          s_ending_logged = ending;
          NOTICE_LOG_FMT(ROLLBACK,
                         "Gameplay-only rollback: match-end guard would turn {} here (off by "
                         "ORCA_TEST_NO_MATCH_END_GUARD) {}",
                         ending ? "on" : "off", why());
        }
      }
      else if (OnlineMatch::SetConfirmedOnly(ending) && (ending || s_ending_logged))
      {
        s_ending_logged = ending;
        NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: match-end guard {} {}",
                       ending ? "on: confirmed input only;" : "off;", why());
      }
      // The guard delay (Region::GuardDelayFrames): up with the guard, down when it ends, at game
      // frame COUNTDOWN_LOADS_DONE after the countdown (GO is 62 or more game frames later).
      if (Region::MatchEndGuardEnabled() && Region::GuardDelayFrames() > 0)
      {
        const std::optional<int> want =
            ending ? std::optional<int>(Region::GuardDelayFrames()) : std::nullopt;
        const int before = OnlineMatch::CurrentDelay();
        if (OnlineMatch::SetGuardDelay(want))
        {
          if (want)
          {
            NOTICE_LOG_FMT(ROLLBACK,
                           "Gameplay-only rollback: guard delay on: input delay {} -> {}, rising "
                           "{} frames per frame {}",
                           before, *want, Orca::Net::GUARD_DELAY_STEP, why());
          }
          else
          {
            NOTICE_LOG_FMT(ROLLBACK,
                           "Gameplay-only rollback: guard delay off: input delay {} -> {} ({}); "
                           "the next {} frames' local presses are dropped {}",
                           before, OnlineMatch::CurrentDelay(), OnlineMatch::DelaySource(),
                           std::max(before - OnlineMatch::CurrentDelay(), 0), why());
          }
        }
      }
    }
    else if (in_match && Region::MatchEndGuardEnabled() &&
             (Region::TestOldFightStart() & 1) == 0)
    {
      // A re-run pass that shows the match's end (or the countdown again): the frame after it runs
      // on confirmed input like the ones after a live pass. Never turned off here (GuardFor); the
      // guard delay and the guard window's log follow at the next live pass.
      const Region::MatchEndSignals end = Region::ReadMatchEnd(guard.GetSystem().GetMemory());
      Region::GuardPass pass;
      pass.region_mode = true;
      pass.live = false;
      pass.in_match = true;
      pass.ending = s_local_menus ? end.Ending() : end.Hold() || s_entry_hold;
      if (Region::GuardFor(pass) == Region::GuardSet::On && OnlineMatch::SetConfirmedOnly(true))
      {
        s_ending_logged = true;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Gameplay-only rollback: match-end guard on: confirmed input only; (game "
                       "frame {}) (re-run)",
                       end.game_frame);
      }
    }
    // G1.6: file and sound loads finish between frames, never under a save or a load.
    // Read gaps: the wait runs over several loop tops (the game's own IO code runs between them);
    // its time is counted from the first that waits to the first that does not.
    // IO probe (log only, reads guest memory, changes nothing): what the file IO queues hold
    // before each step of the wait, and once more when the wait is over at this loop top.
    const bool io_probe = port->RegionMode() && in_match;
    Region::IoProbeTop io_probe_top;
    if (io_probe)
    {
      io_probe_top.frame = port->PadsFrame();
      io_probe_top.game_frame = MatchSync::GameFrame(guard.GetSystem().GetMemory());
      io_probe_top.live = live;
      io_probe_top.loads = port->Loads();
      io_probe_top.mask = port->RegionMask();
      Region::ProbeIoReads(guard, io_probe_top, false);
      // HOME-menu ban: every loop top of a region-mode fight, live or not. The word is outside the
      // rollback set, so the bit must follow the game state AT THIS LOOP TOP on every pass: a
      // re-run (or catch-up) pass reads the same signals the live pass does, so that the bit at
      // the final run of each frame is the same on both PCs (a quit one PC sees live and the
      // other learns of by a rollback: both lift the ban at the same game frame). On a live pass
      // s_home_ban was set just above from these signals. BanHomeMenu(false) does nothing unless
      // a ban is held.
      bool home_ban = s_home_ban;
      if (!live)
      {
        const Region::MatchEndSignals end = Region::ReadMatchEnd(guard.GetSystem().GetMemory());
        home_ban = !(s_local_menus ? end.Ending() : end.Hold() || s_entry_hold);
      }
      Region::BanHomeMenu(guard, home_ban);
    }
    // Read hold (on unless ORCA_READ_HOLD=0): every step of the wait below returns to this loop
    // top, so this runs before each update call the wait makes.
    const bool read_hold = Orca::ReadHoldOn() && io_probe;
    if (read_hold)
    {
      const Region::MatchEndSignals now = Region::ReadMatchEnd(guard.GetSystem().GetMemory());
      Region::ReadHoldRestore(guard, io_probe_top.frame, live,
                              now.countdown || s_entry_hold ||
                                  io_probe_top.frame == s_region_began_after);
      Region::ReadHoldLoopTop(guard, io_probe_top.frame, io_probe_top.game_frame, live,
                              io_probe_top.mask);
    }
    if (port->RegionMode() && in_match && Region::RunIoWait(guard))
    {
      GapSpanBegin(s_gap.io);
      return;
    }
    // Stage select and the pass after it, outside a fight (2026-12-26): the custom stages' loads
    // finish between two frames too, on every pass, so every PC leaves stage select at the same
    // frame. Before the boundary below, so no snapshot holds a load in progress.
    {
      Region::MenuIoPass pass;
      pass.on = Orca::MenuIoWaitOn();
      pass.drives_loop = OnlineMatch::PastOrigin();
      pass.region_mode = port->RegionMode();
      pass.in_match = in_match;
      pass.after_fight = port->AfterFirstFight();
      pass.live = live;
      pass.frame = port->PadsFrame();
      pass.local_menus = s_local_menus;  // the wait is for shared menus only, too
      if (Region::RunMenuIoWait(guard, pass))
      {
        GapSpanBegin(s_gap.io);
        return;
      }
      // Shared menus only: the two seconds a picked stage stays on screen, then the random numbers.
      // Both write guest memory by the session frame alone, before the snapshot below, on every
      // pass: the same on every PC, in a re-run and in a joiner's catching up.
      if (!s_local_menus)
      {
        const bool leaving = Region::StagePickHold(
            guard, pass, static_cast<u32>(Orca::StagePickHoldFrames()));
        Region::MenuRandom(guard, pass, leaving, Orca::FightReseedOn(),
                           OnlineMatch::HistorySeed());
      }
    }
    // The wait is over at this loop top: the held reads' sizes are final.
    if (read_hold)
      Region::ReadHoldAfterWait(guard, io_probe_top.frame, io_probe_top.game_frame, live);
    if (io_probe)
      Region::ProbeIoReads(guard, io_probe_top, true);
    // The wait turns its unthrottled flag off itself; this is for a wait cut short (the fight or
    // region mode ended under it). A flag left on would run the game unthrottled and silent.
    if (IsLoadWait())
    {
      SetLoadWait(false);
      if (live)
        guard.GetSystem().GetCoreTiming().ResetThrottleToNow();
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: WARNING: the unthrottled load wait was still on "
                     "with no wait running (region mode {}, in a match {}); turned off",
                     port->RegionMode() ? "on" : "off", in_match ? "yes" : "no");
    }
    if (s_gap.io.open)
      GapSpanEnd(s_gap.io, GapCause::IoWait, GapClock::now());
    // Local menus: the fight's start (scene entry, the barrier at the first simulated frame, the
    // start barrier at the countdown's end), here because no file load is in flight now. It may
    // hold the game at this loop top, write the match-start state into memory and start the
    // fight's session, which the boundary below then steps.
    if (s_local_menus && live)
      OnlineMatch::LocalFightGate(guard, in_match);
  }
  if (!LoopTop::DrivesLoop())
    Region::EndMenuIoWait(guard, "the session ended under it");
  if (!LoopTop::DrivesLoop() && IsLoadWait())
  {
    // The session ended under a wait (no RingPort any more): the check above is not reached, and
    // the flag's own expiry would leave the game unthrottled and silent for up to a second.
    SetLoadWait(false);
    guard.GetSystem().GetCoreTiming().ResetThrottleToNow();
    NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: WARNING: the unthrottled load wait was still "
                             "on with no session; turned off");
  }
  // Read hold (on unless ORCA_READ_HOLD=0): the session ended inside a fight. Does nothing
  // unless a fight's hold is still open.
  if (Orca::ReadHoldOn() && !LoopTop::DrivesLoop())
    Region::ReadHoldEnd(guard, "the session's end");
  // HOME-menu ban: the session ended inside a fight. Does nothing unless a fight's ban is still on.
  if (!LoopTop::DrivesLoop())
    Region::BanHomeMenu(guard, false);
  // Step 5 measurement logging (log only): the session ended inside a fight. Does nothing unless
  // an S5 fight is still open.
  // Not while the one-copy rollback benchmark has a run open (TEST ONLY; Bench::Active() is one
  // read of a bool, false unless ORCA_TEST_BENCH_ROLLBACK began a run): its S5 fight is offline.
  if (!LoopTop::DrivesLoop() && !Bench::Active())
    Step5::FightEnd("the session's end");
  // Replay playback: disc reads finish before the record that says they did (see
  // Region::RunReplayIoWait). Offline only; a fight's own wait is RunIoWait above.
  if (!LoopTop::DrivesLoop() && Orca::UX::ReplayPlayback::LoopTopIoWait(guard))
    return;
  OnFrameBoundary(guard);
  AnchorPads(guard);
  PadHistoryProof(guard);
  // Step 5 measurement logging (log only; returns at once outside an S5 fight): after every
  // controller read and every arming of this boundary. One clock read; closes the shown frame;
  // prints a due S5 window line here and nowhere else.
  Step5::BoundaryEnd();
  // One-copy rollback benchmark (TEST ONLY): the pass's clock starts here. Never while a live
  // session drives the loop (the benchmark is offline). Offline with the switch off: one test of
  // a static.
  if (!LoopTop::DrivesLoop())
    Bench::BoundaryEnd(guard);
  LoopTop::ContinueFrame(guard.GetSystem().GetPPCState());
}

// Read hold (only while it is on): the pass's frame is the one the session last gave pads for.
void ReadHoldLogicStep(const Core::CPUThreadGuard& guard)
{
  if (!Orca::ReadHoldOn() || !LoopTop::DrivesLoop())
    return;
  RingPort* const port = RingPort::Active();
  if (!port || !port->RegionMode())
    return;
  Region::ReadHoldLogicStep(guard, port->PadsFrame(),
                            !port->Resimulating() && !port->CatchingUp());
}

// At each of the game's logic steps (see PadEdgeStats): what its pad slots hold now is what this
// step's logic reads.
void NoteLogicStepPads(const Core::CPUThreadGuard& guard)
{
  static bool s_live = false;
  static std::array<u16, 4> s_buttons{};
  static int s_queue_oldest = -1, s_queue_newest = -1;
  if (!s_logic_field_in_match || !Orca::Online::Enabled())
  {
    s_live = false;
    return;
  }
  // A rollback's re-run passes are skipped, and the last live step's buttons are kept across
  // them (build 00:21 forgot them at every rollback, so a press on the first live step after
  // one was not counted: 12-18% "missing" with a rollback on nearly every frame).
  if (!s_logic_field_counted)
    return;
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, pad_system))
    return;
  const int seat = OnlineMatch::LocalSeat();
  s_pad_edges.port = seat >= 0 && seat < GAMECUBE_PORTS ? seat : -1;
  ++s_pad_edges.game_steps;
  // Filed like the newest controller read's presses (NoteControllerButtons): in play at both ends
  // of that read's gap.
  PadEdgeStats::GapSide& gap_side = s_pad_edges.gap_sides[s_last_read_gap.in_play ? 0 : 1];
  ++gap_side.logic_steps;
  bool unchanged = true;
  for (int port = 0; port < GAMECUBE_PORTS; ++port)
  {
    const u16 buttons = static_cast<u16>(
        PowerPC::MMU::HostRead<u16>(guard, PadSlotAddress(pad_system, port) + 2) &
        PAD_EDGE_BUTTONS);
    if (s_live)
    {
      const u16 pressed = static_cast<u16>(buttons & ~s_buttons[port]);
      s_pad_edges.game_presses[port] +=
          static_cast<u64>(std::popcount(static_cast<unsigned>(pressed)));
      if (port == s_pad_edges.port)
      {
        gap_side.logic_presses += static_cast<u64>(std::popcount(static_cast<unsigned>(pressed)));
        for (int bit = 0; bit < 16; ++bit)
        {
          if (pressed & (1 << bit))
            ++s_pad_edges.game_by_button[bit];
        }
        if (pressed != 0 && s_pad_edges.game_logged++ < PAD_EDGE_LOG_LIMIT)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Input check: logic press {:04x} (buttons {:04x}) on port {} at logic "
                         "step {}",
                         pressed, buttons, port + 1, s_pad_edges.game_steps);
        }
      }
      if (port == s_pad_edges.port && buttons != s_buttons[port])
        unchanged = false;
    }
    s_buttons[port] = buttons;
  }
  if (s_live && unchanged)
    ++s_pad_edges.game_unchanged;
  if (PowerPC::MMU::HostRead<u8>(guard, pad_system + PAD_FLAGS) & PAD_USE_QUEUE)
    ++s_pad_edges.queue_flag_steps;
  const u32 queue = PowerPC::MMU::HostRead<u32>(guard, pad_system + Diag::PAD_SYSTEM_QUEUE);
  if (PowerPC::MMU::HostIsRAMAddress(guard, queue))
  {
    const int oldest = PowerPC::MMU::HostRead<u16>(guard, queue + Diag::PAD_QUEUE_OLDEST);
    const int newest = PowerPC::MMU::HostRead<u16>(guard, queue + Diag::PAD_QUEUE_NEWEST);
    if (s_live && s_queue_oldest >= 0)
    {
      if (oldest != s_queue_oldest)
        ++s_pad_edges.queue_taken_steps;
      if (newest != s_queue_newest)
        ++s_pad_edges.queue_filled_steps;
    }
    int waiting = newest - oldest;
    if (waiting < 0)
      waiting += Diag::PAD_QUEUE_SLOTS;
    s_pad_edges.queue_most_waiting = std::max(s_pad_edges.queue_most_waiting, waiting);
    s_queue_oldest = oldest;
    s_queue_newest = newest;
  }
  s_live = true;
}

void AnchorPads(const Core::CPUThreadGuard& guard)
{
  if (!Orca::PadAnchorOn())
    return;
  const std::optional<u32> pad_system = PadSystemForAnchor(guard);
  if (!pad_system)
    return;
  int anchored = 0;
  for (int port = 0; port < GAMECUBE_PORTS; ++port)
  {
    const u32 slot_address = PadSlotAddress(*pad_system, port);
    if (PowerPC::MMU::HostRead<u8>(guard, slot_address + PAD_SLOT_ERROR) != 0)
      continue;
    const std::optional<PadSlot> slot = DecodeGameCubePad(guard, port);
    if (!slot)
      continue;
    for (u32 offset = 0; offset < PAD_SLOT_SIZE; offset += 4)
    {
      const u32 word = (u32{(*slot)[offset]} << 24) | (u32{(*slot)[offset + 1]} << 16) |
                       (u32{(*slot)[offset + 2]} << 8) | (*slot)[offset + 3];
      PowerPC::MMU::HostWrite<u32>(guard, word, slot_address + offset);
    }
    ++anchored;
  }
  if (anchored == 0)
    return;
  if (Diag::FrameTraceOn() && !IsResimulating())
    Diag::TraceEvent('A', guard.GetSystem().GetCoreTiming().GetTicks(), anchored);
  const u8 flags = PowerPC::MMU::HostRead<u8>(guard, *pad_system + PAD_FLAGS);
  if (flags & PAD_USE_QUEUE)
    PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(flags & ~PAD_USE_QUEUE),
                                *pad_system + PAD_FLAGS);
  static bool s_reported = false;
  if (!s_reported)
  {
    s_reported = true;
    NOTICE_LOG_FMT(ROLLBACK, "Pads: each frame's controller input is written at the top of the "
                             "game's frame ({} ports)",
                   anchored);
  }
}

void CheckAnchoredPads(const Core::CPUThreadGuard& guard)
{
  if (!Orca::PadAnchorOn() || IsResimulating())
    return;
  const std::optional<u32> pad_system = PadSystemForAnchor(guard);
  if (!pad_system)
    return;
  static u64 s_checks = 0;
  static u64 s_differed = 0;
  for (int port = 0; port < GAMECUBE_PORTS; ++port)
  {
    const u32 slot_address = PadSlotAddress(*pad_system, port);
    if (PowerPC::MMU::HostRead<u8>(guard, slot_address + PAD_SLOT_ERROR) != 0)
      continue;
    const std::optional<PadSlot> slot = DecodeGameCubePad(guard, port);
    if (!slot)
      continue;
    ++s_checks;
    std::string differences;
    for (u32 offset = 0; offset < PAD_SLOT_SIZE; ++offset)
    {
      if (offset > PAD_SLOT_ERROR && offset < PAD_SLOT_KIND)
        continue;
      const u8 game_byte = PowerPC::MMU::HostRead<u8>(guard, slot_address + offset);
      if (game_byte != (*slot)[offset])
        differences += fmt::format(" +{:02x}: {:02x}/{:02x}", offset, game_byte, (*slot)[offset]);
    }
    if (!differences.empty() && (++s_differed <= 20 || s_differed % 100 == 0))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Pads: the game's own reading of port {} differs from the "
                               "anchored one (game/anchored):{} ({} so far)",
                     port + 1, differences, s_differed);
    }
    if (s_checks == 1 || s_checks % 18000 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Pads: the game's own reading checked against the anchored one "
                               "{} times, {} differed",
                     s_checks, s_differed);
    }
  }
}
}
