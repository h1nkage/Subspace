// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Step 5 measurement logging (2026-12-24). LOG ONLY: nothing in this file pair is read by a wait, a
// sleep, the pacing, the arming of a controller read, the input delay or the session; nothing is
// written to guest memory, a packet, the rollback set, a snapshot, a replay record or .sse, and
// nothing is in the pairing key. Lines start "S5 <kind> v1:" (NOTICE, category ROLLBACK): one
// header at a fight's start, one window line at 600 shown fight frames and then every 1800
// (1800, 3600, ...), the rest at the fight's end. Switch: ORCA_S5_LOG (on unless "0").
//
// S5 round 2 (2026-12-24, findings 7.3 C1-C8, C11 and 7.5 A1-A7): keys were ADDED, no v1 key
// changed its name or meaning (fifo and rerun_fifo are now capped at guest and rerun_code;
// busy_mcyc and rerun_busy_mcyc have three decimals). A window line is printed once more as the
// first of the end lines (end=1). New line "S5 parts v1:" (AddPart below). The PC's state
// (GetSystemTimes and the like, and a short timed loop) is read ONLY where a line is printed:
// header, window lines, cost line. Once per boot a helper thread reads and hashes the exe for
// exe= (started at the first loop top with S5 on; the game thread never waits for it).
//
// What ORCA_S5_LOG=0 skips: every S5 line, every clock read S5 adds, the accounts, and the
// adapter thread's step 5 work (finished presses, stick trace, report gap, the Input() copies).
// What still runs with it at 0 (none of it is read by the game, the session's decisions, a packet
// or the pacing): the test `is an S5 fight open` in each glue call; the counting block in
// Session::StartRollback (m_step5; the session reads no environment); GCAdapter::PressWatch is
// about 1.4 KB larger and is still copied twice per noted controller read (GetPressWatch under the
// adapter's read lock, then NoteSourcePresses), and GetPressWatch still writes
// longest_report_gap_ns = 0; one copy of the peer-wait total per boundary in ProcessBoundary. So
// a run with the switch at 0 is not the build before step 5 instruction for instruction.
//
// Two parts:
// - the pure accounts (FrameAccount, InputAccount, FlickAccount): no emulator state, times as s64
//   nanoseconds, fed by plain values; the unit tests drive them with synthetic times;
// - the glue (the functions at the end): game thread only, host statics in Step5Log.cpp; each
//   returns at once unless S5 is on and a fight is open.

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <string>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}
namespace GCAdapter
{
struct PressWatch;
}

namespace Rollback::Step5
{
constexpr int FORMAT = 1;
constexpr double FRAME_MS = 1000.0 / 59.94;
constexpr s64 FRAME_NS = 16683350;
// Upper edges (ms) of the time classes; a value on an edge is in the class below it (16.7 is not
// late, 16.71 is). 19 classes: the last is everything over 100 ms.
constexpr std::array<double, 18> HIST_EDGES = {1,  2,  3,  4,    5,  6,  7,  8,  9,
                                               10, 12, 14, 16.7, 20, 25, 33, 50, 100};
constexpr std::array<s64, 18> HIST_EDGES_NS = {
    1000000,  2000000,  3000000,  4000000,  5000000,  6000000,  7000000,  8000000,  9000000,
    10000000, 12000000, 14000000, 16700000, 20000000, 25000000, 33000000, 50000000, 100000000};
constexpr std::size_t HIST_CLASSES = HIST_EDGES.size() + 1;
constexpr s64 LATE_NS = 16700000;  // a frame is late when its work is OVER this
// The class of a time: the count of edges it is over (0..18).
std::size_t HistClass(s64 ns);

// ---------------------------------------------------------------------------------------------
// The frame account (span tiling).
// ---------------------------------------------------------------------------------------------

// Counters that only ever grow, copied at each stamp; the account takes differences.
struct Counters
{
  s64 sleep_ns = 0;     // the pacing sleep (CoreTiming::ThrottleSleptMs)
  s64 peerwait_ns = 0;  // stall + time-sync wait for the other player (s_boundary_waited)
  s64 save_ns = 0;      // Diag::CostPart::Save
  s64 load_ns = 0;      // Diag::CostPart::Load
  s64 cow_ns = 0;       // copy-on-write fault handler
  s64 jit_ns = 0;       // JIT compiling
  s64 sound_ns = 0;     // sound mixing
  s64 gpuwait_ns = 0;   // waits for the graphics thread
  // Diag::CatchUpPart::Gpu: FifoManager::RunGpuOnCpu, which always runs on the CPU thread. With
  // the deterministic GPU thread (dual core) it is the reading of the game's draw commands into
  // the video buffer; in single core it is all the GPU work. Printed as fifo= (inside guest).
  s64 gpu_ns = 0;
  s64 hook_ns = 0;      // the logic-step hook's own time (Step5::LogicHook)
  // The session step (Step5::SessionStep), ALREADY net of the pacing sleep and of the wait for
  // the other player inside it (the call site in Rollback.cpp takes them out).
  s64 session_ns = 0;
  u64 ticks = 0;       // emulated cycles
  u64 idle_ticks = 0;  // of which idle-skipped
  u32 loads = 0;       // rollback loads
  u32 set_records = 0;  // set hash records (diagnostic inside the save)
  // S5 round 2: the session's desync checksums made so far (Stats::checksums_made, about one a
  // second). The glue fills it from its own copy of the session's counts (no call site change).
  u32 checksums = 0;
};

// Reasons a shown frame is kept out of the clean numbers. (The plan names this enum "Tag"; it is
// TagBit here because the glue function below is Step5::Tag.)
enum TagBit : u32
{
  TAG_IO = 1,        // a file IO wait pass (a loop top followed by a loop top, no boundary between)
  TAG_HOLD = 2,      // a read hold event or release (GameplayRegion.cpp, HoldLine)
  TAG_SETHASH = 4,   // a set hash record was taken
  TAG_JIT = 8,       // 1 ms or more of JIT compiling
  TAG_PRINT = 16,    // an S5 line was printed
  TAG_CATCHUP = 32,  // the port was catching up at a boundary
  TAG_LONG = 64,     // interval of 1000 ms or more
};
constexpr std::size_t TAG_COUNT = 7;

// Parts of one shown frame, in nanoseconds. interval = sleep + peerwait + io + work;
// work = looptop + boundary + rerun_guest + game; boundary = session + boundary_other;
// session = save + load + session_other; game = hook + jit + sound + cow + gpuwait + guest.
// (Each equality holds unless a remainder was clamped at 0, which is counted.)
// Added 2026-12-24 (s5m-plan L2, L3), all INSIDE parts above, none changes them:
// guest = fifo + guest_less_fifo; rerun_guest = rerun_hook + rerun_jit + rerun_sound +
// rerun_cow + rerun_gpuwait + rerun_code, and rerun_fifo is inside rerun_code. A remainder of
// these that is clamped at 0 is NOT counted in `clamped` (that count keeps its meaning).
enum Part : std::size_t
{
  P_INTERVAL,
  P_SLEEP,
  P_PEERWAIT,
  P_IO,
  P_WORK,
  P_LOOPTOP,
  P_BOUNDARY,
  P_SESSION,
  P_SAVE,
  P_LOAD,
  P_SESSION_OTHER,
  P_BOUNDARY_OTHER,
  P_RERUN_GUEST,
  P_GAME,
  P_HOOK,
  P_JIT,
  P_SOUND,
  P_COW,
  P_GPUWAIT,
  P_GUEST,
  P_TO_LIVE,      // the frame's start to the boundary end before its live guest span
  P_RERUN_JIT,    // inside rerun_guest
  P_RERUN_SOUND,  // inside rerun_guest
  P_RERUN_COW,    // inside rerun_guest
  P_FIFO,             // inside guest: Counters::gpu_ns over the live guest span
  P_GUEST_LESS_FIFO,  // guest - fifo
  P_RERUN_CODE,       // inside rerun_guest: the re-run spans' own `guest` (same rule as P_GUEST)
  P_RERUN_HOOK,       // inside rerun_guest
  P_RERUN_GPUWAIT,    // inside rerun_guest
  P_RERUN_FIFO,       // inside rerun_code
  P_COUNT,
  // S5 round 2 (2026-12-24): NAMED TOTALS, not parts of a shown frame. They are past P_COUNT, so
  // they never index FrameParts::ns or FrameBucket::sum_ns; they are only ids for AddPart below
  // and are printed in "S5 parts v1:" at the fight's end. The Load ones are sub-parts of `load`
  // (LoadRegionSlot), the Save ones of `save` (Cow::Snapshot).
  LoadVideoWait = P_COUNT,  // waiting for the video thread
  LoadSoundCheck,           // the sound checks
  LoadEffects,              // the effect ranges
  LoadRestore,              // Cow::Restore
  LoadHotCopy,              // the hot-page copy
  LoadCodeCheck,            // the code check
  LoadOther,                // the rest of the load
  SaveCompare,              // comparing pages
  SaveHash,                 // hashing
  SaveCopy,                 // copying pages
  SaveProtect,              // re-protecting
  SaveOther,                // the rest of the save
  P_NAMED_END,
};
constexpr std::size_t NAMED_PARTS =
    static_cast<std::size_t>(P_NAMED_END) - static_cast<std::size_t>(P_COUNT);
// The key stem of a named total ("load_video_wait", ...); "unknown" for any other value.
const char* NamedPartName(Part id);

// --- The named totals API (S5 round 2), for timers inside the load and the save. LOG ONLY. ---
// PartsOpen(): S5 is on and a fight is open. One relaxed atomic load; callable from ANY thread.
// Take the two clock reads of a timer only when it is true.
// AddPart(id, ns): adds `ns` to the total of `id` and 1 to its call count. Two relaxed atomic
// adds, no clock read, no allocation, no text; callable from ANY thread; does nothing unless
// PartsOpen() and `id` is one of LoadVideoWait..SaveOther. The totals are zeroed at a fight's
// start and printed once, at its end, in "S5 parts v1:" (total ms, calls, ms per call).
// Usage:
//   const bool s5 = Step5::PartsOpen();
//   const auto t0 = s5 ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
//   ... the work ...
//   if (s5) Step5::AddPart(Step5::LoadRestore, Step5::NsSince(t0));
bool PartsOpen();
void AddPart(Part id, u64 ns);
// Nanoseconds from `from` to now (one clock read), 0 if negative.
u64 NsSince(std::chrono::steady_clock::time_point from);
// The values of the "S5 parts v1:" line after its ident (pure; unit tested): for each named
// total "<name>_ms=<total, 3 decimals> <name>_n=<calls> <name>_ms_per_call=<4 decimals>".
// `ns` and `calls` are indexed by id - P_COUNT.
std::string NamedPartsText(const std::array<u64, NAMED_PARTS>& ns,
                           const std::array<u64, NAMED_PARTS>& calls);

// Re-run passes inside a shown frame, as a class: 0, 1, 2, 3, 4-5, 6+.
constexpr std::size_t DEPTH_CLASSES = 6;
std::size_t DepthClass(u32 passes);

// One closed shown frame.
struct FrameParts
{
  std::array<s64, P_COUNT> ns{};
  u32 passes = 0;  // boundaries entered re-running
  u32 loads = 0;
  u32 tags = 0;
  u32 clamped = 0;
  u64 busy_cycles = 0;  // emulated busy cycles of the live guest span
  u64 rerun_busy_cycles = 0;  // emulated busy cycles of the re-run guest spans
  u32 set_records = 0;        // set hash records taken inside the frame
  u32 checksums = 0;          // desync checksums made inside the frame (S5 round 2; no tag)
  bool in_play = false;
};

struct FrameBucket
{
  u64 n = 0;
  std::array<s64, P_COUNT> sum_ns{};
  s64 work_max_ns = 0;
  s64 to_live_max_ns = 0;
  std::array<u32, HIST_CLASSES> work_hist{};
  std::array<u32, HIST_CLASSES> guest_hist{};
  u64 late = 0;     // work over 16.7 ms
  u64 off4 = 0;     // |interval - one frame| over 4 ms
  u64 peer_n = 0;   // a wait for the other player of 1 ms or more inside
  u64 clamped = 0;
  u64 passes = 0;
  u64 loads = 0;
  u64 busy_cycles = 0;
  u64 rerun_busy_cycles = 0;
  // S5 round 2: the frames of this bucket inside which a desync checksum was made (the
  // once-a-second frame). They STAY in every number above; these three only say how many they
  // are, their work summed, and how many of them were late.
  u64 cksum_n = 0;
  s64 cksum_work_ns = 0;
  u64 cksum_late = 0;
};

// S5 round 2. The deepest rollback of a fight, from its rollbacks by depth ([d - 1] for d = 1..7,
// [7] for 8 or more): the top class that is not 0, as 1..8 (8 means 8 or more); 0 with none.
int DeepestFromDepths(const std::array<int, 8>& depths);

// S5 round 2. The fixed arithmetic loop behind spin_ns: `steps` xorshift64 steps from a fixed
// seed; returns the last value (so the loop cannot be dropped). Pure. The glue times SPIN_STEPS
// of them three times where a line is printed and prints the least time (about 10 us each).
constexpr u32 SPIN_STEPS = 5000;
constexpr u64 SPIN_SEED = 0x9E3779B97F4A7C15ull;
u64 SpinWork(u32 steps);

struct TagStat
{
  u64 n = 0;
  s64 work_ns = 0;
  s64 work_max_ns = 0;
  u64 late = 0;
};

// Three stamps per pass of the main loop: L (loop top), T0 (boundary entry), T2 (boundary end).
// A shown frame runs from a boundary entered live to the next one, and is closed at the T2 of
// that next boundary, from the stamps kept. Game thread only (no locking).
class FrameAccount
{
public:
  // Stamp L. A second L with no boundary between is an IO-wait pass.
  void LoopTop(s64 now, const Counters& counters);
  // Stamp T0: a raw copy only (this runs before the boundary's controller read).
  void BoundaryBegin(s64 t0, bool live, bool in_play, const Counters& counters);
  // Stamp T2. Returns true when it closed a shown frame (the boundary was entered live and a
  // frame was open).
  bool BoundaryEnd(s64 now, const Counters& counters);
  // Tags set between two boundary entries go to the shown frame those entries bound; tags set
  // inside a boundary go to the frame that boundary belongs to.
  void AddTag(u32 tags);

  u64 Shown() const { return m_shown; }
  u64 InPlay() const { return m_in_play; }
  s64 InPlayIntervalNs() const { return m_in_play_interval_ns; }
  u64 PassesTotal() const { return m_passes_total; }  // every boundary entered re-running
  const FrameBucket& Clean(std::size_t depth_class) const { return m_clean[depth_class]; }
  const FrameBucket& Tagged() const { return m_tagged; }
  const FrameBucket& NotPlay() const { return m_notplay; }
  // index: 0 io, 1 hold, 2 sethash, 3 jit, 4 print, 5 catchup, 6 long.
  const TagStat& TagStats(std::size_t index) const { return m_tag[index]; }
  s64 TaggedIoNs() const { return m_tagged.sum_ns[P_IO]; }
  // Set hash records taken inside in-play shown frames (a frame can hold more than one).
  u64 SetRecords() const { return m_set_records; }
  // In-play shown frames (clean and tagged) by depth class, and the late ones among them.
  u64 PlayByDepth(std::size_t depth_class) const { return m_play_by_depth[depth_class]; }
  u64 PlayLateByDepth(std::size_t depth_class) const { return m_play_late_by_depth[depth_class]; }
  // The frame closed last (unit tests).
  const FrameParts& Last() const { return m_last; }

private:
  struct Stamp
  {
    s64 t = 0;
    Counters c;
  };
  s64 Net(const Stamp& from, const Stamp& to);
  void AddGuestSpan(const Stamp& from, const Stamp& to, bool live);
  void AddBoundarySpan(const Stamp& from, const Stamp& to);
  void Close(const Stamp& at);

  bool m_have_prev_t2 = false;
  Stamp m_prev_t2;
  bool m_have_l = false;
  Stamp m_l_first;
  Stamp m_l_last;
  u32 m_io_passes = 0;
  bool m_have_t0 = false;
  Stamp m_t0;
  bool m_t0_live = false;
  bool m_t0_in_play = false;
  u32 m_t0_tags = 0;
  u32 m_pending_tags = 0;
  bool m_open = false;
  FrameParts m_cur;
  Stamp m_cur_t0;

  u64 m_shown = 0;
  u64 m_in_play = 0;
  s64 m_in_play_interval_ns = 0;
  u64 m_passes_total = 0;
  u64 m_set_records = 0;
  std::array<FrameBucket, DEPTH_CLASSES> m_clean{};
  FrameBucket m_tagged;
  FrameBucket m_notplay;
  std::array<TagStat, TAG_COUNT> m_tag{};
  std::array<u64, DEPTH_CLASSES> m_play_by_depth{};
  std::array<u64, DEPTH_CLASSES> m_play_late_by_depth{};
  FrameParts m_last;
};

// ---------------------------------------------------------------------------------------------
// The input account (button presses: at the adapter, kept by the session, lost).
// ---------------------------------------------------------------------------------------------

constexpr u16 BUTTON_MASK = 0x1F7F;
constexpr u16 BUTTON_DPAD_DOWN = 0x0004;  // the block marker
constexpr int MAX_BLOCKS = 12;
constexpr s64 BLOCK_MIN_NS = 3000000000;  // at most one new block per 3 s

// Where the lead pad of a read came from. The values are those of LeadPadPath in Rollback.cpp
// (pass static_cast<int>(s_lead_pad_path)).
enum Path : int
{
  PATH_NONE,
  PATH_SCRIPT,
  PATH_APP,
  PATH_ADAPTER,
  PATH_MAPPING,
  PATH_COUNT,
};

enum LostCause : int
{
  LOST_SHORT,  // no read gap of 34 ms or more (or its cause not known) around the lost press
  LOST_RERUN,
  LOST_LOAD,
  LOST_SAVE,
  LOST_IO,
  LOST_PEER,
  LOST_TIMESYNC,
  LOST_OTHER,
  LOST_CAUSES,
};

constexpr std::size_t FINISHED_RING = 32;
constexpr std::size_t TRACE_RING = 64;

struct FinishedPress
{
  s64 down_ns = 0;
  s64 up_ns = 0;
  u32 serial = 0;  // the press's number: PressWatch::presses[bit] as it was while this press was down
  u8 bit = 0;      // button bit index 0..15
};

// The adapter thread's watch as copied for one read (GCAdapter::PressWatch, plain values).
// Ring rule for both rings: the entry with number k (1-based; k = the ring's serial just after it
// was written) sits at index (k - 1) % ring size.
struct WatchCopy
{
  u64 updates = 0;
  u16 read_buttons = 0;                  // raw buttons the newest Input() returned
  std::array<u32, 16> presses{};         // press numbers now
  std::array<u32, 16> read_presses{};    // press numbers when the newest Input() returned
  std::array<s64, 16> last_press_ns{};
  std::array<FinishedPress, FINISHED_RING> finished{};
  u32 finished_serial = 0;
  u8 read_stick_x = 128;       // raw main stick X the newest Input() returned
  u32 read_trace_serial = 0;   // trace_serial when the newest Input() returned
  std::array<s64, TRACE_RING> trace_ns{};
  std::array<u8, TRACE_RING> trace_x{};  // raw main stick X after each change
  u32 trace_serial = 0;
  s64 longest_report_gap_ns = 0;
};

// One live read of the lead seat's controller.
struct ReadSample
{
  s64 time_ns = 0;
  int frame = 0;         // the session frame at the read (for the block's frame range only)
  bool in_play = false;
  u16 pad_buttons = 0;   // the pad after the shortcut filter (what the session is offered)
  s8 centred_x = 0;      // main stick X of that pad, offset from the centre
  int path = PATH_NONE;
  double gap_ms = -1;    // since the read before, below zero at a fight's first read
  int gap_cause = -1;    // LostCause of that gap when it was 34 ms or more and known, else -1
  s64 stored = -1;       // Stats::local_stored BEFORE this read is offered; -1 with no session
  bool origin = false;   // the pad a new connection starts with (PAD_GET_ORIGIN): only sets the count
  // What the game's logic consumed so far (cumulative; the account takes differences per block).
  std::array<u64, 4> c_ports{};
  u64 c_own_play = 0;
  // Dolphin's own GameCube adapter only:
  bool watched = false;
  int chan = -1;
  WatchCopy watch;
};

// Totals of one block (index 0: the whole fight; 1..12: between two D-pad DOWN presses). A, K, L
// and every class below them count presses in play only; notplay_* are the others.
struct InputBlock
{
  u64 reads = 0;
  int first_frame = 0;
  int last_frame = 0;
  s64 first_time_ns = 0;
  s64 last_time_ns = 0;
  std::array<u64, PATH_COUNT> reads_by_path{};
  u64 watched_reads = 0;
  int chan = -1;
  u64 first_updates = 0;
  u64 last_updates = 0;
  s64 first_watch_ns = 0;
  s64 last_watch_ns = 0;
  s64 longest_report_gap_ns = 0;
  u64 kept = 0;
  u64 dropped = 0;
  u64 extra_stores = 0;
  u64 K = 0;
  u64 L = 0;
  u64 merged = 0;
  u64 notplay_K = 0;
  u64 notplay_L = 0;
  u64 pending_first = 0;  // presses at the adapter not yet accounted, at the block's first read
  u64 pending_last = 0;   // and at its newest read
  std::array<u64, 16> lost_by_bit{};
  std::array<u64, 9> lost_held{};   // ms under 2, 4, 8, 12, 17, 25, 33, 50, over
  std::array<u64, 6> lost_gap{};    // ms under 12, 20, 34, 50, 100, over
  std::array<u64, LOST_CAUSES> lost_cause{};
  u64 lost_dropped_saw = 0;
  std::array<u64, 9> held{};        // every finished press, same classes as lost_held
  s64 shortest_held_ns = -1;
  std::array<u64, 5> repress{};     // ms under 2, 4, 8, 17, over
  std::array<u64, 8> wait{};        // ms under 4, 8, 12, 17, 25, 33, 50, over
  s64 wait_sum_ns = 0;
  s64 wait_max_ns = 0;
  u64 wait_n = 0;
  u64 wait_unknown = 0;
  u64 late1 = 0;
  u64 late2 = 0;
  u64 late3 = 0;
  // [held frames 1, 2, 3, 4+][kept reads that saw the press 1, 2, 3, 4+]
  std::array<std::array<u64, 4>, 4> held_by_kept{};
  u64 detail_unknown = 0;
  u64 B_raw = 0;
  u64 B_pad = 0;
  std::array<u64, 4> c_first{};
  std::array<u64, 4> c_last{};
  u64 c_own_first = 0;
  u64 c_own_last = 0;

  // Signed: a block can start with more pending than it ends with (a press that went down just
  // before the block's first read is in pending_first and, once kept, in K). Only the total is
  // floored at 0, so the blocks add up to block 0 (the whole fight).
  u64 A() const
  {
    const s64 a = static_cast<s64>(K + L + pending_last) - static_cast<s64>(pending_first);
    return a > 0 ? static_cast<u64>(a) : 0;
  }
  u64 NotPlayA() const { return notplay_K + notplay_L; }
};

// Feed it every live read in order. Whether a read was KEPT by the session is known one read
// later: the read before was kept if `stored` rose meanwhile. Game thread only.
class InputAccount
{
public:
  void Read(const ReadSample& sample);
  // The fight's end: settles the newest read against the store count as it stands now.
  void End(s64 stored_now);
  // True when the newest Read (or End) found the read before it kept.
  bool PrevKept() const { return m_prev_kept; }
  int Block() const { return m_block; }  // the open block, 1..12
  const InputBlock& BlockStats(std::size_t index) const { return m_blocks[index]; }
  u64 PendingNow() const { return m_blocks[0].pending_last; }

private:
  template <typename F>
  void Both(F&& f)
  {
    f(m_blocks[0]);
    f(m_blocks[static_cast<std::size_t>(m_block)]);
  }
  void Settle(s64 stored_now);
  // Presses at the adapter as of `read` that no kept read has accounted yet.
  u64 PendingAt(const ReadSample& read) const;
  void Kept(const ReadSample& p);
  void Drain(const ReadSample& cur);
  void Resolve();
  void ResolveOne(const FinishedPress& e);

  bool m_have_prev = false;
  ReadSample m_prev;
  bool m_prev_kept = false;
  bool m_need_reset = true;  // the next kept watched read only sets the counts
  int m_block = 1;
  bool m_switch_block = false;  // a D-pad DOWN press was kept: the next block opens at this read's end
  bool m_have_marker = false;
  s64 m_marker_ns = 0;
  std::array<InputBlock, MAX_BLOCKS + 1> m_blocks{};

  // As of the newest kept read.
  bool m_have_kept = false;
  bool m_kept_in_play = false;
  s64 m_kept_time_ns = 0;
  u16 m_kept_pad = 0;
  bool m_have_kept_raw = false;
  u16 m_kept_raw = 0;
  std::array<u32, 16> m_acct{};
  std::array<u32, 16> m_kept_serial{};
  std::array<u8, 16> m_kept_reads{};
  std::array<bool, 16> m_kept_play{};
  std::array<u32, 16> m_dropped_saw{};
  // The newest kept-to-kept interval (what a press lost in it is filed by).
  bool m_settle_play = false;
  s64 m_settle_interval_ns = -1;
  int m_settle_cause = LOST_SHORT;
  // The read gaps since the newest kept read.
  double m_iv_longest_gap_ms = 0;
  int m_iv_cause = -1;
  // Finished presses.
  bool m_drain_live = false;
  u32 m_drained = 0;
  std::array<FinishedPress, 64> m_pending{};
  std::size_t m_pending_n = 0;
  std::array<s64, 16> m_last_up_ns{};
};

// ---------------------------------------------------------------------------------------------
// The flick account (main stick X).
// ---------------------------------------------------------------------------------------------

constexpr std::array<int, 5> FLICK_LEVELS = {40, 56, 64, 72, 80};
constexpr std::size_t FLICK_LEVEL_64 = 2;
constexpr int FLICK_NEUTRAL = 22;  // |offset from the origin| up to this is neutral (SnapFightAxis)

struct FlickLevelStats
{
  u64 flicks = 0;
  u64 left = 0;
  u64 right = 0;
  // [made: whole frames the stick took, 0..3+][got: kept tilt samples before the level, 0..3+]
  std::array<std::array<u64, 4>, 4> table{};
  u64 slowed_strict = 0;  // got > ceil(ms / frame)
  u64 quick_strict = 0;   // got < floor(ms / frame)
  u64 got_sum = 0;
  s64 made_ns_sum = 0;    // / frame = the tilt samples an even 60 Hz reader would get in all
  u64 never = 0;          // reached at the adapter, seen by a kept sample, never kept at the level
  u64 unseen = 0;         // reached at the adapter, no kept sample saw the excursion
  std::array<u64, 5> ms_class{};  // ms under 8, 17, 33, 50, over
  s64 ms_max_ns = 0;
  u64 close = 0;  // kept samples under half a frame apart inside a flick (before the level)
  u64 far_apart = 0;   // over one and a half
};

struct FlickBlock
{
  u64 excursions = 0;
  u64 small = 0;  // peak under 40
  u64 trace_lost = 0;
  u64 origin_changes = 0;
  int origin_x = -1;  // the origin in use at the block's newest read; -1: not known
  std::array<FlickLevelStats, FLICK_LEVELS.size()> level{};
};

struct FlickRead
{
  s64 time_ns = 0;
  bool in_play = false;
  bool watched = false;  // false: this read gives no origin (the pad is not the adapter's)
  s8 centred_x = 0;      // main stick X the session is offered, offset from the centre
  u8 raw_x = 128;        // raw main stick X Input() returned for this read
};

// Feed it the adapter's changes of raw stick X in time order (Trace), then each read (Read) once
// the changes up to that read are in. Game thread only.
class FlickAccount
{
public:
  void SetBlock(int block) { m_block = block; }
  // One change of raw main stick X on the adapter thread.
  void Trace(s64 time_ns, u8 raw_x);
  // Changes were lost between two reads (the ring overran): the open excursion is not filed.
  void TraceLost();
  // `prev_kept`: the read before this one is now known to have been kept by the session.
  void Read(const FlickRead& read, bool prev_kept);
  // The glue's way in: feeds the sample's trace up to its read, then Read.
  void ReadWatch(const ReadSample& sample, bool prev_kept);
  void End(bool prev_kept);
  const FlickBlock& BlockStats(std::size_t index) const { return m_blocks[index]; }

private:
  struct Excursion
  {
    u32 id = 0;
    bool open = false;
    bool ended = false;
    bool finalized = true;
    bool unknown = false;
    bool seen = false;  // by a kept sample
    int dir = 0;
    int peak = 0;
    s64 leave_ns = 0;
    s64 end_ns = 0;
    std::array<bool, FLICK_LEVELS.size()> reached{};
    std::array<s64, FLICK_LEVELS.size()> reach_ns{};
    std::array<u32, FLICK_LEVELS.size()> tilt{};
    std::array<bool, FLICK_LEVELS.size()> kept_reached{};
    bool have_last_kept = false;
    s64 last_kept_ns = 0;
  };
  struct Remembered
  {
    FlickRead read;
    u32 label = 0;  // the excursion open at the read, 0 = none
  };
  template <typename F>
  void Both(F&& f)
  {
    f(m_blocks[0]);
    f(m_blocks[static_cast<std::size_t>(m_block)]);
  }
  void KeptSample(const Remembered& p);
  void File(std::size_t level, const Excursion& e);
  void Finalize(Excursion& e, bool in_play);

  int m_block = 1;
  std::array<FlickBlock, MAX_BLOCKS + 1> m_blocks{};
  bool m_origin_known = false;
  int m_origin = 128;
  std::array<Excursion, 8> m_exc{};
  u32 m_next_id = 1;
  int m_open = -1;  // index into m_exc
  bool m_after_loss = false;
  bool m_have_prev = false;
  Remembered m_prev;
  // ReadWatch's place in the adapter's trace.
  bool m_trace_live = false;
  int m_chan = -1;
  u32 m_fed = 0;
};

// ---------------------------------------------------------------------------------------------
// The glue. Game thread, except where said. Each returns at once unless S5 is on and a fight is
// open (FightBegin: unless S5 is on).
// ---------------------------------------------------------------------------------------------

// ORCA_S5_LOG is not "0". Callable from any thread.
bool On();
// S5 is on and a fight is open: for call sites that take clock reads only then.
bool FightOpen();
// Rollback.cpp, OnGameplayLoopTop, where region mode begins. Prints "S5 header".
void FightBegin(const Core::CPUThreadGuard& guard, int session_frame);
// Prints the fight's lines and closes it. `why` is not printed in a key (log sentence only).
void FightEnd(const char* why);
// First statement of OnGameplayLoopTop: one clock read and a copy of the counters.
void LoopTop();
// OnFrameBoundary, right after its `boundary_start` clock read: a raw copy only.
void BoundaryBegin(std::chrono::steady_clock::time_point boundary_start);
// After PadHistoryProof: one clock read; closes the shown frame; prints a due window line here
// (the only other window line is the one FightEnd prints first, S5 round 2).
void BoundaryEnd();
// A TagBit (or several) for the shown frame now running.
void Tag(u32 tags);
// The time of OnlineMatch::OnBoundary, net of the pacing sleep and the peer wait inside it.
void SessionStep(s64 ns);
// The time of the logic-step hook's own calls (HLE_Misc.cpp, OrcaLogicStep).
void LogicHook(s64 ns);
// A read hold event counted for the first time (GameplayRegion.cpp, beside ++h.events).
void HoldEvent();
// At each live controller read of the lead seat (Rollback.cpp, NoteControllerButtons, after
// NoteSourcePresses). `pad`: the Orca::Net::Pad the read returned. `watch_or_null`: the adapter
// thread's watch as copied for this read, or null when the pad did not come from Dolphin's own
// adapter. `path`: LeadPadPath as an int (Path above). `gap_cause_or_minus1`: the gap's dominant
// GapCause as an int when the gap was 34 ms or more and known, else -1.
void NoteRead(std::chrono::steady_clock::time_point read_time, const std::array<u8, 8>& pad,
              const GCAdapter::PressWatch* watch_or_null, int path, double gap_ms,
              int gap_cause_or_minus1, bool in_play);
// The adapter thread's own cost of the S5 additions, for "S5 cost" (optional): call with the
// nanoseconds one report's additions took, on every 256th report. Callable from any thread.
// NOT CALLED in this build: the plan's rule is no added clock read on the adapter thread, so
// "S5 cost" prints adapter_ns_avg=not_measured.
void AdapterCostAdd(s64 ns);

// What "S5 input" and "S5 shared" print of the game's own press counts.
struct PadEdges
{
  std::array<u64, 4> game_presses{};  // presses the game's logic consumed, by port (live steps)
  u64 own_play_presses = 0;           // the own port's, in play
  std::array<u64, 5> reads_by_path{};
  int port = -1;                      // the own port, -1: not known
};
}  // namespace Rollback::Step5

namespace Rollback
{
// Defined in Rollback.cpp (they return copies of its file statics; nothing is changed).
// hook_ns and session_ns are left 0: the glue adds its own.
Step5::Counters ReadStep5Counters(Core::System& system);
Step5::PadEdges Step5PadEdges();
int Step5SetHashEvery();
}  // namespace Rollback
