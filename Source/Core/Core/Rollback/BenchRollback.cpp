// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/BenchRollback.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/HostMusic.h"
#include "Core/Orca/JitWarm.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Session/Session.h"
#include "Core/PowerPC/MMU.h"
#include "Core/Rollback/BenchLog.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/LoopTop.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/Rollback/SoundDiag.h"
#include "Core/Rollback/Step5Log.h"
#include "Core/System.h"

namespace Rollback::Bench
{
namespace
{
// The game's recorder object, as GameplayRegion.cpp reads it (REC_BYTES). Kept per saved frame
// and written back after a load where the load did not restore it (the object is outside the
// rollback set, or partly outside).
constexpr u32 RECORDER_BYTES = 0x80;
constexpr std::size_t RECORDER_SLOTS = 16;  // more than the ring's 9

// Read by the hot paths (the pacing hooks, the loop top). Plain bools: game thread only.
bool s_active = false;
bool s_rerunning = false;
// The switch was set for a playback that is not a plain file.
bool s_ignored = false;

struct Stamp
{
  std::chrono::steady_clock::time_point wall{};
  u64 cycles = 0;
  u64 busy = 0;
  double slept_ms = 0;
};

struct RecorderCopy
{
  int frame = -1;
  std::array<u8, RECORDER_BYTES> bytes{};
};

struct State
{
  BenchLog::Config config;
  // Owned. Deleted in BoundaryEnd after the run (never inside ProcessBoundary, which holds a
  // pointer to it), or never (the process ends inside a run).
  RingPort* port = nullptr;
  bool begun = false;
  bool done = false;
  bool failed = false;
  bool end_pending = false;
  bool never_said = false;
  bool not_file_said = false;

  // From ReplayPlayback::Frame, at the newest live pass.
  bool ready = false;
  u32 recorder = 0;
  int records_total = 0;
  int same = 0;
  int judged = 0;
  std::string name;

  // The loop tops since the newest boundary.
  bool top_seen = false;
  u32 tops = 0;
  bool notes_at_top = false;

  // Frames, counted from the run's begin: `frame` is the newest frame run live (or about to be);
  // `next` the frame a re-run pass is running.
  int frame = 0;
  int next = 0;
  bool final_pass = false;
  int last_io_frame = -1;
  int last_chunk_frame = -1;
  int last_pause_frame = -1;
  bool disturbed = false;

  int record = 0;
  int last_check_record = -1;
  int check_records = 0;
  u64 check_sum = 0;
  u64 checks_hash = 0;
  u64 gameplay_sum = 0;

  int rollbacks = 0;
  std::array<u32, BenchLog::SKIP_REASONS> skipped{};
  u64 rerun_passes = 0;
  u64 rerun_io = 0;
  u64 load_failed = 0;
  u64 off_top = 0;
  u64 recorder_kept = 0;
  u64 recorder_restored_by_load = 0;
  u64 recorder_written_back = 0;
  u64 recorder_rerun_differs = 0;
  u64 recorder_in_set = 0;
  bool region_lost = false;
  // Proof that the forced rollbacks ran as a live one does (the reader voids the run otherwise):
  // hidden passes whose scene was drawn after all; the port's own count of loads and the 64-byte
  // granules the loads wrote back, as differences over the run.
  u64 hidden_drawn = 0;
  u64 port_loads_at_begin = 0;
  u64 granules_at_begin = 0;
  u64 port_loads = 0;
  u64 granules_restored = 0;
  // Live loop tops with a sound load or a stream prepare in flight (guarded as disc reads are);
  // forced loads that found the sound thread away from its queue, or the DSP in a mix (log only).
  u64 sound_io_tops = 0;
  u64 loads_sound_thread_away = 0;
  u64 loads_dsp_busy = 0;

  // Clocks.
  Stamp last_top;
  Stamp pass_from;
  bool pass_open = false;
  bool skip_hook_work = false;
  BenchLog::Pass pass_kind = BenchLog::Pass::Plain;
  BenchLog::Sample frame_work;
  u32 frame_reruns = 0;

  std::array<RecorderCopy, RECORDER_SLOTS> recorder_copies;
};
State s_state;

const BenchLog::Config* Resolve()
{
  const BenchLog::Config* const config = BenchLog::On();
  if (!config)
    return nullptr;
  const char* why = nullptr;
  if (Orca::Online::Enabled())
    why = "this process is online";
  else if (!Orca::UX::ReplayPlayback::Pending())
    why = "no replay playback is pending (ORCA_REPLAY_PLAY)";
  else if (!Orca::GameplayRollback())
    why = "gameplay-only rollback is off (ORCA_GAMEPLAY_ROLLBACK=1 is needed)";
  if (why)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: ORCA_TEST_BENCH_ROLLBACK is ignored: {}", why);
    return nullptr;
  }
  if (config->depth > 0 && config->every == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Rollback benchmark: on (TEST ONLY): save only (a save on every frame, NO "
                   "forced rollback), stop record {}; begins when the fight shows and its "
                   "countdown is over",
                   config->stop_record);
    return config;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Rollback benchmark: on (TEST ONLY): depth {}, a forced rollback every {} "
                 "frame(s), stop record {}; begins when the fight shows and its countdown is over",
                 config->depth, config->every, config->stop_record);
  return config;
}

// Null when the switch is off or ignored.
const BenchLog::Config* Switch()
{
  static const BenchLog::Config* const s_config = Resolve();
  return s_ignored ? nullptr : s_config;
}

// ORCA_TEST_BENCH_GUARD=<bits> (a test of this test; 0 unless set), read once:
// 1 = no forced load while the sound thread is away from its queue; 2 = none while the DSP is in
// a mix (frames skipped so count as skip_io); 8 = begin although the game streams music itself
// with sound rollback on (see TryBegin).
int MoreGuards()
{
  static const int s_bits = std::atoi(Orca::GetEnv("ORCA_TEST_BENCH_GUARD").c_str());
  return s_bits;
}

Stamp Now(Core::System& system)
{
  auto& timing = system.GetCoreTiming();
  Stamp stamp;
  stamp.wall = std::chrono::steady_clock::now();
  stamp.cycles = BenchLog::ThreadCycles();
  const u64 ticks = timing.GetTicks();
  const u64 idle = timing.GetIdleTicks();
  stamp.busy = ticks > idle ? ticks - idle : 0;
  stamp.slept_ms = timing.ThrottleSleptMs();
  return stamp;
}

// From `from` to `to`, the pacing sleep taken out of the wall time.
BenchLog::Sample Between(const Stamp& from, const Stamp& to)
{
  BenchLog::Sample sample;
  const s64 wall =
      std::chrono::duration_cast<std::chrono::nanoseconds>(to.wall - from.wall).count();
  const s64 slept = static_cast<s64>(std::max(to.slept_ms - from.slept_ms, 0.0) * 1e6);
  sample.wall_ns = std::max<s64>(wall - slept, 0);
  sample.thread_cycles = to.cycles > from.cycles ? to.cycles - from.cycles : 0;
  sample.busy_cycles = to.busy > from.busy ? to.busy - from.busy : 0;
  return sample;
}

void Add(BenchLog::Sample& sum, const BenchLog::Sample& sample)
{
  sum.wall_ns += sample.wall_ns;
  sum.thread_cycles += sample.thread_cycles;
  sum.busy_cycles += sample.busy_cycles;
}

// The pads the playback itself gives the game (neutral; the recorder supplies the fight's
// inputs from guest memory), by seat, for RingPort::SetPads.
Orca::Net::Pads PlaybackPads()
{
  Orca::Net::Pads pads{};
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    const std::optional<GCPadStatus> pad =
        Orca::UX::ReplayPlayback::PadOverride(Orca::Online::SeatPort(seat));
    pads[static_cast<std::size_t>(seat)] = pad ? Orca::Net::EncodePad(*pad) : Orca::Net::Pad{};
  }
  return pads;
}

void TimedSave(RingPort& port, int frame)
{
  const auto from = std::chrono::steady_clock::now();
  const u64 cycles = BenchLog::ThreadCycles();
  port.Save(frame);
  BenchLog::Sample sample;
  sample.thread_cycles = BenchLog::ThreadCycles() - cycles;
  sample.wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - from)
                       .count();
  BenchLog::AddPart(BenchLog::Part::Save, sample);
}

bool TimedLoad(RingPort& port, int frame)
{
  const auto from = std::chrono::steady_clock::now();
  const u64 cycles = BenchLog::ThreadCycles();
  const bool loaded = port.Load(frame);
  BenchLog::Sample sample;
  sample.thread_cycles = BenchLog::ThreadCycles() - cycles;
  sample.wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now() - from)
                       .count();
  if (loaded)
    BenchLog::AddPart(BenchLog::Part::Load, sample);
  return loaded;
}

const u8* RecorderBytes(Core::System& system, u32 recorder)
{
  if (recorder == 0 || !Region::IsMemAddr(recorder, RECORDER_BYTES))
    return nullptr;
  return Region::GuestRead(system.GetMemory()).Ptr(recorder, RECORDER_BYTES);
}

RecorderCopy& CopySlot(int frame)
{
  return s_state.recorder_copies[static_cast<std::size_t>(frame) % RECORDER_SLOTS];
}

// After Save(frame): the recorder as that frame begins. After a re-run's save the bytes must be
// the ones the live run left (counted when not).
void KeepRecorder(Core::System& system, int frame, bool rerun)
{
  State& s = s_state;
  const u8* const now = RecorderBytes(system, s.recorder);
  RecorderCopy& copy = CopySlot(frame);
  if (!now)
  {
    copy.frame = -1;
    return;
  }
  if (rerun && copy.frame == frame && std::memcmp(copy.bytes.data(), now, RECORDER_BYTES) != 0)
    ++s.recorder_rerun_differs;
  copy.frame = frame;
  std::memcpy(copy.bytes.data(), now, RECORDER_BYTES);
  ++s.recorder_kept;
}

// After Load(frame): the recorder must stand as it did when `frame` was saved, or the re-run
// would play later records. The load restores what the rollback set holds; the rest is written
// back here, a word at a time, through the guest write path.
void RestoreRecorder(const Core::CPUThreadGuard& guard, int frame)
{
  State& s = s_state;
  const RecorderCopy& copy = CopySlot(frame);
  const u8* const now = RecorderBytes(guard.GetSystem(), s.recorder);
  if (!now || copy.frame != frame)
    return;
  if (std::memcmp(copy.bytes.data(), now, RECORDER_BYTES) == 0)
  {
    ++s.recorder_restored_by_load;
    return;
  }
  std::string offsets;
  for (u32 at = 0; at < RECORDER_BYTES; at += 4)
  {
    if (std::memcmp(copy.bytes.data() + at, now + at, 4) == 0)
      continue;
    const u32 word = u32{copy.bytes[at]} << 24 | u32{copy.bytes[at + 1]} << 16 |
                     u32{copy.bytes[at + 2]} << 8 | u32{copy.bytes[at + 3]};
    PowerPC::MMU::HostWrite<u32>(guard, word, s.recorder + at);
    if (s.recorder_written_back == 0)
      offsets += fmt::format("{}+{:#x}", offsets.empty() ? "" : " ", at);
  }
  if (s.recorder_written_back++ == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Rollback benchmark: the game's recorder ({:08x}) is not wholly in the rollback "
                   "set: after a load its words are written back from the copy kept at the save "
                   "(first time: {})",
                   s.recorder, offsets);
  }
}

u64 Fold(u64 hash, u64 record, u64 sum)
{
  const std::array<u64, 3> values{hash, record, sum};
  return Harness::HashBytes(reinterpret_cast<const u8*>(values.data()), sizeof(values));
}

// Closes the run's engine side. The end lines are printed by PrintEnd, when the checks' final
// counts are known.
void Finish(const char* why)
{
  State& s = s_state;
  if (!s.begun || s.done)
    return;
  if (s.port)
  {
    if (s_rerunning)
    {
      s.port->SetResimulating(false);
      s.port->SetFinalResimFrame(false);
    }
    s.port_loads = s.port->Loads() - s.port_loads_at_begin;
    const u64 granules = Cow::GetCounters().region_granules_restored;
    s.granules_restored = granules > s.granules_at_begin ? granules - s.granules_at_begin : 0;
    s.port->EndRegionMode();
    Step5::FightEnd("the rollback benchmark's end");
  }
  s_rerunning = false;
  s_active = false;
  s.done = true;
  s.end_pending = true;
  s.pass_open = false;
  NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: run over ({}) at frame {}, record {}", why,
                 s.frame, s.record);
}

void PrintEnd(int same, int judged)
{
  State& s = s_state;
  if (!s.end_pending)
    return;
  s.end_pending = false;
  BenchLog::EndInfo info{};
  info.records = s.record;
  info.rollbacks = s.rollbacks;
  info.skipped = s.skipped;
  info.check_sum = s.check_sum;
  info.checks_hash = s.checks_hash;
  info.gameplay_sum = s.gameplay_sum;
  info.same = same;
  info.judged = judged;
  info.disturbed = s.disturbed;
  BenchLog::End(info);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Rollback benchmark: driver v1: depth={} frames={} rollbacks={} rerun_passes={} "
                 "check_records={} recorder_bytes_in_set={} recorder_restored_by_load={} "
                 "recorder_written_back={} recorder_rerun_differs={} rerun_io={} load_failed={} "
                 "off_top={} region_lost={} one_step_per_pass=1 port_loads={} "
                 "granules_restored={} hidden_drawn={} resim_hide={} sound_rollback={}",
                 s.config.depth, s.frame, s.rollbacks, s.rerun_passes, s.check_records,
                 s.recorder_in_set, s.recorder_restored_by_load, s.recorder_written_back,
                 s.recorder_rerun_differs, s.rerun_io, s.load_failed, s.off_top,
                 s.region_lost ? 1 : 0, s.port_loads, s.granules_restored, s.hidden_drawn,
                 Orca::ResimHideOn() ? 1 : 0, Orca::SoundRollbackOn() ? 1 : 0);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Rollback benchmark: sound v1: sound_io_tops={} loads_sound_thread_away={} "
                 "loads_dsp_busy={}",
                 s.sound_io_tops, s.loads_sound_thread_away, s.loads_dsp_busy);
  // ORCA_TEST_BENCH_HOST_MUSIC=1 only (TEST ONLY): what the music did over the run.
  if (Orca::HostMusic::BenchSwitch())
  {
    const Orca::HostMusic::PlayState play = Orca::HostMusic::GetPlayState();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Rollback benchmark: music v1: host_music_switch=1 game_own_calls={} "
                   "menu_calls_answered={} menu_calls_left_to_game={} stray_stream_frames={} "
                   "host_saw_match={} host_playing={} host_song={:#x} host_samples_played={}",
                   Orca::HostMusic::GameOwnCalls(), Orca::HostMusic::MenuMusicSkipped(),
                   Orca::HostMusic::MenuMusicNotSkipped(), Orca::HostMusic::StrayStreamFrames(),
                   Orca::HostMusic::InMatch() ? 1 : 0, play.playing ? 1 : 0, play.id, play.played);
  }
}

// At a live boundary before the run: the fight shows, its inputs play, the countdown is over.
void TryBegin(const Core::CPUThreadGuard& guard, const BenchLog::Config& config)
{
  State& s = s_state;
  if (s.failed || !s.ready || !Rollback::LoopTop::Installed() || IsResimulating())
    return;
  Core::System& system = guard.GetSystem();
  if (!Orca::JitWarm::SceneIsMatch(guard).value_or(false))
    return;
  const Region::MatchEndSignals end = Region::ReadMatchEnd(system.GetMemory());
  if (!end.in_fight_scene || end.Hold())
    return;
  s.config = config;
  // ORCA_TEST_BENCH_HOST_MUSIC=1 (TEST ONLY; false unless set): the app plays the match music as
  // in a live fight. The run begins only when not one music call of the match was left to the
  // game, at any depth.
  if (Orca::HostMusic::BenchSwitch())
  {
    const u64 own = Orca::HostMusic::GameOwnCalls();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Rollback benchmark: host music switch (TEST ONLY, ORCA_TEST_BENCH_HOST_MUSIC=1): "
                   "the app plays the match music, as in a live fight. GameOwnCalls() == {} at the "
                   "run's begin (must be 0); music calls outside the match answered {}, left to "
                   "the game {}; host music saw the match scene: {}",
                   own, Orca::HostMusic::MenuMusicSkipped(), Orca::HostMusic::MenuMusicNotSkipped(),
                   Orca::HostMusic::InMatch() ? "yes" : "NO");
    if (own > 0)
    {
      s.failed = true;
      NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: FAILED to begin: ORCA_TEST_BENCH_HOST_MUSIC=1 "
                               "is set and {} music call(s) of the match were left to the game "
                               "all the same. No run",
                     own);
      return;
    }
  }
  if (config.depth > 0)
  {
    // Replay playback plays the match song as the game's own stream (the music handle still holds
    // the menu song when the match begins, so host music leaves it to the game). A live fight has
    // no game stream. With sound rollback on, the first series (2026-12-24) crashed in the sound
    // thread a few hundred forced loads in. No run then, unless ORCA_TEST_BENCH_GUARD has bit 8.
    if (Orca::SoundRollbackOn() && Orca::HostMusic::GameOwnCalls() > 0 && (MoreGuards() & 8) == 0)
    {
      s.failed = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Rollback benchmark: FAILED to begin: sound rollback is on and the game "
                     "streams the match music itself in playback ({} music calls left to the game); "
                     "forced loads then crash the sound thread. No run. Set ORCA_SOUND_ROLLBACK=0 "
                     "(the runner does), or ORCA_TEST_BENCH_GUARD=8 to try anyway",
                     Orca::HostMusic::GameOwnCalls());
      return;
    }
    if (RingPort::Active() != nullptr)
    {
      s.failed = true;
      NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: FAILED to begin: another RingPort is active");
      return;
    }
    s.port = new RingPort(system, BenchLog::MAX_DEPTH);
    if (!s.port->BeginRegionMode())
    {
      // The port stays (ProcessBoundary holds a pointer to it); BoundaryEnd deletes it.
      s.failed = true;
      s.done = true;
      NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: FAILED to begin: region snapshots did not "
                               "turn on (see the line above); no run");
      return;
    }
    if (const Region::Mask* const mask = s.port->RegionMask();
        mask && RecorderBytes(system, s.recorder))
    {
      s.recorder_in_set = Region::BytesInSet(*mask, s.recorder, RECORDER_BYTES);
    }
    s.port_loads_at_begin = s.port->Loads();
    s.granules_at_begin = Cow::GetCounters().region_granules_restored;
    Step5::FightBegin(guard, 0);
  }
  BenchLog::Begin(config, s.name, s.records_total);
  s.begun = true;
  s_active = true;
  s.frame = 0;
  s.skip_hook_work = true;
  s.frame_work = {};
  s.frame_reruns = 0;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Rollback benchmark: run begins at game frame {}, record {} of {}; recorder "
                 "{:08x}, {} of its {} bytes in the rollback set",
                 end.game_frame, s.record, s.records_total, s.recorder, s.recorder_in_set,
                 RECORDER_BYTES);
  if (s.port)
  {
    TimedSave(*s.port, 0);
    KeepRecorder(system, 0, false);
    s.port->SetPads(0, PlaybackPads());
  }
}
}  // namespace

bool SwitchOn()
{
  return Switch() != nullptr;
}

bool Active()
{
  return s_active;
}

bool Rerunning()
{
  return s_rerunning;
}

bool OneStepPerPass()
{
  return s_active;
}

void AtLoopTop(const Core::CPUThreadGuard& guard, bool record_has_notes)
{
  if (!Switch())
    return;
  State& s = s_state;
  if (s.done)
    return;
  const Stamp now = Now(guard.GetSystem());
  if (s.pass_open)
  {
    // The first loop top after a boundary: the pass is over.
    s.pass_open = false;
    const BenchLog::Sample pass = Between(s.pass_from, now);
    BenchLog::AddPass(s.pass_kind, pass);
    Add(s.frame_work, pass);
    if (s.pass_kind == BenchLog::Pass::Live || s.pass_kind == BenchLog::Pass::Plain)
    {
      BenchLog::AddFrame(s.frame_work, s.frame_reruns);
      s.frame_work = {};
      s.frame_reruns = 0;
    }
  }
  ++s.tops;
  s.notes_at_top = s.notes_at_top || record_has_notes;
  s.top_seen = true;
  // The newest loop top: a disc read wait's time (several loop tops) is not the boundary's work.
  s.last_top = now;
}

void Step(const Core::CPUThreadGuard& guard)
{
  const BenchLog::Config* const config = Switch();
  if (!config)
    return;
  // ORCA_TEST_BENCH_HOST_MUSIC=1 (TEST ONLY; false unless set): host music's own frame step, which
  // a live session's boundary runs (BrawlModule::OnBoundary) and playback's does not. It follows
  // the match scene, the music volume fields and a rollback's music calls. Not in a re-run pass.
  if (Orca::HostMusic::BenchSwitch())
    Orca::HostMusic::Frame(guard, IsResimulating());
  State& s = s_state;
  const bool at_top = std::exchange(s.top_seen, false);
  const u32 tops = std::exchange(s.tops, 0);
  const bool notes = std::exchange(s.notes_at_top, false);
  if (s.done)
    return;
  if (!s.begun)
  {
    if (at_top)
      TryBegin(guard, *config);
    return;
  }
  if (!at_top)
  {
    // A boundary that is not the loop top's: nothing may be saved or loaded here.
    ++s.off_top;
    return;
  }
  Core::System& system = guard.GetSystem();
  auto& memory = system.GetMemory();
  RingPort* const port = s.port;
  const int depth = s.config.depth;
  if (!s_rerunning)
  {
    // The pass that ran frame s.frame live is over.
    if (!Orca::JitWarm::SceneIsMatch(guard).value_or(false))
    {
      Finish("the fight scene was left");
      return;
    }
    const int f = ++s.frame;
    if (!port)
      return;  // depth 0: the plain run
    if (!port->RegionMode())
    {
      s.region_lost = true;
      s.disturbed = true;
      NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: FAILED: region snapshots went off at frame "
                               "{}; the run ends",
                     f);
      Finish("region snapshots went off");
      return;
    }
    // As the live loop top does (Rollback.cpp, OnGameplayLoopTop): follow the heap layout; the
    // sound checks' loop top (it sets the audio clock again during a re-run).
    port->RefreshRegion();
    SoundDiag::OnLoopTop(memory, true);
    TimedSave(*port, f);
    KeepRecorder(system, f, false);
    // Disc reads: a wait ran before this boundary, the record about to be played carries a
    // read's note, or a request is queued. No forced rollback may reach back across such a frame.
    // Sound loads and music stream prepares too (2026-12-24, after the first series crashed in the
    // sound thread): a live fight waits for them at every loop top (Region::RunIoWait), playback's
    // wait does not, and a region load under one takes the sound heap away from a thread at work.
    const u32 sound_io = Region::SoundIoPending(Region::GuestRead(memory));
    if (sound_io != 0)
      ++s.sound_io_tops;
    if (tops > 1 || notes || Region::ReplayIoWaitActive() || sound_io != 0 ||
        Region::FileIoPendingFor(Region::GuestRead(memory), false) != 0)
    {
      s.last_io_frame = f;
    }
    bool roll = false;
    // Where the sound thread and the DSP stand at this loop top. Counted at every forced load (log
    // only: a live load is not guarded by these; MoreGuards() bits 1 and 2 make them guards).
    const int s_more_guards = MoreGuards();
    const Region::SoundCheck sound = Region::ReadSoundAtLoopTop(memory);
    const bool sound_away =
        sound.instance != 0 && (sound.queue != sound.expected_queue || sound.state != 4);
    const bool dsp_busy = sound.dsp_ready != 1;
    // every 0: the save-only run. Region mode and the save as in a depth run, no forced rollback.
    if (s.config.every > 0 && f % s.config.every == 0)
    {
      const Region::MatchEndSignals end = Region::ReadMatchEnd(memory);
      const int to = f - depth;
      if (end.Hold() || !end.in_fight_scene)
        ++s.skipped[BenchLog::SKIP_GUARD];
      else if (f < WARM_FRAMES || to < 0)
        ++s.skipped[BenchLog::SKIP_WARM];
      else if (to <= s.last_io_frame)
        ++s.skipped[BenchLog::SKIP_IO];
      else if (((s_more_guards & 1) != 0 && sound_away) || ((s_more_guards & 2) != 0 && dsp_busy))
        ++s.skipped[BenchLog::SKIP_IO];
      else if (to <= s.last_chunk_frame)
        ++s.skipped[BenchLog::SKIP_CHUNK];
      else if (to <= s.last_pause_frame)
        ++s.skipped[BenchLog::SKIP_PAUSE];
      else
        roll = true;
    }
    if (roll)
    {
      const int to = f - depth;
      if (sound_away)
        ++s.loads_sound_thread_away;
      if (dsp_busy)
        ++s.loads_dsp_busy;
      if (!TimedLoad(*port, to))
      {
        ++s.load_failed;
        s.disturbed = true;
        // Load took the throttle's reference; this gives it back.
        port->SetResimulating(false);
        if (s.load_failed == 1)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: FAILED: the load of frame {} at frame {} "
                                   "did not work; no rollback there",
                         to, f);
        }
        roll = false;
      }
      else
      {
        RestoreRecorder(guard, to);
        port->SetResimulating(true);
        s.final_pass = depth == 1;
        port->SetFinalResimFrame(s.final_pass);
        port->SetPads(to, PlaybackPads());
        s.next = to;
        s_rerunning = true;
        ++s.rollbacks;
        s.frame_reruns = 0;
      }
    }
    if (!roll)
      port->SetPads(f, PlaybackPads());
    return;
  }
  // A re-run pass is over: it ran frame s.next.
  const int f = s.frame;
  const int g = s.next;
  ++s.rerun_passes;
  ++s.frame_reruns;
  port->RefreshRegion();
  SoundDiag::OnLoopTop(memory, false);
  // The guards keep disc reads out of the window; say so if a re-run meets one anyway.
  if (tops > 1 || Region::FileIoPendingFor(Region::GuestRead(memory), false) != 0 ||
      Region::SoundIoPending(Region::GuestRead(memory)) != 0)
  {
    ++s.rerun_io;
  }
  TimedSave(*port, g + 1);
  KeepRecorder(system, g + 1, true);
  if (g + 1 < f)
  {
    s.next = g + 1;
    port->SetPads(g + 1, PlaybackPads());
    s.final_pass = g + 1 == f - 1;
    port->SetFinalResimFrame(s.final_pass);
    return;
  }
  port->SetResimulating(false);
  port->SetFinalResimFrame(false);
  s.final_pass = false;
  s_rerunning = false;
  port->SetPads(f, PlaybackPads());
}

bool PlaybackPassDone(const Core::CPUThreadGuard& guard, const PlaybackPass& pass)
{
  const BenchLog::Config* const config = Switch();
  if (!config)
    return false;
  State& s = s_state;
  if (!pass.file_source)
  {
    // Watching a room or following a chain: not this benchmark's input. Nothing more is done.
    s_ignored = true;
    if (!std::exchange(s.not_file_said, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: ORCA_TEST_BENCH_ROLLBACK is ignored: the "
                               "playback's source is not a plain .sse file");
    }
    return false;
  }
  s.same = pass.same;
  s.judged = pass.judged;
  if (s.done || s.failed)
    return true;
  s.ready = pass.showing && pass.played > 0 && pass.recorder != 0;
  s.recorder = pass.recorder;
  s.records_total = pass.records;
  if (!s.begun)
  {
    s.name = pass.name;
    if (pass.played > 0)
      s.record = pass.played;
    return false;
  }
  if (pass.played <= 0)
    return false;
  s.record = pass.played;
  const bool stop = config->stop_record > 0 && pass.played >= config->stop_record;
  const bool check = pass.check_record && pass.played != s.last_check_record;
  if (check || stop || pass.played % GAMEPLAY_SUM_EVERY == 0)
  {
    const u64 sum = Harness::ReplayCheckSum(guard.GetSystem());
    if (check)
    {
      s.last_check_record = pass.played;
      ++s.check_records;
      s.check_sum = sum;
      s.checks_hash = Fold(s.checks_hash, static_cast<u64>(pass.played), sum);
    }
    if (stop || pass.played % GAMEPLAY_SUM_EVERY == 0)
      s.gameplay_sum = sum;
  }
  if (stop)
  {
    Finish("the stop record");
    return true;
  }
  return false;
}

void NoteChunkChange()
{
  if (s_active)
    s_state.last_chunk_frame = s_state.frame;
}

void NoteDisturbed()
{
  if (!s_active)
    return;
  State& s = s_state;
  if (!std::exchange(s.disturbed, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: DISTURBED at frame {}: a pause, a seek, a clip "
                             "or fast forward; the run does not count",
                   s.frame);
  }
  s.last_pause_frame = s.frame;
}

void PlaybackEnded(const Core::CPUThreadGuard& guard, int same, int judged)
{
  static_cast<void>(guard);
  if (!Switch())
    return;
  State& s = s_state;
  if (s.begun && !s.done)
    Finish("playback ended");
  if (s.end_pending)
  {
    PrintEnd(same, judged);
  }
  else if (!s.begun && !std::exchange(s.never_said, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Rollback benchmark: playback ended and no run began{}",
                   s.failed ? " (it failed to begin)" : " (the fight never showed with its "
                                                        "inputs playing and the countdown over)");
  }
}

void BoundaryEnd(const Core::CPUThreadGuard& guard)
{
  if (!Switch())
    return;
  State& s = s_state;
  if (s.done)
  {
    // The run ended in this boundary or an earlier one. If playback did not end with it, the end
    // lines are printed here with the checks' counts as last seen.
    if (s.end_pending)
      PrintEnd(s.same, s.judged);
    if (s.port)
    {
      // Outside ProcessBoundary: nothing holds the pointer now.
      delete s.port;
      s.port = nullptr;
    }
    return;
  }
  if (!s.begun)
    return;
  const Stamp now = Now(guard.GetSystem());
  // The boundary's own work since the newest loop top belongs to the shown frame (not at the
  // run's first boundary: that one turned region mode on and printed the header).
  if (!std::exchange(s.skip_hook_work, false))
    Add(s.frame_work, Between(s.last_top, now));
  s.pass_kind = s.config.depth == 0 ? BenchLog::Pass::Plain :
                !s_rerunning        ? BenchLog::Pass::Live :
                s.final_pass        ? BenchLog::Pass::Final :
                                      BenchLog::Pass::Hidden;
  // ProcessBoundary (run just before this) decided whether the pass about to run hides its scene.
  if (s.pass_kind == BenchLog::Pass::Hidden && !SceneHidden())
    ++s.hidden_drawn;
  s.pass_from = now;
  s.pass_open = true;
}
}  // namespace Rollback::Bench
