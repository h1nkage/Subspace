// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Step 5 measurement logging (Core/Rollback/Step5Log): the three pure accounts, driven with
// made-up times. Nothing here starts the emulator or reads a clock.
//
//   OrcaStep5Frames: FrameAccount (the span tiling of one shown frame, tags, classes).
//   OrcaStep5Input:  InputAccount (presses at the adapter against the reads the session kept).
//   OrcaStep5Flicks: FlickAccount (main stick X flicks against the kept samples).
//   OrcaStep5Parts:  the named totals' names and text, and the fixed loop behind spin_ns (S5
//   round 2; pure: no fight is open here, so AddPart takes nothing).
//
// The adapter thread's side (GCAdapter::PressWatch) is played by FakePad below, which follows the
// ring rule written in Step5Log.h: the entry with number k sits at index (k - 1) % ring size.
//   OrcaStep5Adapter: GCAdapter's own writing of that watch (its ...ForTests helpers), against the
//   same ring rule. No adapter is opened.
//
// How a read becomes "kept" in these tests: ReadSample::stored is the session's store count BEFORE
// the read is offered, so a read was kept when the NEXT read (or End) carries a larger count.

#include <array>
#include <cstddef>
#include <string>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Rollback/Step5Log.h"
#include "InputCommon/GCAdapter.h"
#include "InputCommon/GCPadStatus.h"

namespace
{
namespace S5 = Rollback::Step5;

constexpr s64 US = 1000;
constexpr s64 MS = 1000000;
constexpr std::size_t BIT_A = 8;  // the A button's bit in the pad's button word

// A time, `ms` after an arbitrary start that is not zero (a zero press time means "not known").
constexpr s64 At(s64 ms)
{
  return (1000 + ms) * MS;
}

// ---------------------------------------------------------------------------------------------
// FrameAccount
// ---------------------------------------------------------------------------------------------

// One main loop: the three stamps of a pass, with counters that only grow.
struct Loop
{
  S5::FrameAccount acct;
  S5::Counters c;
  s64 t = At(0);

  void Top() { acct.LoopTop(t, c); }
  void Begin(bool live, bool in_play = true) { acct.BoundaryBegin(t, live, in_play, c); }
  bool End() { return acct.BoundaryEnd(t, c); }
  // A whole live pass: `guest_ns` of game code, a loop top, at once the boundary, which takes
  // `boundary_ns`. Returns whether a shown frame was closed.
  bool Pass(s64 guest_ns, s64 boundary_ns)
  {
    t += guest_ns;
    Top();
    Begin(true);
    t += boundary_ns;
    return End();
  }
};

// Plan test 1: L, T0, T2, L, T0 (live) with known counter steps.
TEST(OrcaStep5Frames, TilingPartsEqualTheInputsAndAddUpToWork)
{
  Loop d;
  d.Top();
  d.Begin(true);
  // The boundary: 2.3 ms on the clock, 0.3 ms of it waiting for the other player.
  d.t += 2300 * US;
  d.c.peerwait_ns += 300 * US;
  d.c.session_ns += 1500 * US;
  d.c.save_ns += 700 * US;
  EXPECT_FALSE(d.End());  // the first boundary opens a frame, it closes none
  EXPECT_EQ(d.acct.Shown(), 0u);
  // The live guest span: 15 ms on the clock, 8 ms of it the pacing sleep.
  d.t += 15 * MS;
  d.c.sleep_ns += 8 * MS;
  d.c.hook_ns += 100 * US;
  d.c.jit_ns += 200 * US;
  d.c.sound_ns += 400 * US;
  d.c.cow_ns += 50 * US;
  d.c.gpuwait_ns += 250 * US;
  d.c.ticks += 1000000;
  d.c.idle_ticks += 400000;
  d.Top();
  d.t += 60 * US;  // loop-top host code
  d.Begin(true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.ns[S5::P_INTERVAL], 17360 * US);
  EXPECT_EQ(f.ns[S5::P_SLEEP], 8 * MS);
  EXPECT_EQ(f.ns[S5::P_PEERWAIT], 300 * US);
  EXPECT_EQ(f.ns[S5::P_IO], s64{0});
  EXPECT_EQ(f.ns[S5::P_LOOPTOP], 60 * US);
  // The peer wait is taken out of the boundary, the sleep out of the guest span.
  EXPECT_EQ(f.ns[S5::P_BOUNDARY], 2 * MS);
  EXPECT_EQ(f.ns[S5::P_SESSION], 1500 * US);
  EXPECT_EQ(f.ns[S5::P_SAVE], 700 * US);
  EXPECT_EQ(f.ns[S5::P_LOAD], s64{0});
  EXPECT_EQ(f.ns[S5::P_SESSION_OTHER], 800 * US);
  EXPECT_EQ(f.ns[S5::P_BOUNDARY_OTHER], 500 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_GUEST], s64{0});
  EXPECT_EQ(f.ns[S5::P_GAME], 7 * MS);
  EXPECT_EQ(f.ns[S5::P_HOOK], 100 * US);
  EXPECT_EQ(f.ns[S5::P_JIT], 200 * US);
  EXPECT_EQ(f.ns[S5::P_SOUND], 400 * US);
  EXPECT_EQ(f.ns[S5::P_COW], 50 * US);
  EXPECT_EQ(f.ns[S5::P_GPUWAIT], 250 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST], 6 * MS);
  EXPECT_EQ(f.ns[S5::P_TO_LIVE], 2 * MS);
  EXPECT_EQ(f.ns[S5::P_WORK], 9060 * US);
  // The two ways to work.
  EXPECT_EQ(f.ns[S5::P_WORK], f.ns[S5::P_INTERVAL] - f.ns[S5::P_SLEEP] - f.ns[S5::P_PEERWAIT]);
  EXPECT_EQ(f.ns[S5::P_WORK], f.ns[S5::P_LOOPTOP] + f.ns[S5::P_BOUNDARY] +
                                  f.ns[S5::P_RERUN_GUEST] + f.ns[S5::P_GAME]);
  EXPECT_EQ(f.ns[S5::P_GAME], f.ns[S5::P_HOOK] + f.ns[S5::P_JIT] + f.ns[S5::P_SOUND] +
                                  f.ns[S5::P_COW] + f.ns[S5::P_GPUWAIT] + f.ns[S5::P_GUEST]);
  EXPECT_EQ(f.busy_cycles, 600000u);
  EXPECT_EQ(f.passes, 0u);
  EXPECT_EQ(f.tags, 0u);
  EXPECT_EQ(f.clamped, 0u);
  EXPECT_TRUE(f.in_play);

  EXPECT_EQ(d.acct.Shown(), 1u);
  EXPECT_EQ(d.acct.InPlay(), 1u);
  EXPECT_EQ(d.acct.InPlayIntervalNs(), 17360 * US);
  const S5::FrameBucket& b = d.acct.Clean(0);
  EXPECT_EQ(b.n, 1u);
  EXPECT_EQ(b.sum_ns[S5::P_WORK], 9060 * US);
  EXPECT_EQ(b.work_max_ns, 9060 * US);
  EXPECT_EQ(b.late, 0u);
  EXPECT_EQ(b.off4, 0u);
  EXPECT_EQ(b.peer_n, 0u);  // a wait under 1 ms is not counted
  EXPECT_EQ(b.busy_cycles, 600000u);
  EXPECT_EQ(b.work_hist[S5::HistClass(9060 * US)], 1u);
  EXPECT_EQ(b.guest_hist[S5::HistClass(6 * MS)], 1u);
  EXPECT_EQ(d.acct.Tagged().n, 0u);
  EXPECT_EQ(d.acct.NotPlay().n, 0u);
}

TEST(OrcaStep5Frames, AFrameOpenedOutsidePlayIsNotInAnyPlayNumber)
{
  Loop d;
  d.Top();
  d.Begin(true, false);
  d.t += 1 * MS;
  d.End();
  d.t += 5 * MS;
  d.Top();
  d.Begin(true, true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());
  EXPECT_EQ(d.acct.Shown(), 1u);
  EXPECT_EQ(d.acct.InPlay(), 0u);
  EXPECT_EQ(d.acct.NotPlay().n, 1u);
  EXPECT_EQ(d.acct.Clean(0).n, 0u);
  // The next frame was opened in play.
  d.t += 5 * MS;
  d.Top();
  d.Begin(true, true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());
  EXPECT_EQ(d.acct.InPlay(), 1u);
  EXPECT_EQ(d.acct.Clean(0).n, 1u);
}

// Plan test 2: a rollback of depth 2 (three boundaries, two re-run guest spans).
TEST(OrcaStep5Frames, RollbackOfDepthTwo)
{
  Loop d;
  d.Top();
  d.Begin(true);
  // The live boundary that finds the misprediction and loads.
  d.t += 3 * MS;
  d.c.session_ns += 2500 * US;
  d.c.load_ns += 2 * MS;
  d.c.loads += 1;
  EXPECT_FALSE(d.End());
  // Re-run frame 1.
  d.t += 6 * MS;
  d.c.jit_ns += 100 * US;
  d.Top();
  d.t += 50 * US;
  d.Begin(false);
  d.t += 1 * MS;
  d.c.session_ns += 800 * US;
  d.c.save_ns += 600 * US;
  EXPECT_FALSE(d.End());
  // Re-run frame 2.
  d.t += 7 * MS;
  d.Top();
  d.t += 50 * US;
  d.Begin(false);
  d.t += 1 * MS;
  d.c.session_ns += 800 * US;
  d.c.save_ns += 600 * US;
  EXPECT_FALSE(d.End());
  // The live frame's game code, then the next live boundary closes the shown frame.
  d.t += 6500 * US;
  d.Top();
  d.t += 50 * US;
  d.Begin(true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.passes, 2u);
  EXPECT_EQ(f.loads, 1u);
  EXPECT_EQ(f.ns[S5::P_RERUN_GUEST], 13 * MS);
  EXPECT_EQ(f.ns[S5::P_RERUN_JIT], 100 * US);
  EXPECT_EQ(f.ns[S5::P_JIT], s64{0});  // the re-run's compiling is not the live span's
  EXPECT_EQ(f.ns[S5::P_GAME], 6500 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST], 6500 * US);
  EXPECT_EQ(f.ns[S5::P_LOOPTOP], 150 * US);
  EXPECT_EQ(f.ns[S5::P_BOUNDARY], 5 * MS);
  EXPECT_EQ(f.ns[S5::P_SESSION], 4100 * US);
  EXPECT_EQ(f.ns[S5::P_SAVE], 1200 * US);
  EXPECT_EQ(f.ns[S5::P_LOAD], 2 * MS);
  EXPECT_EQ(f.ns[S5::P_SESSION_OTHER], 900 * US);
  EXPECT_EQ(f.ns[S5::P_BOUNDARY_OTHER], 900 * US);
  // To the end of the third boundary: two loop tops, three boundaries, two re-run spans.
  EXPECT_EQ(f.ns[S5::P_TO_LIVE], 18100 * US);
  EXPECT_EQ(f.ns[S5::P_WORK], 24650 * US);
  EXPECT_EQ(f.ns[S5::P_INTERVAL], 24650 * US);
  EXPECT_EQ(f.tags, 0u);

  EXPECT_EQ(S5::DepthClass(f.passes), 2u);
  EXPECT_EQ(d.acct.Clean(0).n, 0u);
  EXPECT_EQ(d.acct.Clean(1).n, 0u);
  const S5::FrameBucket& b = d.acct.Clean(2);
  EXPECT_EQ(b.n, 1u);
  EXPECT_EQ(b.passes, 2u);
  EXPECT_EQ(b.loads, 1u);
  EXPECT_EQ(b.late, 1u);
  EXPECT_EQ(b.off4, 1u);
  EXPECT_EQ(b.to_live_max_ns, 18100 * US);
  EXPECT_EQ(d.acct.PassesTotal(), 2u);
  EXPECT_EQ(d.acct.PlayByDepth(2), 1u);
  EXPECT_EQ(d.acct.PlayLateByDepth(2), 1u);
  EXPECT_EQ(d.acct.PlayByDepth(0), 0u);
}

// Plan test 3: L, L, L, T0.
TEST(OrcaStep5Frames, IoWaitPassesAreTaggedAndKeptOutOfClean)
{
  Loop d;
  d.Top();
  d.Begin(true);
  d.t += 1 * MS;
  d.End();
  d.t += 6 * MS;
  d.Top();  // an IO-wait pass starts here: no boundary follows it
  d.t += 5 * MS;
  d.Top();
  d.t += 7 * MS;
  d.Top();  // the pass that ends the wait
  d.t += 100 * US;
  d.Begin(true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.ns[S5::P_IO], 12 * MS);
  EXPECT_EQ(f.ns[S5::P_GAME], 6 * MS);
  EXPECT_EQ(f.ns[S5::P_LOOPTOP], 100 * US);
  EXPECT_EQ(f.ns[S5::P_WORK], 7100 * US);
  EXPECT_EQ(f.ns[S5::P_INTERVAL], 19100 * US);
  EXPECT_EQ(f.tags, static_cast<u32>(S5::TAG_IO));
  EXPECT_EQ(d.acct.InPlay(), 1u);
  EXPECT_EQ(d.acct.Tagged().n, 1u);
  EXPECT_EQ(d.acct.TaggedIoNs(), 12 * MS);
  EXPECT_EQ(d.acct.TagStats(0).n, 1u);
  EXPECT_EQ(d.acct.TagStats(0).work_ns, 7100 * US);
  for (std::size_t depth = 0; depth < S5::DEPTH_CLASSES; ++depth)
    EXPECT_EQ(d.acct.Clean(depth).n, 0u) << depth;

  // The frame after it has no wait: clean.
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().tags, 0u);
  EXPECT_EQ(d.acct.Last().ns[S5::P_IO], s64{0});
  EXPECT_EQ(d.acct.Clean(0).n, 1u);
  EXPECT_EQ(d.acct.Tagged().n, 1u);
}

TEST(OrcaStep5Frames, ATagGoesToTheFrameItWasSetIn)
{
  Loop d;
  d.Pass(0, 1 * MS);  // opens frame 1
  d.t += 3 * MS;
  d.acct.AddTag(S5::TAG_HOLD);  // in frame 1's game code
  d.t += 3 * MS;
  d.Top();
  d.Begin(true);
  d.acct.AddTag(S5::TAG_PRINT);  // inside the boundary that starts frame 2
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());
  EXPECT_EQ(d.acct.Last().tags, static_cast<u32>(S5::TAG_HOLD));
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().tags, static_cast<u32>(S5::TAG_PRINT));
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().tags, 0u);

  EXPECT_EQ(d.acct.Tagged().n, 2u);
  EXPECT_EQ(d.acct.TagStats(1).n, 1u);  // hold
  EXPECT_EQ(d.acct.TagStats(4).n, 1u);  // print
  EXPECT_EQ(d.acct.Clean(0).n, 1u);
}

TEST(OrcaStep5Frames, CompilingForAMillisecondAndASetHashRecordTagTheFrame)
{
  Loop d;
  d.Pass(0, 1 * MS);
  d.c.jit_ns += 1 * MS;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().tags, static_cast<u32>(S5::TAG_JIT));
  d.c.set_records += 1;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().tags, static_cast<u32>(S5::TAG_SETHASH));
  d.c.jit_ns += 999 * US;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().tags, 0u);
  EXPECT_EQ(d.acct.TagStats(3).n, 1u);  // jit
  EXPECT_EQ(d.acct.TagStats(2).n, 1u);  // sethash
}

// Plan test 4: the timers behind the counters can nest.
TEST(OrcaStep5Frames, OverlappingTimersClampTheGuestRemainderAtZero)
{
  Loop d;
  d.Pass(0, 1 * MS);
  d.c.sound_ns += 600 * US;
  d.c.cow_ns += 800 * US;
  EXPECT_TRUE(d.Pass(1 * MS, 1 * MS));

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.ns[S5::P_GAME], 1 * MS);
  EXPECT_EQ(f.ns[S5::P_GUEST], s64{0});
  EXPECT_EQ(f.clamped, 1u);
  for (std::size_t part = 0; part < S5::P_COUNT; ++part)
    EXPECT_GE(f.ns[part], s64{0}) << part;
  EXPECT_EQ(d.acct.Clean(0).clamped, 1u);
}

// Plan test 5.
TEST(OrcaStep5Frames, ClassEdges)
{
  EXPECT_EQ(S5::HistClass(0), 0u);
  EXPECT_EQ(S5::HistClass(1 * MS), 0u);
  EXPECT_EQ(S5::HistClass(1 * MS + 1), 1u);
  EXPECT_EQ(S5::HistClass(16700 * US), 12u);
  EXPECT_EQ(S5::HistClass(16710 * US), 13u);
  EXPECT_EQ(S5::HistClass(100 * MS), 17u);
  EXPECT_EQ(S5::HistClass(100 * MS + 1), 18u);
  EXPECT_EQ(S5::HIST_CLASSES, 19u);
  for (std::size_t i = 0; i < S5::HIST_EDGES.size(); ++i)
  {
    EXPECT_NEAR(S5::HIST_EDGES[i] * 1e6, static_cast<double>(S5::HIST_EDGES_NS[i]), 0.5) << i;
  }

  EXPECT_EQ(S5::DepthClass(0), 0u);
  EXPECT_EQ(S5::DepthClass(1), 1u);
  EXPECT_EQ(S5::DepthClass(2), 2u);
  EXPECT_EQ(S5::DepthClass(3), 3u);
  EXPECT_EQ(S5::DepthClass(4), 4u);
  EXPECT_EQ(S5::DepthClass(5), 4u);
  EXPECT_EQ(S5::DepthClass(6), 5u);
  EXPECT_EQ(S5::DepthClass(40), 5u);
}

TEST(OrcaStep5Frames, WorkOfExactly16Point7IsNotLate)
{
  Loop d;
  d.Pass(0, 1 * MS);
  EXPECT_TRUE(d.Pass(15700 * US, 1 * MS));  // work 16.7 ms
  EXPECT_EQ(d.acct.Last().ns[S5::P_WORK], 16700 * US);
  EXPECT_EQ(d.acct.Clean(0).late, 0u);
  EXPECT_TRUE(d.Pass(15710 * US, 1 * MS));  // work 16.71 ms
  EXPECT_EQ(d.acct.Last().ns[S5::P_WORK], 16710 * US);
  const S5::FrameBucket& b = d.acct.Clean(0);
  EXPECT_EQ(b.n, 2u);
  EXPECT_EQ(b.late, 1u);
  EXPECT_EQ(b.work_hist[12], 1u);
  EXPECT_EQ(b.work_hist[13], 1u);
  EXPECT_EQ(d.acct.PlayLateByDepth(0), 1u);
}

// s5m-plan L2: draw command reading on the CPU thread (Counters::gpu_ns) is shown inside guest;
// guest itself and the parts that add up to game keep their meaning.
TEST(OrcaStep5Frames, FifoReadingIsInsideGuestAndChangesNoOtherPart)
{
  Loop d;
  d.Pass(0, 1 * MS);
  d.c.sound_ns += 400 * US;
  d.c.gpu_ns += 900 * US;
  EXPECT_TRUE(d.Pass(7 * MS, 1 * MS));

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.ns[S5::P_GAME], 7 * MS);
  EXPECT_EQ(f.ns[S5::P_GUEST], 6600 * US);
  EXPECT_EQ(f.ns[S5::P_FIFO], 900 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST_LESS_FIFO], 5700 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST], f.ns[S5::P_FIFO] + f.ns[S5::P_GUEST_LESS_FIFO]);
  EXPECT_EQ(f.ns[S5::P_GAME], f.ns[S5::P_HOOK] + f.ns[S5::P_JIT] + f.ns[S5::P_SOUND] +
                                  f.ns[S5::P_COW] + f.ns[S5::P_GPUWAIT] + f.ns[S5::P_GUEST]);
  EXPECT_EQ(f.ns[S5::P_WORK], 8 * MS);
  EXPECT_EQ(f.ns[S5::P_RERUN_FIFO], s64{0});
  EXPECT_EQ(f.clamped, 0u);
  const S5::FrameBucket& b = d.acct.Clean(0);
  EXPECT_EQ(b.sum_ns[S5::P_FIFO], 900 * US);
  EXPECT_EQ(b.sum_ns[S5::P_GUEST_LESS_FIFO], 5700 * US);
}

// The Gpu timer can hold a wait that gpuwait holds too: the remainder stops at 0 and, unlike the
// guest remainder, is not counted in `clamped`. S5 round 2 (C3): fifo is inside guest, so it is
// capped at guest; fifo + guest_less_fifo = guest always.
TEST(OrcaStep5Frames, FifoOverGuestStopsAtZeroAndIsNotCountedAsClamped)
{
  Loop d;
  d.Pass(0, 1 * MS);
  d.c.sound_ns += 600 * US;
  d.c.gpu_ns += 2 * MS;
  EXPECT_TRUE(d.Pass(1 * MS, 1 * MS));

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.ns[S5::P_GUEST], 400 * US);
  EXPECT_EQ(f.ns[S5::P_FIFO], 400 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST_LESS_FIFO], s64{0});
  EXPECT_EQ(f.ns[S5::P_GUEST], f.ns[S5::P_FIFO] + f.ns[S5::P_GUEST_LESS_FIFO]);
  EXPECT_EQ(f.clamped, 0u);
  EXPECT_EQ(d.acct.Clean(0).clamped, 0u);
  EXPECT_EQ(d.acct.Clean(0).sum_ns[S5::P_FIFO], 400 * US);
}

// S5 round 2 (C3): the same cap in a re-run span: rerun_fifo is inside rerun_code.
TEST(OrcaStep5Frames, RerunFifoOverRerunCodeIsCappedAtRerunCode)
{
  Loop d;
  d.Top();
  d.Begin(true);
  d.t += 3 * MS;
  d.c.session_ns += 2500 * US;
  d.c.load_ns += 2 * MS;
  d.c.loads += 1;
  EXPECT_FALSE(d.End());
  // The re-run frame: 2 ms of game code, 600 us of it sound; the Gpu timer says 5 ms.
  d.t += 2 * MS;
  d.c.sound_ns += 600 * US;
  d.c.gpu_ns += 5 * MS;
  d.Top();
  d.Begin(false);
  d.t += 1 * MS;
  EXPECT_FALSE(d.End());
  // The live frame: 7 ms, fifo 800 us (under guest: not capped).
  d.t += 7 * MS;
  d.c.gpu_ns += 800 * US;
  d.Top();
  d.Begin(true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.passes, 1u);
  EXPECT_EQ(f.ns[S5::P_RERUN_GUEST], 2 * MS);
  EXPECT_EQ(f.ns[S5::P_RERUN_CODE], 1400 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_FIFO], 1400 * US);
  EXPECT_EQ(f.ns[S5::P_FIFO], 800 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST], 7 * MS);
  EXPECT_EQ(f.ns[S5::P_GUEST_LESS_FIFO], 6200 * US);
  EXPECT_EQ(f.clamped, 0u);
}

// S5 round 2 (A7): the frames inside which a desync checksum was made (about one a second) are
// counted in their bucket, with their work and how many were late. They get no tag and stay in
// every other number.
TEST(OrcaStep5Frames, ChecksumFramesAreCountedAndStayClean)
{
  Loop d;
  d.Pass(0, 1 * MS);  // opens frame 1
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));  // frame 1: work 7 ms, no checksum
  EXPECT_EQ(d.acct.Last().checksums, 0u);
  // Frame 2 was opened by the boundary just ended. A checksum made in the NEXT boundary belongs
  // to frame 3, which that boundary opens: the count is seen at the stamp after it.
  d.t += 6 * MS;
  d.Top();
  d.Begin(true);  // closes frame 2 (no checksum), opens frame 3
  d.t += 14 * MS;  // the long boundary of the once-a-second frame
  EXPECT_TRUE(d.End());
  EXPECT_EQ(d.acct.Last().checksums, 0u);
  d.c.checksums += 1;  // the glue's copy shows it from the next stamp on
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));  // closes frame 3: boundary 14 + game 6 = 20 ms, late
  EXPECT_EQ(d.acct.Last().checksums, 1u);
  EXPECT_EQ(d.acct.Last().ns[S5::P_WORK], 20 * MS);
  EXPECT_EQ(d.acct.Last().tags, 0u);
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));  // frame 4: no checksum
  EXPECT_EQ(d.acct.Last().checksums, 0u);
  // A second checksum frame that is not late.
  d.c.checksums += 1;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().checksums, 1u);

  const S5::FrameBucket& b = d.acct.Clean(0);
  EXPECT_EQ(b.n, 5u);
  EXPECT_EQ(b.late, 1u);
  EXPECT_EQ(b.cksum_n, 2u);
  EXPECT_EQ(b.cksum_work_ns, 27 * MS);
  EXPECT_EQ(b.cksum_late, 1u);
  EXPECT_EQ(d.acct.Tagged().n, 0u);
  EXPECT_EQ(d.acct.Tagged().cksum_n, 0u);

  // A count that ran backwards (another session) is not a checksum frame.
  d.c.checksums = 0;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().checksums, 0u);
  EXPECT_EQ(d.acct.Clean(0).cksum_n, 2u);

  // A tagged checksum frame is counted in the tagged bucket, not in a clean one.
  d.c.checksums += 1;
  d.acct.AddTag(S5::TAG_HOLD);
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_EQ(d.acct.Last().checksums, 1u);
  EXPECT_EQ(d.acct.Tagged().cksum_n, 1u);
  EXPECT_EQ(d.acct.Clean(0).cksum_n, 2u);
}

// S5 round 2 (C1): the fight's deepest rollback from its rollbacks by depth.
TEST(OrcaStep5Frames, DeepestOfAFightIsTheTopDepthClassThatIsNotZero)
{
  EXPECT_EQ(S5::DeepestFromDepths({0, 0, 0, 0, 0, 0, 0, 0}), 0);
  EXPECT_EQ(S5::DeepestFromDepths({26, 0, 0, 0, 0, 0, 0, 0}), 1);
  EXPECT_EQ(S5::DeepestFromDepths({16, 14, 3, 0, 0, 0, 0, 0}), 3);
  EXPECT_EQ(S5::DeepestFromDepths({0, 0, 0, 0, 2, 0, 0, 0}), 5);
  EXPECT_EQ(S5::DeepestFromDepths({1, 0, 0, 0, 0, 0, 0, 4}), 8);
}

// S5 round 2: the named totals of the load and the save ("S5 parts v1:").
TEST(OrcaStep5Parts, NamesTextAndNoFightOpen)
{
  EXPECT_EQ(S5::NAMED_PARTS, 12u);
  EXPECT_STREQ(S5::NamedPartName(S5::LoadVideoWait), "load_video_wait");
  EXPECT_STREQ(S5::NamedPartName(S5::LoadSoundCheck), "load_sound_check");
  EXPECT_STREQ(S5::NamedPartName(S5::LoadEffects), "load_effects");
  EXPECT_STREQ(S5::NamedPartName(S5::LoadRestore), "load_restore");
  EXPECT_STREQ(S5::NamedPartName(S5::LoadHotCopy), "load_hot_copy");
  EXPECT_STREQ(S5::NamedPartName(S5::LoadCodeCheck), "load_code_check");
  EXPECT_STREQ(S5::NamedPartName(S5::LoadOther), "load_other");
  EXPECT_STREQ(S5::NamedPartName(S5::SaveCompare), "save_compare");
  EXPECT_STREQ(S5::NamedPartName(S5::SaveHash), "save_hash");
  EXPECT_STREQ(S5::NamedPartName(S5::SaveCopy), "save_copy");
  EXPECT_STREQ(S5::NamedPartName(S5::SaveProtect), "save_protect");
  EXPECT_STREQ(S5::NamedPartName(S5::SaveOther), "save_other");
  EXPECT_STREQ(S5::NamedPartName(S5::P_WORK), "unknown");
  EXPECT_STREQ(S5::NamedPartName(S5::P_NAMED_END), "unknown");
  // The named ids are past the parts of a shown frame: they index no array of FrameParts.
  EXPECT_EQ(static_cast<std::size_t>(S5::LoadVideoWait), static_cast<std::size_t>(S5::P_COUNT));
  EXPECT_EQ(S5::FrameParts{}.ns.size(), static_cast<std::size_t>(S5::P_COUNT));

  std::array<u64, S5::NAMED_PARTS> ns{};
  std::array<u64, S5::NAMED_PARTS> calls{};
  const std::size_t restore =
      static_cast<std::size_t>(S5::LoadRestore) - static_cast<std::size_t>(S5::P_COUNT);
  ns[restore] = 3000000;  // 3 ms in 4 calls
  calls[restore] = 4;
  const std::string text = S5::NamedPartsText(ns, calls);
  EXPECT_NE(text.find("load_restore_ms=3.000 load_restore_n=4 load_restore_ms_per_call=0.7500"),
            std::string::npos)
      << text;
  // A part with no call prints zeros (no division by 0).
  EXPECT_NE(text.find("save_hash_ms=0.000 save_hash_n=0 save_hash_ms_per_call=0.0000"),
            std::string::npos)
      << text;
  EXPECT_EQ(text.find("load_video_wait_ms="), 0u) << text;
  EXPECT_EQ(text.find("unknown"), std::string::npos) << text;

  // No fight is open in a unit test: the totals take nothing, whatever the id.
  EXPECT_FALSE(S5::PartsOpen());
  S5::AddPart(S5::LoadRestore, 1000);
  S5::AddPart(S5::P_WORK, 1000);
  S5::AddPart(S5::P_NAMED_END, 1000);
  EXPECT_FALSE(S5::PartsOpen());
}

// S5 round 2 (A5): the loop behind spin_ns is the same work every time.
TEST(OrcaStep5Parts, SpinWorkIsFixedArithmetic)
{
  EXPECT_EQ(S5::SpinWork(0), S5::SPIN_SEED);
  u64 x = S5::SPIN_SEED;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  EXPECT_EQ(S5::SpinWork(1), x);
  EXPECT_NE(S5::SpinWork(2), x);
  EXPECT_EQ(S5::SpinWork(S5::SPIN_STEPS), S5::SpinWork(S5::SPIN_STEPS));
  EXPECT_NE(S5::SpinWork(S5::SPIN_STEPS), u64{0});
}

// s5m-plan L3: a re-run span keeps its own busy cycles, hook, GPU wait and fifo; none of them
// leaks into the live span's parts, and rerun_guest is what it was.
TEST(OrcaStep5Frames, RerunSpansKeepTheirOwnCyclesHookWaitAndFifo)
{
  Loop d;
  d.Top();
  d.Begin(true);
  // The live boundary that loads.
  d.t += 3 * MS;
  d.c.session_ns += 2500 * US;
  d.c.load_ns += 2 * MS;
  d.c.loads += 1;
  EXPECT_FALSE(d.End());
  // The re-run frame: 6 ms of game code.
  d.t += 6 * MS;
  d.c.hook_ns += 100 * US;
  d.c.jit_ns += 200 * US;
  d.c.sound_ns += 400 * US;
  d.c.cow_ns += 50 * US;
  d.c.gpuwait_ns += 250 * US;
  d.c.gpu_ns += 300 * US;
  d.c.ticks += 900000;
  d.c.idle_ticks += 400000;
  d.Top();
  d.Begin(false);
  d.t += 1 * MS;
  EXPECT_FALSE(d.End());
  // The live frame: 7 ms of game code.
  d.t += 7 * MS;
  d.c.gpu_ns += 800 * US;
  d.c.ticks += 1000000;
  d.c.idle_ticks += 300000;
  d.Top();
  d.Begin(true);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());

  const S5::FrameParts& f = d.acct.Last();
  EXPECT_EQ(f.passes, 1u);
  EXPECT_EQ(f.ns[S5::P_RERUN_GUEST], 6 * MS);
  EXPECT_EQ(f.ns[S5::P_RERUN_HOOK], 100 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_JIT], 200 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_SOUND], 400 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_COW], 50 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_GPUWAIT], 250 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_FIFO], 300 * US);
  EXPECT_EQ(f.ns[S5::P_RERUN_CODE], 5 * MS);
  EXPECT_EQ(f.ns[S5::P_RERUN_GUEST],
            f.ns[S5::P_RERUN_HOOK] + f.ns[S5::P_RERUN_JIT] + f.ns[S5::P_RERUN_SOUND] +
                f.ns[S5::P_RERUN_COW] + f.ns[S5::P_RERUN_GPUWAIT] + f.ns[S5::P_RERUN_CODE]);
  EXPECT_EQ(f.rerun_busy_cycles, 500000u);
  // The live span has only its own.
  EXPECT_EQ(f.ns[S5::P_HOOK], s64{0});
  EXPECT_EQ(f.ns[S5::P_JIT], s64{0});
  EXPECT_EQ(f.ns[S5::P_SOUND], s64{0});
  EXPECT_EQ(f.ns[S5::P_GPUWAIT], s64{0});
  EXPECT_EQ(f.ns[S5::P_GAME], 7 * MS);
  EXPECT_EQ(f.ns[S5::P_GUEST], 7 * MS);
  EXPECT_EQ(f.ns[S5::P_FIFO], 800 * US);
  EXPECT_EQ(f.ns[S5::P_GUEST_LESS_FIFO], 6200 * US);
  EXPECT_EQ(f.busy_cycles, 700000u);
  // Two boundaries (3 + 1), one re-run span, the live span.
  EXPECT_EQ(f.ns[S5::P_WORK], 17 * MS);
  EXPECT_EQ(f.ns[S5::P_INTERVAL], 17 * MS);
  EXPECT_EQ(f.clamped, 0u);

  const S5::FrameBucket& b = d.acct.Clean(1);
  EXPECT_EQ(b.n, 1u);
  EXPECT_EQ(b.passes, 1u);
  EXPECT_EQ(b.busy_cycles, 700000u);
  EXPECT_EQ(b.rerun_busy_cycles, 500000u);
  EXPECT_EQ(b.sum_ns[S5::P_RERUN_CODE], 5 * MS);
  EXPECT_EQ(b.sum_ns[S5::P_RERUN_HOOK], 100 * US);
  EXPECT_EQ(d.acct.Clean(0).rerun_busy_cycles, 0u);
}

// s5m-plan L4: every tag has n, work, work max and late; set hash records are counted in in-play
// frames (a frame can hold several).
TEST(OrcaStep5Frames, SetHashRecordsAndTheirFramesWork)
{
  Loop d;
  d.Pass(0, 1 * MS);
  d.c.set_records += 2;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));  // work 7 ms: this frame's boundary and game code
  EXPECT_EQ(d.acct.Last().tags, static_cast<u32>(S5::TAG_SETHASH));
  EXPECT_EQ(d.acct.Last().set_records, 2u);
  d.c.set_records += 1;
  EXPECT_TRUE(d.Pass(19 * MS, 1 * MS));  // work 20 ms: late
  EXPECT_EQ(d.acct.Last().set_records, 1u);
  EXPECT_EQ(d.acct.SetRecords(), 3u);
  const S5::TagStat& sethash = d.acct.TagStats(2);
  EXPECT_EQ(sethash.n, 2u);
  EXPECT_EQ(sethash.work_ns, 27 * MS);
  EXPECT_EQ(sethash.work_max_ns, 20 * MS);
  EXPECT_EQ(sethash.late, 1u);

  // A frame opened outside play: its record is in no play number.
  d.t += 6 * MS;
  d.Top();
  d.Begin(true, false);
  d.t += 1 * MS;
  EXPECT_TRUE(d.End());  // closes a clean in-play frame, opens one outside play
  EXPECT_EQ(d.acct.Last().set_records, 0u);
  d.c.set_records += 1;
  EXPECT_TRUE(d.Pass(6 * MS, 1 * MS));
  EXPECT_FALSE(d.acct.Last().in_play);
  EXPECT_EQ(d.acct.Last().set_records, 1u);
  EXPECT_EQ(d.acct.SetRecords(), 3u);
  EXPECT_EQ(d.acct.TagStats(2).n, 2u);
}

// ---------------------------------------------------------------------------------------------
// InputAccount
// ---------------------------------------------------------------------------------------------

// Dolphin's own adapter as the account sees it: press numbers, the ring of finished presses, the
// ring of stick changes, and the copies Input() takes.
struct FakePad
{
  S5::WatchCopy w;
  u16 buttons = 0;
  std::array<s64, 16> down_ns{};
  u8 stick = 128;
  int chan = 0;

  void Press(std::size_t bit, s64 t)
  {
    buttons = static_cast<u16>(buttons | (1u << bit));
    ++w.presses[bit];
    w.last_press_ns[bit] = t;
    down_ns[bit] = t;
    ++w.updates;
  }
  void Release(std::size_t bit, s64 t)
  {
    buttons = static_cast<u16>(buttons & ~(1u << bit));
    S5::FinishedPress e;
    e.down_ns = down_ns[bit];
    e.up_ns = t;
    e.serial = w.presses[bit];
    e.bit = static_cast<u8>(bit);
    w.finished[w.finished_serial % S5::FINISHED_RING] = e;
    ++w.finished_serial;
    ++w.updates;
  }
  void Tap(std::size_t bit, s64 down, s64 up)
  {
    Press(bit, down);
    Release(bit, up);
  }
  // A report with another raw main stick X.
  void Stick(int raw_x, s64 t)
  {
    const u8 x = static_cast<u8>(raw_x);
    if (x == stick)
      return;
    stick = x;
    w.trace_ns[w.trace_serial % S5::TRACE_RING] = t;
    w.trace_x[w.trace_serial % S5::TRACE_RING] = x;
    ++w.trace_serial;
    ++w.updates;
  }
  // One controller read: what Input() returns and copies. `centred_x`: the stick X the session is
  // offered (offset from the origin).
  S5::ReadSample Read(s64 t, s64 stored, int centred_x = 0)
  {
    w.read_buttons = buttons;
    w.read_presses = w.presses;
    w.read_stick_x = stick;
    w.read_trace_serial = w.trace_serial;
    S5::ReadSample s;
    s.time_ns = t;
    s.in_play = true;
    s.pad_buttons = buttons;
    s.centred_x = static_cast<s8>(centred_x);
    s.path = S5::PATH_ADAPTER;
    s.stored = stored;
    s.watched = true;
    s.chan = chan;
    s.watch = w;
    return s;
  }
};

// A read of a pad that is not the adapter's (no watch).
S5::ReadSample PlainRead(s64 t, s64 stored, u16 buttons)
{
  S5::ReadSample s;
  s.time_ns = t;
  s.in_play = true;
  s.pad_buttons = buttons;
  s.path = S5::PATH_APP;
  s.stored = stored;
  return s;
}

template <std::size_t N>
u64 Sum(const std::array<u64, N>& values)
{
  u64 sum = 0;
  for (const u64 value : values)
    sum += value;
  return sum;
}

// Plan test 6: reads kept and dropped in turn, one press seen by a kept read.
TEST(OrcaStep5Input, APressSeenByAKeptReadIsKept)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(8), 1));  // the read at 0 was kept: it only sets the counts
  EXPECT_TRUE(in.PrevKept());
  pad.Press(BIT_A, At(10));
  in.Read(pad.Read(At(16), 1));  // the read at 8 was dropped
  EXPECT_FALSE(in.PrevKept());
  in.Read(pad.Read(At(24), 2));  // the read at 16 was kept, and it saw A down
  EXPECT_TRUE(in.PrevKept());
  pad.Release(BIT_A, At(30));
  in.Read(pad.Read(At(32), 2));  // the read at 24 was dropped
  in.Read(pad.Read(At(40), 3));  // the read at 32 was kept
  in.End(3);                     // the read at 40 was not

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.reads, 6u);
  EXPECT_EQ(b.watched_reads, 6u);
  EXPECT_EQ(b.reads_by_path[S5::PATH_ADAPTER], 6u);
  EXPECT_EQ(b.kept, 3u);
  EXPECT_EQ(b.dropped, 3u);
  EXPECT_EQ(b.extra_stores, 0u);
  EXPECT_EQ(b.A(), 1u);
  EXPECT_EQ(b.K, 1u);
  EXPECT_EQ(b.L, 0u);
  EXPECT_EQ(b.merged, 0u);
  EXPECT_EQ(b.B_raw, 1u);
  EXPECT_EQ(b.B_pad, 1u);
  EXPECT_EQ(b.NotPlayA(), 0u);
  // Pressed at 10, kept by the read at 16.
  EXPECT_EQ(b.wait_n, 1u);
  EXPECT_EQ(b.wait_sum_ns, 6 * MS);
  EXPECT_EQ(b.wait_max_ns, 6 * MS);
  EXPECT_EQ(b.wait[1], 1u);  // 4 to under 8 ms
  EXPECT_EQ(b.wait_unknown, 0u);
  EXPECT_EQ(b.late1 + b.late2 + b.late3, 0u);
  // Held 20 ms (two frames), in one kept read.
  EXPECT_EQ(b.held[5], 1u);  // 17 to under 25 ms
  EXPECT_EQ(b.shortest_held_ns, 20 * MS);
  EXPECT_EQ(b.held_by_kept[1][0], 1u);
  EXPECT_EQ(Sum(b.lost_held), 0u);
  EXPECT_EQ(b.detail_unknown, 0u);
  // The open block has the same.
  EXPECT_EQ(in.Block(), 1);
  EXPECT_EQ(in.BlockStats(1).K, 1u);
  EXPECT_EQ(in.BlockStats(1).A(), 1u);
}

// Plan test 7: a press down and up between two kept reads.
TEST(OrcaStep5Input, APressBetweenTwoKeptReadsIsLostWithItsHeldTimeAndTheGapsCause)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  pad.Tap(BIT_A, At(20), At(26));
  S5::ReadSample late = pad.Read(At(60), 2);  // 44 ms after the read before it, during a re-run
  late.gap_ms = 44.0;
  late.gap_cause = S5::LOST_RERUN;
  in.Read(late);
  EXPECT_EQ(in.PendingNow(), 1u);  // at the adapter, not yet in or past a kept read
  EXPECT_EQ(in.BlockStats(0).A(), 1u);
  EXPECT_EQ(in.BlockStats(0).L, 0u);
  in.Read(pad.Read(At(76), 3));  // the read at 60 was kept: A is up, press 1 was in no kept read
  in.End(4);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.A(), 1u);
  EXPECT_EQ(b.K, 0u);
  EXPECT_EQ(b.L, 1u);
  EXPECT_EQ(in.PendingNow(), 0u);
  EXPECT_EQ(b.lost_by_bit[BIT_A], 1u);
  EXPECT_EQ(b.held[2], 1u);       // held 6 ms: 4 to under 8
  EXPECT_EQ(b.lost_held[2], 1u);
  EXPECT_EQ(b.lost_gap[3], 1u);   // the two kept reads were 44 ms apart: 34 to under 50
  EXPECT_EQ(b.lost_cause[S5::LOST_RERUN], 1u);
  EXPECT_EQ(b.lost_cause[S5::LOST_SHORT], 0u);
  EXPECT_EQ(b.lost_dropped_saw, 0u);
  EXPECT_EQ(b.B_raw, 0u);
  EXPECT_EQ(b.B_pad, 0u);
  EXPECT_EQ(b.dropped, 0u);
}

// The same press with the kept read after it outside play: a guard-window drop, by design.
TEST(OrcaStep5Input, APressLostOutsidePlayGoesToTheNotPlayTotals)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  pad.Tap(BIT_A, At(20), At(26));
  S5::ReadSample outside = pad.Read(At(32), 2);
  outside.in_play = false;
  in.Read(outside);
  in.Read(pad.Read(At(48), 3));
  in.End(4);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.L, 0u);
  EXPECT_EQ(b.K, 0u);
  EXPECT_EQ(b.notplay_L, 1u);
  EXPECT_EQ(b.NotPlayA(), 1u);
  EXPECT_EQ(Sum(b.lost_held), 0u);
  EXPECT_EQ(Sum(b.lost_cause), 0u);
}

// Plan test 8: a press seen only by a read the session dropped.
TEST(OrcaStep5Input, APressSeenOnlyByADroppedReadIsLostAndSaidSo)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  pad.Press(BIT_A, At(18));
  in.Read(pad.Read(At(24), 2));  // this read sees A down
  pad.Release(BIT_A, At(28));
  in.Read(pad.Read(At(32), 2));  // and it was dropped
  EXPECT_FALSE(in.PrevKept());
  in.Read(pad.Read(At(48), 3));  // the read at 32 (A up) was kept
  in.End(4);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.dropped, 1u);
  EXPECT_EQ(b.A(), 1u);
  EXPECT_EQ(b.K, 0u);
  EXPECT_EQ(b.L, 1u);
  EXPECT_EQ(b.lost_dropped_saw, 1u);
  EXPECT_EQ(b.lost_held[3], 1u);  // held 10 ms: 8 to under 12
  EXPECT_EQ(b.lost_gap[1], 1u);   // kept reads 16 ms apart: 12 to under 20
  EXPECT_EQ(b.lost_cause[S5::LOST_SHORT], 1u);
}

// Plan test 9: two presses, the kept reads see down, then down with a newer press number.
TEST(OrcaStep5Input, TwoPressesMergedInTheKeptReadsAreBothKept)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  pad.Press(BIT_A, At(17));
  in.Read(pad.Read(At(32), 2));  // sees press 1 down
  pad.Release(BIT_A, At(34));
  pad.Press(BIT_A, At(36));
  in.Read(pad.Read(At(48), 3));  // sees press 2 down: no "up" between the two kept reads
  in.Read(pad.Read(At(64), 4));
  in.End(5);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.dropped, 0u);
  EXPECT_EQ(b.A(), 2u);
  EXPECT_EQ(b.K, 2u);
  EXPECT_EQ(b.L, 0u);
  EXPECT_EQ(b.merged, 1u);
  EXPECT_EQ(b.B_raw, 1u);
  EXPECT_EQ(b.B_pad, 1u);
  EXPECT_EQ(b.K - b.merged, b.B_raw);  // the check the summary script makes
  EXPECT_EQ(b.wait_n, 2u);
  EXPECT_EQ(b.wait_sum_ns, 27 * MS);  // 15 ms and 12 ms
  EXPECT_EQ(b.wait_unknown, 0u);
}

// Plan test 10.
TEST(OrcaStep5Input, AnotherChannelAndTheOriginPadOnlySetTheCounts)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  // Another controller, whose press numbers are far from the first one's.
  FakePad other;
  other.chan = 1;
  other.w.presses[BIT_A] = 5;
  other.w.updates = 3;
  in.Read(other.Read(At(32), 2));
  in.Read(other.Read(At(48), 3));
  EXPECT_EQ(in.BlockStats(0).L, 0u);
  EXPECT_EQ(in.BlockStats(0).K, 0u);
  // Presses made around a new connection's first pad.
  other.Tap(BIT_A, At(50), At(51));
  other.Tap(BIT_A, At(52), At(53));
  other.Tap(BIT_A, At(54), At(55));
  S5::ReadSample origin = other.Read(At(64), 4);
  origin.origin = true;
  in.Read(origin);
  in.Read(other.Read(At(80), 5));
  // A store with no read of its own: the count rose by 2.
  in.Read(other.Read(At(96), 7));
  in.End(8);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.A(), 0u);
  EXPECT_EQ(b.K, 0u);
  EXPECT_EQ(b.L, 0u);
  EXPECT_EQ(b.NotPlayA(), 0u);
  EXPECT_EQ(Sum(b.lost_held), 0u);
  EXPECT_EQ(b.extra_stores, 1u);
  EXPECT_EQ(b.dropped, 0u);
}

// The contrast to the test above: with no new connection the same three presses are lost.
TEST(OrcaStep5Input, ThreeTapsBetweenTwoKeptReadsAreThreeLost)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  pad.Tap(BIT_A, At(18), At(19));
  pad.Tap(BIT_A, At(20), At(21));
  pad.Tap(BIT_A, At(22), At(23));
  in.Read(pad.Read(At(32), 2));
  in.Read(pad.Read(At(48), 3));
  in.End(4);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.A(), 3u);
  EXPECT_EQ(b.L, 3u);
  EXPECT_EQ(b.lost_held[0], 3u);  // 1 ms each
  EXPECT_EQ(b.repress[0], 2u);    // re-pressed 1 ms after the release, twice
  EXPECT_EQ(b.extra_stores, 0u);
}

// Plan test 11: more releases between two reads than the finished ring holds.
TEST(OrcaStep5Input, FinishedRingOverflowKeepsTheCountsExact)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  // 40 presses 2 ms apart; the first 39 are released after 1 ms, the last stays down.
  for (int i = 0; i < 40; ++i)
  {
    pad.Press(BIT_A, At(20 + 2 * i));
    if (i < 39)
      pad.Release(BIT_A, At(21 + 2 * i));
  }
  in.Read(pad.Read(At(120), 2));  // sees press 40 down; 39 releases since the read before
  EXPECT_EQ(in.PendingNow(), 40u);
  in.Read(pad.Read(At(136), 3));
  pad.Release(BIT_A, At(140));
  in.Read(pad.Read(At(152), 4));
  in.End(5);

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.A(), 40u);
  EXPECT_EQ(b.K, 1u);
  EXPECT_EQ(b.L, 39u);
  EXPECT_EQ(b.lost_by_bit[BIT_A], 39u);
  EXPECT_GT(b.detail_unknown, 0u);
  EXPECT_EQ(b.detail_unknown, 39u - S5::FINISHED_RING);
  // The 32 the ring still held have their held time; the 7 overwritten ones do not.
  EXPECT_EQ(Sum(b.lost_held), u64{S5::FINISHED_RING});
  EXPECT_EQ(b.lost_held[0], u64{S5::FINISHED_RING});
  EXPECT_EQ(b.extra_stores, 0u);
}

// Plan test 12.
TEST(OrcaStep5Input, DpadDownClosesABlockOncePerThreeSecondsUpToTwelve)
{
  S5::InputAccount in;
  s64 stored = 0;
  // Every read is kept.
  const auto read = [&](s64 t, u16 buttons) {
    in.Read(PlainRead(t, stored, buttons));
    ++stored;
  };
  // A D-pad DOWN press: a read with it up, one with it down, one with it up again.
  const auto taunt = [&](s64 ms) {
    read(At(ms), 0);
    read(At(ms + 16), S5::BUTTON_DPAD_DOWN);
    read(At(ms + 32), 0);
  };
  EXPECT_EQ(in.Block(), 1);
  taunt(1000);
  EXPECT_EQ(in.Block(), 2);
  taunt(2000);  // 1 s after the marker before it: no new block
  EXPECT_EQ(in.Block(), 2);
  taunt(4500);
  EXPECT_EQ(in.Block(), 3);
  for (int k = 0; k < 9; ++k)
  {
    taunt(8000 + 3500 * k);
    EXPECT_EQ(in.Block(), 4 + k);
  }
  EXPECT_EQ(in.Block(), S5::MAX_BLOCKS);
  // The 12th and 13th marker: later presses stay in block 12.
  taunt(8000 + 3500 * 9);
  EXPECT_EQ(in.Block(), S5::MAX_BLOCKS);
  taunt(8000 + 3500 * 10);
  EXPECT_EQ(in.Block(), S5::MAX_BLOCKS);
  in.End(stored);  // the last read was kept too
  EXPECT_EQ(in.BlockStats(0).extra_stores, 0u);

  // 14 presses in all. A marker press is filed in the block it closes.
  EXPECT_EQ(in.BlockStats(0).B_pad, 14u);
  EXPECT_EQ(in.BlockStats(1).B_pad, 1u);
  EXPECT_EQ(in.BlockStats(2).B_pad, 2u);  // the one that came too soon, and the one that closed it
  EXPECT_EQ(in.BlockStats(3).B_pad, 1u);
  EXPECT_EQ(in.BlockStats(12).B_pad, 2u);
  EXPECT_EQ(in.BlockStats(0).reads, 42u);
  u64 reads = 0;
  u64 kept = 0;
  for (std::size_t block = 1; block <= static_cast<std::size_t>(S5::MAX_BLOCKS); ++block)
  {
    EXPECT_GT(in.BlockStats(block).reads, 0u) << block;
    reads += in.BlockStats(block).reads;
    kept += in.BlockStats(block).kept;
  }
  EXPECT_EQ(reads, 42u);
  EXPECT_EQ(kept, in.BlockStats(0).kept);
  EXPECT_EQ(in.BlockStats(0).kept, 42u);
  // Not the adapter's pad: nothing is watched, no press is counted at the adapter.
  EXPECT_EQ(in.BlockStats(0).watched_reads, 0u);
  EXPECT_EQ(in.BlockStats(0).reads_by_path[S5::PATH_APP], 42u);
  EXPECT_EQ(in.BlockStats(0).A(), 0u);
}

// Every press is in one block's A: the blocks add up to the whole fight. The marker press (D-pad
// DOWN) is in the block it closes; a press that went down between the closing block's last read
// and the read that opens the next block is in the closing block's A (it was at the adapter
// then) and in the next block's K (that is where a kept read first saw it).
TEST(OrcaStep5Input, TheBlocksPressesAddUpToTheWholeFights)
{
  constexpr std::size_t BIT_DOWN = 2;  // D-pad DOWN, S5::BUTTON_DPAD_DOWN
  constexpr std::size_t BIT_B = 9;
  FakePad pad;
  S5::InputAccount in;
  // Every read is kept.
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));  // the read at 0 only set the counts
  pad.Press(BIT_DOWN, At(20));
  in.Read(pad.Read(At(32), 2));  // sees DOWN
  EXPECT_EQ(in.PendingNow(), 1u);
  pad.Press(BIT_B, At(40));
  in.Read(pad.Read(At(48), 3));  // the read at 32 was kept: DOWN closes block 1; block 2 opens
  EXPECT_EQ(in.Block(), 2);
  pad.Press(BIT_A, At(50));
  in.Read(pad.Read(At(64), 4));  // the read at 48 was kept: B
  in.Read(pad.Read(At(80), 5));  // the read at 64 was kept: A
  in.End(6);

  const S5::InputBlock& all = in.BlockStats(0);
  const S5::InputBlock& one = in.BlockStats(1);
  const S5::InputBlock& two = in.BlockStats(2);
  EXPECT_EQ(all.K, 3u);
  EXPECT_EQ(all.L, 0u);
  EXPECT_EQ(all.A(), 3u);
  EXPECT_EQ(one.K, 1u);    // DOWN
  EXPECT_EQ(one.A(), 2u);  // DOWN, and B (down before block 2's first read)
  EXPECT_EQ(two.K, 2u);    // B and A
  EXPECT_EQ(two.pending_first, 1u);
  EXPECT_EQ(two.A(), 1u);  // A only
  EXPECT_EQ(one.A() + two.A(), all.A());
  EXPECT_EQ(one.K + two.K, all.K);
  EXPECT_EQ(in.PendingNow(), 0u);
}

// The fight's last read was the first to see a press and was kept: the press is in K, and not in
// the pending part of A as well.
TEST(OrcaStep5Input, APressFirstSeenByTheLastReadIsCountedOnce)
{
  FakePad pad;
  S5::InputAccount in;
  in.Read(pad.Read(At(0), 0));
  in.Read(pad.Read(At(16), 1));
  pad.Press(BIT_A, At(20));
  in.Read(pad.Read(At(32), 2));  // sees A down
  EXPECT_EQ(in.PendingNow(), 1u);
  in.End(3);                     // and was kept

  const S5::InputBlock& b = in.BlockStats(0);
  EXPECT_EQ(b.K, 1u);
  EXPECT_EQ(b.A(), 1u);
  EXPECT_EQ(in.PendingNow(), 0u);
}

// ---------------------------------------------------------------------------------------------
// FlickAccount
// ---------------------------------------------------------------------------------------------

// Raw main stick X at `offset` from `origin`.
u8 Raw(int offset, int origin = 128)
{
  return static_cast<u8>(origin + offset);
}

// One read of the adapter's pad with the stick at `offset` from `origin`.
S5::FlickRead StickRead(s64 t, int offset, int origin = 128)
{
  S5::FlickRead read;
  read.time_ns = t;
  read.in_play = true;
  read.watched = true;
  read.centred_x = static_cast<s8>(offset);
  read.raw_x = Raw(offset, origin);
  return read;
}

const S5::FlickLevelStats& Level64(const S5::FlickAccount& flicks)
{
  return flicks.BlockStats(0).level[S5::FLICK_LEVEL_64];
}

// Plan test 13, first half: a 5 ms flick, kept samples at neutral and then past 64.
TEST(OrcaStep5Flicks, AQuickFlickWithNoTiltSampleIsMade0Got0)
{
  S5::FlickAccount fl;
  fl.Read(StickRead(At(0), 0), false);
  fl.Trace(At(2), Raw(30));  // leaves neutral
  fl.Trace(At(4), Raw(50));
  fl.Trace(At(7), Raw(90));  // past every level, 5 ms after leaving
  fl.Read(StickRead(At(16), 90), true);
  fl.Read(StickRead(At(32), 90), true);
  fl.End(true);

  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.flicks, 1u);
  EXPECT_EQ(s.right, 1u);
  EXPECT_EQ(s.left, 0u);
  EXPECT_EQ(s.table[0][0], 1u);
  EXPECT_EQ(s.got_sum, 0u);
  EXPECT_EQ(s.made_ns_sum, 5 * MS);
  EXPECT_EQ(s.ms_max_ns, 5 * MS);
  EXPECT_EQ(s.ms_class[0], 1u);
  EXPECT_EQ(s.slowed_strict, 0u);
  EXPECT_EQ(s.quick_strict, 0u);
  EXPECT_EQ(s.close, 0u);
  EXPECT_EQ(s.far_apart, 0u);
  EXPECT_EQ(s.never + s.unseen, 0u);
  // Level 40 was passed 2 ms after leaving.
  EXPECT_EQ(fl.BlockStats(0).level[0].flicks, 1u);
  EXPECT_EQ(fl.BlockStats(0).level[0].made_ns_sum, 2 * MS);
  // The open block has the same.
  EXPECT_EQ(fl.BlockStats(1).level[S5::FLICK_LEVEL_64].flicks, 1u);
  EXPECT_EQ(fl.BlockStats(0).origin_x, 128);
  EXPECT_EQ(fl.BlockStats(0).origin_changes, 0u);
}

// Plan test 13, second half: the same flick with two kept samples 3 ms apart, the first a tilt.
// The plan's text expects slowed_strict = 1 here; by the definition the code follows (plan 3.4:
// got > ceil(ms / frame)) a 5 ms flick may show one tilt sample to an even reader too (ceil = 1),
// so one is NOT slowed. Two tilt samples are (the test after this one).
TEST(OrcaStep5Flicks, TheSameFlickSampledTwiceThreeMsApartIsGot1AndClose)
{
  S5::FlickAccount fl;
  fl.Read(StickRead(At(0), 0), false);
  fl.Trace(At(2), Raw(30));
  fl.Trace(At(4), Raw(50));
  fl.Read(StickRead(At(0) + 4500 * US, 50), true);  // a tilt
  fl.Trace(At(7), Raw(90));
  fl.Read(StickRead(At(0) + 7500 * US, 90), true);  // 3 ms later, past 64
  fl.Read(StickRead(At(24), 90), true);
  fl.End(true);

  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.flicks, 1u);
  EXPECT_EQ(s.table[0][1], 1u);
  EXPECT_EQ(s.got_sum, 1u);
  EXPECT_EQ(s.close, 1u);
  EXPECT_EQ(s.far_apart, 0u);
  EXPECT_EQ(s.slowed_strict, 0u);
  EXPECT_EQ(s.quick_strict, 0u);
  // Level 40 was already reached by the first kept sample.
  EXPECT_EQ(fl.BlockStats(0).level[0].flicks, 1u);
  EXPECT_EQ(fl.BlockStats(0).level[0].got_sum, 0u);
}

TEST(OrcaStep5Flicks, TwoTiltSamplesInsideAFiveMsFlickAreSlowedStrict)
{
  S5::FlickAccount fl;
  fl.Read(StickRead(At(0), 0), false);
  fl.Trace(At(2), Raw(30));
  fl.Read(StickRead(At(3), 30), true);
  fl.Trace(At(4), Raw(50));
  fl.Read(StickRead(At(5), 50), true);
  fl.Trace(At(7), Raw(90));
  fl.Read(StickRead(At(0) + 7500 * US, 90), true);
  fl.Read(StickRead(At(24), 90), true);
  fl.End(true);

  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.flicks, 1u);
  EXPECT_EQ(s.table[0][2], 1u);
  EXPECT_EQ(s.got_sum, 2u);
  EXPECT_EQ(s.slowed_strict, 1u);
  EXPECT_EQ(s.close, 2u);
  // Level 40 (reached 2 ms after leaving) got one tilt sample: not slowed.
  EXPECT_EQ(fl.BlockStats(0).level[0].got_sum, 1u);
  EXPECT_EQ(fl.BlockStats(0).level[0].slowed_strict, 0u);
}

struct StickChange
{
  s64 t;
  int offset;
};

// Plan test 14: a 20 ms flick read once a frame, at every phase.
TEST(OrcaStep5Flicks, AnEvenReaderIsNeverSlowedStrict)
{
  for (s64 phase_ms = 0; phase_ms <= 16; ++phase_ms)
  {
    S5::FlickAccount fl;
    const s64 leave = At(100);
    const std::array<StickChange, 3> changes = {
        {{leave, 30}, {leave + 10 * MS, 50}, {leave + 20 * MS, 90}}};
    std::size_t fed = 0;
    int offset = 0;
    bool first = true;
    for (int k = -2; k <= 4; ++k)
    {
      const s64 t = leave + phase_ms * MS + k * S5::FRAME_NS;
      while (fed < changes.size() && changes[fed].t <= t)
      {
        fl.Trace(changes[fed].t, Raw(changes[fed].offset));
        offset = changes[fed].offset;
        ++fed;
      }
      fl.Read(StickRead(t, offset), !first);
      first = false;
    }
    fl.End(true);

    // Kept samples in the 20 ms before level 64: the one at `phase`, and the one a frame later
    // when that is still under 20 ms.
    const std::size_t got = phase_ms <= 3 ? 2 : 1;
    const S5::FlickLevelStats& s = Level64(fl);
    EXPECT_EQ(s.flicks, 1u) << phase_ms;
    EXPECT_EQ(s.got_sum, got) << phase_ms;
    EXPECT_EQ(s.table[1][got], 1u) << phase_ms;
    EXPECT_EQ(s.made_ns_sum, 20 * MS) << phase_ms;
    EXPECT_EQ(s.ms_class[2], 1u) << phase_ms;  // 17 to under 33 ms
    EXPECT_EQ(s.slowed_strict, 0u) << phase_ms;
    EXPECT_EQ(s.quick_strict, 0u) << phase_ms;
    EXPECT_EQ(s.close, 0u) << phase_ms;
    EXPECT_EQ(s.far_apart, 0u) << phase_ms;
  }
}

// Plan test 15, first half.
TEST(OrcaStep5Flicks, OutAndBackBetweenTwoKeptSamplesIsUnseen)
{
  S5::FlickAccount fl;
  fl.Read(StickRead(At(0), 0), false);
  fl.Trace(At(2), Raw(90));
  fl.Trace(At(8), Raw(0));
  fl.Read(StickRead(At(16), 0), true);
  EXPECT_EQ(fl.BlockStats(0).excursions, 0u);  // not known yet: the read at 16 may be dropped
  fl.Read(StickRead(At(32), 0), true);

  EXPECT_EQ(fl.BlockStats(0).excursions, 1u);
  EXPECT_EQ(fl.BlockStats(0).small, 0u);
  for (std::size_t level = 0; level < S5::FLICK_LEVELS.size(); ++level)
  {
    EXPECT_EQ(fl.BlockStats(0).level[level].unseen, 1u) << level;
    EXPECT_EQ(fl.BlockStats(0).level[level].never, 0u) << level;
    EXPECT_EQ(fl.BlockStats(0).level[level].flicks, 0u) << level;
  }

  // A second one that stays under level 40: small, nothing undelivered.
  fl.Trace(At(40), Raw(30));
  fl.Trace(At(44), Raw(0));
  fl.Read(StickRead(At(48), 0), true);
  fl.Read(StickRead(At(64), 0), true);
  fl.End(true);
  EXPECT_EQ(fl.BlockStats(0).excursions, 2u);
  EXPECT_EQ(fl.BlockStats(0).small, 1u);
  EXPECT_EQ(Level64(fl).unseen, 1u);
}

// Plan test 15, second half: out, one kept tilt sample, back.
TEST(OrcaStep5Flicks, OutOneKeptTiltSampleAndBackIsNever)
{
  S5::FlickAccount fl;
  fl.Read(StickRead(At(0), 0), false);
  fl.Trace(At(2), Raw(-50));
  fl.Read(StickRead(At(4), -50), true);  // the one kept sample: past 40, under 56
  fl.Trace(At(6), Raw(-90));
  fl.Trace(At(9), Raw(0));
  fl.Read(StickRead(At(20), 0), true);
  fl.Read(StickRead(At(36), 0), true);
  fl.End(true);

  EXPECT_EQ(fl.BlockStats(0).excursions, 1u);
  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.never, 1u);
  EXPECT_EQ(s.unseen, 0u);
  EXPECT_EQ(s.flicks, 0u);
  // Level 40 did reach the session.
  const S5::FlickLevelStats& s40 = fl.BlockStats(0).level[0];
  EXPECT_EQ(s40.flicks, 1u);
  EXPECT_EQ(s40.left, 1u);
  EXPECT_EQ(s40.right, 0u);
  EXPECT_EQ(s40.never, 0u);
  EXPECT_EQ(s40.unseen, 0u);
}

// Plan test 16, first half: the zones follow the origin the reads give (raw less centred).
TEST(OrcaStep5Flicks, ZonesFollowTheDerivedOrigin)
{
  S5::FlickAccount fl;
  EXPECT_EQ(fl.BlockStats(0).origin_x, -1);
  fl.Read(StickRead(At(0), 0, 131), false);
  EXPECT_EQ(fl.BlockStats(0).origin_x, 131);
  fl.Trace(At(2), Raw(22, 131));  // 22 from 131: neutral (25 from 128 would be out)
  fl.Trace(At(3), Raw(23, 131));  // leaves here
  fl.Trace(At(4), Raw(63, 131));  // under 64 (66 from 128 would be past it)
  fl.Trace(At(5), Raw(64, 131));
  fl.Read(StickRead(At(16), 64, 131), true);
  fl.Read(StickRead(At(32), 64, 131), true);

  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.flicks, 1u);
  EXPECT_EQ(s.made_ns_sum, 2 * MS);                            // from 3 ms to 5 ms
  EXPECT_EQ(fl.BlockStats(0).level[1].made_ns_sum, 1 * MS);    // level 56: from 3 ms to 4 ms
  EXPECT_EQ(fl.BlockStats(0).level[3].flicks, 0u);             // level 72: not reached
  EXPECT_EQ(fl.BlockStats(0).origin_changes, 0u);

  // The same raw value with another centred value: the origin moved.
  fl.Read(StickRead(At(48), 60, 135), true);
  EXPECT_EQ(fl.BlockStats(0).origin_changes, 1u);
  EXPECT_EQ(fl.BlockStats(0).origin_x, 135);
  // A read that is not the adapter's gives no origin.
  S5::FlickRead plain = StickRead(At(64), 0, 90);
  plain.watched = false;
  fl.Read(plain, true);
  EXPECT_EQ(fl.BlockStats(0).origin_changes, 1u);
  EXPECT_EQ(fl.BlockStats(0).origin_x, 135);
}

// The glue's way in: the adapter's ring of stick changes, fed up to each read.
TEST(OrcaStep5Flicks, ReadWatchFeedsTheAdaptersTrace)
{
  FakePad pad;
  S5::FlickAccount fl;
  fl.ReadWatch(pad.Read(At(0), 0), false);  // the trace starts here
  pad.Stick(129, At(1));                    // a change inside neutral: the stick is known neutral
  pad.Stick(Raw(30), At(2));
  pad.Stick(Raw(90), At(7));
  fl.ReadWatch(pad.Read(At(16), 1, 90), true);
  fl.ReadWatch(pad.Read(At(32), 2, 90), true);
  fl.End(true);

  EXPECT_EQ(fl.BlockStats(0).trace_lost, 0u);
  EXPECT_EQ(fl.BlockStats(0).origin_x, 128);
  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.flicks, 1u);
  EXPECT_EQ(s.table[0][0], 1u);
  EXPECT_EQ(s.made_ns_sum, 5 * MS);
}

// Plan test 16, second half: more stick changes between two reads than the ring holds.
TEST(OrcaStep5Flicks, TraceOverrunIsCountedAndFilesNothing)
{
  FakePad pad;
  S5::FlickAccount fl;
  fl.ReadWatch(pad.Read(At(0), 0), false);
  pad.Stick(129, At(1));
  pad.Stick(Raw(30), At(2));
  for (int i = 0; i < 70; ++i)
    pad.Stick(Raw(i % 2 ? 91 : 90), At(3) + i * 100 * US);
  EXPECT_EQ(pad.w.trace_serial, 72u);
  fl.ReadWatch(pad.Read(At(16), 1, 91), true);  // entries 1 to 8 are gone from the ring
  pad.Stick(128, At(20));
  fl.ReadWatch(pad.Read(At(32), 2, 0), true);
  fl.ReadWatch(pad.Read(At(48), 3, 0), true);
  fl.End(true);

  const S5::FlickBlock& b = fl.BlockStats(0);
  EXPECT_EQ(b.trace_lost, 1u);
  EXPECT_EQ(b.excursions, 0u);
  EXPECT_EQ(b.origin_changes, 0u);
  for (std::size_t level = 0; level < S5::FLICK_LEVELS.size(); ++level)
  {
    EXPECT_EQ(b.level[level].flicks, 0u) << level;
    EXPECT_EQ(b.level[level].never, 0u) << level;
    EXPECT_EQ(b.level[level].unseen, 0u) << level;
  }

  // The flick after it is whole again.
  pad.Stick(Raw(30), At(50));
  pad.Stick(Raw(90), At(55));
  fl.ReadWatch(pad.Read(At(64), 4, 90), true);
  fl.ReadWatch(pad.Read(At(80), 5, 90), true);
  fl.End(true);
  EXPECT_EQ(fl.BlockStats(0).trace_lost, 1u);
  EXPECT_EQ(Level64(fl).flicks, 1u);
  EXPECT_EQ(Level64(fl).made_ns_sum, 5 * MS);
}

TEST(OrcaStep5Flicks, FlicksAreFiledInTheBlockThatIsSet)
{
  S5::FlickAccount fl;
  fl.SetBlock(3);
  fl.Read(StickRead(At(0), 0), false);
  fl.Trace(At(2), Raw(90));
  fl.Read(StickRead(At(16), 90), true);
  fl.Read(StickRead(At(32), 90), true);
  EXPECT_EQ(fl.BlockStats(0).level[S5::FLICK_LEVEL_64].flicks, 1u);
  EXPECT_EQ(fl.BlockStats(3).level[S5::FLICK_LEVEL_64].flicks, 1u);
  EXPECT_EQ(fl.BlockStats(1).level[S5::FLICK_LEVEL_64].flicks, 0u);
}

// The adapter writes a trace entry only when the raw stick X changes. A stick at rest in neutral
// when the trace starts (a fight's first read) leaves no entry: the read itself says where the
// stick is, and the first flick is filed.
TEST(OrcaStep5Flicks, AStickAtRestWhenTheTraceStartsStillFilesItsFirstFlick)
{
  FakePad pad;
  S5::FlickAccount fl;
  fl.ReadWatch(pad.Read(At(0), 0), false);  // the trace starts here; no entry before the flick
  pad.Stick(Raw(30), At(2));
  pad.Stick(Raw(90), At(7));
  fl.ReadWatch(pad.Read(At(16), 1, 90), true);
  fl.ReadWatch(pad.Read(At(32), 2, 90), true);
  fl.End(true);

  EXPECT_EQ(fl.BlockStats(0).trace_lost, 0u);
  const S5::FlickLevelStats& s = Level64(fl);
  EXPECT_EQ(s.flicks, 1u);
  EXPECT_EQ(s.table[0][0], 1u);
  EXPECT_EQ(s.made_ns_sum, 5 * MS);
}

// The other way round: the stick is already out when the trace starts, so when it left is not
// known and that excursion is not filed or counted.
TEST(OrcaStep5Flicks, AStickAlreadyOutWhenTheTraceStartsIsNotFiled)
{
  FakePad pad;
  S5::FlickAccount fl;
  pad.Stick(Raw(90), At(-5));
  fl.ReadWatch(pad.Read(At(0), 0, 90), false);  // the trace starts here, with the stick out
  pad.Stick(Raw(0), At(4));
  fl.ReadWatch(pad.Read(At(16), 1, 0), true);
  fl.ReadWatch(pad.Read(At(32), 2, 0), true);
  fl.End(true);

  const S5::FlickBlock& b = fl.BlockStats(0);
  EXPECT_EQ(b.origin_x, 128);
  EXPECT_EQ(b.excursions, 0u);
  for (std::size_t level = 0; level < S5::FLICK_LEVELS.size(); ++level)
  {
    EXPECT_EQ(b.level[level].flicks, 0u) << level;
    EXPECT_EQ(b.level[level].never, 0u) << level;
    EXPECT_EQ(b.level[level].unseen, 0u) << level;
  }
}

// ---------------------------------------------------------------------------------------------
// The adapter thread's side (plan test 18): GCAdapter's own bookkeeping, fed by hand through its
// test helpers. No adapter is opened and no thread is started. It checks that GCAdapter.cpp writes
// the two rings by the rule Step5Log.cpp reads them by (entry number k at index (k - 1) % size),
// and that with step 5 off the older press watch fields come out the same and the step 5 fields
// stay at their defaults.
// ---------------------------------------------------------------------------------------------

constexpr int WATCH_CHAN = 3;
constexpr u16 WATCH_A = 0x0100;       // PAD_BUTTON_A
constexpr u16 WATCH_ORIGIN = 0x2000;  // PAD_GET_ORIGIN

void WatchReport(u16 buttons, int stick_x, s64 t)
{
  GCAdapter::NotePressWatchReportForTests(WATCH_CHAN, buttons, static_cast<u8>(stick_x), t);
}

void WatchRead(u16 buttons, int stick_x)
{
  GCPadStatus pad;
  pad.button = buttons;
  pad.stickX = static_cast<u8>(stick_x);
  GCAdapter::NotePressWatchReadForTests(WATCH_CHAN, pad);
}

TEST(OrcaStep5Adapter, ReportsWriteThePressNumbersAndTheTwoRings)
{
  GCAdapter::SetPressWatchStep5ForTests(1);
  GCAdapter::ResetPressWatchForTests(WATCH_CHAN);
  WatchReport(0, 128, At(0));        // the first report: trace entry 1, though nothing changed
  WatchReport(WATCH_A, 128, At(1));  // press 1 of A
  WatchReport(WATCH_A, 160, At(2));  // trace entry 2
  WatchReport(0, 160, At(5));        // press 1 ends: finished entry 1
  WatchReport(WATCH_A, 200, At(6));  // press 2 of A, trace entry 3
  WatchRead(WATCH_A, 200);           // Input() returns A down, stick 200
  WatchReport(0, 200, At(9));        // press 2 ends: finished entry 2, after the read

  GCAdapter::PressWatch w = GCAdapter::GetPressWatch(WATCH_CHAN);
  EXPECT_EQ(w.updates, 6u);
  EXPECT_EQ(w.reads, 1u);
  EXPECT_EQ(w.presses[BIT_A], 2u);
  EXPECT_EQ(w.read_buttons, WATCH_A);
  EXPECT_EQ(w.last_held_ns[BIT_A], 3 * MS);
  // As of the read.
  EXPECT_EQ(w.read_presses[BIT_A], 2u);
  EXPECT_EQ(static_cast<int>(w.read_stick_x), 200);
  EXPECT_EQ(w.read_trace_serial, 3u);
  EXPECT_FALSE(w.read_origin);
  // The trace: the changes of raw stick X.
  EXPECT_EQ(w.trace_serial, 3u);
  EXPECT_EQ(static_cast<int>(w.trace_x[0]), 128);
  EXPECT_EQ(static_cast<int>(w.trace_x[1]), 160);
  EXPECT_EQ(static_cast<int>(w.trace_x[2]), 200);
  EXPECT_EQ(w.trace_ns[0], At(0));
  EXPECT_EQ(w.trace_ns[1], At(2));
  EXPECT_EQ(w.trace_ns[2], At(6));
  // The finished presses.
  EXPECT_EQ(w.finished_serial, 2u);
  EXPECT_EQ(w.finished[0].down_ns, At(1));
  EXPECT_EQ(w.finished[0].up_ns, At(5));
  EXPECT_EQ(w.finished[0].serial, 1u);
  EXPECT_EQ(static_cast<std::size_t>(w.finished[0].bit), BIT_A);
  EXPECT_EQ(w.finished[1].down_ns, At(6));
  EXPECT_EQ(w.finished[1].up_ns, At(9));
  EXPECT_EQ(w.finished[1].serial, 2u);
  EXPECT_EQ(static_cast<std::size_t>(w.finished[1].bit), BIT_A);
  // The longest time between two reports since the GetPressWatch call before (3 ms, twice).
  EXPECT_EQ(w.longest_report_gap_ns, 3 * MS);
  w = GCAdapter::GetPressWatch(WATCH_CHAN);
  EXPECT_EQ(w.longest_report_gap_ns, 0);
  EXPECT_EQ(w.updates, 6u);
  EXPECT_EQ(w.finished_serial, 2u);

  // 40 more taps: the finished ring (32) wraps. Tap i is press 3 + i and finished entry 3 + i.
  for (int i = 0; i < 40; ++i)
  {
    WatchReport(WATCH_A, 200, At(20 + 2 * i));
    WatchReport(0, 200, At(21 + 2 * i));
  }
  w = GCAdapter::GetPressWatch(WATCH_CHAN);
  EXPECT_EQ(w.presses[BIT_A], 42u);
  EXPECT_EQ(w.finished_serial, 42u);
  EXPECT_EQ(w.trace_serial, 3u);  // the stick did not move
  // Entry 42, the newest, at index 41 % 32; entry 11, the oldest still held, at index 10.
  EXPECT_EQ(w.finished[9].serial, 42u);
  EXPECT_EQ(w.finished[9].down_ns, At(98));
  EXPECT_EQ(w.finished[9].up_ns, At(99));
  EXPECT_EQ(w.finished[10].serial, 11u);
  EXPECT_EQ(w.finished[10].up_ns, At(37));
  // The read's copies are still the read's.
  EXPECT_EQ(w.read_presses[BIT_A], 2u);

  // A new connection's first pad.
  WatchRead(WATCH_ORIGIN, 131);
  w = GCAdapter::GetPressWatch(WATCH_CHAN);
  EXPECT_TRUE(w.read_origin);
  EXPECT_EQ(w.read_buttons, u16{0});
  EXPECT_EQ(static_cast<int>(w.read_stick_x), 131);
  EXPECT_EQ(w.read_presses[BIT_A], 42u);

  GCAdapter::ResetPressWatchForTests(WATCH_CHAN);
  GCAdapter::SetPressWatchStep5ForTests(-1);
}

TEST(OrcaStep5Adapter, WithStep5OffTheOlderWatchIsTheSameAndTheNewFieldsStayEmpty)
{
  std::array<GCAdapter::PressWatch, 2> seen;
  for (int on = 0; on < 2; ++on)
  {
    GCAdapter::SetPressWatchStep5ForTests(on);
    GCAdapter::ResetPressWatchForTests(WATCH_CHAN);
    WatchReport(0, 128, At(0));
    WatchReport(WATCH_A, 150, At(1));
    WatchRead(WATCH_A, 150);
    WatchReport(0, 150, At(4));
    seen[static_cast<std::size_t>(on)] = GCAdapter::GetPressWatch(WATCH_CHAN);
  }
  GCAdapter::ResetPressWatchForTests(WATCH_CHAN);
  GCAdapter::SetPressWatchStep5ForTests(-1);

  const GCAdapter::PressWatch& off = seen[0];
  const GCAdapter::PressWatch& on = seen[1];
  // The press watch as it was before step 5: the same either way.
  EXPECT_EQ(off.updates, 3u);
  EXPECT_EQ(off.updates, on.updates);
  EXPECT_EQ(off.last_update_ns, on.last_update_ns);
  EXPECT_EQ(off.reads, 1u);
  EXPECT_EQ(off.reads, on.reads);
  EXPECT_EQ(off.source_buttons, on.source_buttons);
  EXPECT_EQ(off.read_buttons, WATCH_A);
  EXPECT_EQ(off.read_buttons, on.read_buttons);
  EXPECT_EQ(off.presses, on.presses);
  EXPECT_EQ(off.presses[BIT_A], 1u);
  EXPECT_EQ(off.last_press_ns, on.last_press_ns);
  EXPECT_EQ(off.last_release_ns, on.last_release_ns);
  EXPECT_EQ(off.last_held_ns, on.last_held_ns);
  EXPECT_EQ(off.last_held_ns[BIT_A], 3 * MS);
  // Step 5's fields: written only with it on.
  EXPECT_EQ(off.read_presses[BIT_A], 0u);
  EXPECT_EQ(static_cast<int>(off.read_stick_x), 128);
  EXPECT_EQ(off.read_trace_serial, 0u);
  EXPECT_FALSE(off.read_origin);
  EXPECT_EQ(off.finished_serial, 0u);
  EXPECT_EQ(off.trace_serial, 0u);
  EXPECT_EQ(off.longest_report_gap_ns, 0);
  EXPECT_EQ(on.read_presses[BIT_A], 1u);
  EXPECT_EQ(static_cast<int>(on.read_stick_x), 150);
  EXPECT_EQ(on.read_trace_serial, 2u);
  EXPECT_EQ(on.finished_serial, 1u);
  EXPECT_EQ(on.trace_serial, 2u);
  EXPECT_EQ(on.longest_report_gap_ns, 3 * MS);
}
}  // namespace
