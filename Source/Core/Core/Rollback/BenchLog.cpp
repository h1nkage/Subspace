// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/BenchLog.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/Profile.h"
#include "Core/Rollback/Step5Log.h"
#include "Core/System.h"

namespace Rollback::BenchLog
{
// ---------------------------------------------------------------------------------------------
// The pure part.
// ---------------------------------------------------------------------------------------------

namespace
{
// Digits only, the whole text, a value that fits an int.
bool Number(std::string_view text, int* out)
{
  if (text.empty())
    return false;
  for (const char c : text)
  {
    if (c < '0' || c > '9')
      return false;
  }
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), *out);
  return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

double WallMs(const Sample& sample)
{
  return static_cast<double>(sample.wall_ns) / 1e6;
}

// Thread cycles as ms: cycles / (MHz * 1e6) seconds.
double CpuMs(const Sample& sample, double tsc_mhz)
{
  return tsc_mhz > 0 ? static_cast<double>(sample.thread_cycles) / (tsc_mhz * 1000.0) : 0.0;
}

double BusyMcyc(const Sample& sample)
{
  return static_cast<double>(sample.busy_cycles) / 1e6;
}

template <typename F>
std::vector<double> Column(const std::vector<Sample>& samples, F&& value)
{
  std::vector<double> column;
  column.reserve(samples.size());
  for (const Sample& sample : samples)
    column.push_back(value(sample));
  return column;
}

double Max(const std::vector<double>& values)
{
  return values.empty() ? 0.0 : *std::max_element(values.begin(), values.end());
}

// "<stem>_med=.. <stem>_p90=.. <stem>_p99=.. <stem>_max=.." of the wall times.
std::string WallFour(const char* stem, const std::vector<Sample>& samples)
{
  const std::vector<double> wall = Column(samples, WallMs);
  return fmt::format("{0}_med={1:.3f} {0}_p90={2:.3f} {0}_p99={3:.3f} {0}_max={4:.3f}", stem,
                     Median(wall), Percentile(wall, 90), Percentile(wall, 99), Max(wall));
}

// No spaces inside a value: a space after a comma goes, any other becomes "_".
std::string NoSpaces(const std::string& text)
{
  std::string out;
  out.reserve(text.size());
  for (const char c : text)
  {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
    {
      if (!out.empty() && out.back() == ',')
        continue;
      out.push_back('_');
    }
    else
    {
      out.push_back(c);
    }
  }
  return out.empty() ? std::string("none") : out;
}

const std::vector<Sample> NO_SAMPLES;
}  // namespace

std::optional<Config> ParseSwitch(const std::string& text, const std::string& records)
{
  if (text.empty())
    return std::nullopt;
  Config config;
  const std::string_view view(text);
  const std::size_t comma = view.find(',');
  if (!Number(view.substr(0, comma), &config.depth))
    return std::nullopt;
  if (comma != std::string_view::npos && !Number(view.substr(comma + 1), &config.every))
    return std::nullopt;
  // every 0: the save-only run (no forced rollback). Number() takes digits only, so not under 0.
  if (config.depth > MAX_DEPTH || config.every < 0)
    return std::nullopt;
  if (!records.empty() && !Number(records, &config.stop_record))
    return std::nullopt;
  return config;
}

double Median(std::vector<double> values)
{
  if (values.empty())
    return 0.0;
  std::sort(values.begin(), values.end());
  const std::size_t n = values.size();
  return n % 2 == 1 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

double Percentile(std::vector<double> values, int percent)
{
  if (values.empty())
    return 0.0;
  std::sort(values.begin(), values.end());
  const std::size_t n = values.size();
  const std::size_t p = static_cast<std::size_t>(std::clamp(percent, 1, 100));
  // The nearest rank: place ceil(n * p / 100), counted from 1.
  const std::size_t place = (n * p + 99) / 100;
  return values[std::clamp<std::size_t>(place, 1, n) - 1];
}

const char* PassName(Pass kind)
{
  switch (kind)
  {
  case Pass::Plain:
    return "plain";
  case Pass::Live:
    return "live";
  case Pass::Hidden:
    return "hidden";
  case Pass::Final:
    return "final";
  default:
    return "unknown";
  }
}

const char* PartName(Part kind)
{
  switch (kind)
  {
  case Part::Save:
    return "save";
  case Part::Load:
    return "load";
  default:
    return "unknown";
  }
}

std::string HeaderText(const Config& config, const std::string& sse_name, int records,
                       double tsc_mhz, const std::string& switches, bool dual_core)
{
  return fmt::format("S5 bench header v{}: sse={} records={} depth={} every={} ring={} "
                     "stop_record={} tsc_mhz={:.1f} switches={} read_hold=off dual_core={} "
                     "snapshot_every={}",
                     FORMAT, NoSpaces(sse_name), records, config.depth, config.every,
                     config.depth > 0 ? RING_SLOTS : 0, config.stop_record,
                     tsc_mhz > 0 ? tsc_mhz : 0.0, NoSpaces(switches), dual_core ? 1 : 0,
                     config.depth > 0 ? 1 : 0);
}

std::string PassText(int depth, Pass kind, const std::vector<Sample>& samples, double tsc_mhz)
{
  const std::vector<double> cpu =
      Column(samples, [tsc_mhz](const Sample& s) { return CpuMs(s, tsc_mhz); });
  const std::vector<double> busy = Column(samples, BusyMcyc);
  return fmt::format("S5 bench pass v{}: depth={} kind={} n={} {} cpu_ms_med={:.3f} "
                     "cpu_ms_p90={:.3f} busy_mcyc_med={:.3f} busy_mcyc_p90={:.3f}",
                     FORMAT, depth, PassName(kind), samples.size(), WallFour("wall_ms", samples),
                     Median(cpu), Percentile(cpu, 90), Median(busy), Percentile(busy, 90));
}

std::string PartText(int depth, Part kind, const std::vector<Sample>& samples, double tsc_mhz)
{
  const std::vector<double> cpu =
      Column(samples, [tsc_mhz](const Sample& s) { return CpuMs(s, tsc_mhz); });
  return fmt::format("S5 bench part v{}: depth={} kind={} n={} {} cpu_ms_med={:.3f}", FORMAT,
                     depth, PartName(kind), samples.size(), WallFour("wall_ms", samples),
                     Median(cpu));
}

std::string FrameText(int depth, bool rollback, const std::vector<Sample>& samples,
                      double tsc_mhz)
{
  const std::vector<double> cpu =
      Column(samples, [tsc_mhz](const Sample& s) { return CpuMs(s, tsc_mhz); });
  const std::vector<double> busy = Column(samples, BusyMcyc);
  u64 late = 0;
  for (const Sample& sample : samples)
  {
    if (sample.wall_ns > Step5::LATE_NS)
      ++late;
  }
  const double late_pct = samples.empty() ? 0.0 :
                                            100.0 * static_cast<double>(late) /
                                                static_cast<double>(samples.size());
  return fmt::format("S5 bench frame v{}: depth={} kind={} n={} {} cpu_ms_med={:.3f} "
                     "busy_mcyc_med={:.3f} late={} late_pct={:.2f}",
                     FORMAT, depth, rollback ? "rollback" : "normal", samples.size(),
                     WallFour("work_ms", samples), Median(cpu), Median(busy), late, late_pct);
}

std::string EndText(int depth, const EndInfo& info, const std::string& self)
{
  u64 skipped = 0;
  for (const u32 count : info.skipped)
    skipped += count;
  return fmt::format("S5 bench end v{}: depth={} records={} rollbacks={} skipped={} "
                     "skip_guard={} skip_warm={} skip_io={} skip_chunk={} skip_pause={} "
                     "check_sum={:016x} checks_hash={:016x} gameplay_sum={:016x} same={} "
                     "judged={} disturbed={} self={}",
                     FORMAT, depth, info.records, info.rollbacks, skipped,
                     info.skipped[SKIP_GUARD], info.skipped[SKIP_WARM], info.skipped[SKIP_IO],
                     info.skipped[SKIP_CHUNK], info.skipped[SKIP_PAUSE], info.check_sum,
                     info.checks_hash, info.gameplay_sum, info.same, info.judged,
                     info.disturbed ? 1 : 0, self);
}

std::string SelfVerdict(const EndInfo& info, u64 frames)
{
  if (frames == 0)
    return "void:no_frames";
  if (info.judged <= 0)
    return "void:no_checks";
  if (info.same < info.judged)
    return "void:checks_differ";
  if (info.disturbed)
    return "void:disturbed";
  u64 skipped = 0;
  for (const u32 count : info.skipped)
    skipped += count;
  if (skipped * 10 > frames)
    return "void:skipped";
  return "ok";
}

void Store::Reserve(int records, int depth)
{
  // 40000 records are 11 minutes of fight; a longer run only grows the vectors.
  const std::size_t n = records > 0 ? static_cast<std::size_t>(std::min(records, 40000)) : 36000;
  const std::size_t d = static_cast<std::size_t>(std::clamp(depth, 0, MAX_DEPTH));
  m_frames[0].reserve(n);
  if (d == 0)
  {
    m_passes[static_cast<std::size_t>(Pass::Plain)].reserve(n);
    return;
  }
  m_frames[1].reserve(n);
  m_passes[static_cast<std::size_t>(Pass::Live)].reserve(n);
  m_passes[static_cast<std::size_t>(Pass::Final)].reserve(n);
  m_passes[static_cast<std::size_t>(Pass::Hidden)].reserve(n * (d - 1));
  m_parts[static_cast<std::size_t>(Part::Save)].reserve(n * (d + 1));
  m_parts[static_cast<std::size_t>(Part::Load)].reserve(n);
}

void Store::AddPass(Pass kind, const Sample& sample)
{
  const std::size_t index = static_cast<std::size_t>(kind);
  if (index < PASS_KINDS)
    m_passes[index].push_back(sample);
}

void Store::AddPart(Part kind, const Sample& sample)
{
  const std::size_t index = static_cast<std::size_t>(kind);
  if (index < PART_KINDS)
    m_parts[index].push_back(sample);
}

void Store::AddFrame(const Sample& work, u32 passes)
{
  m_frames[passes > 0 ? 1 : 0].push_back(work);
}

const std::vector<Sample>& Store::Passes(Pass kind) const
{
  const std::size_t index = static_cast<std::size_t>(kind);
  return index < PASS_KINDS ? m_passes[index] : NO_SAMPLES;
}

const std::vector<Sample>& Store::Parts(Part kind) const
{
  const std::size_t index = static_cast<std::size_t>(kind);
  return index < PART_KINDS ? m_parts[index] : NO_SAMPLES;
}

std::vector<std::string> Store::EndLines(int depth, double tsc_mhz, const EndInfo& info) const
{
  std::vector<std::string> lines;
  lines.reserve(PASS_KINDS + PART_KINDS + 3);
  for (const Pass kind : {Pass::Plain, Pass::Live, Pass::Hidden, Pass::Final})
    lines.push_back(PassText(depth, kind, Passes(kind), tsc_mhz));
  for (const Part kind : {Part::Save, Part::Load})
    lines.push_back(PartText(depth, kind, Parts(kind), tsc_mhz));
  lines.push_back(FrameText(depth, true, FrameSamples(true), tsc_mhz));
  lines.push_back(FrameText(depth, false, FrameSamples(false), tsc_mhz));
  lines.push_back(EndText(depth, info, SelfVerdict(info, Frames())));
  return lines;
}

// ---------------------------------------------------------------------------------------------
// The glue. Game thread only.
// ---------------------------------------------------------------------------------------------

namespace
{
using Clock = std::chrono::steady_clock;

// The processor's time stamp counter, 0 where the build has none. Defined at the end of the file.
u64 ReadTsc();

struct Run
{
  Config config;
  double tsc_mhz = 0;
  Store store;
};
std::unique_ptr<Run> s_run;

// The TSC rate, measured between two (clock, counter) pairs at least 50 ms apart. The first pair
// is taken when On() first finds the switch set.
bool s_tsc_have_base = false;
u64 s_tsc_base = 0;
Clock::time_point s_tsc_base_at;
double s_tsc_mhz = 0;

void NoteTscBase()
{
  if (s_tsc_have_base)
    return;
  s_tsc_base_at = Clock::now();
  s_tsc_base = ReadTsc();
  s_tsc_have_base = true;
}

double TscMhz()
{
  if (s_tsc_mhz > 0)
    return s_tsc_mhz;
  NoteTscBase();
  if (s_tsc_base == 0)
    return 0;  // no counter in this build
  constexpr s64 LEAST_NS = 50'000'000;
  s64 ns = 0;
  u64 tsc = 0;
  do
  {
    const Clock::time_point now = Clock::now();
    tsc = ReadTsc();
    ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_tsc_base_at).count();
  } while (ns < LEAST_NS);
  if (tsc <= s_tsc_base)
    return 0;
  s_tsc_mhz = static_cast<double>(tsc - s_tsc_base) / static_cast<double>(ns) * 1000.0;
  return s_tsc_mhz;
}
}  // namespace

const Config* On()
{
  static const std::optional<Config> config = []() -> std::optional<Config> {
    const std::string text = Orca::TestBenchRollback();
    if (text.empty())
      return std::nullopt;
    const std::string records = Orca::TestBenchRecords();
    std::optional<Config> parsed = ParseSwitch(text, records);
    if (!parsed)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Rollback benchmark: ignored. ORCA_TEST_BENCH_ROLLBACK=\"{}\" must be "
                     "<depth 0..{}> or <depth>,<every; 0 = save only>, and ORCA_TEST_BENCH_RECORDS="
                     "\"{}\" must be empty or a whole number.",
                     text, MAX_DEPTH, records);
      return std::nullopt;
    }
    NoteTscBase();
    return parsed;
  }();
  return config ? &*config : nullptr;
}

bool Open()
{
  return s_run != nullptr;
}

void Begin(const Config& config, const std::string& sse_name, int records)
{
  s_run = std::make_unique<Run>();
  Run& run = *s_run;
  run.config = config;
  run.tsc_mhz = TscMhz();
  run.store.Reserve(config.stop_record > 0 && (records <= 0 || config.stop_record < records) ?
                        config.stop_record :
                        records,
                    config.depth);
  NOTICE_LOG_FMT(ROLLBACK, "{}",
                 HeaderText(config, sse_name, records, run.tsc_mhz, Diag::BenchSwitchesText(),
                            Core::System::GetInstance().IsDualCoreMode()));
}

void AddPass(Pass kind, const Sample& sample)
{
  if (s_run)
    s_run->store.AddPass(kind, sample);
}

void AddPart(Part kind, const Sample& sample)
{
  if (s_run)
    s_run->store.AddPart(kind, sample);
}

void AddFrame(const Sample& work, u32 passes)
{
  if (s_run)
    s_run->store.AddFrame(work, passes);
}

void End(const EndInfo& info)
{
  if (!s_run)
    return;
  const std::unique_ptr<Run> run = std::move(s_run);
  for (const std::string& line : run->store.EndLines(run->config.depth, run->tsc_mhz, info))
    NOTICE_LOG_FMT(ROLLBACK, "{}", line);
}
}  // namespace Rollback::BenchLog

// =============================================================================================
// The two functions that ask the processor and the operating system. Last in the file, below
// their own includes, so that no Windows macro can touch the code above (as Step5Log.cpp does).
// =============================================================================================
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>
#define ORCA_BENCH_HAVE_CYCLES 1
#endif

namespace Rollback::BenchLog
{
namespace
{
u64 ReadTsc()
{
#ifdef ORCA_BENCH_HAVE_CYCLES
  return static_cast<u64>(__rdtsc());
#else
  return 0;
#endif
}
}  // namespace

u64 ThreadCycles()
{
#ifdef ORCA_BENCH_HAVE_CYCLES
  ULONG64 cycles = 0;
  if (!QueryThreadCycleTime(GetCurrentThread(), &cycles))
    return 0;
  return static_cast<u64>(cycles);
#else
  return 0;
#endif
}
}  // namespace Rollback::BenchLog
