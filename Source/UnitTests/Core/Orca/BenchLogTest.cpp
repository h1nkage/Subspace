// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The one-copy rollback benchmark's log (Core/Rollback/BenchLog): its pure part, with made-up
// samples. Nothing here starts the emulator, reads a clock or the environment, or prints a line.
//
//   OrcaBenchSwitch:  ParseSwitch (ORCA_TEST_BENCH_ROLLBACK and ORCA_TEST_BENCH_RECORDS).
//   OrcaBenchStats:   Median and Percentile.
//   OrcaBenchLines:   the exact text of each "S5 bench ... v1:" line, and the 16.7 ms edge.
//   OrcaBenchVerdict: every SelfVerdict reason.
//   OrcaBenchStore:   Store (which sample goes where, and the nine end lines in order).
//
// The made-up TSC rate is 2000 MHz, so 2000 thread cycles are one microsecond of CPU time.

#include <array>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Rollback/BenchLog.h"

namespace
{
namespace BL = Rollback::BenchLog;

constexpr double TSC_MHZ = 2000.0;

// A sample of `wall_us` microseconds of wall time, `cpu_us` of CPU time, `busy_kcyc` thousand
// emulated busy cycles.
BL::Sample Make(s64 wall_us, u64 cpu_us, u64 busy_kcyc)
{
  BL::Sample sample;
  sample.wall_ns = wall_us * 1000;
  sample.thread_cycles = cpu_us * 2000;
  sample.busy_cycles = busy_kcyc * 1000;
  return sample;
}

BL::EndInfo GoodEnd()
{
  BL::EndInfo info{};
  info.records = 3600;
  info.rollbacks = 3400;
  info.skipped = {{10, 120, 40, 20, 10}};
  info.check_sum = 0x0123456789abcdefull;
  info.checks_hash = 0xffull;
  info.gameplay_sum = 0xfedcba9876543210ull;
  info.same = 22;
  info.judged = 22;
  info.disturbed = false;
  return info;
}

bool StartsWith(const std::string& text, const std::string& start)
{
  return text.compare(0, start.size(), start) == 0;
}

// ---------------------------------------------------------------------------------------------
// ParseSwitch
// ---------------------------------------------------------------------------------------------

TEST(OrcaBenchSwitch, DepthAlone)
{
  const std::optional<BL::Config> c = BL::ParseSwitch("2", "");
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->depth, 2);
  EXPECT_EQ(c->every, 1);
  EXPECT_EQ(c->stop_record, 0);
}

TEST(OrcaBenchSwitch, DepthEveryRecords)
{
  const std::optional<BL::Config> c = BL::ParseSwitch("3,4", "3600");
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->depth, 3);
  EXPECT_EQ(c->every, 4);
  EXPECT_EQ(c->stop_record, 3600);
}

TEST(OrcaBenchSwitch, TheEdges)
{
  // Depth 0 is the plain run; 7 is the deepest.
  ASSERT_TRUE(BL::ParseSwitch("0", "").has_value());
  EXPECT_EQ(BL::ParseSwitch("0", "")->depth, 0);
  ASSERT_TRUE(BL::ParseSwitch("7", "0").has_value());
  EXPECT_EQ(BL::ParseSwitch("7", "0")->depth, 7);
  EXPECT_EQ(BL::ParseSwitch("7", "0")->stop_record, 0);
  EXPECT_FALSE(BL::ParseSwitch("8", "").has_value());
  // every 0 is the save-only run: region mode and a save on every frame, no forced rollback.
  ASSERT_TRUE(BL::ParseSwitch("1,0", "").has_value());
  EXPECT_EQ(BL::ParseSwitch("1,0", "")->depth, 1);
  EXPECT_EQ(BL::ParseSwitch("1,0", "")->every, 0);
  ASSERT_TRUE(BL::ParseSwitch("1,1", "").has_value());
  EXPECT_EQ(BL::ParseSwitch("1,600", "")->every, 600);
}

TEST(OrcaBenchSwitch, OffAndBadText)
{
  EXPECT_FALSE(BL::ParseSwitch("", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("", "3600").has_value());  // the records switch alone is off
  EXPECT_FALSE(BL::ParseSwitch("-1", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("+1", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("two", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2 ", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch(" 2", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2,", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch(",2", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2,3,4", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2.5", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("99999999999999999999", "").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2", "-5").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2", "all").has_value());
  EXPECT_FALSE(BL::ParseSwitch("2", "36 00").has_value());
}

// ---------------------------------------------------------------------------------------------
// Median and Percentile
// ---------------------------------------------------------------------------------------------

TEST(OrcaBenchStats, Median)
{
  EXPECT_DOUBLE_EQ(BL::Median({}), 0.0);
  EXPECT_DOUBLE_EQ(BL::Median({7.0}), 7.0);
  EXPECT_DOUBLE_EQ(BL::Median({3.0, 1.0, 2.0}), 2.0);       // not in order
  EXPECT_DOUBLE_EQ(BL::Median({4.0, 1.0, 3.0, 2.0}), 2.5);  // even: the two middle ones' mean
  // One huge value does not move it (why the benchmark prints medians).
  EXPECT_DOUBLE_EQ(BL::Median({5.0, 5.0, 5.0, 5.0, 900.0}), 5.0);
}

TEST(OrcaBenchStats, PercentileIsTheNearestRank)
{
  EXPECT_DOUBLE_EQ(BL::Percentile({}, 90), 0.0);
  EXPECT_DOUBLE_EQ(BL::Percentile({7.0}, 90), 7.0);
  std::vector<double> ten;
  for (int i = 10; i >= 1; --i)
    ten.push_back(i);
  EXPECT_DOUBLE_EQ(BL::Percentile(ten, 90), 9.0);    // place ceil(9.0) = 9
  EXPECT_DOUBLE_EQ(BL::Percentile(ten, 99), 10.0);   // place ceil(9.9) = 10
  EXPECT_DOUBLE_EQ(BL::Percentile(ten, 100), 10.0);
  EXPECT_DOUBLE_EQ(BL::Percentile(ten, 50), 5.0);    // place 5 (Median gives 5.5)
  EXPECT_DOUBLE_EQ(BL::Percentile(ten, 1), 1.0);
  std::vector<double> hundred;
  for (int i = 1; i <= 100; ++i)
    hundred.push_back(i);
  EXPECT_DOUBLE_EQ(BL::Percentile(hundred, 90), 90.0);
  EXPECT_DOUBLE_EQ(BL::Percentile(hundred, 99), 99.0);
  std::vector<double> eleven;
  for (int i = 1; i <= 11; ++i)
    eleven.push_back(i);
  EXPECT_DOUBLE_EQ(BL::Percentile(eleven, 90), 10.0);  // place ceil(9.9) = 10
}

// ---------------------------------------------------------------------------------------------
// The lines
// ---------------------------------------------------------------------------------------------

TEST(OrcaBenchLines, Names)
{
  EXPECT_STREQ(BL::PassName(BL::Pass::Plain), "plain");
  EXPECT_STREQ(BL::PassName(BL::Pass::Live), "live");
  EXPECT_STREQ(BL::PassName(BL::Pass::Hidden), "hidden");
  EXPECT_STREQ(BL::PassName(BL::Pass::Final), "final");
  EXPECT_STREQ(BL::PassName(BL::Pass::Count), "unknown");
  EXPECT_STREQ(BL::PartName(BL::Part::Save), "save");
  EXPECT_STREQ(BL::PartName(BL::Part::Load), "load");
  EXPECT_STREQ(BL::PartName(BL::Part::Count), "unknown");
}

TEST(OrcaBenchLines, Header)
{
  BL::Config config;
  config.depth = 2;
  config.every = 1;
  config.stop_record = 3600;
  EXPECT_EQ(BL::HeaderText(config, "Doubles0(Ike)-Doubles1(Zelda)-12-24-2026-1305.sse", 6881,
                           2394.56, "ORCA_GAMEPLAY_ROLLBACK=1, ORCA_TEST_BENCH_ROLLBACK=2", false),
            "S5 bench header v1: sse=Doubles0(Ike)-Doubles1(Zelda)-12-24-2026-1305.sse "
            "records=6881 depth=2 every=1 ring=9 stop_record=3600 tsc_mhz=2394.6 "
            "switches=ORCA_GAMEPLAY_ROLLBACK=1,ORCA_TEST_BENCH_ROLLBACK=2 read_hold=off "
            "dual_core=0 snapshot_every=1");
}

TEST(OrcaBenchLines, HeaderOfTheSaveOnlyRun)
{
  // every 0: a ring and a save on every frame, as a depth run; dual core is named.
  BL::Config config;
  config.depth = 1;
  config.every = 0;
  config.stop_record = 3600;
  EXPECT_EQ(BL::HeaderText(config, "a.sse", 6881, 2000.0, "", true),
            "S5 bench header v1: sse=a.sse records=6881 depth=1 every=0 ring=9 "
            "stop_record=3600 tsc_mhz=2000.0 switches=none read_hold=off dual_core=1 "
            "snapshot_every=1");
}

TEST(OrcaBenchLines, HeaderOfThePlainRun)
{
  // Depth 0 makes no ring; a space in a value becomes "_"; no switches and no TSC rate.
  BL::Config config;
  EXPECT_EQ(BL::HeaderText(config, "my fight.sse", 100, 0.0, "", false),
            "S5 bench header v1: sse=my_fight.sse records=100 depth=0 every=1 ring=0 "
            "stop_record=0 tsc_mhz=0.0 switches=none read_hold=off dual_core=0 "
            "snapshot_every=0");
}

TEST(OrcaBenchLines, Pass)
{
  // Wall 1..10 ms, CPU half of it, busy 2 Mcyc per ms; not in order.
  std::vector<BL::Sample> samples;
  for (const int i : {7, 1, 10, 4, 2, 9, 3, 8, 5, 6})
    samples.push_back(Make(i * 1000, static_cast<u64>(i) * 500, static_cast<u64>(i) * 2000));
  EXPECT_EQ(BL::PassText(2, BL::Pass::Hidden, samples, TSC_MHZ),
            "S5 bench pass v1: depth=2 kind=hidden n=10 wall_ms_med=5.500 wall_ms_p90=9.000 "
            "wall_ms_p99=10.000 wall_ms_max=10.000 cpu_ms_med=2.750 cpu_ms_p90=4.500 "
            "busy_mcyc_med=11.000 busy_mcyc_p90=18.000");
}

TEST(OrcaBenchLines, EachKeyOverItsOwnValues)
{
  // The slowest pass by the clock is the cheapest in CPU time and in cycles.
  const std::vector<BL::Sample> samples = {Make(1000, 9000, 30000), Make(2000, 5000, 20000),
                                           Make(3000, 1000, 10000)};
  EXPECT_EQ(BL::PassText(1, BL::Pass::Final, samples, TSC_MHZ),
            "S5 bench pass v1: depth=1 kind=final n=3 wall_ms_med=2.000 wall_ms_p90=3.000 "
            "wall_ms_p99=3.000 wall_ms_max=3.000 cpu_ms_med=5.000 cpu_ms_p90=9.000 "
            "busy_mcyc_med=20.000 busy_mcyc_p90=30.000");
}

TEST(OrcaBenchLines, PassWithNoSamples)
{
  EXPECT_EQ(BL::PassText(0, BL::Pass::Plain, {}, TSC_MHZ),
            "S5 bench pass v1: depth=0 kind=plain n=0 wall_ms_med=0.000 wall_ms_p90=0.000 "
            "wall_ms_p99=0.000 wall_ms_max=0.000 cpu_ms_med=0.000 cpu_ms_p90=0.000 "
            "busy_mcyc_med=0.000 busy_mcyc_p90=0.000");
}

TEST(OrcaBenchLines, NoTscRateGivesNoCpuTime)
{
  const std::vector<BL::Sample> samples = {Make(4000, 3000, 8000)};
  EXPECT_EQ(BL::PassText(3, BL::Pass::Live, samples, 0.0),
            "S5 bench pass v1: depth=3 kind=live n=1 wall_ms_med=4.000 wall_ms_p90=4.000 "
            "wall_ms_p99=4.000 wall_ms_max=4.000 cpu_ms_med=0.000 cpu_ms_p90=0.000 "
            "busy_mcyc_med=8.000 busy_mcyc_p90=8.000");
}

TEST(OrcaBenchLines, Part)
{
  const std::vector<BL::Sample> samples = {Make(2200, 1000, 0), Make(2400, 3000, 0),
                                           Make(2300, 2000, 0)};
  EXPECT_EQ(BL::PartText(3, BL::Part::Load, samples, TSC_MHZ),
            "S5 bench part v1: depth=3 kind=load n=3 wall_ms_med=2.300 wall_ms_p90=2.400 "
            "wall_ms_p99=2.400 wall_ms_max=2.400 cpu_ms_med=2.000");
  EXPECT_EQ(BL::PartText(1, BL::Part::Save, {}, TSC_MHZ),
            "S5 bench part v1: depth=1 kind=save n=0 wall_ms_med=0.000 wall_ms_p90=0.000 "
            "wall_ms_p99=0.000 wall_ms_max=0.000 cpu_ms_med=0.000");
}

TEST(OrcaBenchLines, FrameAndThe167Edge)
{
  // 16.7 ms is not late; one nanosecond more is.
  std::vector<BL::Sample> samples = {Make(16700, 1000, 10000), Make(16700, 2000, 20000),
                                     Make(20000, 3000, 30000), Make(5000, 4000, 40000)};
  samples[1].wall_ns += 1;
  EXPECT_EQ(BL::FrameText(1, true, samples, TSC_MHZ),
            "S5 bench frame v1: depth=1 kind=rollback n=4 work_ms_med=16.700 work_ms_p90=20.000 "
            "work_ms_p99=20.000 work_ms_max=20.000 cpu_ms_med=2.500 busy_mcyc_med=25.000 late=2 "
            "late_pct=50.00");
}

TEST(OrcaBenchLines, FrameLateCounts)
{
  const std::vector<BL::Sample> on_the_edge = {Make(16700, 0, 0)};
  EXPECT_EQ(BL::FrameText(2, false, on_the_edge, TSC_MHZ),
            "S5 bench frame v1: depth=2 kind=normal n=1 work_ms_med=16.700 work_ms_p90=16.700 "
            "work_ms_p99=16.700 work_ms_max=16.700 cpu_ms_med=0.000 busy_mcyc_med=0.000 late=0 "
            "late_pct=0.00");
  // One late frame in three: 33.33 %.
  const std::vector<BL::Sample> one_in_three = {Make(7000, 0, 0), Make(8000, 0, 0),
                                                Make(16701, 0, 0)};
  EXPECT_EQ(BL::FrameText(2, false, one_in_three, TSC_MHZ),
            "S5 bench frame v1: depth=2 kind=normal n=3 work_ms_med=8.000 work_ms_p90=16.701 "
            "work_ms_p99=16.701 work_ms_max=16.701 cpu_ms_med=0.000 busy_mcyc_med=0.000 late=1 "
            "late_pct=33.33");
  EXPECT_EQ(BL::FrameText(0, false, {}, TSC_MHZ),
            "S5 bench frame v1: depth=0 kind=normal n=0 work_ms_med=0.000 work_ms_p90=0.000 "
            "work_ms_p99=0.000 work_ms_max=0.000 cpu_ms_med=0.000 busy_mcyc_med=0.000 late=0 "
            "late_pct=0.00");
}

TEST(OrcaBenchLines, End)
{
  EXPECT_EQ(BL::EndText(2, GoodEnd(), "ok"),
            "S5 bench end v1: depth=2 records=3600 rollbacks=3400 skipped=200 skip_guard=10 "
            "skip_warm=120 skip_io=40 skip_chunk=20 skip_pause=10 check_sum=0123456789abcdef "
            "checks_hash=00000000000000ff gameplay_sum=fedcba9876543210 same=22 judged=22 "
            "disturbed=0 self=ok");
  BL::EndInfo bad = GoodEnd();
  bad.same = 21;
  bad.disturbed = true;
  bad.skipped = {{0, 0, 0, 0, 0}};
  EXPECT_EQ(BL::EndText(0, bad, "void:checks_differ"),
            "S5 bench end v1: depth=0 records=3600 rollbacks=3400 skipped=0 skip_guard=0 "
            "skip_warm=0 skip_io=0 skip_chunk=0 skip_pause=0 check_sum=0123456789abcdef "
            "checks_hash=00000000000000ff gameplay_sum=fedcba9876543210 same=21 judged=22 "
            "disturbed=1 self=void:checks_differ");
}

// ---------------------------------------------------------------------------------------------
// SelfVerdict
// ---------------------------------------------------------------------------------------------

TEST(OrcaBenchVerdict, Ok)
{
  // 200 skipped of 3600 frames is under a tenth.
  EXPECT_EQ(BL::SelfVerdict(GoodEnd(), 3600), "ok");
}

TEST(OrcaBenchVerdict, NoFrames)
{
  EXPECT_EQ(BL::SelfVerdict(GoodEnd(), 0), "void:no_frames");
}

TEST(OrcaBenchVerdict, NoChecks)
{
  BL::EndInfo info = GoodEnd();
  info.judged = 0;
  info.same = 0;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:no_checks");
}

TEST(OrcaBenchVerdict, ChecksDiffer)
{
  BL::EndInfo info = GoodEnd();
  info.same = 21;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:checks_differ");
  info.same = 0;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:checks_differ");
}

TEST(OrcaBenchVerdict, Disturbed)
{
  BL::EndInfo info = GoodEnd();
  info.disturbed = true;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:disturbed");
}

TEST(OrcaBenchVerdict, SkippedOverATenth)
{
  BL::EndInfo info = GoodEnd();
  info.skipped = {{100, 120, 100, 30, 10}};  // 360: a tenth exactly, still ok
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "ok");
  info.skipped = {{100, 120, 100, 30, 11}};  // 361
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:skipped");
  info.skipped = {{0, 0, 0, 0, 0}};
  EXPECT_EQ(BL::SelfVerdict(info, 1), "ok");
}

TEST(OrcaBenchVerdict, TheFirstReasonWins)
{
  BL::EndInfo info = GoodEnd();
  info.judged = 0;
  info.same = 0;
  info.disturbed = true;
  info.skipped = {{9000, 0, 0, 0, 0}};
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:no_checks");
  info.judged = 22;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:checks_differ");
  info.same = 22;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:disturbed");
  info.disturbed = false;
  EXPECT_EQ(BL::SelfVerdict(info, 3600), "void:skipped");
}

// ---------------------------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------------------------

TEST(OrcaBenchStore, WhereASampleGoes)
{
  BL::Store store;
  store.Reserve(100, 2);
  EXPECT_EQ(store.Frames(), 0u);
  store.AddPass(BL::Pass::Live, Make(5000, 0, 0));
  store.AddPass(BL::Pass::Hidden, Make(3000, 0, 0));
  store.AddPass(BL::Pass::Hidden, Make(3100, 0, 0));
  store.AddPass(BL::Pass::Final, Make(4000, 0, 0));
  store.AddPass(BL::Pass::Count, Make(1, 0, 0));  // not a kind: dropped
  store.AddPart(BL::Part::Save, Make(100, 0, 0));
  store.AddPart(BL::Part::Load, Make(2200, 0, 0));
  store.AddPart(BL::Part::Count, Make(1, 0, 0));  // dropped
  store.AddFrame(Make(7000, 0, 0), 0);            // no re-run pass: a normal frame
  store.AddFrame(Make(15000, 0, 0), 2);           // a rollback frame
  store.AddFrame(Make(11000, 0, 0), 1);
  EXPECT_EQ(store.Passes(BL::Pass::Plain).size(), 0u);
  EXPECT_EQ(store.Passes(BL::Pass::Live).size(), 1u);
  EXPECT_EQ(store.Passes(BL::Pass::Hidden).size(), 2u);
  EXPECT_EQ(store.Passes(BL::Pass::Final).size(), 1u);
  EXPECT_EQ(store.Passes(BL::Pass::Count).size(), 0u);
  EXPECT_EQ(store.Parts(BL::Part::Save).size(), 1u);
  EXPECT_EQ(store.Parts(BL::Part::Load).size(), 1u);
  EXPECT_EQ(store.Parts(BL::Part::Count).size(), 0u);
  EXPECT_EQ(store.FrameSamples(false).size(), 1u);
  EXPECT_EQ(store.FrameSamples(true).size(), 2u);
  EXPECT_EQ(store.Frames(), 3u);
  EXPECT_EQ(store.Passes(BL::Pass::Hidden)[1].wall_ns, 3100000);
}

TEST(OrcaBenchStore, TheNineEndLines)
{
  BL::Store store;
  store.AddPass(BL::Pass::Live, Make(5000, 4000, 9000));
  store.AddPass(BL::Pass::Final, Make(4000, 3000, 8000));
  store.AddPart(BL::Part::Save, Make(100, 100, 0));
  store.AddPart(BL::Part::Load, Make(2200, 2000, 0));
  store.AddFrame(Make(11000, 9000, 17000), 1);
  BL::EndInfo info = GoodEnd();
  info.records = 1;
  info.rollbacks = 1;
  info.skipped = {{0, 0, 0, 0, 0}};
  const std::vector<std::string> lines = store.EndLines(1, TSC_MHZ, info);
  ASSERT_EQ(lines.size(), 9u);
  EXPECT_TRUE(StartsWith(lines[0], "S5 bench pass v1: depth=1 kind=plain n=0 "));
  EXPECT_EQ(lines[1], BL::PassText(1, BL::Pass::Live, store.Passes(BL::Pass::Live), TSC_MHZ));
  EXPECT_TRUE(StartsWith(lines[1], "S5 bench pass v1: depth=1 kind=live n=1 wall_ms_med=5.000 "));
  EXPECT_TRUE(StartsWith(lines[2], "S5 bench pass v1: depth=1 kind=hidden n=0 "));
  EXPECT_TRUE(StartsWith(lines[3], "S5 bench pass v1: depth=1 kind=final n=1 wall_ms_med=4.000 "));
  EXPECT_TRUE(StartsWith(lines[4], "S5 bench part v1: depth=1 kind=save n=1 wall_ms_med=0.100 "));
  EXPECT_TRUE(StartsWith(lines[5], "S5 bench part v1: depth=1 kind=load n=1 wall_ms_med=2.200 "));
  EXPECT_EQ(lines[6],
            "S5 bench frame v1: depth=1 kind=rollback n=1 work_ms_med=11.000 work_ms_p90=11.000 "
            "work_ms_p99=11.000 work_ms_max=11.000 cpu_ms_med=9.000 busy_mcyc_med=17.000 late=0 "
            "late_pct=0.00");
  EXPECT_TRUE(StartsWith(lines[7], "S5 bench frame v1: depth=1 kind=normal n=0 "));
  EXPECT_EQ(lines[8], BL::EndText(1, info, "ok"));

  // The end line carries the verdict of this store's own frame count.
  info.disturbed = true;
  EXPECT_EQ(store.EndLines(1, TSC_MHZ, info)[8], BL::EndText(1, info, "void:disturbed"));
  BL::Store empty;
  info.disturbed = false;
  EXPECT_EQ(empty.EndLines(1, TSC_MHZ, info)[8], BL::EndText(1, info, "void:no_frames"));
}
}  // namespace
