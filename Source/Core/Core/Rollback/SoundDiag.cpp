// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/SoundDiag.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "AudioCommon/AudioCommon.h"
#include "Common/Logging/Log.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DSP.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Orca/HostMusic.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Voices.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"

namespace Rollback::SoundDiag
{
namespace
{
constexpr u32 GAME_FRAME_COUNTER = 0x901812A4;  // g_GameFrame.frameCounter
constexpr u32 SND_SYSTEM_PTR = 0x805A01D0;      // g_sndSystem
constexpr u32 SS_FIELDS = 0x700;                // m_bgmVolume, m_bgmDuck, m_bgmFade (+0x8)
constexpr u32 SS_BALANCE = 0x714;               // m_bgmBalance
// A second start of the same sample data within this many audio frames (~213 ms, more than the
// deepest rollback, 7 frames = ~22 audio frames) counts as a double. "Across a load" (the doubled
// sound effect): the earlier voice started inside the span the load rewound and still plays, and
// the new one started after the load; else an ordinary double (the game playing a sound twice).
constexpr u64 DOUBLE_WINDOW = 40;
// Voice position after the re-run against before the load, in the voice's own per-audio-frame
// steps: exact up to 0.5, one frame up to 1.5, drifted up to 32, beyond that looped or restarted.
constexpr double EXACT_FRAMES = 0.5;
constexpr double ONE_FRAME = 1.5;
constexpr double JUMP_FRAMES = 32;
// A speaker join this far (16-bit) from where the last two samples were heading is a click.
constexpr int CLICK_JUMP = 8192;
// An effect bus whose returned samples average this much (16-bit, after the bus volume) in an
// audio frame counts as bringing sound back.
constexpr double FX_LEVEL = 64.0;
// A jump counts against loudness when it passes LOUD_RATIO times the previous frame's mean level,
// and LOUD_FLOOR (so that near-silence doesn't count every wiggle).
constexpr int LOUD_RATIO = 4;
constexpr int LOUD_FLOOR = 2048;
constexpr u32 HOST_MUSIC_FRAME = 96;
constexpr u32 DETAILED = 10;
constexpr u64 SUMMARY_EVERY = 500;
constexpr u32 FRAME_RING = 512;

struct Voice
{
  bool running = false;
  u32 current = 0;
  u32 end = 0;
  u32 step = 0;     // the last per-frame advance of current (0: not yet known)
  u64 started = 0;  // the audio frame it started in (0: before tracking, or restored)
  u64 seen = 0;     // the last audio frame it was in the list
};

struct Fields
{
  bool valid = false;
  float volume = 0, duck = 0, fade = 0, balance = 0;
  bool operator==(const Fields& o) const
  {
    return valid == o.valid && volume == o.volume && duck == o.duck && fade == o.fade &&
           balance == o.balance;
  }
};

// One loop top per game frame, its latest pass (live or re-run): the audio frame count and phase
// then, and the audio frames until the next frame's loop top (that run of the frame, if no load
// came between).
struct Top
{
  u32 game_frame = ~0u;
  u64 ax = 0;         // s_ax at the loop top
  double phase = -1;  // fraction of an audio frame since the last one (-1 unknown)
  u32 ax_frames = 0;  // 7
  bool ax_known = false;
  u64 tl = 0;  // 9: voice passes on this timeline at the loop top
  // The audio clock at the loop top: blocks left in the DMA's buffer, ticks to the next block.
  u32 dma_remaining = 0;
  s64 dma_ticks = -1;
  // Emulated ticks since the loop top before, or since the load for the first re-run frame (-1:
  // not known), and how many of them the CPU spent idle (waiting, mostly for the video frame).
  s64 since_prev = -1;
  s64 idle_prev = -1;
};

struct Stats
{
  // 1 and 4 (new)
  u64 compared = 0, exact = 0, one = 0, drifted = 0, jumped = 0, too_new = 0, cut = 0, added = 0;
  double worst_drift = 0;
  // 2
  u64 starts = 0, restored = 0, doubles_across = 0, doubles_other = 0, doubles_logged = 0;
  // 6 and 1 (new): clicks by what came with them
  u64 joins = 0, rollback_joins = 0, catchup_joins = 0, clicks = 0;
  u64 clicks_mismatch = 0, clicks_changed = 0, clicks_neither = 0, clicks_logged = 0;
  // Baseline: ordinary joins over the same threshold. Effects: live audio frames, re-run joins,
  // clicks and ordinary joins and clicks while an effect bus brought sound back.
  u64 ordinary_clicks = 0, fx_frames = 0, rollback_joins_fx = 0, clicks_fx = 0;
  u64 ordinary_joins_fx = 0, ordinary_clicks_fx = 0;
  // Effects or voices: clicks whose effect buses alone jumped by half the gap or more, and the
  // effects' own join gap summed (ordinary, after a re-run).
  u64 clicks_wet = 0, ordinary_clicks_wet = 0;
  double sum_wet_join = 0, sum_wet_rollback_join = 0;
  // By depth (frames rolled back, 1..7, 8 = 8 or more): re-run joins and clicks.
  std::array<u64, 9> depth_joins{}, depth_clicks{};
  // Gap spread: under 2k, 2-4k, 4-8k, 8-16k, 16k and over.
  std::array<u64, 5> ordinary_spread{}, rollback_spread{};
  // Against loudness: a jump over LOUD_RATIO times the previous frame's level (and LOUD_FLOOR).
  u64 loud_clicks = 0, ordinary_loud_clicks = 0;
  // JP voices: lines swapped, lines with effect sends, swapped voice frames (and those with
  // English sends but no JP ones), the sends moved per bus, and unswapped voice-pack frames.
  u64 jp_lines = 0, jp_lines_fx = 0, jp_frames = 0, jp_frames_lost = 0;
  std::array<double, 3> jp_english{}, jp_japanese{};
  u64 jp_samples = 0;
  u64 jp_leak_frames = 0, jp_leak_frames_fx = 0;
  double jp_leak_sum = 0;
  u64 jp_leak_samples = 0;
  // JP voices, more: audio frames switched on but not yet loaded (and the audio frame it became
  // ready, 0 not in this match); near-misses; lines by sound group; and, [0] ordinary against [1]
  // around a rollback (a re-run, its catch-up passes, or the first audio frame after a load):
  // lines started, lines started while the same line played in JP, jumps back and ahead, cuts.
  u64 jp_not_ready = 0, jp_ready_at = 0, jp_near = 0;
  std::map<std::string, u64> jp_groups;
  std::array<u64, 2> jp_starts{}, jp_overlaps{}, jp_back{}, jp_ahead{}, jp_cuts{};
  std::array<u64, 4> jp_put_back{};
  // Put-back lines: distance between the held JP voice and where its English voice put it
  // (samples of the JP clip), summed and worst, carried on / moved back / moved ahead.
  std::array<double, 3> jp_put_back_sum{};
  std::array<u32, 3> jp_put_back_worst{};
  // Holds and put-backs (must match), and lines started in a re-run that play on into live play
  // (joined part-way: how far in, ms, summed and worst).
  u64 jp_holds = 0, jp_put_backs = 0, jp_rerun_lines = 0;
  double jp_rerun_ms_sum = 0, jp_rerun_ms_worst = 0;
  // The effects' own join on the first three live audio frames after a re-run (mean and over
  // CLICK_JUMP), to catch a jump the hand-off ring moves later.
  std::array<double, 3> wet_after_sum{};
  std::array<u64, 3> wet_after_n{}, wet_after_big{};
  // The hand-off ring: per bus, audio frames compared with the frame three before, and those
  // whose buffers didn't repeat it (must be 0: else roles are mapped to the wrong buffers).
  std::array<u64, 3> ring_frames{}, ring_off{};
  // Audio-frame anomalies, [0] ordinary / [1] near a load (a re-run, or within three audio frames
  // of a load): the same command list address twice in a row (AX alternates two), __AXOutDspReady
  // at 2 (overrun: the game skipped a frame) when a list arrived, a list over 1.5 periods after
  // the one before (a frame missing) or under 0.5 (an extra one), the ring words not stepping as
  // they usually do.
  std::array<u64, 2> cmd_same{}, cmd_overrun{}, cmd_late{}, cmd_early{}, cmd_ring_odd{},
      cmd_lists{};
  int worst_join = 0, worst_rollback_join = 0, worst_catchup_join = 0;
  double sum_join = 0, sum_rollback_join = 0, sum_catchup_join = 0;
  // 7 and 2 (new): phase shift by outcome. ax_*: voice passes (aligned) against the replaced run;
  // raw_*: audio frames as they came.
  u64 ax_compared = 0, ax_equal = 0, ax_one = 0, ax_unknown = 0, nested = 0;
  s64 ax_worst = 0;
  u64 raw_equal = 0, raw_one = 0;
  // Alignment: passes skipped in re-runs, extra passes after them, loads with no target, owed
  // passes over the cap.
  u64 align_skipped = 0, align_extra = 0, align_untargeted = 0, align_capped = 0;
  double phase_sum_equal = 0, phase_sum_off = 0;
  u64 phase_n_equal = 0, phase_n_off = 0;
  // 8
  u64 field_changes = 0;
  // 5 (new): host music
  u64 music_frames = 0, music_skips = 0, music_rollback_joins = 0, music_rollback_skips = 0;
  u64 music_logged = 0;
  // 9: the re-run's voices against the audio they replaced, voice pass by voice pass. Rollbacks
  // compared to the last pass, those with every pass the same, where the first difference came
  // (pass 1, passes 2-6, later), what it was (AudioCause), rollbacks whose last pass was the same,
  // the step at the join (under 256, 2048, 8192, over), the load's phase shift summed for the same
  // and the differing ones, clicks by what the comparison says, and rollbacks not compared.
  u64 audio_n = 0, audio_same = 0, audio_last_same = 0, audio_logged = 0;
  std::array<u64, 3> audio_first_at{};
  std::array<u64, 8> audio_cause{};
  std::array<u64, 4> audio_step{};
  double audio_shift_same = 0, audio_shift_diff = 0;
  u64 audio_shift_same_n = 0, audio_shift_diff_n = 0;
  u64 audio_clicks_same = 0, audio_clicks_step = 0, audio_clicks_other = 0, audio_clicks_unknown = 0;
  u64 audio_nested = 0, audio_unknown = 0, audio_incomplete = 0;
  // The speaker join: rollbacks joined, samples kept and DMA samples left out; the join as it
  // would have been (straight on from the DMA), into the kept audio, and back to the DMA (gap
  // summed, and over CLICK_JUMP); ordinary block joins for scale; rollbacks not joined (no audio
  // kept, a load while still leaving blocks out) and joins ended by the cap. The audio clock:
  // loads that set it back, and how many blocks it moved, summed.
  u64 spk_joins = 0, spk_kept = 0, spk_left_out = 0;
  double spk_old_sum = 0, spk_kept_sum = 0, spk_back_sum = 0, spk_ordinary_sum = 0;
  u64 spk_old_clicks = 0, spk_kept_clicks = 0, spk_back_clicks = 0, spk_ordinary_clicks = 0;
  u64 spk_ordinary = 0, spk_backs = 0;
  u64 spk_no_audio = 0, spk_busy = 0, spk_capped = 0;
  u64 clock_set = 0, clock_moved = 0, clock_unknown = 0;
  // Re-run timing against the replaced run, at the re-run's loop tops: [0] the second frame's,
  // [1] later ones, [2] the one that ends the re-run. Drift = how far the next audio frame is
  // from where it was at that loop top in the replaced run, in audio frames (before the clock is
  // set again). Frame length: emulated time between loop tops, re-run against replaced run.
  std::array<u64, 3> top_n{}, top_big{};
  std::array<double, 3> top_drift{}, top_signed{};
  u64 len_n = 0, len_big = 0, clock_tops = 0;
  // First difference by re-run game frame: 1, 2, 3, 4 and later.
  std::array<u64, 4> audio_first_frame{};
  // The re-run's largest clock drift, when its audio was the same in every pass / not.
  std::array<double, 2> audio_drift{};
  std::array<u64, 2> audio_drift_n{}, audio_drift_big{};
  // The join back to live audio by what the re-run's audio did: [0] same in every pass, [1]
  // differed but its last pass was the same, [2] last pass differed, [3] not compared.
  std::array<u64, 4> back_n{}, back_clicks{};
  std::array<double, 4> back_sum{};
  // A re-run frame's emulated length less the replaced frame's, in audio frames, for the
  // re-run's first / later / last frame: all of it, the part the CPU was busy, the part it was
  // idle; how many were 2.5 audio frames or more apart (about half a video frame).
  // The fade at a join ([0] into the kept audio, [1] back to live): joins faded, joins left
  // alone (the gap no larger than ordinary audio's), the offset faded out, the gap after it.
  std::array<u64, 2> fade_n{}, fade_skipped{}, fade_after_clicks{};
  std::array<double, 2> fade_offset{}, fade_after{};
  // Block joins in the NEAR_BLOCKS blocks after a join back to live, as heard.
  u64 near_n = 0, near_clicks = 0;
  // What differed in the re-run's last pass (AudioCause).
  std::array<u64, 8> audio_last_cause{};
  // Sound starts the re-run moved: begun earlier / later by 1, 2, 3+ voice passes; the re-run
  // game frame they began in (1, 2, 3, later); starts on one side only for 3+ passes (a changed
  // input); starts too near the end to tell.
  std::array<u64, 3> start_early{}, start_late{};
  std::array<u64, 4> start_moved_frame{};
  u64 start_only_rerun = 0, start_only_replaced = 0, start_undecided = 0;
  // Voice passes in a re-run frame against the replaced frame, and the audio-frame phase at the
  // loop top, for the re-run's first / later / last frame.
  std::array<u64, 3> passes_n{}, passes_differ{}, tphase_n{};
  std::array<double, 3> tphase_drift{};
  std::array<u64, 3> flen_n{}, flen_far{};
  std::array<double, 3> flen_all{}, flen_busy{}, flen_idle{}, flen_abs{};
  u64 timing_logged = 0;
  double len_diff = 0, len_signed = 0;
  // loads
  u64 loads = 0;
};

bool s_region = false;
// This audio frame's effect buses: the loudest bus's mean level, and which buses passed FX_LEVEL.
double s_fx_level = 0;
u32 s_fx_buses = 0;
u64 s_ax = 1;   // audio frames since the region began (from 1: 0 means "unknown" in Voice)
u64 s_adv = 0;  // voice passes since the region began (audio frames as the voices see them)

// Alignment: during a re-run, the voice passes owed to reach the replaced run's count; after it,
// the passes still owed for the first live audio frame.
struct Align
{
  bool active = false;
  u64 target = 0;
  u64 done = 0;
};
Align s_align;
u64 s_owed = 0;
constexpr u64 MOST_OWED = 3;
int s_passes_this_frame = 1;  // 0: the voices weren't processed (or listed) this audio frame
std::unordered_map<u32, Voice> s_voices;
Stats s_stats;

struct Pending
{
  bool active = false;
  bool nested = false;
  std::unordered_map<u32, Voice> voices;
  Fields fields;
  u32 game_frame = 0;     // at the load (the frame about to run)
  u32 restore_frame = 0;  // after the restore
  u64 ax_at_load = 0;
  u64 adv_at_load = 0;
  double phase_at_load = -1;
  double phase_restored = -1;  // at the restored frame's loop top when it was saved
  bool first_known = false;    // 7: audio frames of the span's last run before the load
  u64 first = 0;
};
Pending s_pending;

// The latest load: its audio frame, the audio frame of the loop top it restored, and the first
// audio frame after it (restored voices, not starts).
u64 s_last_load_ax = 0;
u64 s_last_restore_ax = 0;
bool s_any_load = false;
bool s_first_after_load = false;

// 9: the re-run's voices against the audio they replaced. Every voice pass has a place on the
// timeline (s_tl: passes since the region began, set back by a load to the restored loop top's);
// the last PASS_RING passes are kept by place, and a pass run again at a place is compared with
// the one before it there: each voice's share of the dry main mix, and its settings.
struct VoiceRec
{
  u32 pb = 0, current = 0, end = 0, ratio = 0;
  u16 volume = 0, main_l = 0, main_r = 0;
  bool running = false;
  int last_l = 0, last_r = 0;
  u32 level = 0;
  u64 hash = 0;
};
struct PassRec
{
  u64 tl = ~0ull;
  bool live = false;
  std::array<int, 96> left{}, right{};
  std::vector<VoiceRec> voices;
};
constexpr std::size_t PASS_RING = 128;
constexpr int AUDIO_SAME = 8;
constexpr u32 AUDIO_LOGGED = 40;
std::array<PassRec, PASS_RING> s_passes;
PassRec s_pass_now;
u64 s_tl = 0;
enum AudioCause
{
  OnlyReplaced,
  OnlyRerun,
  OtherSound,
  Position,
  Pitch,
  Volume,
  MixLevel,
  SamplesOnly
};
constexpr std::array<const char*, 8> AUDIO_CAUSE_NAMES = {
    "a sound only in the replaced run", "a sound only in the re-run", "another sound on the voice",
    "position",                         "pitch",                      "volume",
    "mix level",                        "samples only"};
struct RerunAudio
{
  bool active = false, nested = false, valid = false;
  u64 tl_load = 0, tl_restore = 0;
  u32 game_frame = 0, restore_frame = 0;
  double shift = -1;
  u32 compared = 0, missing = 0;
  u32 first_diff = 0;  // the first differing pass, from 1 (0: none)
  int first_max = 0, first_cause = -1;
  std::string first_text;
  // The re-run game frame (from 1) the first difference fell in; the largest clock drift and
  // frame-length difference at this re-run's loop tops, in audio frames (-1: none measured).
  u32 first_frame = 0;
  double drift_most = -1, length_most = -1;
  int last_max = 0, step = 0;
  bool last_live = false;
  std::string last_text;
};
RerunAudio s_rerun_audio, s_last_audio;

// Sound starts the re-run moved: a voice running on one side only (re-run or replaced run) that
// was running on neither side the pass before; when both sides run it, the start was moved by
// the passes between.
struct MovedStart
{
  bool rerun = false;
  u32 pass = 0, end = 0, frame = 0;
};
std::unordered_map<u32, MovedStart> s_moved;
std::vector<u64> s_moved_before;  // voices (pb and end) running on either side the pass before

// The speaker join (SoundDiag.h). Kept: big-endian right/left pairs, as the DMA reads them.
struct SpeakerJoin
{
  enum class State
  {
    Idle,
    Kept,       // audio kept at a load, waiting for the first block after the re-run
    LeavingOut  // kept audio sent; the DMA's blocks are left out until the first live buffer
  };
  State state = State::Idle;
  std::vector<s16> kept;
  bool resume_known = false;
  u32 resume = 0;  // the first buffer mixed live after the re-run
  u32 left_out = 0;
};
SpeakerJoin s_join;
u32 s_last_live_lr = 0;
bool s_heard = false;
std::array<int, 2> s_heard_last{}, s_heard_prev{};
// A buffer is 12 blocks; four buffers with none of them the live one ends the join.
constexpr u32 MOST_LEFT_OUT = 48;

bool SpeakerJoinOn()
{
  static const bool on = [] {
    const char* v = std::getenv("ORCA_SPEAKER_JOIN");
    return !(v && v[0] == '0');
  }();
  return on && Orca::SoundRollbackOn();
}

bool AudioClockOn()
{
  static const bool on = [] {
    const char* v = std::getenv("ORCA_SOUND_CLOCK");
    return !(v && v[0] == '0');
  }();
  return on && Orca::SoundRollbackOn();
}

// ORCA_SOUND_CLOCK=1: set the clock at the load only, not again at each re-run loop top.
bool AudioClockEveryTop()
{
  static const bool on = [] {
    const char* v = std::getenv("ORCA_SOUND_CLOCK");
    return !(v && v[0] == '1');
  }();
  return on && AudioClockOn();
}

u32 SameMemory(u32 address)
{
  return address & 0x3FFFFFFF;
}

int SpeakerSample(const s16* pairs, std::size_t i, std::size_t channel)
{
  const u8* p = reinterpret_cast<const u8*>(pairs + 2 * i + channel);
  return static_cast<s16>((p[0] << 8) | p[1]);
}

void PutSpeakerSample(s16* pairs, std::size_t i, std::size_t channel, int value)
{
  value = std::clamp(value, -32768, 32767);
  u8* p = reinterpret_cast<u8*>(pairs + 2 * i + channel);
  p[0] = static_cast<u8>((value >> 8) & 0xff);
  p[1] = static_cast<u8>(value & 0xff);
}

// The fade at a join (run 032418): a re-run whose audio ends different from the audio it
// replaced (a corrected input started or dropped a sound, or a voice an audio frame off) leaves
// a step where the speakers go back to live audio. The step is taken out as an offset that
// starts at the step's size and fades to nothing over FadeSamples() samples: the first sample
// carries on from where the heard audio was heading, with no click. Speaker output only; game
// memory and the DSP are untouched. ORCA_SPEAKER_FADE=0 off, =N the length in samples.
struct SpeakerFade
{
  u32 left = 0;
  std::array<int, 2> offset{};
};
SpeakerFade s_fade;
double s_ordinary_gap = 0;  // running mean of the ordinary block joins' gap
u32 s_near_left = 0;
constexpr u32 NEAR_BLOCKS = 32;
constexpr double FADE_FLOOR = 1024;

u32 FadeSamples()
{
  static const u32 samples = [] {
    const char* v = std::getenv("ORCA_SPEAKER_FADE");
    if (!v || !v[0])
      return 256u;
    const int n = std::atoi(v);
    return n <= 0 ? 0u : static_cast<u32>(std::clamp(n, 16, 4096));
  }();
  return SpeakerJoinOn() ? samples : 0;
}

// The first sample of a piece against where the last two heard were heading.
int HeardGap(const s16* pairs)
{
  if (!s_heard)
    return 0;
  int worst = 0;
  for (std::size_t c = 0; c < 2; ++c)
  {
    const int heading = 2 * s_heard_last[c] - s_heard_prev[c];
    worst = std::max(worst, std::abs(SpeakerSample(pairs, 0, c) - heading));
  }
  return worst;
}

void NoteHeard(const s16* pairs, std::size_t samples)
{
  if (samples < 2)
    return;
  for (std::size_t c = 0; c < 2; ++c)
  {
    s_heard_prev[c] = SpeakerSample(pairs, samples - 2, c);
    s_heard_last[c] = SpeakerSample(pairs, samples - 1, c);
  }
  s_heard = true;
}

// A join whose first sample is further from where the heard audio was heading than ordinary
// audio's joins are: fade the difference out from here.
void StartFade(const s16* pairs, int gap, std::size_t which)
{
  if (FadeSamples() == 0 || !s_heard)
    return;
  if (gap <= std::max(FADE_FLOOR, 2.0 * s_ordinary_gap))
  {
    ++s_stats.fade_skipped[which];
    return;
  }
  int most = 0;
  for (std::size_t c = 0; c < 2; ++c)
  {
    const int heading = std::clamp(2 * s_heard_last[c] - s_heard_prev[c], -32768, 32767);
    s_fade.offset[c] = heading - SpeakerSample(pairs, 0, c);
    most = std::max(most, std::abs(s_fade.offset[c]));
  }
  s_fade.left = FadeSamples();
  ++s_stats.fade_n[which];
  s_stats.fade_offset[which] += most;
}

void ApplyFade(s16* pairs, std::size_t samples)
{
  const u32 length = FadeSamples();
  for (std::size_t i = 0; i < samples && s_fade.left > 0 && length > 0; ++i, --s_fade.left)
  {
    const double w =
        0.5 * (1.0 + std::cos(3.14159265358979323846 * (length - s_fade.left) / length));
    for (std::size_t c = 0; c < 2; ++c)
    {
      PutSpeakerSample(pairs, i, c,
                       SpeakerSample(pairs, i, c) + static_cast<int>(std::lround(s_fade.offset[c] * w)));
    }
  }
}

// At a load: the audio mixed live and not yet played, in the order the DMA would play it.
void KeepSpeakerAudio()
{
  if (!SpeakerJoinOn())
    return;
  if (s_join.state != SpeakerJoin::State::Idle)
  {
    // A load inside a re-run keeps the first load's audio; one while blocks are still being left
    // out has nothing live to keep.
    if (s_join.state == SpeakerJoin::State::LeavingOut)
    {
      // Wait for the first buffer mixed live after this new re-run.
      ++s_stats.spk_busy;
      s_join.resume_known = false;
      s_join.left_out = 0;
    }
    return;
  }
  auto& dsp = Core::System::GetInstance().GetDSP();
  const DSP::DSPManager::AudioDMAState d = dsp.GetAudioDMAState();
  if (!d.enabled || d.blocks == 0 || d.remaining == 0 || d.remaining > d.blocks)
  {
    ++s_stats.spk_no_audio;
    return;
  }
  std::vector<s16>& kept = s_join.kept;
  kept.clear();
  bool whole = true;
  const auto add = [&](u32 address, u32 blocks) {
    for (u32 b = 0; b < blocks; ++b)
    {
      const short* block = dsp.SpeakerBlock(address + 32 * b);
      if (!block)
      {
        whole = false;
        return;
      }
      kept.insert(kept.end(), block, block + 16);
    }
  };
  const u32 playing = d.current - (d.blocks - d.remaining) * 32;
  add(d.current, d.remaining);
  if (SameMemory(d.next) != SameMemory(playing))
    add(d.next, d.blocks);
  if (s_last_live_lr != 0 && SameMemory(s_last_live_lr) != SameMemory(playing) &&
      SameMemory(s_last_live_lr) != SameMemory(d.next))
  {
    add(s_last_live_lr, d.blocks);
  }
  if (!whole || kept.empty())
  {
    kept.clear();
    ++s_stats.spk_no_audio;
    return;
  }
  s_join.state = SpeakerJoin::State::Kept;
  s_join.resume_known = false;
  s_join.left_out = 0;
}

// The latest compared rollback, for click attribution (1 new).
struct LastRollback
{
  bool valid = false;
  u32 game_frame = 0, restore_frame = 0;
  bool ax_known = false;
  s64 ax_diff = 0;
  u64 cut = 0, added = 0;
};
LastRollback s_last_rb;

std::array<Top, FRAME_RING> s_tops{};
bool s_pass_valid = false;  // the last loop top pass, with no load since
u32 s_pass_frame = 0;
u64 s_pass_ticks = 0;
u64 s_pass_idle = 0;
// The load that began the re-run: its first frame's length is measured from here.
bool s_load_valid = false;
u32 s_load_frame = 0;
u64 s_load_ticks = 0, s_load_idle = 0;
// Run 032418: one line per rollback (the first few of a match) with every loop top's timing.
std::string s_top_detail;
constexpr u64 TIMING_LOGGED = 25;
u64 s_pass_adv = 0;

// Audio frame timing (2 new).
u64 s_last_ax_ticks = 0;
u64 s_ax_period = 0;

// 6
enum class Gap
{
  None,
  Rerun,
  Catchup
};
Gap s_gap = Gap::None;
bool s_have_last = false;
std::array<int, 2> s_last{}, s_prev{};  // left, right: the last and second-to-last samples
u32 s_last_level = 0;                   // the last live frame's mean absolute level
// The effect buses' own edges (all buses summed): this frame's, and the last live frame's.
std::array<int, 2> s_wet_first{}, s_wet_prev_now{}, s_wet_last_now{};
std::array<int, 2> s_wet_last{}, s_wet_prev{};

// Desync checks, kept across matches (not reset by SetRegion): where audio frames hand sound to
// game memory; JP voices outside fights (since the last fight began, and in all); the last JP lines.
struct AuxAddress
{
  u32 write = 0, read = 0;
};
std::array<AuxAddress, 3> s_aux_address{};
// Every hand-off buffer each bus has used (written or read); more than three means the ring isn't
// the one expected, and the third role stays unknown.
std::array<std::vector<u32>, 3> s_aux_seen{};
// Each bus's last three audio frames' buffers, oldest first (the ring check).
std::array<std::vector<AuxAddress>, 3> s_aux_history{};
// Live audio frames since the last re-run join (0 = that join), -1 when not counting.
int s_after_rerun = -1;
// Ring break hunt (run 004353: ~one break of the hand-off ring per rollback, all buses at once).
// AX's .sbss (0x805A0A00-0x805A0B80: AI and AX, AXAlloc, AXAux's ring counters, AXOut's frame
// flags, AXProf, MIX, DSP) read before each load and compared after. Only AXAlloc's and MIX's
// words are in the set (SOUND_ADD); a change anywhere else is the load rewinding AX itself.
constexpr u32 AX_SBSS = 0x805A0A00;
constexpr u32 AX_SBSS_WORDS = 0x180 / 4;
bool AxSbssInSet(u32 address)
{
  return (address >= 0x805A0A28 && address < 0x805A0A30) ||
         (address >= 0x805A0B60 && address < 0x805A0B78);
}
std::array<u32, AX_SBSS_WORDS> s_ax_sbss_before{};
u64 s_ax_sbss_loads = 0, s_ax_sbss_changed = 0, s_ring_breaks_logged = 0;
constexpr u64 RING_BREAKS_LOGGED = 20;
// Per audio frame (each command list the game mails the DSP), the last eight, dumped at each
// logged break: the command list's address (AX alternates two), emulated time since the one
// before (in audio-frame periods), AXAux's four .sbss words (the ring counters), __AXOutDspReady
// and __AXDSPDoneFlag, re-run or live, audio frames since the last load, bus A's write/read.
constexpr u32 AXAUX_SBSS = 0x805A0A30;
constexpr u32 AX_OUT_DSP_READY = 0x805A0AC8, AX_DSP_DONE_FLAG = 0x805A0ABC;
struct AudioFrameRecord
{
  u64 ax = 0;
  u32 cmdlist = 0;
  double gap = 0;  // audio-frame periods since the command list before
  std::array<u32, 4> ring{};
  u32 dsp_ready = 0, dsp_done = 0;
  bool resim = false;
  u64 since_load = 0;
  u32 a_write = 0, a_read = 0;
};
std::array<AudioFrameRecord, 8> s_frame_log{};
std::size_t s_frame_log_count = 0;
u32 s_prev_cmdlist = 0;
u64 s_prev_cmd_ticks = 0;
u32 s_out_lr = 0, s_out_surround = 0;
bool s_out_auxc = false;
struct JpOutside
{
  u64 lines = 0, frames = 0, sent = 0;
};
JpOutside s_jp_outside, s_jp_outside_all;
struct JpRecent
{
  std::string name;
  bool in_fight = false;
  std::chrono::steady_clock::time_point at;
};
std::vector<JpRecent> s_jp_recent;
constexpr std::size_t JP_RECENT = 8;
// The bytes AXWii writes per hand-off: three channels of 96 32-bit samples (effect buses), and
// 96 stereo 16-bit samples (main output), 96 32-bit samples (surround).
constexpr u32 AUX_HANDOFF_BYTES = AUX_HANDOFF_SIZE;
constexpr u32 OUT_LR_BYTES = 3 * 32 * 2 * 2;
constexpr u32 OUT_SURROUND_BYTES = 3 * 32 * 4;

// A DSP (physical) address as a guest one.
u32 GuestOf(u32 physical)
{
  const u32 p = physical & 0x1FFFFFFF;
  return p >= 0x10000000 ? 0x90000000 + (p - 0x10000000) : 0x80000000 + p;
}

// 5 (new)
bool s_music_valid = false;
Orca::HostMusic::PlayState s_music;

u32 Read32(const Memory::MemoryManager& memory, u32 address)
{
  return Region::GuestRead(memory).U32(address).value_or(0);
}

float ReadF32(const Memory::MemoryManager& memory, u32 address)
{
  const u32 bits = Read32(memory, address);
  float value;
  std::memcpy(&value, &bits, 4);
  return value;
}

u64 Ticks()
{
  return Core::System::GetInstance().GetCoreTiming().GetTicks();
}

double Phase()
{
  if (s_ax_period == 0 || s_last_ax_ticks == 0)
    return -1;
  return static_cast<double>(Ticks() - s_last_ax_ticks) / static_cast<double>(s_ax_period);
}

Top& TopOf(u32 game_frame)
{
  return s_tops[game_frame % FRAME_RING];
}

Fields ReadFields(const Memory::MemoryManager& memory)
{
  Fields f;
  const u32 sys = Read32(memory, SND_SYSTEM_PTR);
  if (!Region::IsMemAddr(sys, SS_BALANCE + 4))
    return f;
  f.valid = true;
  f.volume = ReadF32(memory, sys + SS_FIELDS);
  f.duck = ReadF32(memory, sys + SS_FIELDS + 4);
  f.fade = ReadF32(memory, sys + SS_FIELDS + 8);
  f.balance = ReadF32(memory, sys + SS_BALANCE);
  return f;
}

std::string FieldsText(const Fields& f)
{
  if (!f.valid)
    return "unreadable";
  return fmt::format("volume {:.3f} duck {:.3f} pause fade {:.3f} balance {:.3f}", f.volume,
                     f.duck, f.fade, f.balance);
}

double Mean(double sum, u64 n)
{
  return n ? sum / static_cast<double>(n) : 0.0;
}

double Percent(u64 part, u64 whole)
{
  return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

// A sound's group for the JP line count: snd_vc_Dedede_Attack01 -> vc_Dedede (the character's
// voice), snd_se_narration_characall_Dedede -> se_narration (the announcer).
std::string JpGroup(const std::string& name)
{
  std::vector<std::string> parts;
  std::size_t from = 0;
  while (parts.size() < 3)
  {
    const std::size_t at = name.find('_', from);
    parts.push_back(name.substr(from, at == std::string::npos ? std::string::npos : at - from));
    if (at == std::string::npos)
      break;
    from = at + 1;
  }
  if (parts.size() >= 3 && parts[0] == "snd")
    return parts[1] + "_" + parts[2];
  return name;
}

// A JP event's place: around a rollback (a re-run, the catch-up passes after one, or the first
// audio frame after a load) or ordinary.
std::size_t JpWhen()
{
  return Rollback::IsResimulating() || s_first_after_load || s_passes_this_frame > 1 ? 1 : 0;
}

// JP voices: loading, near-misses, lines per group, and rollbacks.
std::string JpMoreText()
{
  const Stats& s = s_stats;
  std::vector<std::pair<u64, std::string>> groups;
  for (const auto& [group, n] : s.jp_groups)
    groups.emplace_back(n, group);
  std::sort(groups.begin(), groups.end(), std::greater<>());
  std::string by_group;
  for (std::size_t i = 0; i < groups.size() && i < 8; ++i)
    by_group += fmt::format("{}{} {}", i ? ", " : "", groups[i].second, groups[i].first);
  if (groups.size() > 8)
    by_group += fmt::format(", {} more groups", groups.size() - 8);
  const auto pair = [](const std::array<u64, 2>& a) { return fmt::format("{}/{}", a[1], a[0]); };
  return fmt::format(
      "; JP checks: {} audio frames of the match before JP voices were ready{}; {} near-misses "
      "(a voice clip's length, mostly its bytes, played in English); lines by group: {}; around "
      "a rollback / ordinary: lines started {}, started while the same line already played in JP "
      "(heard twice) {}, jumped back (replayed) {}, jumped ahead (skipped) {}, cut before the end "
      "{}; put back after a re-run: {} carried on, {} moved back, {} moved ahead, {} stopped; "
      "distance to the English voice in JP samples, mean/worst: carried on {:.0f}/{}, moved back "
      "{:.0f}/{}, moved ahead {:.0f}/{}; holds {}, put back {} (must match); lines started in a "
      "re-run, joined part-way: {} (mean {:.0f} ms in, worst {:.0f} ms)",
      s.jp_not_ready,
      s.jp_ready_at ? fmt::format(" (ready at audio frame {})", s.jp_ready_at) : std::string(),
      s.jp_near, by_group.empty() ? std::string("none") : by_group, pair(s.jp_starts),
      pair(s.jp_overlaps), pair(s.jp_back), pair(s.jp_ahead), pair(s.jp_cuts), s.jp_put_back[0],
      s.jp_put_back[1], s.jp_put_back[2], s.jp_put_back[3],
      Mean(s.jp_put_back_sum[0], s.jp_put_back[0]), s.jp_put_back_worst[0],
      Mean(s.jp_put_back_sum[1], s.jp_put_back[1]), s.jp_put_back_worst[1],
      Mean(s.jp_put_back_sum[2], s.jp_put_back[2]), s.jp_put_back_worst[2], s.jp_holds,
      s.jp_put_backs, s.jp_rerun_lines, Mean(s.jp_rerun_ms_sum, s.jp_rerun_lines),
      s.jp_rerun_ms_worst);
}

// JP voices' effect sends.
std::string JpText()
{
  const Stats& s = s_stats;
  if (!Orca::Voices::On())
    return "; JP voices: off on this PC";
  if (!Orca::Voices::Active())
    return "; JP voices: on but never loaded in this match" + JpMoreText();
  const auto mean = [&s](double sum) {
    return s.jp_samples ? sum / static_cast<double>(s.jp_samples) : 0.0;
  };
  return fmt::format(
      "; JP voices: on; {} lines swapped, {} with effect sends; {} voice frames swapped, {} with "
      "English sends and no JP ones; effect sends per bus, English taken out against JP put in "
      "(mean level): A {:.1f}/{:.1f}, B {:.1f}/{:.1f}, C {:.1f}/{:.1f}; English left in: {} "
      "frames of voice-pack lines played unswapped, {} with effect sends (mean level {:.1f})",
      s.jp_lines, s.jp_lines_fx, s.jp_frames, s.jp_frames_lost, mean(s.jp_english[0]),
      mean(s.jp_japanese[0]), mean(s.jp_english[1]), mean(s.jp_japanese[1]),
      mean(s.jp_english[2]), mean(s.jp_japanese[2]), s.jp_leak_frames, s.jp_leak_frames_fx,
             s.jp_leak_samples ? s.jp_leak_sum / static_cast<double>(s.jp_leak_samples) : 0.0) +
         JpMoreText();
}

// The join details: effects against voices, depth, spread, loudness.
std::string DetailText()
{
  const Stats& s = s_stats;
  std::string depth;
  for (std::size_t d = 1; d < s.depth_joins.size(); ++d)
  {
    if (s.depth_joins[d] == 0)
      continue;
    depth += fmt::format("{}{}{}: {} of {} ({:.0f}%)", depth.empty() ? "" : ", ", d,
                         d + 1 == s.depth_joins.size() ? "+" : "", s.depth_clicks[d],
                         s.depth_joins[d], Percent(s.depth_clicks[d], s.depth_joins[d]));
  }
  const auto spread = [](const std::array<u64, 5>& b) {
    u64 all = 0;
    for (const u64 n : b)
      all += n;
    return fmt::format("<2k {:.1f}%, 2-4k {:.1f}%, 4-8k {:.1f}%, 8-16k {:.1f}%, 16k+ {:.1f}%",
                       Percent(b[0], all), Percent(b[1], all), Percent(b[2], all),
                       Percent(b[3], all), Percent(b[4], all));
  };
  return fmt::format(
      "; join detail: effects alone jumped by half the gap or more in {} of {} re-run clicks and "
      "{} of {} ordinary ones (effects' own join, mean: {:.0f} after a re-run, {:.0f} ordinary); "
      "re-run clicks by depth {}; spread: ordinary {}; after a re-run {}; against loudness (over "
      "{}x the frame before and {}): {} of {} ordinary ({:.1f}%), {} of {} after a re-run "
      "({:.1f}%)",
      s.clicks_wet, s.clicks, s.ordinary_clicks_wet, s.ordinary_clicks,
      Mean(s.sum_wet_rollback_join, s.rollback_joins), Mean(s.sum_wet_join, s.joins),
      depth.empty() ? std::string("none") : depth, spread(s.ordinary_spread),
      spread(s.rollback_spread), LOUD_RATIO, LOUD_FLOOR, s.ordinary_loud_clicks, s.joins,
      Percent(s.ordinary_loud_clicks, s.joins), s.loud_clicks, s.rollback_joins,
      Percent(s.loud_clicks, s.rollback_joins)) +
         fmt::format(
             "; effects' own join on live frames 1/2/3 after a re-run: mean {:.0f}/{:.0f}/{:.0f}, "
             "over {} {}/{}/{} of {}/{}/{}; hand-off ring (buffers as three frames before), "
             "frames off: A {} of {}, B {} of {}, C {} of {}; loads that changed AX's .sbss outside the set "
             "{} of {} (0 expected); audio frames near a load / ordinary: {}/{} command lists, "
             "same list twice {}/{}, overrun {}/{}, late (over 1.5 periods) {}/{}, early (under "
             "0.5) {}/{}, ring words stepping oddly {}/{}",
             Mean(s.wet_after_sum[0], s.wet_after_n[0]), Mean(s.wet_after_sum[1], s.wet_after_n[1]),
             Mean(s.wet_after_sum[2], s.wet_after_n[2]), CLICK_JUMP, s.wet_after_big[0],
             s.wet_after_big[1], s.wet_after_big[2], s.wet_after_n[0], s.wet_after_n[1],
             s.wet_after_n[2], s.ring_off[0], s.ring_frames[0], s.ring_off[1], s.ring_frames[1],
             s.ring_off[2], s.ring_frames[2], s_ax_sbss_changed, s_ax_sbss_loads,
             s.cmd_lists[1], s.cmd_lists[0], s.cmd_same[1], s.cmd_same[0], s.cmd_overrun[1],
             s.cmd_overrun[0], s.cmd_late[1], s.cmd_late[0], s.cmd_early[1], s.cmd_early[0],
             s.cmd_ring_odd[1], s.cmd_ring_odd[0]) +
         fmt::format(
             "; re-run voices against the audio they replaced: {} rollbacks compared, {} the same "
             "in every pass, last pass the same in {}; first difference at pass 1: {}, passes "
             "2-6: {}, later: {}; what differed first: only in the replaced run {}, only in the "
             "re-run {}, another sound {}, position {}, pitch {}, volume {}, mix level {}, samples "
             "only {}; step at the join: under 256 {}, under 2048 {}, under 8192 {}, over {}; "
             "phase shift, mean: {:.2f} when the same, {:.2f} when not; clicks: {} with the same "
             "audio, {} with a step of half the gap or more, {} with a smaller step, {} not "
             "compared; not compared: {} nested, {} with no place, {} incomplete",
             s.audio_n, s.audio_same, s.audio_last_same, s.audio_first_at[0], s.audio_first_at[1],
             s.audio_first_at[2], s.audio_cause[0], s.audio_cause[1], s.audio_cause[2],
             s.audio_cause[3], s.audio_cause[4], s.audio_cause[5], s.audio_cause[6],
             s.audio_cause[7], s.audio_step[0], s.audio_step[1], s.audio_step[2], s.audio_step[3],
             Mean(s.audio_shift_same, s.audio_shift_same_n),
             Mean(s.audio_shift_diff, s.audio_shift_diff_n), s.audio_clicks_same,
             s.audio_clicks_step, s.audio_clicks_other, s.audio_clicks_unknown, s.audio_nested,
             s.audio_unknown, s.audio_incomplete) +
         fmt::format(
             "; speaker join: {} rollbacks joined, kept audio {:.0f} samples each, left out "
             "{:.0f}; the join straight on from the DMA (as before): mean {:.0f}, {} over {}; "
             "into the kept audio: mean {:.0f}, {} over; back to the DMA at the first live "
             "buffer: mean {:.0f}, {} of {} over; ordinary blocks: mean {:.0f}, {} of {} over; "
             "not joined: {} with no audio kept, {} loads while leaving out; {} ended by the "
             "cap; audio clock set back at {} loads ({:.1f} blocks moved each), not known at {}",
             s.spk_joins, Mean(static_cast<double>(s.spk_kept), s.spk_joins),
             Mean(static_cast<double>(s.spk_left_out), s.spk_joins),
             Mean(s.spk_old_sum, s.spk_joins), s.spk_old_clicks, CLICK_JUMP,
             Mean(s.spk_kept_sum, s.spk_joins), s.spk_kept_clicks,
             Mean(s.spk_back_sum, s.spk_backs), s.spk_back_clicks, s.spk_backs,
             Mean(s.spk_ordinary_sum, s.spk_ordinary), s.spk_ordinary_clicks, s.spk_ordinary,
             s.spk_no_audio, s.spk_busy, s.spk_capped, s.clock_set,
             Mean(static_cast<double>(s.clock_moved), s.clock_set), s.clock_unknown) +
         fmt::format(
             "; re-run timing against the replaced run, in audio frames, at the re-run's second "
             "/ later / last loop top: {}/{}/{} loop tops, clock drift mean {:.3f}/{:.3f}/{:.3f} "
             "(signed {:+.3f}/{:+.3f}/{:+.3f}), over 0.02 at {}/{}/{}; frame length differs by "
             "mean {:.3f} (signed {:+.3f}) over {} frames, {} over 0.02; clock set again at {} "
             "loop tops",
             s.top_n[0], s.top_n[1], s.top_n[2], Mean(s.top_drift[0], s.top_n[0]),
             Mean(s.top_drift[1], s.top_n[1]), Mean(s.top_drift[2], s.top_n[2]),
             Mean(s.top_signed[0], s.top_n[0]), Mean(s.top_signed[1], s.top_n[1]),
             Mean(s.top_signed[2], s.top_n[2]), s.top_big[0], s.top_big[1], s.top_big[2],
             Mean(s.len_diff, s.len_n), Mean(s.len_signed, s.len_n), s.len_n, s.len_big,
             s.clock_tops) +
         fmt::format(
             "; first difference by re-run game frame 1/2/3/later: {}/{}/{}/{}; largest clock "
             "drift in a re-run, audio the same / not: mean {:.3f}/{:.3f}, over 0.02 in {} of {} "
             "/ {} of {}; back to live by the re-run's audio, same in every pass / last pass the "
             "same / last pass differed / not compared: mean {:.0f}/{:.0f}/{:.0f}/{:.0f}, over "
             "the click line {} of {} / {} of {} / {} of {} / {} of {}",
             s.audio_first_frame[0], s.audio_first_frame[1], s.audio_first_frame[2],
             s.audio_first_frame[3], Mean(s.audio_drift[0], s.audio_drift_n[0]),
             Mean(s.audio_drift[1], s.audio_drift_n[1]), s.audio_drift_big[0], s.audio_drift_n[0],
             s.audio_drift_big[1], s.audio_drift_n[1], Mean(s.back_sum[0], s.back_n[0]),
             Mean(s.back_sum[1], s.back_n[1]), Mean(s.back_sum[2], s.back_n[2]),
             Mean(s.back_sum[3], s.back_n[3]), s.back_clicks[0], s.back_n[0], s.back_clicks[1],
             s.back_n[1], s.back_clicks[2], s.back_n[2], s.back_clicks[3], s.back_n[3]) +
         fmt::format(
             "; a re-run frame's length less the replaced frame's, in audio frames, first / "
             "later / last frame: mean {:+.3f}/{:+.3f}/{:+.3f} (size {:.3f}/{:.3f}/{:.3f}), busy "
             "part {:+.3f}/{:+.3f}/{:+.3f}, idle part {:+.3f}/{:+.3f}/{:+.3f}, 2.5 or more apart "
             "in {} of {} / {} of {} / {} of {}",
             Mean(s.flen_all[0], s.flen_n[0]), Mean(s.flen_all[1], s.flen_n[1]),
             Mean(s.flen_all[2], s.flen_n[2]), Mean(s.flen_abs[0], s.flen_n[0]),
             Mean(s.flen_abs[1], s.flen_n[1]), Mean(s.flen_abs[2], s.flen_n[2]),
             Mean(s.flen_busy[0], s.flen_n[0]), Mean(s.flen_busy[1], s.flen_n[1]),
             Mean(s.flen_busy[2], s.flen_n[2]), Mean(s.flen_idle[0], s.flen_n[0]),
             Mean(s.flen_idle[1], s.flen_n[1]), Mean(s.flen_idle[2], s.flen_n[2]), s.flen_far[0],
             s.flen_n[0], s.flen_far[1], s.flen_n[1], s.flen_far[2], s.flen_n[2]) +
         fmt::format(
             "; voice passes in a re-run frame against the replaced frame, first / later / last: "
             "differ in {} of {} / {} of {} / {} of {}; audio-frame phase at the loop top away "
             "from the replaced run's: mean {:.3f}/{:.3f}/{:.3f}",
             s.passes_differ[0], s.passes_n[0], s.passes_differ[1], s.passes_n[1],
             s.passes_differ[2], s.passes_n[2], Mean(s.tphase_drift[0], s.tphase_n[0]),
             Mean(s.tphase_drift[1], s.tphase_n[1]), Mean(s.tphase_drift[2], s.tphase_n[2])) +
         fmt::format(
             "; last pass, what differed: only in the replaced run {}, only in the re-run {}, "
             "another sound {}, position {}, pitch {}, volume {}, mix level {}, samples only {}; "
             "sound starts the re-run moved: earlier by 1/2/3+ voice passes {}/{}/{}, later by "
             "{}/{}/{}, begun in re-run game frame 1/2/3/later {}/{}/{}/{}; starts on one side "
             "only for 3+ passes: re-run {}, replaced run {}; too near the end to tell {}",
             s.audio_last_cause[0], s.audio_last_cause[1], s.audio_last_cause[2],
             s.audio_last_cause[3], s.audio_last_cause[4], s.audio_last_cause[5],
             s.audio_last_cause[6], s.audio_last_cause[7], s.start_early[0], s.start_early[1],
             s.start_early[2], s.start_late[0], s.start_late[1], s.start_late[2],
             s.start_moved_frame[0], s.start_moved_frame[1], s.start_moved_frame[2],
             s.start_moved_frame[3], s.start_only_rerun, s.start_only_replaced,
             s.start_undecided) +
         fmt::format(
             "; fade at the joins, into the kept audio / back to live ({} samples long): faded "
             "{}/{}, left alone {}/{}, offset faded out mean {:.0f}/{:.0f}, gap after mean "
             "{:.0f}/{:.0f}, still over the click line {}/{}; the {} blocks after a join back "
             "to live: {} of {} over",
             FadeSamples(), s.fade_n[0], s.fade_n[1], s.fade_skipped[0], s.fade_skipped[1],
             Mean(s.fade_offset[0], s.fade_n[0]), Mean(s.fade_offset[1], s.fade_n[1]),
             Mean(s.fade_after[0], s.spk_joins), Mean(s.fade_after[1], s.spk_backs),
             s.fade_after_clicks[0], s.fade_after_clicks[1], NEAR_BLOCKS, s.near_clicks, s.near_n);
}

std::string SummaryText()
{
  const Stats& s = s_stats;
  return fmt::format(
      "{} rollback loads, sound rollback {}; 1) voices at the same frame after the re-run: {} "
      "compared, {} exact, {} one audio frame off, {} drifted (worst {:.1f}), {} looped or "
      "restarted, {} too new to measure, {} cut, {} new; 2) {} sound starts ({} restored voices "
      "not counted), {} doubles across a load (the doubled sound), {} ordinary doubles; 6) "
      "speaker joins (gap from where the wave was heading): ordinary {} (mean {:.0f}, worst {}), "
      "after a re-run {} (mean {:.0f}, worst {}), after catch-up {} (mean {:.0f}, worst {}), {} "
      "re-run clicks over {} ({} with an audio-frame mismatch, {} with a sound changed, {} "
      "neither); baseline: {} of {} ordinary joins over {} ({:.1f}%) against {} of {} after a "
      "re-run ({:.1f}%); effects (an effect bus brought sound back, mean level over {}): {} of {} "
      "live audio frames, re-run joins {} of {} ({} clicks), ordinary joins {} ({} clicks); 7) "
      "voice passes in re-runs vs the runs they replace: {} compared, {} equal, {} "
      "off by one, worst {:+} (audio frames as they came: {} equal, {} off by one), {} unknown, "
      "{} nested loads; alignment {}: {} passes skipped, {} extra, {} loads with no target, {} "
      "capped; phase shift (load against restored frame, fraction of an audio frame): mean "
      "{:.2f} when the raw counts matched, {:.2f} when not; 8) {} rollbacks "
      "changed the music fields; host music: {} live audio frames checked, {} not one audio "
      "frame on ({} of {} across a re-run)",
      s.loads, Orca::SoundRollbackOn() ? "on" : "off", s.compared, s.exact, s.one, s.drifted,
      s.worst_drift, s.jumped, s.too_new, s.cut, s.added, s.starts, s.restored,
      s.doubles_across, s.doubles_other, s.joins, Mean(s.sum_join, s.joins), s.worst_join,
      s.rollback_joins, Mean(s.sum_rollback_join, s.rollback_joins), s.worst_rollback_join,
      s.catchup_joins, Mean(s.sum_catchup_join, s.catchup_joins), s.worst_catchup_join, s.clicks,
      CLICK_JUMP, s.clicks_mismatch, s.clicks_changed, s.clicks_neither, s.ordinary_clicks,
      s.joins, CLICK_JUMP, Percent(s.ordinary_clicks, s.joins), s.clicks, s.rollback_joins,
      Percent(s.clicks, s.rollback_joins), FX_LEVEL, s.fx_frames,
      s.joins + s.rollback_joins + s.catchup_joins, s.rollback_joins_fx, s.rollback_joins,
      s.clicks_fx, s.ordinary_joins_fx, s.ordinary_clicks_fx, s.ax_compared,
      s.ax_equal, s.ax_one, s.ax_worst, s.raw_equal, s.raw_one, s.ax_unknown, s.nested,
      Orca::SoundRollbackOn() ? "on" : "off", s.align_skipped, s.align_extra,
      s.align_untargeted, s.align_capped,
      Mean(s.phase_sum_equal, s.phase_n_equal), Mean(s.phase_sum_off, s.phase_n_off),
      s.field_changes, s.music_frames, s.music_skips, s.music_rollback_skips,
      s.music_rollback_joins) + DetailText() + JpText();
}

void Compare(const Memory::MemoryManager& memory)
{
  Pending& p = s_pending;
  ++s_stats.compared;
  u64 exact = 0, one = 0, drifted = 0, jumped = 0, too_new = 0, cut = 0, added = 0;
  double worst = 0;
  for (const auto& [pb, before] : p.voices)
  {
    const auto it = s_voices.find(pb);
    const bool now = it != s_voices.end() && it->second.running;
    if (!now || it->second.end != before.end)
    {
      ++cut;
      continue;
    }
    const Voice& after = it->second;
    const u32 step = std::max(before.step, after.step);
    if (step == 0)
    {
      ++too_new;
      continue;
    }
    // Passes still owed (run on the next live audio frame) count as done.
    const s64 owed = static_cast<s64>(s_owed) * step;
    const double frames = std::abs(static_cast<double>(static_cast<s64>(after.current) + owed -
                                                       static_cast<s64>(before.current))) /
                          step;
    if (frames > JUMP_FRAMES)
    {
      ++jumped;
      continue;
    }
    worst = std::max(worst, frames);
    if (frames <= EXACT_FRAMES)
      ++exact;
    else if (frames <= ONE_FRAME)
      ++one;
    else
      ++drifted;
  }
  for (const auto& [pb, after] : s_voices)
  {
    if (!after.running)
      continue;
    const auto it = p.voices.find(pb);
    if (it == p.voices.end() || it->second.end != after.end)
      ++added;
  }
  s_stats.exact += exact;
  s_stats.one += one;
  s_stats.drifted += drifted;
  s_stats.jumped += jumped;
  s_stats.too_new += too_new;
  s_stats.cut += cut;
  s_stats.added += added;
  s_stats.worst_drift = std::max(s_stats.worst_drift, worst);

  // 7, with the phase at the load against the restored frame's loop top (2 new).
  std::string ax_text = "unknown";
  bool ax_known = false;
  s64 diff = 0;
  const double restored_phase = p.phase_restored;
  const double shift = p.phase_at_load >= 0 && restored_phase >= 0 ?
                           std::abs(p.phase_at_load - restored_phase) :
                           -1;
  if (p.nested)
  {
    ++s_stats.nested;
    ax_text = "nested load";
  }
  else
  {
    const u64 raw = s_ax - p.ax_at_load;
    const u64 rerun = s_adv - p.adv_at_load + s_owed;
    const u64 first = p.first;
    if (p.first_known)
    {
      ax_known = true;
      ++s_stats.ax_compared;
      const s64 raw_diff = static_cast<s64>(raw) - static_cast<s64>(first);
      if (raw_diff == 0)
        ++s_stats.raw_equal;
      else if (raw_diff == 1 || raw_diff == -1)
        ++s_stats.raw_one;
      diff = static_cast<s64>(rerun) - static_cast<s64>(first);
      if (diff == 0)
        ++s_stats.ax_equal;
      else if (diff == 1 || diff == -1)
        ++s_stats.ax_one;
      if (std::abs(diff) > std::abs(s_stats.ax_worst))
        s_stats.ax_worst = diff;
      if (shift >= 0)
      {
        if (raw_diff == 0)
        {
          s_stats.phase_sum_equal += shift;
          ++s_stats.phase_n_equal;
        }
        else
        {
          s_stats.phase_sum_off += shift;
          ++s_stats.phase_n_off;
        }
      }
      ax_text = fmt::format("{} voice passes in the re-run{} against {} in the replaced run "
                            "({:+}; {} audio frames as they came, {:+})",
                            rerun, s_owed ? fmt::format(" ({} owed)", s_owed) : std::string(),
                            first, diff, raw, raw_diff);
    }
    else
    {
      ++s_stats.ax_unknown;
    }
  }
  s_last_rb = {true, p.game_frame, p.restore_frame, ax_known, diff, cut, added};

  // 8
  const Fields now_fields = ReadFields(memory);
  const bool fields_changed = !(now_fields == p.fields);
  if (fields_changed)
  {
    ++s_stats.field_changes;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Sound check: a rollback to game frame {} changed the music fields at game "
                   "frame {}: {} -> {}; host music applies them this live frame (its \"music "
                   "volume\" line)",
                   p.restore_frame, p.game_frame, FieldsText(p.fields), FieldsText(now_fields));
  }

  if (s_stats.compared <= DETAILED)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Sound check, rollback {} (game frame {} back to {}, sound rollback {}): "
                   "voices {} exact, {} one audio frame off, {} drifted (worst {:.1f}), {} "
                   "looped or restarted, {} too new, {} cut, {} new; audio frames {}; phase at "
                   "the load {:.2f}, at the restored frame {:.2f}{}",
                   s_stats.compared, p.game_frame, p.restore_frame,
                   Orca::SoundRollbackOn() ? "on" : "off", exact, one, drifted, worst, jumped,
                   too_new, cut, added, ax_text, p.phase_at_load, restored_phase,
                   fields_changed ? "; music fields changed" : "");
  }
  if (s_stats.compared % SUMMARY_EVERY == 0)
    NOTICE_LOG_FMT(ROLLBACK, "Sound check so far: {}", SummaryText());
  p = {};
}

// 9: what differs between two runs of one voice pass. Returns the cause for the voice that
// differs most; text names up to three voices.
int VoiceDiff(const PassRec& before, const PassRec& after, std::string* text)
{
  struct Row
  {
    s64 score;
    int cause;
    std::string line;
  };
  std::vector<Row> rows;
  const auto heard = [](const VoiceRec* v) { return v && (v->running || v->level != 0); };
  const auto find = [](const PassRec& p, u32 pb) -> const VoiceRec* {
    for (const VoiceRec& v : p.voices)
    {
      if (v.pb == pb)
        return &v;
    }
    return nullptr;
  };
  const auto add = [&](const VoiceRec* b, const VoiceRec* a) {
    const bool hb = heard(b), ha = heard(a);
    if (!hb && !ha)
      return;
    if (hb && ha && b->hash == a->hash)
      return;
    const VoiceRec zero{};
    const VoiceRec& vb = b ? *b : zero;
    const VoiceRec& va = a ? *a : zero;
    const s64 score = std::abs(s64{va.last_l} - vb.last_l) + std::abs(s64{va.last_r} - vb.last_r) +
                      std::abs(s64{va.level} - s64{vb.level});
    int cause = SamplesOnly;
    std::string what;
    if (!ha)
    {
      cause = OnlyReplaced;
      what = fmt::format("only in the replaced run (end {:08x}, at {:08x}, level {})", vb.end,
                         vb.current, vb.level);
    }
    else if (!hb)
    {
      cause = OnlyRerun;
      what = fmt::format("only in the re-run (end {:08x}, at {:08x}, level {})", va.end, va.current,
                         va.level);
    }
    else if (vb.end != va.end)
    {
      cause = OtherSound;
      what = fmt::format("another sound (end {:08x} -> {:08x})", vb.end, va.end);
    }
    else
    {
      if (vb.current != va.current)
      {
        cause = Position;
        what += fmt::format("position {:+} ({:08x} -> {:08x})",
                            s64{va.current} - s64{vb.current}, vb.current, va.current);
      }
      if (vb.ratio != va.ratio)
      {
        if (what.empty())
          cause = Pitch;
        what += fmt::format("{}pitch {:x} -> {:x}", what.empty() ? "" : ", ", vb.ratio, va.ratio);
      }
      if (vb.volume != va.volume)
      {
        if (what.empty())
          cause = Volume;
        what += fmt::format("{}volume {:04x} -> {:04x}", what.empty() ? "" : ", ", vb.volume,
                            va.volume);
      }
      if (vb.main_l != va.main_l || vb.main_r != va.main_r)
      {
        if (what.empty())
          cause = MixLevel;
        what += fmt::format("{}mix {:04x}/{:04x} -> {:04x}/{:04x}", what.empty() ? "" : ", ",
                            vb.main_l, vb.main_r, va.main_l, va.main_r);
      }
      if (what.empty())
        what = "same settings, other samples";
      what += fmt::format(" (end {:08x})", va.end);
    }
    rows.push_back({score, cause,
                    fmt::format("voice {:08x}: {}; level {} -> {}, last sample {}/{} -> {}/{}",
                                b ? b->pb : a->pb, what, vb.level, va.level, vb.last_l, vb.last_r,
                                va.last_l, va.last_r)});
  };
  for (const VoiceRec& b : before.voices)
    add(&b, find(after, b.pb));
  for (const VoiceRec& a : after.voices)
  {
    if (!find(before, a.pb))
      add(nullptr, &a);
  }
  if (rows.empty())
  {
    if (text)
      *text = "no voice differs (the voice list's order?)";
    return SamplesOnly;
  }
  std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.score > y.score; });
  if (text)
  {
    text->clear();
    for (std::size_t i = 0; i < rows.size() && i < 3; ++i)
      *text += fmt::format("{}{}", i ? " | " : "", rows[i].line);
    if (rows.size() > 3)
      *text += fmt::format(" | and {} more", rows.size() - 3);
  }
  return rows.front().cause;
}

void FinishRerunAudio(bool complete)
{
  RerunAudio& a = s_rerun_audio;
  Stats& s = s_stats;
  if (!complete)
  {
    ++(a.nested ? s.audio_nested : s.audio_incomplete);
    a = {};
    return;
  }
  ++s.audio_n;
  const bool same = a.first_diff == 0;
  if (same)
    ++s.audio_same;
  else
  {
    ++s.audio_first_at[a.first_diff == 1 ? 0 : a.first_diff <= 6 ? 1 : 2];
    if (a.first_frame != 0)
      ++s.audio_first_frame[std::min<u32>(a.first_frame, 4) - 1];
    if (a.first_cause >= 0)
      ++s.audio_cause[static_cast<std::size_t>(a.first_cause)];
  }
  if (a.last_max <= AUDIO_SAME)
    ++s.audio_last_same;
  ++s.audio_step[a.step < 256 ? 0 : a.step < 2048 ? 1 : a.step < 8192 ? 2 : 3];
  if (a.drift_most >= 0)
  {
    const std::size_t k = same ? 0 : 1;
    s.audio_drift[k] += a.drift_most;
    ++s.audio_drift_n[k];
    if (a.drift_most > 0.02)
      ++s.audio_drift_big[k];
  }
  if (a.shift >= 0)
  {
    (same ? s.audio_shift_same : s.audio_shift_diff) += a.shift;
    ++(same ? s.audio_shift_same_n : s.audio_shift_diff_n);
  }
  if (!same && s.audio_logged++ < AUDIO_LOGGED)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Sound check: re-run audio differs from the audio it replaced (rollback game "
                   "frame {} back to {}, {} voice passes compared{}, phase shift {:.2f}): first at "
                   "pass {} (largest difference {}): {}; last pass: largest difference {}, step at "
                   "the join {}{}{}; first difference in re-run game frame {}; at this re-run's "
                   "loop tops the audio clock was at most {:.3f} audio frames from the replaced "
                   "run's, a frame's length at most {:.3f} from it (-1: not measured)",
                   a.game_frame, a.restore_frame, a.compared,
                   a.missing ? fmt::format(", {} not kept", a.missing) : std::string(), a.shift,
                   a.first_diff, a.first_max, a.first_text, a.last_max, a.step,
                   a.last_live ? "" : " (the replaced pass was itself a re-run's)",
                   a.last_text.empty() ? std::string() : ": " + a.last_text, a.first_frame,
                   a.drift_most, a.length_most);
  }
  a.valid = true;
  a.active = false;
  s_last_audio = a;
  a = {};
}

// 6: the first sample against where the last two were heading.
int JoinGap(const std::array<int, 2>& first)
{
  int worst = 0;
  for (std::size_t c = 0; c < 2; ++c)
  {
    const int predicted = std::clamp(2 * s_last[c] - s_prev[c], -32768, 32767);
    worst = std::max(worst, std::abs(first[c] - predicted));
  }
  return worst;
}

std::string FxText()
{
  if (s_fx_buses == 0)
    return fmt::format("effects quiet (level {:.0f})", s_fx_level);
  std::string buses;
  for (int i = 0; i < 3; ++i)
  {
    if (s_fx_buses & (1u << i))
      buses += static_cast<char>('A' + i);
  }
  return fmt::format("effects on bus {} (level {:.0f})", buses, s_fx_level);
}

void ResetWetFrame()
{
  s_wet_first = {};
  s_wet_prev_now = {};
  s_wet_last_now = {};
}

// The effect buses' own join: their first summed sample against where their last two were
// heading.
int WetJoinGap()
{
  int worst = 0;
  for (std::size_t c = 0; c < 2; ++c)
  {
    const int predicted = 2 * s_wet_last[c] - s_wet_prev[c];
    worst = std::max(worst, std::abs(s_wet_first[c] - predicted));
  }
  return worst;
}

std::size_t SpreadBucket(int gap)
{
  return gap < 2048 ? 0 : gap < 4096 ? 1 : gap < 8192 ? 2 : gap < 16384 ? 3 : 4;
}

bool LoudJump(int gap)
{
  return gap > LOUD_FLOOR && gap > LOUD_RATIO * static_cast<int>(s_last_level);
}

void NoteRollbackJoin(int gap, int wet_gap)
{
  Stats& s = s_stats;
  const bool fx = s_fx_buses != 0;
  const LastRollback& r = s_last_rb;
  const std::size_t depth =
      r.valid ? std::clamp<std::size_t>(r.game_frame - r.restore_frame, 1, 8) : 0;
  ++s.rollback_joins;
  ++s.depth_joins[depth];
  ++s.rollback_spread[SpreadBucket(gap)];
  s.sum_wet_rollback_join += wet_gap;
  if (LoudJump(gap))
    ++s.loud_clicks;
  if (fx)
    ++s.rollback_joins_fx;
  s.sum_rollback_join += gap;
  s.worst_rollback_join = std::max(s.worst_rollback_join, gap);
  if (gap <= CLICK_JUMP)
    return;
  ++s.clicks;
  ++s.depth_clicks[depth];
  const bool wet = 2 * wet_gap >= gap;
  if (wet)
    ++s.clicks_wet;
  if (fx)
    ++s.clicks_fx;
  const bool mismatch = r.valid && r.ax_known && r.ax_diff != 0;
  const bool changed = r.valid && (r.cut > 0 || r.added > 0);
  const char* cause = mismatch ? "an audio-frame mismatch" :
                      changed  ? "a sound the re-run cut or started" :
                                 "neither";
  if (mismatch)
    ++s.clicks_mismatch;
  else if (changed)
    ++s.clicks_changed;
  else
    ++s.clicks_neither;
  // 9: what the pass-by-pass comparison says of this click.
  const RerunAudio& a = s_last_audio;
  std::string audio = "re-run audio not compared";
  if (!a.valid)
    ++s.audio_clicks_unknown;
  else if (a.first_diff == 0)
  {
    ++s.audio_clicks_same;
    audio = fmt::format("re-run audio the same as the audio it replaced in all {} passes",
                        a.compared);
  }
  else
  {
    ++(2 * a.step >= gap ? s.audio_clicks_step : s.audio_clicks_other);
    audio = fmt::format("re-run audio differs from pass {} of {} ({}), step at the join {}: {}",
                        a.first_diff, a.compared,
                        a.first_cause >= 0 ? AUDIO_CAUSE_NAMES[static_cast<std::size_t>(a.first_cause)] :
                                             "?",
                        a.step, a.last_text.empty() ? a.first_text : a.last_text);
  }
  if (s.clicks_logged++ < 4 * DETAILED)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Sound check: click after a re-run (gap {}): {}; rollback game frame {} back "
                   "to {}, audio frames {}, {} voices cut, {} new; {}; the effects alone "
                   "jumped {} ({}); level before {}; {}",
                   gap, cause, r.game_frame, r.restore_frame,
                   r.ax_known ? fmt::format("{:+}", r.ax_diff) : std::string("unknown"), r.cut,
                   r.added, FxText(), wet_gap, wet ? "from the effects" : "from the voices",
                   s_last_level, audio);
  }
}

// 5 (new): host music moves on by one audio frame per live audio frame.
void CheckHostMusic(bool after_gap)
{
  if (!Orca::HostMusic::On())
    return;
  const Orca::HostMusic::PlayState now = Orca::HostMusic::GetPlayState();
  if (s_music_valid && s_music.playing && now.playing && s_music.id == now.id)
  {
    const u64 moved = now.played - s_music.played;
    ++s_stats.music_frames;
    if (after_gap)
      ++s_stats.music_rollback_joins;
    if (moved != HOST_MUSIC_FRAME)
    {
      ++s_stats.music_skips;
      if (after_gap)
        ++s_stats.music_rollback_skips;
      if (s_stats.music_logged++ < DETAILED)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Sound check: host music {:#x} moved {} samples in a live audio frame "
                       "(not {}){}",
                       now.id, moved, HOST_MUSIC_FRAME, after_gap ? ", right after a re-run" : "");
      }
    }
  }
  s_music_valid = true;
  s_music = now;
}
}  // namespace

void SetRegion(bool on)
{
  if (on == s_region)
    return;
  if (!on && (s_stats.loads || s_stats.starts))
    NOTICE_LOG_FMT(ROLLBACK, "Sound check, match end: {}", SummaryText());
  if (on && Orca::Voices::On())
  {
    // Before this fight, outside one: JP lines swap the dry signal only; sends into the effect
    // buses (game memory, checked by the whole-memory checksum in menus) must be 0.
    const JpOutside& o = s_jp_outside;
    const auto line = fmt::format(
        "Sound check, fight start: JP voices outside fights since the last one: {} lines, {} voice "
        "frames, {} frames with JP sent into the effect buses (must be 0)",
        o.lines, o.frames, o.sent);
    if (o.sent != 0)
      NOTICE_LOG_FMT(ROLLBACK, "{}", line);
    else
      NOTICE_LOG_FMT(ROLLBACK, "{}", line);
    s_jp_outside = {};
  }
  s_region = on;
  s_ax = 1;
  s_voices.clear();
  s_stats = {};
  s_pending = {};
  s_tops = {};
  s_pass_valid = false;
  s_any_load = false;
  s_first_after_load = false;
  // s_ax starts again at 1: a load frame kept from the fight before would be ahead of it.
  s_last_load_ax = 0;
  s_last_restore_ax = 0;
  // The hand-off ring check's three steps: the buses' buffers of the scene before this fight are
  // not this fight's ring.
  for (std::vector<AuxAddress>& history : s_aux_history)
    history.clear();
  s_last_rb = {};
  s_last_ax_ticks = 0;
  s_ax_period = 0;
  s_gap = Gap::None;
  s_have_last = false;
  s_music_valid = false;
  s_adv = 0;
  s_align = {};
  s_owed = 0;
  s_passes_this_frame = 1;
  s_fx_level = 0;
  s_fx_buses = 0;
  s_last_level = 0;
  s_wet_last = {};
  s_wet_prev = {};
  s_after_rerun = -1;
  s_join = {};
  s_last_live_lr = 0;
  s_heard = false;
  s_fade = {};
  s_ordinary_gap = 0;
  s_near_left = 0;
  s_moved.clear();
  s_moved_before.clear();
  for (PassRec& p : s_passes)
    p.tl = ~0ull;
  s_pass_now = {};
  s_tl = 0;
  s_rerun_audio = {};
  s_last_audio = {};
  ResetWetFrame();
}

bool Active()
{
  return s_region;
}

int VoicePasses()
{
  if (!s_region)
    return 1;
  int passes = 1;
  if (Orca::SoundRollbackOn())
  {
    const bool rerun = Rollback::IsResimulating();
    if (rerun && s_align.active && s_align.done >= s_align.target)
    {
      passes = 0;
      ++s_stats.align_skipped;
    }
    else if (!rerun && s_owed > 0)
    {
      passes = 1 + static_cast<int>(s_owed);
      s_stats.align_extra += s_owed;
      s_owed = 0;
    }
    if (rerun && s_align.active)
      s_align.done += static_cast<u64>(passes);
  }
  s_adv += static_cast<u64>(passes);
  s_passes_this_frame = passes;
  return passes;
}

void NoteVoice(u32 pb, bool running, bool stream, u32 current, u32 end)
{
  if (!s_region || stream)
    return;
  Voice& v = s_voices[pb];
  const bool same = running && v.running && v.end == end;
  if (same && current > v.current)
    v.step = current - v.current;
  if (running && !same)
  {
    if (s_first_after_load)
    {
      // The restore put this voice back on an earlier sound: not a start, age unknown.
      ++s_stats.restored;
      v.started = 0;
    }
    else
    {
      ++s_stats.starts;
      // 2: another voice playing the same data, started within the window.
      for (const auto& [other_pb, other] : s_voices)
      {
        if (other_pb == pb || !other.running || other.end != end || other.started == 0 ||
            other.seen + 1 < s_ax || s_ax - other.started > DOUBLE_WINDOW)
        {
          continue;
        }
        // Across a load: the earlier one started in the span the latest load rewound (it should
        // have been undone), this one after the load.
        const bool across = s_any_load && other.started >= s_last_restore_ax &&
                            other.started < s_last_load_ax && s_ax >= s_last_load_ax;
        if (across)
        {
          ++s_stats.doubles_across;
          if (s_stats.doubles_logged++ < DETAILED)
          {
            NOTICE_LOG_FMT(ROLLBACK,
                           "Sound check: doubled sound across a load (sound rollback {}): voice "
                           "{:08x} started {} audio frames before the load (the load went back "
                           "{}), voice {:08x} starts the same data (end {:08x}) {} audio frames "
                           "after it",
                           Orca::SoundRollbackOn() ? "on" : "off", other_pb,
                           s_last_load_ax - other.started, s_last_load_ax - s_last_restore_ax, pb,
                           end, s_ax - s_last_load_ax);
          }
        }
        else
        {
          ++s_stats.doubles_other;
        }
        break;
      }
    }
    v.started = s_first_after_load ? 0 : s_ax;
    v.step = 0;
  }
  v.running = running;
  v.current = current;
  v.end = end;
  v.seen = s_ax;
}

void NoteVoiceMix(u32 pb, bool running, bool stream, u32 current, u32 end, u32 ratio, u16 volume,
                  u16 main_l, u16 main_r, const int* before_left, const int* before_right,
                  const int* after_left, const int* after_right)
{
  if (!s_region || stream)
    return;
  VoiceRec v{pb, current, end, ratio, volume, main_l, main_r, running};
  u64 hash = 0xcbf29ce484222325ull, level = 0;
  for (std::size_t i = 0; i < 96; ++i)
  {
    const int l = after_left[i] - before_left[i];
    const int r = after_right[i] - before_right[i];
    s_pass_now.left[i] += l;
    s_pass_now.right[i] += r;
    level += static_cast<u64>(std::abs(l)) + static_cast<u64>(std::abs(r));
    hash = (hash ^ static_cast<u32>(l)) * 0x100000001b3ull;
    hash = (hash ^ static_cast<u32>(r)) * 0x100000001b3ull;
    if (i == 95)
    {
      v.last_l = l;
      v.last_r = r;
    }
  }
  v.level = static_cast<u32>(level / 192);
  v.hash = level ? hash : 0;
  s_pass_now.voices.push_back(v);
}

void TrackStarts(const PassRec& old, const PassRec& now, u32 pass, u32 frame)
{
  Stats& s = s_stats;
  const auto key = [](const VoiceRec& v) { return (u64{v.pb} << 32) | v.end; };
  const auto find = [](const PassRec& p, const VoiceRec& v) {
    for (const VoiceRec& o : p.voices)
    {
      if (o.pb == v.pb && o.running && o.end == v.end)
        return true;
    }
    return false;
  };
  const auto see = [&](const VoiceRec& v, bool rerun_side, const PassRec& other) {
    if (!v.running)
      return;
    const auto it = s_moved.find(v.pb);
    if (find(other, v))
    {
      if (it != s_moved.end() && it->second.end == v.end && pass > it->second.pass)
      {
        const u32 by = pass - it->second.pass;
        ++(it->second.rerun ? s.start_early : s.start_late)[std::min<u32>(by, 3) - 1];
        ++s.start_moved_frame[std::clamp<u32>(it->second.frame, 1, 4) - 1];
        s_moved.erase(it);
      }
      return;
    }
    const bool before =
        std::find(s_moved_before.begin(), s_moved_before.end(), key(v)) != s_moved_before.end();
    if (!before && (it == s_moved.end() || it->second.end != v.end))
      s_moved[v.pb] = {rerun_side, pass, v.end, frame};
  };
  for (const VoiceRec& v : now.voices)
    see(v, true, old);
  for (const VoiceRec& v : old.voices)
    see(v, false, now);
  s_moved_before.clear();
  for (const VoiceRec& v : now.voices)
  {
    if (v.running)
      s_moved_before.push_back(key(v));
  }
  for (const VoiceRec& v : old.voices)
  {
    if (v.running)
      s_moved_before.push_back(key(v));
  }
}

// The re-run is over: starts still on one side only.
void FinishStarts(u32 pass)
{
  for (const auto& [pb, m] : s_moved)
  {
    if (pass >= m.pass + 3)
      ++(m.rerun ? s_stats.start_only_rerun : s_stats.start_only_replaced);
    else
      ++s_stats.start_undecided;
  }
  s_moved.clear();
  s_moved_before.clear();
}

void EndVoicePass()
{
  if (!s_region)
    return;
  PassRec& now = s_pass_now;
  now.tl = s_tl;
  now.live = !Rollback::IsResimulating();
  PassRec& old = s_passes[s_tl % PASS_RING];
  RerunAudio& a = s_rerun_audio;
  if (a.active && s_tl >= a.tl_load)
    FinishRerunAudio(false);
  if (a.active && !a.nested)
  {
    const bool last = s_tl + 1 == a.tl_load;
    if (old.tl == s_tl)
    {
      int most = 0;
      for (std::size_t i = 0; i < 96; ++i)
      {
        most = std::max(most, std::abs(now.left[i] - old.left[i]));
        most = std::max(most, std::abs(now.right[i] - old.right[i]));
      }
      ++a.compared;
      const u32 pass_now = static_cast<u32>(s_tl - a.tl_restore) + 1;
      TrackStarts(old, now, pass_now,
                  s_pass_valid && s_pass_frame >= a.restore_frame ?
                      s_pass_frame - a.restore_frame + 1 :
                      0);
      if (most > AUDIO_SAME && a.first_diff == 0)
      {
        a.first_diff = static_cast<u32>(s_tl - a.tl_restore) + 1;
        a.first_frame = s_pass_valid && s_pass_frame >= a.restore_frame ?
                            s_pass_frame - a.restore_frame + 1 :
                            0;
        a.first_max = most;
        a.first_cause = VoiceDiff(old, now, &a.first_text);
      }
      if (last)
      {
        a.last_max = most;
        a.last_live = old.live;
        a.step = std::max(std::abs(now.left[95] - old.left[95]),
                          std::abs(now.right[95] - old.right[95]));
        if (most > AUDIO_SAME)
        {
          const int cause = VoiceDiff(old, now, &a.last_text);
          if (cause >= 0 && cause < 8)
            ++s_stats.audio_last_cause[static_cast<std::size_t>(cause)];
        }
        FinishStarts(pass_now);
        FinishRerunAudio(true);
      }
    }
    else
    {
      ++a.missing;
      if (last)
        FinishRerunAudio(false);
    }
  }
  std::swap(old, now);
  now.tl = ~0ull;
  now.left.fill(0);
  now.right.fill(0);
  now.voices.clear();
  ++s_tl;
}

bool OnSpeakerBlock(Core::System& system, u32 source, const short* block)
{
  if (!s_region || !block)
    return true;
  if (Rollback::IsResimulating())
    return false;
  SpeakerJoin& j = s_join;
  Stats& s = s_stats;
  using State = SpeakerJoin::State;
  if (j.state == State::Kept)
  {
    // The first block after the re-run: the kept audio, in one piece.
    const int old_gap = HeardGap(block);
    const int kept_gap = HeardGap(j.kept.data());
    ++s.spk_joins;
    s.spk_kept += j.kept.size() / 2;
    s.spk_old_sum += old_gap;
    s.spk_kept_sum += kept_gap;
    if (old_gap > CLICK_JUMP)
      ++s.spk_old_clicks;
    if (kept_gap > CLICK_JUMP)
      ++s.spk_kept_clicks;
    StartFade(j.kept.data(), kept_gap, 0);
    ApplyFade(j.kept.data(), j.kept.size() / 2);
    {
      const int after = HeardGap(j.kept.data());
      s.fade_after[0] += after;
      if (after > CLICK_JUMP)
        ++s.fade_after_clicks[0];
    }
    AudioCommon::SendAIBuffer(system, j.kept.data(), static_cast<unsigned int>(j.kept.size() / 2));
    NoteHeard(j.kept.data(), j.kept.size() / 2);
    j.kept.clear();
    j.state = State::LeavingOut;
  }
  // The block as the speakers get it: a fade under way changes it.
  std::array<s16, 16> out;
  std::memcpy(out.data(), block, sizeof(out));
  if (j.state == State::LeavingOut)
  {
    const bool live_buffer = j.resume_known && SameMemory(source) == SameMemory(j.resume);
    const bool capped = j.left_out >= MOST_LEFT_OUT;
    if (!live_buffer && !capped)
    {
      ++j.left_out;
      s.spk_left_out += 8;
      return false;
    }
    if (capped && !live_buffer)
      ++s.spk_capped;
    const int back_gap = HeardGap(block);
    ++s.spk_backs;
    s.spk_back_sum += back_gap;
    if (back_gap > CLICK_JUMP)
      ++s.spk_back_clicks;
    {
      const RerunAudio& a = s_last_audio;
      const std::size_t k = !a.valid ? 3 : a.first_diff == 0 ? 0 : a.last_max <= AUDIO_SAME ? 1 : 2;
      ++s.back_n[k];
      s.back_sum[k] += back_gap;
      if (back_gap > CLICK_JUMP)
        ++s.back_clicks[k];
    }
    StartFade(out.data(), back_gap, 1);
    ApplyFade(out.data(), 8);
    {
      const int after = HeardGap(out.data());
      s.fade_after[1] += after;
      if (after > CLICK_JUMP)
        ++s.fade_after_clicks[1];
    }
    s_near_left = NEAR_BLOCKS;
    j.state = State::Idle;
  }
  else
  {
    const bool fading = s_fade.left > 0;
    ApplyFade(out.data(), 8);
    const int gap = HeardGap(out.data());
    if (s_near_left > 0)
    {
      --s_near_left;
      ++s.near_n;
      if (gap > CLICK_JUMP)
        ++s.near_clicks;
    }
    ++s.spk_ordinary;
    s.spk_ordinary_sum += gap;
    if (gap > CLICK_JUMP)
      ++s.spk_ordinary_clicks;
    if (!fading)
      s_ordinary_gap = s_ordinary_gap == 0 ? gap : 0.99 * s_ordinary_gap + 0.01 * gap;
  }
  NoteHeard(out.data(), 8);
  if (std::memcmp(out.data(), block, sizeof(out)) == 0)
    return true;
  AudioCommon::SendAIBuffer(system, out.data(), 8);
  return false;
}

void NoteAux(int aux_id, u64 abs_sum, u32 samples, const std::array<int, 2>& first,
             const std::array<int, 2>& prev_last, const std::array<int, 2>& last)
{
  if (!s_region || samples == 0 || aux_id < 0 || aux_id > 2)
    return;
  for (std::size_t c = 0; c < 2; ++c)
  {
    s_wet_first[c] += first[c];
    s_wet_prev_now[c] += prev_last[c];
    s_wet_last_now[c] += last[c];
  }
  const double level = static_cast<double>(abs_sum) / samples;
  s_fx_level = std::max(s_fx_level, level);
  if (level >= FX_LEVEL)
    s_fx_buses |= 1u << aux_id;
}

void NoteJpSwap(bool line_start, bool first_fx, const std::array<u64, 3>& english,
                const std::array<u64, 3>& japanese, u32 samples_per_bus)
{
  if (!s_region)
    return;
  Stats& s = s_stats;
  ++s.jp_frames;
  if (line_start)
    ++s.jp_lines;
  if (first_fx)
    ++s.jp_lines_fx;
  u64 english_all = 0, japanese_all = 0;
  for (std::size_t b = 0; b < 3; ++b)
  {
    s.jp_english[b] += static_cast<double>(english[b]);
    s.jp_japanese[b] += static_cast<double>(japanese[b]);
    english_all += english[b];
    japanese_all += japanese[b];
  }
  s.jp_samples += samples_per_bus;
  if (english_all != 0 && japanese_all == 0)
    ++s.jp_frames_lost;
}

void NoteJpLeak(u64 english, u32 samples)
{
  if (!s_region)
    return;
  Stats& s = s_stats;
  ++s.jp_leak_frames;
  if (english != 0)
    ++s.jp_leak_frames_fx;
  s.jp_leak_sum += static_cast<double>(english);
  s.jp_leak_samples += samples;
}

void NoteJpReady(bool on, bool ready)
{
  if (!s_region || !on)
    return;
  if (!ready)
    ++s_stats.jp_not_ready;
  else if (s_stats.jp_ready_at == 0 && s_stats.jp_not_ready != 0)
    s_stats.jp_ready_at = s_ax;
}

void NoteJpLine(const std::string& name, bool overlap)
{
  if (!s_region)
    return;
  Stats& s = s_stats;
  ++s.jp_groups[JpGroup(name)];
  const std::size_t when = JpWhen();
  ++s.jp_starts[when];
  if (overlap)
  {
    ++s.jp_overlaps[when];
    if (s.jp_overlaps[0] + s.jp_overlaps[1] <= DETAILED)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Sound check: JP line {} started while it already played in JP ({})",
                     name, when ? "around a rollback" : "ordinary");
    }
  }
}

void NoteJpJump(bool back)
{
  if (!s_region || IsResimulating())
    return;
  ++(back ? s_stats.jp_back : s_stats.jp_ahead)[JpWhen()];
}

void NoteJpCut()
{
  if (!s_region || IsResimulating())
    return;
  ++s_stats.jp_cuts[JpWhen()];
}

void NoteJpPutBack(int outcome, u32 distance)
{
  if (!s_region || outcome < 0 || outcome >= 4)
    return;
  ++s_stats.jp_put_back[outcome];
  if (outcome < 3)
  {
    s_stats.jp_put_back_sum[outcome] += distance;
    s_stats.jp_put_back_worst[outcome] = std::max(s_stats.jp_put_back_worst[outcome], distance);
  }
}

void NoteJpHold(bool put_back)
{
  if (s_region)
    ++(put_back ? s_stats.jp_put_backs : s_stats.jp_holds);
}

void NoteJpRerunLine(double ms_in)
{
  if (!s_region)
    return;
  ++s_stats.jp_rerun_lines;
  s_stats.jp_rerun_ms_sum += ms_in;
  s_stats.jp_rerun_ms_worst = std::max(s_stats.jp_rerun_ms_worst, ms_in);
}

std::string FrameLogText()
{
  std::string text;
  const std::size_t n = std::min(s_frame_log_count, s_frame_log.size());
  for (std::size_t k = 0; k < n; ++k)
  {
    const AudioFrameRecord& r = s_frame_log[(s_frame_log_count - n + k) % s_frame_log.size()];
    text += fmt::format("{}[ax {} list {:08x} gap {:.2f} ring {:x} {:x} {:x} {:x} ready {} done {} "
                        "{} load+{} A {:08x}/{:08x}]",
                        k ? " " : "", r.ax, r.cmdlist, r.gap, r.ring[0], r.ring[1], r.ring[2],
                        r.ring[3], r.dsp_ready, r.dsp_done, r.resim ? "re-run" : "live",
                        r.since_load, r.a_write, r.a_read);
  }
  return text;
}

void NoteCommandList(const Memory::MemoryManager& memory, u32 address)
{
  AudioFrameRecord r;
  r.ax = s_ax;
  r.cmdlist = address;
  const u64 ticks = Ticks();
  if (s_prev_cmd_ticks && ticks > s_prev_cmd_ticks && s_ax_period)
    r.gap = double(ticks - s_prev_cmd_ticks) / double(s_ax_period);
  for (u32 i = 0; i < 4; ++i)
    r.ring[i] = Read32(memory, AXAUX_SBSS + 4 * i);
  r.dsp_ready = Read32(memory, AX_OUT_DSP_READY);
  r.dsp_done = Read32(memory, AX_DSP_DONE_FLAG);
  r.resim = IsResimulating();
  r.since_load = s_ax >= s_last_load_ax ? s_ax - s_last_load_ax : 0;
  if (s_region && s_frame_log_count > 0)
  {
    const AudioFrameRecord& prev = s_frame_log[(s_frame_log_count - 1) % s_frame_log.size()];
    const int zone = (r.resim || r.since_load <= 3) ? 1 : 0;
    ++s_stats.cmd_lists[zone];
    if (address == s_prev_cmdlist)
      ++s_stats.cmd_same[zone];
    if (r.dsp_ready == 2)
      ++s_stats.cmd_overrun[zone];
    if (r.gap > 1.5)
      ++s_stats.cmd_late[zone];
    else if (r.gap > 0 && r.gap < 0.5)
      ++s_stats.cmd_early[zone];
    // The ring words' steps mod 3 (a counter of three steps 1, a fixed word 0), against the
    // step before: a change of pattern.
    if (s_frame_log_count > 1)
    {
      const AudioFrameRecord& prev2 =
          s_frame_log[(s_frame_log_count - 2) % s_frame_log.size()];
      bool odd = false;
      for (u32 i = 0; i < 4; ++i)
      {
        const auto step = [](u32 a, u32 b) { return (((s64(a) - s64(b)) % 3) + 3) % 3; };
        odd |= step(r.ring[i], prev.ring[i]) != step(prev.ring[i], prev2.ring[i]);
      }
      if (odd)
        ++s_stats.cmd_ring_odd[zone];
    }
  }
  s_prev_cmdlist = address;
  s_prev_cmd_ticks = ticks;
  s_frame_log[s_frame_log_count % s_frame_log.size()] = r;
  ++s_frame_log_count;
}

void NoteAuxAddresses(int aux_id, u32 write_addr, u32 read_addr)
{
  if (aux_id < 0 || aux_id >= 3)
    return;
  if (aux_id == 0 && s_frame_log_count > 0)
  {
    AudioFrameRecord& r = s_frame_log[(s_frame_log_count - 1) % s_frame_log.size()];
    r.a_write = write_addr;
    r.a_read = read_addr;
  }
  s_aux_address[aux_id] = {write_addr, read_addr};
  std::vector<AuxAddress>& history = s_aux_history[aux_id];
  if (history.size() == 3)
  {
    if (s_region)
    {
      ++s_stats.ring_frames[aux_id];
      if (history.front().write != write_addr || history.front().read != read_addr)
      {
        ++s_stats.ring_off[aux_id];
        // Bus A only (the buses break together); each break makes about three frames compare
        // wrong, so the first ~20 breaks.
        if (aux_id == 0 && s_ring_breaks_logged < RING_BREAKS_LOGGED * 3)
        {
          ++s_ring_breaks_logged;
          NOTICE_LOG_FMT(ROLLBACK,
                         "Sound check: hand-off ring off, bus A: last three (write/read) "
                         "{:08x}/{:08x} {:08x}/{:08x} {:08x}/{:08x}, now {:08x}/{:08x}; {} audio "
                         "frames since the last load, {}{}",
                         history[0].write, history[0].read, history[1].write, history[1].read,
                         history[2].write, history[2].read, write_addr, read_addr,
                         s_ax >= s_last_load_ax ? s_ax - s_last_load_ax : 0,
                         IsResimulating() ? "in a re-run" : "live",
                         s_first_after_load ? ", first audio frame after a load" : "");
          NOTICE_LOG_FMT(ROLLBACK, "Sound check: the last audio frames: {}", FrameLogText());
        }
      }
    }
    history.erase(history.begin());
  }
  history.push_back({write_addr, read_addr});
  std::vector<u32>& seen = s_aux_seen[aux_id];
  for (const u32 a : {write_addr, read_addr})
  {
    if (a && seen.size() < 8 && std::find(seen.begin(), seen.end(), a) == seen.end())
    {
      seen.push_back(a);
      NOTICE_LOG_FMT(ROLLBACK, "Sound: effect bus {} hand-off buffer {} at {:08x}", "ABC"[aux_id],
                   seen.size(), a);
    }
  }
}

std::array<u32, 3> AuxHandOffRoles(int aux_id)
{
  if (aux_id < 0 || aux_id >= 3)
    return {};
  const AuxAddress& a = s_aux_address[aux_id];
  std::array<u32, 3> roles{a.write, a.read, 0};
  const std::vector<u32>& seen = s_aux_seen[aux_id];
  if (a.write && a.read && a.write != a.read && seen.size() == 3)
  {
    for (const u32 s : seen)
    {
      if (s != a.write && s != a.read)
        roles[2] = s;
    }
  }
  return roles;
}

void NoteOutAddresses(u32 lr_addr, u32 surround_addr, bool upload_auxc)
{
  s_out_lr = lr_addr;
  s_out_surround = surround_addr;
  s_out_auxc = upload_auxc;
  // The speaker join: the latest buffer mixed live, and the first one after a re-run.
  if (s_region && !Rollback::IsResimulating())
  {
    s_last_live_lr = lr_addr;
    if (s_join.state != SpeakerJoin::State::Idle && !s_join.resume_known)
    {
      s_join.resume = lr_addr;
      s_join.resume_known = true;
    }
  }
}

void NoteJpOutside(const std::string& name, bool line_start, bool sent)
{
  for (JpOutside* o : {&s_jp_outside, &s_jp_outside_all})
  {
    ++o->frames;
    if (line_start)
      ++o->lines;
    if (sent)
      ++o->sent;
  }
  if (sent && s_jp_outside_all.sent <= DETAILED)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Sound check: JP line {} sent into the effect buses outside a fight",
                 name);
  }
}

void NoteJpRecent(const std::string& name, bool in_fight)
{
  if (s_jp_recent.size() >= JP_RECENT)
    s_jp_recent.erase(s_jp_recent.begin());
  s_jp_recent.push_back({name, in_fight, std::chrono::steady_clock::now()});
}

std::vector<NamedRange> DesyncReport(const Memory::MemoryManager& memory)
{
  std::vector<NamedRange> ranges;
  static constexpr const char* BUS = "ABC";
  std::string buses;
  for (std::size_t k = 0; k < s_aux_address.size(); ++k)
  {
    const AuxAddress& a = s_aux_address[k];
    buses += fmt::format("{}{} write {:08x} read {:08x}", k ? ", " : "", BUS[k], a.write, a.read);
    if (a.write)
      ranges.push_back({GuestOf(a.write), AUX_HANDOFF_BYTES, fmt::format("effect bus {} to the game", BUS[k])});
    if (a.read)
      ranges.push_back({GuestOf(a.read), AUX_HANDOFF_BYTES, fmt::format("effect bus {} from the game", BUS[k])});
  }
  if (s_out_lr)
    ranges.push_back({GuestOf(s_out_lr), OUT_LR_BYTES, "sound output (main mix)"});
  if (s_out_surround)
  {
    ranges.push_back({GuestOf(s_out_surround),
                      OUT_SURROUND_BYTES * (s_out_auxc ? 2 : 1), "sound output (surround, aux C)"});
  }
  // The effects' memory and the sound engine's, as the gameplay set sees them.
  Region::Resolved scratch;
  std::vector<Region::Range> sound, effects;
  Region::AddSoundEngine(memory, scratch, &sound, &effects);
  for (const Region::Range& r : effects)
    ranges.push_back({r.address, r.size, "effects: " + r.label});
  for (const Region::Range& r : sound)
    ranges.push_back({r.address, r.size, "sound: " + r.label});
  NOTICE_LOG_FMT(ROLLBACK,
                 "Desync report, sound: effect buses (DSP addresses) {}; output main {:08x}, "
                 "surround {:08x}{}; {} sound and {} effects ranges",
                 buses, s_out_lr, s_out_surround, s_out_auxc ? " (aux C after it)" : "",
                 sound.size(), effects.size());
  if (Orca::Voices::On())
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Desync report, JP voices: outside fights since the last fight {} lines, {} "
                   "voice frames, {} with JP sent into the effect buses; this session {} lines, "
                   "{} frames, {} sent (must be 0)",
                   s_jp_outside.lines, s_jp_outside.frames, s_jp_outside.sent,
                   s_jp_outside_all.lines, s_jp_outside_all.frames, s_jp_outside_all.sent);
    const auto now = std::chrono::steady_clock::now();
    std::string recent;
    for (const JpRecent& r : s_jp_recent)
    {
      recent += fmt::format(
          "{}{} ({}, {} ms ago)", recent.empty() ? "" : "; ", r.name,
          r.in_fight ? "in a fight" : "outside a fight",
          std::chrono::duration_cast<std::chrono::milliseconds>(now - r.at).count());
    }
    NOTICE_LOG_FMT(ROLLBACK, "Desync report, last JP lines: {}",
                   recent.empty() ? std::string("none") : recent);
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Desync report, JP voices: off on this PC");
  }
  return ranges;
}

void NoteJpNearMiss(const std::string& name, u32 same, u32 compared)
{
  if (!s_region)
    return;
  if (++s_stats.jp_near <= DETAILED)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Sound check: JP near-miss: a sound with {}'s length matched {} of {} bytes, so "
                   "it played in English",
                   name, same, compared);
  }
}

void EndAxFrame(bool live, const std::array<s16, 2>& first, const std::array<s16, 2>& prev_last,
                const std::array<s16, 2>& last, u32 level)
{
  if (!s_region)
    return;
  // Voices missing from this frame's list are not running; with no voice pass (alignment) none
  // were listed, and all stay as they were.
  const bool listed = s_passes_this_frame != 0;
  for (auto& [pb, v] : s_voices)
  {
    if (!listed && v.seen + 1 == s_ax)
      v.seen = s_ax;
    else if (v.seen != s_ax)
      v.running = false;
  }
  s_passes_this_frame = 1;
  ++s_ax;
  if (listed)
    s_first_after_load = false;
  const u64 ticks = Ticks();
  if (s_last_ax_ticks != 0 && ticks > s_last_ax_ticks)
  {
    const u64 period = ticks - s_last_ax_ticks;
    // A steady period (outside pauses): the median-free estimate keeps the latest sane one.
    if (s_ax_period == 0 || (period < s_ax_period * 2 && period * 2 > s_ax_period))
      s_ax_period = period;
  }
  s_last_ax_ticks = ticks;
  // 6
  const bool fx = s_fx_buses != 0;
  if (!live)
  {
    const RingPort* port = RingPort::Active();
    const Gap gap = port && port->CatchingUp() ? Gap::Catchup : Gap::Rerun;
    if (s_gap != Gap::Rerun)
      s_gap = gap;
    s_fx_level = 0;
    s_fx_buses = 0;
    ResetWetFrame();
    return;
  }
  if (fx)
    ++s_stats.fx_frames;
  const std::array<int, 2> first_now{first[0], first[1]};
  if (s_have_last)
  {
    const int gap = JoinGap(first_now);
    const int wet_gap = WetJoinGap();
    if (s_gap == Gap::Rerun)
      s_after_rerun = 0;
    else if (s_gap == Gap::None && s_after_rerun >= 0 && s_after_rerun < 2)
      ++s_after_rerun;
    else
      s_after_rerun = -1;
    if (s_after_rerun >= 0)
    {
      ++s_stats.wet_after_n[s_after_rerun];
      s_stats.wet_after_sum[s_after_rerun] += wet_gap;
      if (wet_gap > CLICK_JUMP)
        ++s_stats.wet_after_big[s_after_rerun];
    }
    if (s_gap == Gap::Rerun)
    {
      NoteRollbackJoin(gap, wet_gap);
    }
    else if (s_gap == Gap::Catchup)
    {
      ++s_stats.catchup_joins;
      s_stats.sum_catchup_join += gap;
      s_stats.worst_catchup_join = std::max(s_stats.worst_catchup_join, gap);
    }
    else
    {
      ++s_stats.joins;
      s_stats.sum_join += gap;
      s_stats.worst_join = std::max(s_stats.worst_join, gap);
      if (fx)
        ++s_stats.ordinary_joins_fx;
      ++s_stats.ordinary_spread[SpreadBucket(gap)];
      s_stats.sum_wet_join += wet_gap;
      if (LoudJump(gap))
        ++s_stats.ordinary_loud_clicks;
      if (gap > CLICK_JUMP)
      {
        ++s_stats.ordinary_clicks;
        if (fx)
          ++s_stats.ordinary_clicks_fx;
        if (2 * wet_gap >= gap)
          ++s_stats.ordinary_clicks_wet;
      }
    }
  }
  s_fx_level = 0;
  s_fx_buses = 0;
  CheckHostMusic(s_gap != Gap::None);
  s_gap = Gap::None;
  s_have_last = true;
  s_last = {last[0], last[1]};
  s_prev = {prev_last[0], prev_last[1]};
  s_last_level = level;
  s_wet_last = s_wet_last_now;
  s_wet_prev = s_wet_prev_now;
  ResetWetFrame();
}

void BeforeLoad(const Memory::MemoryManager& memory)
{
  if (!s_region)
    return;
  ++s_stats.loads;
  s_last_load_ax = s_ax;
  s_any_load = true;
  s_pass_valid = false;
  for (u32 i = 0; i < AX_SBSS_WORDS; ++i)
    s_ax_sbss_before[i] = Read32(memory, AX_SBSS + 4 * i);
  if (s_pending.active)
  {
    // A load inside a re-run: keep the live state from the first load.
    s_pending.nested = true;
    s_rerun_audio.nested = true;
    KeepSpeakerAudio();
    return;
  }
  s_pending.active = true;
  s_pending.voices.clear();
  for (const auto& [pb, v] : s_voices)
  {
    if (v.running)
      s_pending.voices[pb] = v;
  }
  s_pending.fields = ReadFields(memory);
  s_pending.game_frame = Read32(memory, GAME_FRAME_COUNTER);
  s_pending.ax_at_load = s_ax;
  s_pending.adv_at_load = s_adv;
  s_pending.phase_at_load = Phase();
  KeepSpeakerAudio();
  // 9
  if (s_rerun_audio.active)
    FinishRerunAudio(false);
  s_rerun_audio = {};
  s_moved.clear();
  s_moved_before.clear();
  s_rerun_audio.active = true;
  s_rerun_audio.tl_load = s_tl;
  s_rerun_audio.game_frame = s_pending.game_frame;
  s_last_audio = {};
}

void AfterLoad(const Memory::MemoryManager& memory)
{
  if (!s_region)
    return;
  {
    ++s_ax_sbss_loads;
    std::string changed;
    for (u32 i = 0; i < AX_SBSS_WORDS; ++i)
    {
      const u32 now = Read32(memory, AX_SBSS + 4 * i);
      if (now != s_ax_sbss_before[i] && !AxSbssInSet(AX_SBSS + 4 * i))
      {
        changed += fmt::format("{}{:08x} {:08x}->{:08x}", changed.empty() ? "" : ", ",
                               AX_SBSS + 4 * i, s_ax_sbss_before[i], now);
      }
    }
    if (!changed.empty() && ++s_ax_sbss_changed <= RING_BREAKS_LOGGED)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Sound check: a load changed AX's .sbss outside the set (must not): {}",
                   changed);
    }
  }
  const u32 restored = Read32(memory, GAME_FRAME_COUNTER);
  const Top& t = TopOf(restored);
  s_last_restore_ax = t.game_frame == restored ? t.ax : s_last_load_ax;
  {
    auto& timing = Core::System::GetInstance().GetCoreTiming();
    s_load_valid = true;
    s_load_frame = restored;
    s_load_ticks = timing.GetTicks();
    s_load_idle = timing.GetIdleTicks();
    if (!s_pending.nested)
    {
      const DSP::DSPManager::AudioDMAState d = Core::System::GetInstance().GetDSP().GetAudioDMAState();
      s_top_detail = fmt::format(
          "at the load the clock stood at {} blocks left and {} ticks to the next, the restored "
          "loop top's was {} and {}",
          d.remaining, Core::System::GetInstance().GetSystemTimers().TicksToAudioDMA(),
          t.game_frame == restored ? t.dma_remaining : 0, t.game_frame == restored ? t.dma_ticks : -1);
    }
  }
  // The audio clock goes back to where it was at the restored loop top: the re-run's audio
  // frames then fall where the replaced run's did (sounds start in the same audio frame), and
  // the re-run ends with the clock where the load found it.
  if (AudioClockOn())
  {
    auto& system = Core::System::GetInstance();
    const DSP::DSPManager::AudioDMAState d = system.GetDSP().GetAudioDMAState();
    if (t.game_frame == restored && t.dma_ticks >= 0 && t.dma_remaining != 0 && d.enabled &&
        t.dma_remaining <= d.blocks)
    {
      ++s_stats.clock_set;
      s_stats.clock_moved += d.remaining > t.dma_remaining ? d.remaining - t.dma_remaining :
                                                             t.dma_remaining - d.remaining;
      system.GetDSP().SetAudioDMARemaining(t.dma_remaining);
      system.GetSystemTimers().SetTicksToAudioDMA(t.dma_ticks);
    }
    else
    {
      ++s_stats.clock_unknown;
    }
  }
  // 9: the timeline goes back to the restored loop top's place.
  if (t.game_frame == restored)
  {
    s_tl = t.tl;
    RerunAudio& a = s_rerun_audio;
    if (a.active && !a.nested)
    {
      a.tl_restore = s_tl;
      a.restore_frame = restored;
      const double at_load = s_pending.active ? s_pending.phase_at_load : -1;
      a.shift = at_load >= 0 && t.phase >= 0 ? std::abs(at_load - t.phase) : -1;
      if (a.shift > 0.5)
        a.shift = 1 - a.shift;
    }
  }
  else
  {
    // No place known: no earlier pass will match.
    s_tl += u64{1} << 20;
    if (s_rerun_audio.active)
    {
      ++s_stats.audio_unknown;
      s_rerun_audio = {};
    }
  }
  // With sound rollback on, the next audio frame sees the restored voices.
  const bool sound_rb = Orca::SoundRollbackOn();
  s_first_after_load = sound_rb;
  if (!s_pending.active)
    return;
  Pending& p = s_pending;
  // The voice passes of the span's last run (restored frame to the frame the first load left),
  // read now, before the re-run's passes replace them: check 7's count and the alignment target.
  bool known = p.game_frame > restored && p.game_frame - restored < FRAME_RING;
  u64 first = 0;
  for (u32 f = restored; known && f < p.game_frame; ++f)
  {
    const Top& top = TopOf(f);
    if (top.game_frame != f || !top.ax_known)
      known = false;
    else
      first += top.ax_frames;
  }
  // A load (nested or not) starts the alignment again from the voices it restored. With no
  // target the re-run runs as it comes.
  s_owed = 0;
  s_align = {};
  if (sound_rb)
  {
    if (known)
      s_align = {true, first, 0};
    else
      ++s_stats.align_untargeted;
  }
  if (s_pending.nested)
    return;
  p.restore_frame = restored;
  p.phase_restored = t.game_frame == restored ? t.phase : -1;
  p.first_known = known;
  p.first = first;
}

void OnLoopTop(const Memory::MemoryManager& memory, bool live)
{
  if (!s_region)
    return;
  const u32 game_frame = Read32(memory, GAME_FRAME_COUNTER);
  (void)live;
  // 7: the voice passes of the frame that just ran (live or re-run), with no load between.
  // Voice passes of the frame that just ran, and of the same frame in the run before it.
  s64 passes_new = -1, passes_old = -1;
  if (s_pass_valid && game_frame == s_pass_frame + 1)
  {
    const Top& was = TopOf(s_pass_frame);
    if (was.game_frame == s_pass_frame && was.ax_known)
      passes_old = was.ax_frames;
    passes_new = static_cast<s64>(s_adv - s_pass_adv);
  }
  else if (s_pending.active && !s_pending.nested && s_load_valid &&
           game_frame == s_load_frame + 1)
  {
    const Top& was = TopOf(s_load_frame);
    if (was.game_frame == s_load_frame && was.ax_known)
      passes_old = was.ax_frames;
    passes_new = static_cast<s64>(s_adv - s_pending.adv_at_load);
  }
  const double phase_now = Phase();
  if (s_pass_valid && game_frame == s_pass_frame + 1)
  {
    Top& prev = TopOf(s_pass_frame);
    if (prev.game_frame == s_pass_frame)
    {
      prev.ax_frames = static_cast<u32>(s_adv - s_pass_adv);
      prev.ax_known = true;
    }
  }
  const u64 now_ticks = Ticks();
  const u64 now_idle = Core::System::GetInstance().GetCoreTiming().GetIdleTicks();
  s64 since_prev = -1, idle_prev = -1;
  if (s_pass_valid && game_frame == s_pass_frame + 1)
  {
    since_prev = static_cast<s64>(now_ticks - s_pass_ticks);
    idle_prev = static_cast<s64>(now_idle - s_pass_idle);
  }
  else if (s_load_valid && game_frame == s_load_frame + 1)
  {
    // The first frame of a re-run: no emulated time passes between the load and the frame.
    since_prev = static_cast<s64>(now_ticks - s_load_ticks);
    idle_prev = static_cast<s64>(now_idle - s_load_idle);
  }
  s_load_valid = false;
  // A re-run's loop tops after its first: where the audio clock stands against the replaced
  // run's same loop top, and the frame's length against the replaced run's. Run 025426: with the
  // clock set at the load only, the re-run's first frame matched and its later ones drifted
  // (first differences in game frame 2-3, sounds starting an audio frame early), so the clock is
  // set again here, at every loop top of the re-run and the one that ends it.
  {
    const Top old = TopOf(game_frame);
    auto& system = Core::System::GetInstance();
    const DSP::DSPManager::AudioDMAState d = system.GetDSP().GetAudioDMAState();
    const s64 to_next = system.GetSystemTimers().TicksToAudioDMA();
    if (s_pending.active && !s_pending.nested && !live && old.game_frame == game_frame &&
        game_frame > s_pending.restore_frame && old.dma_ticks >= 0 && old.dma_remaining != 0 &&
        d.enabled && d.blocks != 0 && to_next >= 0 && s_ax_period != 0)
    {
      const double period = static_cast<double>(s_ax_period);
      const double block = period / d.blocks;
      const double was = (old.dma_remaining - 1) * block + static_cast<double>(old.dma_ticks);
      const double is = (d.remaining - 1) * block + static_cast<double>(to_next);
      double drift = (is - was) / period;
      drift -= std::round(drift);
      const std::size_t k = game_frame >= s_pending.game_frame ? 2 :
                            game_frame == s_pending.restore_frame + 1 ? 0 : 1;
      ++s_stats.top_n[k];
      s_stats.top_drift[k] += std::abs(drift);
      s_stats.top_signed[k] += drift;
      if (std::abs(drift) > 0.02)
        ++s_stats.top_big[k];
      if (s_rerun_audio.active)
        s_rerun_audio.drift_most = std::max(s_rerun_audio.drift_most, std::abs(drift));
      if (since_prev >= 0 && old.since_prev >= 0)
      {
        const double diff = static_cast<double>(since_prev - old.since_prev) / period;
        ++s_stats.len_n;
        s_stats.len_diff += std::abs(diff);
        s_stats.len_signed += diff;
        if (std::abs(diff) > 0.02)
          ++s_stats.len_big;
        if (s_rerun_audio.active)
          s_rerun_audio.length_most = std::max(s_rerun_audio.length_most, std::abs(diff));
      }
      {
        const bool len_known = since_prev >= 0 && old.since_prev >= 0;
        const bool idle_known = len_known && idle_prev >= 0 && old.idle_prev >= 0;
        const double all = len_known ? static_cast<double>(since_prev - old.since_prev) / period : 0;
        const double idle = idle_known ? static_cast<double>(idle_prev - old.idle_prev) / period : 0;
        if (idle_known)
        {
          ++s_stats.flen_n[k];
          s_stats.flen_all[k] += all;
          s_stats.flen_abs[k] += std::abs(all);
          s_stats.flen_idle[k] += idle;
          s_stats.flen_busy[k] += all - idle;
          if (std::abs(all) >= 2.5)
            ++s_stats.flen_far[k];
        }
        if (passes_new >= 0 && passes_old >= 0)
        {
          ++s_stats.passes_n[k];
          if (passes_new != passes_old)
            ++s_stats.passes_differ[k];
        }
        double phase_drift = -1;
        if (phase_now >= 0 && old.phase >= 0)
        {
          phase_drift = std::abs(phase_now - old.phase);
          if (phase_drift > 0.5)
            phase_drift = 1 - phase_drift;
          ++s_stats.tphase_n[k];
          s_stats.tphase_drift[k] += phase_drift;
        }
        if (s_stats.timing_logged < TIMING_LOGGED)
        {
          s_top_detail += fmt::format(
              "; frame {} ({}): length {} ticks against {} ({:+.3f} audio frames; idle {} against "
              "{}), clock {} blocks left and {} ticks against {} and {} (drift {:+.3f}), voice "
              "passes {} against {}, audio-frame phase {:.3f} against {:.3f}",
              game_frame, k == 0 ? "first" : k == 1 ? "later" : "last", since_prev, old.since_prev,
              all, idle_prev, old.idle_prev, d.remaining, to_next, old.dma_remaining,
              old.dma_ticks, drift, passes_new, passes_old, phase_now, old.phase);
          if (k == 2)
          {
            ++s_stats.timing_logged;
            NOTICE_LOG_FMT(ROLLBACK,
                           "Sound check: re-run timing (rollback game frame {} back to {}, an "
                           "audio frame is {} ticks, {} blocks): {}",
                           s_pending.game_frame, s_pending.restore_frame, s_ax_period, d.blocks,
                           s_top_detail);
            s_top_detail.clear();
          }
        }
      }
      if (AudioClockEveryTop() && old.dma_remaining <= d.blocks)
      {
        ++s_stats.clock_tops;
        system.GetDSP().SetAudioDMARemaining(old.dma_remaining);
        system.GetSystemTimers().SetTicksToAudioDMA(old.dma_ticks);
      }
    }
  }
  // Every pass leaves the loop top's audio frame and phase, for the save made here.
  TopOf(game_frame) = {game_frame, s_ax, Phase(), 0, false, s_tl};
  {
    auto& system = Core::System::GetInstance();
    Top& top = TopOf(game_frame);
    top.dma_remaining = system.GetDSP().GetAudioDMAState().remaining;
    top.dma_ticks = system.GetSystemTimers().TicksToAudioDMA();
    top.since_prev = since_prev;
    top.idle_prev = idle_prev;
  }
  s_pass_ticks = now_ticks;
  s_pass_idle = now_idle;
  s_pass_valid = true;
  s_pass_frame = game_frame;
  s_pass_adv = s_adv;
  // The loop top where the re-run is back at the frame the load left: the session clears the
  // re-run flag only after this hook, so that loop top still reads as a re-run (run 204535
  // compared one live frame later: +5-6 audio frames on every load). The alignment ends here;
  // passes the re-run came short by run on the first live audio frame.
  if (s_pending.active && game_frame >= s_pending.game_frame)
  {
    if (s_align.active)
    {
      const u64 owed = s_align.target > s_align.done ? s_align.target - s_align.done : 0;
      if (owed > MOST_OWED)
        ++s_stats.align_capped;
      s_owed = std::min(owed, MOST_OWED);
      s_align = {};
    }
    Compare(memory);
  }
}
}  // namespace Rollback::SoundDiag
