// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The one-copy rollback benchmark's driver (2026-12-24). TEST ONLY.
//
// One game process plays a recorded fight (.sse, ORCA_REPLAY_PLAY). At every <every>th frame of
// the fight the driver loads the state of <depth> frames ago and runs those frames again, although
// the inputs were right. It uses the calls a live session makes, in the live order (Session.cpp,
// StartRollback and the m_resim_until branch of OnBoundary), on a RingPort of its own:
//   live pass f:        Save(f); Load(f - depth); SetResimulating(true);
//                       SetFinalResimFrame(depth == 1); SetPads(f - depth)
//   re-run pass, g ran: Save(g + 1); then SetPads(g + 1), SetFinalResimFrame(g + 1 == f - 1)
//                       or, at g + 1 == f: SetResimulating(false), SetFinalResimFrame(false),
//                       SetPads(f), and f runs live in the same shown frame.
// So the region save and load, the hiding of re-run frames and the sound handling are the live
// code (Rollback.cpp), not copies. The numbers go to Rollback/BenchLog.h ("S5 bench" lines).
//
// Switches: ORCA_TEST_BENCH_ROLLBACK=<depth>[,<every>] and ORCA_TEST_BENCH_RECORDS=<n>, read by
// BenchLog::On() (inside a session only). OFF unless the first is set. Ignored, with one NOTICE,
// when the process is online, when no playback is pending, or without ORCA_GAMEPLAY_ROLLBACK=1.
// <every> 0 is the save-only run: region mode and a save on every frame as in a depth run, but no
// forced rollback. It gives the frame a live fight has when no rollback happens.
//
// With the switch off: SwitchOn(), Step, AtLoopTop, PlaybackPassDone and PlaybackEnded return
// after one test of a static (its first test reads the environment once); Active(), Rerunning()
// and OneStepPerPass() are one read of a plain bool and false; BoundaryEnd is not called while a
// live session drives the loop (Rollback.cpp tests LoopTop::DrivesLoop() first) and returns after
// one test of a static otherwise.
//
// What differs from a live session (the runner's table and the notes say the same):
//   1. No session step: no packets, no network thread, no per-frame events to the launcher
//      (Events::NotifyFrame), no once-a-second desync checksum. No second copy on the PC.
//   2. None of the live loop-top block (Rollback.cpp, OnGameplayLoopTop, the part behind
//      LoopTop::DrivesLoop()): no thread check, no sound/DSP check, no IO probe, no HOME-menu
//      ban, no guard windows. On every pass, re-runs too.
//   3. No replay recording of the game (ReplayCapture, RecordPads), which every online game does.
//   4. No controller reads and no read hold; the rollback is forced.
//   5. Region mode begins at the countdown's end (game frame 120), not at the scene's entry.
//   6. The disc read wait is playback's (Region::RunReplayIoWait), not Region::RunIoWait, and
//      re-run passes skip it.
//   7. A save on every frame. Live picks every 1 to 4 frames from the save's time
//      (Session.cpp); it is 1 while a save is under 3.25 ms.
//   8. The music: playback leaves the match song to the game (its own stream), a live fight has
//      the app play it. ORCA_TEST_BENCH_HOST_MUSIC=1 (TEST ONLY, 2026-12-25, OFF unless set; it
//      needs ORCA_TEST_BENCH_ROLLBACK) makes the playback take the live way: Orca/HostMusic.h,
//      BenchSwitch. With it Step also runs HostMusic::Frame, the run begins only with
//      GameOwnCalls() == 0, and a "music v1" line is printed at the end.
// The header line names single or dual core: cpu_ms is the game thread's time only.
//
// Game thread only.

#pragma once

#include <string>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Rollback::Bench
{
// The first frames of a run make no forced rollback (skip_warm).
constexpr int WARM_FRAMES = 120;
// gameplay_sum is taken at the stop record, and at every record that is a multiple of this.
constexpr int GAMEPLAY_SUM_EVERY = 60;

// What ReplayPlayback::Frame hands over at each live pass of its Playing phase.
struct PlaybackPass
{
  bool file_source = false;   // a plain .sse file: no live feed, no room, no chain of files
  bool showing = false;       // the load cover is lifted
  int played = -1;            // the records behind the game's player; -1: it plays none
  int records = 0;            // the records in the file
  bool check_record = false;  // the file holds a recorded check for record `played`
  u32 recorder = 0;           // the game's recorder object (ipKeyRecorder); 0: none
  int same = 0;               // checks judged the same so far
  int judged = 0;             // checks judged so far
  std::string name;           // the file's name without its folder
};

// The switch is set, it parses, and this process may use it (see the top). Decided once, at the
// first call. After that: one test of a static.
bool SwitchOn();
// A run is open: from its begin (fight showing, countdown over) to its end.
bool Active();
// The pass that runs next re-runs an old frame. True from a forced rollback's load until the
// boundary that goes live again. ReplayPlayback's host counters stand still while it is true.
bool Rerunning();
// HLE_Misc.cpp, the two pacing hooks: while a run is open every pass of the main loop runs
// exactly one game-logic step, as a live session's does (LoopTop::DrivesLoop). A region load
// does not rewind emulated time, so the game's own count of elapsed VI fields cannot be replayed.
bool OneStepPerPass();

// ReplayPlayback::LoopTopIoWaitInner, at every gameplay loop top, before the disc read wait.
// `record_has_notes`: the record about to be played carries a disc read's "finished" note.
// Only when SwitchOn(). (Not named LoopTop: Rollback::LoopTop is a namespace this code uses.)
void AtLoopTop(const Core::CPUThreadGuard& guard, bool record_has_notes);
// Rollback.cpp, ProcessBoundary, first in the playback branch: where the session step runs live.
void Step(const Core::CPUThreadGuard& guard);
// ReplayPlayback::Frame, a live pass of the Playing phase, after CheckFrame. True: the run is
// over (the stop record, or a failure) and playback must end now.
bool PlaybackPassDone(const Core::CPUThreadGuard& guard, const PlaybackPass& pass);
// ReplayPlayback::Frame, right after a Refill that moved the replay chunk.
void NoteChunkChange();
// ReplayPlayback::Hold, a live pass: a pause, a seek, a clip, fast forward. The run is disturbed.
void NoteDisturbed();
// ReplayPlayback::Frame, when playback has ended or closed: closes the run if it is still open
// and prints the "S5 bench" end lines. `same`, `judged`: the checks' final counts.
void PlaybackEnded(const Core::CPUThreadGuard& guard, int same, int judged);
// Rollback.cpp, OnGameplayLoopTop, after Step5::BoundaryEnd, only while no live session drives
// the loop: the pass's clock starts here.
void BoundaryEnd(const Core::CPUThreadGuard& guard);
}  // namespace Rollback::Bench
