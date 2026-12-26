// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The one-copy rollback benchmark's log (2026-12-24). TEST ONLY and LOG ONLY.
//
// The benchmark (Rollback/BenchRollback.h) plays a recorded fight (.sse) in ONE copy of the game
// and forces a rollback of <depth> frames at every <every>th frame. This file pair reads the two
// switches, keeps one sample per pass, per save, per load and per shown frame, and prints the
// "S5 bench <kind> v1:" lines (NOTICE, category ROLLBACK) at the run's end.
//
// Switches (read once per process, only inside a session: Orca::TestBenchRollback()):
//   ORCA_TEST_BENCH_ROLLBACK=<depth>[,<every>]   depth 0..7 (0: the plain run), every 0 or more
//                                                (0: the save-only run, no forced rollback)
//   ORCA_TEST_BENCH_RECORDS=<n>                  the stop record; 0 or not set: the file's end
// OFF unless ORCA_TEST_BENCH_ROLLBACK is set. When it is set the pairing key carries test=
// (Orca::TestOverridesActive) and the cost profile's switch list names it (Diag.cpp).
//
// With the switch off: On() is one test of a static and returns null; nothing else in this file
// pair runs. Nothing here is read by a wait, a sleep, the pacing, a controller read or the
// session; nothing is written to guest memory, a packet, a snapshot, a replay record or a .sse.
//
// The lines, in the order End prints them (Begin prints the header):
//   S5 bench header v1: sse= records= depth= every= ring= stop_record= tsc_mhz= switches=
//       read_hold=off dual_core=0|1 snapshot_every=1|0
//       (dual_core: cpu_ms is the game thread's time only, so a dual core run's cpu_ms leaves the
//       video thread out. snapshot_every: 1 = a save on every frame; 0 at depth 0, which saves
//       nothing. Live picks 1 to 4 from the save's time.)
//   S5 bench pass v1: depth= kind=plain|live|hidden|final n= wall_ms_med= wall_ms_p90=
//       wall_ms_p99= wall_ms_max= cpu_ms_med= cpu_ms_p90= busy_mcyc_med= busy_mcyc_p90=
//       (four lines, one per kind, also when n=0)
//   S5 bench part v1: depth= kind=save|load n= wall_ms_med= wall_ms_p90= wall_ms_p99=
//       wall_ms_max= cpu_ms_med=                                  (two lines)
//   S5 bench frame v1: depth= kind=rollback|normal n= work_ms_med= work_ms_p90= work_ms_p99=
//       work_ms_max= cpu_ms_med= busy_mcyc_med= late= late_pct=   (two lines)
//   S5 bench end v1: depth= records= rollbacks= skipped= skip_guard= skip_warm= skip_io=
//       skip_chunk= skip_pause= check_sum= checks_hash= gameplay_sum= same= judged= disturbed=
//       self=
// Number rules: ms and Mcyc have three decimals, late_pct two, tsc_mhz one; the three sums are
// 16 hex digits; disturbed is 0 or 1; a line with n=0 prints 0 for every number.
// Median: the middle value, or the mean of the two middle values when n is even. p90, p99: the
// nearest rank (the value at place ceil(n * p / 100), counted from 1, in rising order). Each key
// is taken over its own values (the median of cpu_ms is not the cpu_ms of the median wall frame).
// cpu_ms = thread cycles (QueryThreadCycleTime) / the TSC rate in the header. It is 0 where the
// build has no cycle counter (not Windows, or not x86-64).
// late: frames whose work is OVER 16.7 ms (Step5::LATE_NS; 16.7 itself is not late).
//
// Two parts, as Step5Log: the pure part (ParseSwitch, the statistics, the line texts, Store,
// SelfVerdict: no emulator state, no clock, no environment; the unit tests in
// UnitTests/Core/Orca/BenchLogTest.cpp drive it) and the glue (On, ThreadCycles, Begin, Add*,
// End: game thread only, no locking).

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Rollback::BenchLog
{
constexpr int FORMAT = 1;
constexpr int MAX_DEPTH = 7;
// RingPort(system, 7) keeps 7 + 2 slots (SessionPort.cpp), as a live session does.
constexpr int RING_SLOTS = 9;
// EndInfo::skipped by index.
constexpr std::size_t SKIP_GUARD = 0;  // the match end guard (ReadMatchEnd().Hold())
constexpr std::size_t SKIP_WARM = 1;   // the first 120 frames
constexpr std::size_t SKIP_IO = 2;     // an open IO wait
constexpr std::size_t SKIP_CHUNK = 3;  // a replay chunk change in the window
constexpr std::size_t SKIP_PAUSE = 4;  // pause, seek or clip
constexpr std::size_t SKIP_REASONS = 5;

// Plain: a pass of the depth 0 run. Live: a pass that ran a new frame in a depth run. Hidden: a
// re-run pass another re-run follows. Final: the last re-run pass of a rollback.
enum class Pass : u8
{
  Plain,
  Live,
  Hidden,
  Final,
  Count
};
enum class Part : u8
{
  Save,
  Load,
  Count
};
constexpr std::size_t PASS_KINDS = static_cast<std::size_t>(Pass::Count);
constexpr std::size_t PART_KINDS = static_cast<std::size_t>(Part::Count);

struct Sample
{
  s64 wall_ns = 0;
  u64 thread_cycles = 0;  // ThreadCycles() at the end minus at the start
  u64 busy_cycles = 0;    // emulated cycles that were not idle-skipped
};
struct Config
{
  int depth = 0;
  int every = 1;
  int stop_record = 0;
};
struct EndInfo
{
  int records;
  int rollbacks;
  std::array<u32, 5> skipped;  // by SKIP_*
  u64 check_sum;
  u64 checks_hash;
  u64 gameplay_sum;
  int same;
  int judged;
  bool disturbed;
};

// ---------------------------------------------------------------------------------------------
// The pure part.
// ---------------------------------------------------------------------------------------------

// `text`: the value of ORCA_TEST_BENCH_ROLLBACK, "<depth>" or "<depth>,<every>", digits only.
// `records`: the value of ORCA_TEST_BENCH_RECORDS, "" (0) or digits. nullopt when `text` is empty
// or either value is not of that form or is out of range (depth over 7). every 0 is allowed: the
// save-only run (region mode and a save on every frame, no forced rollback).
std::optional<Config> ParseSwitch(const std::string& text, const std::string& records);

// 0 for no values. The values need not be in order (both take a copy).
double Median(std::vector<double> values);
double Percentile(std::vector<double> values, int percent);  // nearest rank; percent 1..100

const char* PassName(Pass kind);  // "plain", "live", "hidden", "final"; "unknown" otherwise
const char* PartName(Part kind);  // "save", "load"; "unknown" otherwise

// Whole lines, from "S5 bench" on. `tsc_mhz` 0 or less prints every cpu_ms as 0.
// `sse_name` and `switches` are printed with no spaces ("_" for a space; "none" when empty).
std::string HeaderText(const Config& config, const std::string& sse_name, int records,
                       double tsc_mhz, const std::string& switches, bool dual_core);
std::string PassText(int depth, Pass kind, const std::vector<Sample>& samples, double tsc_mhz);
std::string PartText(int depth, Part kind, const std::vector<Sample>& samples, double tsc_mhz);
std::string FrameText(int depth, bool rollback, const std::vector<Sample>& samples,
                      double tsc_mhz);
std::string EndText(int depth, const EndInfo& info, const std::string& self);

// "ok", or "void:<reason>" with the first reason that holds:
//   no_frames      frames == 0
//   no_checks      judged == 0
//   checks_differ  same < judged
//   disturbed      disturbed
//   skipped        the five skip counts together are over 10% of `frames`
// `frames`: the shown frames of the run (Store::Frames()).
std::string SelfVerdict(const EndInfo& info, u64 frames);

// The samples of one run.
class Store
{
public:
  // Room for a run of `records` frames at `depth` (no growth inside the run when it fits).
  void Reserve(int records, int depth);
  void AddPass(Pass kind, const Sample& sample);
  void AddPart(Part kind, const Sample& sample);
  // `passes`: the re-run passes inside the shown frame; over 0 files it as a rollback frame.
  void AddFrame(const Sample& work, u32 passes);
  u64 Frames() const { return m_frames[0].size() + m_frames[1].size(); }
  const std::vector<Sample>& Passes(Pass kind) const;
  const std::vector<Sample>& Parts(Part kind) const;
  const std::vector<Sample>& FrameSamples(bool rollback) const
  {
    return m_frames[rollback ? 1 : 0];
  }
  // The nine lines End prints: four pass, two part (save, load), two frame (rollback, normal),
  // the end line with self=SelfVerdict(info, Frames()).
  std::vector<std::string> EndLines(int depth, double tsc_mhz, const EndInfo& info) const;

private:
  std::array<std::vector<Sample>, PASS_KINDS> m_passes;
  std::array<std::vector<Sample>, PART_KINDS> m_parts;
  std::array<std::vector<Sample>, 2> m_frames;  // [0] normal, [1] rollback
};

// ---------------------------------------------------------------------------------------------
// The glue. Game thread only.
// ---------------------------------------------------------------------------------------------

// The switch as parsed, null when it is off. Read once per process, at the first call (so call it
// first where Orca::GetEnv already answers as it will for the whole run). A text that does not
// parse is reported once (NOTICE) and counts as off. It does NOT look at Orca::Online::Enabled()
// or at whether a playback is pending: the driver does.
const Config* On();
// The calling thread's CPU cycles so far (QueryThreadCycleTime: counts only while the thread
// runs). 0 where the build has none. About 0.1 us a call.
u64 ThreadCycles();
// A run is open (between Begin and End).
bool Open();
// Opens a run and prints the header line. `sse_name`: the file's name without its folder.
// `records`: the file's record count. May wait up to 50 ms, once per process, to measure the TSC
// rate (only when On() was first asked under 50 ms ago).
void Begin(const Config& config, const std::string& sse_name, int records);
// One pass: from a boundary's end to the next boundary's begin. Nothing unless a run is open.
void AddPass(Pass kind, const Sample& sample);
// One RingPort::Save or RingPort::Load call.
void AddPart(Part kind, const Sample& sample);
// One shown frame, the pacing sleep taken out. `passes`: its re-run passes.
void AddFrame(const Sample& work, u32 passes);
// Prints the nine end lines and closes the run. Nothing unless a run is open.
void End(const EndInfo& info);
}  // namespace Rollback::BenchLog

namespace Rollback::Diag
{
// Defined in Diag.cpp: the cost profile's switch list ("none" or "NAME=value, NAME=value").
std::string BenchSwitchesText();
}  // namespace Rollback::Diag
