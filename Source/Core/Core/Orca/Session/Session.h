// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>

#include <array>
#include <chrono>
#include <climits>
#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Orca::Net
{
using Pad = std::array<u8, 8>;
constexpr int MAX_SEATS = 4;
constexpr u8 PAD_WIRE_UNPLUGGED = 0x80;
constexpr u8 PAD_WIRE_START_HIGH = 0x10;
constexpr Pad UNPLUGGED_PAD{PAD_WIRE_UNPLUGGED, 0, 0, 0, 0, 0, 0, 0};
inline bool IsUnplugged(const Pad& pad)
{
  return (pad[0] & PAD_WIRE_UNPLUGGED) != 0;
}
constexpr int NEVER = 0x3fffffff;
constexpr int MAX_PADS_IN_PACKET = 64;
constexpr int MAX_FRAMES_AHEAD = 240;
// Session::SetGuardDelay: the highest guard delay, and the most it raises the delay per frame (so
// a raise never leaves a gap wider than one packet's newest inputs, max_pads_per_packet).
constexpr int MAX_GUARD_DELAY = 30;
constexpr int GUARD_DELAY_STEP = 7;
constexpr int MAX_HISTORY_IN_PACKET = 512;
constexpr int MAX_SNAPSHOT_EVERY = 4;
constexpr int RTT_SAMPLES = 15;
constexpr size_t MAX_DELAY_NOTES = 16;
constexpr int SPARED_FRAMES = 4;
constexpr int NEED_WINDOWS = 45;
using Pads = std::array<Pad, MAX_SEATS>;

// Desync report: the pads a session handed the game for each of the last 300 frames (a frame's
// last run counts), as "pads <frame> <seat 0 hex> <seat 1 hex> ..." lines after a "padsconfirmed"
// line with the confirmed frame at the newest of them. Frames after that one may be guesses.
std::string RecentUsedPadsText();
// The pads a session handed the game for `frame` at its last run, if still kept (the last 300).
std::optional<std::array<Pad, MAX_SEATS>> UsedPadsOf(int frame);
// The session's confirmed frame when it last handed the game pads (-1 before any).
int UsedPadsConfirmed();

// Test switches for the misprediction test (PORT_GUIDE roadmap step 2). A seat mask names copies
// by their local seat: bit s is the copy whose own player sits in seat s.
// - no_prediction_seats: that copy never guesses (stall limit 0 for the whole session), so it never
//   rolls back: the run's ground truth.
// - mispredict_frames > 0 on mispredict_seats: that copy's guess for another seat's missing input
//   is the input from this many frames before the newest one known, not the newest. Wrong far
//   more often, so nearly every guessed frame is rolled back.
struct TestHooks
{
  unsigned no_prediction_seats = 0;
  int mispredict_frames = 0;
  unsigned mispredict_seats = 0;
};
void SetTestHooks(const TestHooks& hooks);
const TestHooks& GetTestHooks();
// Guesses taken from the older input since the process began (per seat guessed, per frame run).
u64 TestForcedGuesses();

class Game
{
public:
  virtual ~Game() = default;
  virtual bool Save(int frame) = 0;
  virtual bool Load(int frame) = 0;
  virtual void SetPads(int frame, const Pads& pads) = 0;
  virtual void SetResimulating(bool resimulating) = 0;
  virtual void SetFinalResimFrame(bool) {}
  virtual std::optional<u64> SnapshotChecksum(int frame) = 0;
  virtual void ResetPacing() = 0;
  virtual void SetSpeedScale(double) {}
  virtual double SaveMs() const { return 0; }
  virtual double NowMs() const;
};

struct SeatPlan
{
  int plug_from = NEVER;
  int unplug_from = NEVER;
  int live_from = NEVER;
  bool operator==(const SeatPlan&) const = default;
};

struct DepartedInputs
{
  int from = NEVER;
  int until = NEVER;
  int first_frame = 0;
  std::vector<Pad> pads;
};

struct Packet
{
  int seat = 0;
  int sequence = 0;
  int first_frame = 0;
  std::vector<Pad> pads;
  std::vector<std::pair<int, std::vector<Pad>>> co;
  std::array<int, MAX_SEATS> ack{-1, -1, -1, -1};
  int current_frame = 0;
  int resimulated = -1;
  int stalls = -1;
  int hitches = -1;
  std::optional<std::array<int, SPARED_FRAMES>> spared;
  std::optional<std::array<int, MAX_SEATS>> stalls_by_seat;
  std::optional<std::array<int, MAX_SEATS>> spared_by_seat;
  std::optional<int> advantage;
  std::optional<int> rtt;
  std::optional<int> player_ping;
  std::optional<int> checksum_frame;
  u64 checksum = 0;

  std::optional<std::array<SeatPlan, MAX_SEATS>> roster;
  std::optional<std::array<int, MAX_SEATS>> groups;
  std::optional<std::pair<int, int>> start_gate;
  std::map<int, DepartedInputs> departed;
  int history_ack = -1;
  int history_seat = -1;
  int history_first = 0;
  std::vector<Pads> history;
  bool leaving = false;
  int values_ack = -1;
};

class Transport
{
public:
  virtual ~Transport() = default;
  virtual void Send(const Packet& packet) = 0;
  virtual void SendToSeats(const std::map<int, Packet>& packets)
  {
    for (const auto& [seat, packet] : packets)
      Send(packet);
  }
  virtual std::vector<Packet> Receive() = 0;
  virtual bool Connected() const = 0;
};

struct Config
{
  int seats = 2;
  bool per_peer_inputs = false;
  int local_seat = 0;
  std::vector<int> co_seats;
  int input_delay = 2;
  int max_delay = 12;
  std::optional<int> fixed_delay;
  int frame_rate = 60;
  bool time_sync = true;
  bool smooth_time_sync = false;
  bool late_local_sample = false;
  int max_rollback = 7;
  int prediction_window = 0;
  int checksum_every = 60;
  int max_pads_per_packet = 16;
  int snapshot_every = 0;

  int start_frame = 0;
  Pad start_pad{};
  std::array<Pad, MAX_SEATS> start_pads{};
  std::optional<std::array<SeatPlan, MAX_SEATS>> plan;
  int authority_seat = -1;
};

enum class StepKind
{
  Run,
  Rollback,
  Stall,
  Wait,
  Ended,
  IdleDone,
};

struct Step
{
  StepKind kind = StepKind::Run;
  int frame = 0;
};

struct Stats
{
  int rollbacks = 0;
  int resimulated_frames = 0;
  int deepest_rollback = 0;
  // Rollbacks by depth (frames re-run): [d - 1] for d = 1..7, [7] for 8 or more.
  std::array<int, 8> rollback_depths{};
  int idle_rollbacks = 0;
  int saves = 0;
  int snapshot_every = 1;
  int stalls = 0;
  int checksums_matched = 0;
  int confirmed_frame = -1;
  // The match's delay; in a guard window, the one the window ends with (guard_delay is the
  // delay in use there, 0 outside one).
  int delay = 0;
  int guard_delay = 0;
  bool delay_fixed = false;
  bool delay_automatic = false;
  int delay_raises = 0;
  int delay_lowers = 0;
  int delay_reverts = 0;
  int waits = 0;
  double frame_advantage = 0;
  int hitches = 0;
  int peer_hitches = 0;
  int load_hitches = 0;
  int counted_stalls = 0;
  int spared_stalls = 0;
  int rtt_median = -1;
  int peer_rtt_median = -1;
  int late_seats = 0;
  int late_samples = 0;
  int boundary_samples = 0;
  double late_sample_ms = 0;
  int early_samples = 0;
  double early_sample_ms = 0;
  int checksums_made = 0;
  double checksum_ms = 0;
  double checksum_max_ms = 0;
  // Two-PC checks (PORT_GUIDE "Logs each step needs", step 1). The frames whose checksums were
  // compared with another seat's; the other seats' checksums still waiting for this side's; the
  // mismatch if there was one; a running hash of this side's checksums, marked every
  // CHAIN_EVERY of them (the two sides' marks are equal while they agree and began together);
  // and how far time sync moved the speed.
  static constexpr int CHAIN_EVERY = 5;
  int first_compared_frame = -1;
  int last_compared_frame = -1;
  int peer_checksums_waiting = 0;
  int desync_frame = -1;
  u64 desync_here = 0;
  u64 desync_there = 0;
  u64 checksum_chain = 0;
  int chain_count = 0;
  int chain_frame = -1;
  u64 chain_mark = 0;
  double speed_least = 1.0;
  double speed_most = 1.0;
  int speed_steered = 0;
  int speed_steps = 0;
  // Dropped inputs (PORT_GUIDE roadmap step 2). The
  // local player's pad as the session was offered it, a boundary or an early/late read at a time:
  // stored for a frame; offered again for the newest frame stored (a stall or a wait reads the
  // same frame again, and an early read is read again at the boundary: local_repolls); refused
  // because its frame is older than the newest stored (the frames after a guard delay ends were
  // sent already: local_refused); either of those while differing from the pad kept; frames that
  // got the held pad because the delay rose; and button presses that were only ever in pads not
  // stored (down in one, up in the pad kept before it and in the next pad stored): the game never
  // saw those.
  int local_stored = 0;
  int local_repolls = 0;
  int local_refused = 0;
  int local_refused_changed = 0;
  int local_held_frames = 0;
  int local_lost_presses = 0;
  int local_lost_last_frame = -1;
  // Wall time between one stored pad and the next, in frame periods: under 0.5 (two frames read
  // nearly the same instant of the controller: a repeated sample), 0.5 to 1.5 (as it should be),
  // 1.5 to 2.5 and over 2.5 (controller time no frame read: a skipped sample).
  std::array<int, 4> local_sample_gaps{};
};

// Step 5 measurement logging (Rollback/Step5Log.h): counts only, kept apart from Stats. Never
// read by the session, never in a packet.
// guess_age[n - 1]: rollbacks whose wrong guess was n frames old (n = 1..10), [10] for 11 or more.
// cause: what differed between the pads used and the pads that arrived, on the seats that are
// not local: [0] buttons only, [1] main stick only, [2] C-stick only, [3] several or triggers,
// [4] nothing differed (the rollback was not caused by an input).
struct Step5Counts
{
  std::array<int, 11> guess_age{};
  std::array<int, 5> cause{};
};

class Session
{
public:
  Session(const Config& config, Game& game, Transport& transport);

  Step OnBoundary(int completed_frame, const Pad& local_pad);
  Step OnBoundary(int completed_frame, const Pad& local_pad, const Pads* co_pads);
  std::optional<Step> IdleCheck(int completed_frame);
  int IdleDepth(int completed_frame);
  void OnRoundTrip(int rtt_ms);
  void SetFixedDelay(std::optional<int> frames, bool automatic = false);
  void SetPredictionWindow(int frames);
  // No prediction: every frame waits for every seat's input (stall limit 0, as while catching up).
  // Gameplay-only rollback uses it at match end so no rollback crosses Brawl's teardown.
  void SetConfirmedOnly(bool on) { m_confirmed_only = on; }
  bool ConfirmedOnly() const { return m_confirmed_only; }
  // Gameplay-only rollback's guard windows (countdown loads, match end): every frame waits for
  // confirmed input there, so the local input is sent this many frames ahead instead (at most
  // MAX_GUARD_DELAY), and the frames run without waiting. The delay rises GUARD_DELAY_STEP frames
  // per frame (the frames in between get the held pad). nullopt goes back to the match's delay at
  // once: the next presses are dropped until the frames already sent run out (the caller ends the
  // window where those frames do not matter: before GO, after the match).
  void SetGuardDelay(std::optional<int> frames);
  std::optional<int> GuardDelay() const { return m_guard_delay; }
  std::optional<int> FixedDelay() const { return m_fixed_delay; }
  void OnLocalHitch();
  void OnLoadHitch();

  void SetLog(int base, std::vector<Pads> log);
  std::vector<Pads> TakeLog(int* base);
  int LogEnd() const { return m_log_base + static_cast<int>(m_log.size()); }
  void AddPeer(int seat, int live_from, int history_from);
  void AddPeerBatch(const std::vector<int>& seats, int live_from, int history_from);
  void SetGroup(int lead, const std::vector<int>& co_seats);
  bool IsLocal(int seat) const;
  int LocalSeat() const { return m_config.local_seat; }
  int LeadOf(int seat) const;
  std::optional<int> PeerRoundTrip(int seat) const { return m_peer_rtt[LeadOf(seat)]; }
  void SetPlayerPing(std::optional<int> ping) { m_player_ping = ping; }
  void SetEarlyRead(bool on) { m_early_read = on; }
  bool EarlyRead() const { return m_early_read; }
  bool EarlySampleDue() const;
  bool SampleEarly(const Pads& pads, double ms_after_boundary);
  int PeerCountedStalls(int seat) const { return m_peer_stalls[LeadOf(seat)]; }
  int PeerStallsSparedByOneFrame(int seat) const { return m_peer_spared[LeadOf(seat)][0]; }
  std::optional<int> PeerStallsCausedBy(int seat, int culprit) const
  {
    const auto& counts = m_peer_stalls_by_seat[LeadOf(seat)];
    return counts ? std::optional<int>((*counts)[LeadOf(culprit)]) : std::nullopt;
  }
  std::optional<int> PeerStallsSparedFor(int seat, int culprit) const
  {
    const auto& counts = m_peer_spared_by_seat[LeadOf(seat)];
    return counts ? std::optional<int>((*counts)[LeadOf(culprit)]) : std::nullopt;
  }
  int StallsCausedBy(int seat) const { return m_stalls_by_seat[LeadOf(seat)]; }
  std::optional<int> PeerPlayerPing(int seat) const
  {
    return m_peer_player_ping[LeadOf(seat)];
  }
  bool SameMachine(int a, int b) const;
  int PeersInPlay() const;
  void DropSeat(int seat);
  void PrepareAdmission(int seat);
  void UnplugSeat(int seat);
  void RequestLeave();
  bool LeftDone() const;
  bool Idle() const;
  int PlayersInPlay() const;
  void RequireValues(int seat, int version);
  void SetValuesHeld(int version);
  std::vector<Pad> PendingLocal() const;
  std::vector<Pad> PendingLocal(int seat) const;
  bool Plugged(int seat, int frame) const;
  int AuthorityFrame() const;
  int AuthoritySeat() const { return m_config.authority_seat; }
  bool CatchingUp() const;
  bool RerunFrom(int frame);
  void DropAllPeers();
  bool Settled() const;
  const std::array<SeatPlan, MAX_SEATS>& Plan() const { return m_plan; }
  std::string Describe() const;

  std::vector<std::string> TakeDelayNotes() { return std::exchange(m_delay_notes, {}); }

  const std::string& Error() const { return m_error; }
  bool ErrorFromPeer() const { return m_error_from_peer; }
  bool LateSeat(int seat) const;
  void EndForPeer(std::string error) { FailPeer(std::move(error)); }
  const Stats& GetStats() const { return m_stats; }
  const Step5Counts& GetStep5() const { return m_step5; }
  int CurrentFrame() const { return m_frame; }
  bool Resimulating() const { return m_resim_until >= 0; }
  std::optional<std::chrono::steady_clock::time_point> TakeAppliedSample();
  bool InputStalled() const { return m_stalling && m_stall_ended_ms < 0; }
  std::vector<int> MissingInputSeats() const;
  // The last frame whose input from `seat` has arrived (input-wait logs).
  int InputsKnownThrough(int seat) const { return KnownThrough(seat); }
  int Delay() const { return m_delay; }
  double SpeedScale() const { return m_speed_scale; }
  bool NeedsBoundarySample() const;
  bool LateSampleDue() const;
  bool SampleLate(const Pads& pads, double ms_after_boundary);
  int ConfirmedFrame() const;
  // The pads the session holds for a frame (final once the frame is confirmed). For traces only.
  Pads TracePads(int frame) const { return PadsFor(frame); }
  int FinalFrame() const { return std::min({m_frame, ConfirmedFrame() + 1, m_dirty}); }
  const std::map<int, u64>& LocalChecksums() const { return m_local_checksums; }

private:
  void AdmitSeat(int seat, int live_from, int history_from);
  void RetireSeat(int seat, bool preserve_unplug = false);
  void CloseEmptyBatch();
  void ReceiveCoPrefixReplies(const Packet& packet);
  void PrepareCoPrefixReplies(const Packet& packet);
  void ReceivePackets();
  Step StartRollback();
  void ReceiveOne(const Packet& packet, bool input_only = false);
  bool ApplyGroups(const Packet& packet);
  void AddCoPads(Packet* packet) const;
  void AddPeerChecksum(int seat, const Packet& packet);
  void SendPacket();
  Pads PadsFor(int frame, bool hold_local = false) const;
  bool NeedsSnapshot(int frame) const;
  void ChooseSnapshotEvery();
  void CheckChecksums();
  void UpdateLateness();
  void ResetLateness(int seat);
  Step Fail(std::string error);
  Step FailPeer(std::string error);
  bool SaveOnce(int frame);
  bool SampleLocal(const Pad& local_pad, const Pads* co_pads, int target);
  int LateTarget() const { return m_frame - 1 + m_delay; }
  bool LocalSampled(int target) const;
  bool LocalPlanned(int target) const;
  void AdaptDelay();
  void RaiseToLink();
  void StepGuardDelay();
  // The delay that plug and unplug frames leave room for: max_delay, or the guard delay above it.
  int PlanDelay() const;
  void NoteDelay(int from, std::string why);
  int DelayOfInput(int frame) const;
  std::optional<int> LatencyDelay(double margin_ms) const;
  int RoundTripFrames(int seat) const;
  double FramesFromMs(double ms) const;
  void TrackAdvantage();
  void SteerSpeed(std::optional<double> ahead);
  int KnownThrough(int seat) const;
  int DepartedThrough(int seat) const;
  const Pad* DepartedPad(int seat, int frame) const;
  void AddDeparted(Packet* packet, int recipient) const;
  bool InPlay(int seat) const;
  int SettleFrom() const;
  int StallLimit() const;
  void AdvanceReceived(int seat);
  void ApplyRoster(const std::array<SeatPlan, MAX_SEATS>& roster);
  void ReceiveHistory(const Packet& packet);
  void AppendConfirmedToLog();
  void PlugCaughtUpPeers();
  void AddHistory(Packet* packet);
  std::set<int> m_plug_batch;
  int m_history_next = 0;
  std::optional<std::pair<int, int>> m_start_gate;
  std::vector<std::pair<int, int>> m_previous_start_gates;
  std::array<int, MAX_SEATS> m_authority_ack{-1, -1, -1, -1};
  std::array<std::array<int, MAX_SEATS>, MAX_SEATS> m_peer_ack{};
  std::map<int, DepartedInputs> m_departed;

  Config m_config;
  Game& m_game;
  Transport& m_transport;

  int m_frame = 0;
  int m_resim_until = -1;
  bool m_idle_rollback = false;
  int m_dirty;

  std::map<int, Pad> m_local;
  std::map<int, std::chrono::steady_clock::time_point> m_sample_times;
  std::optional<std::chrono::steady_clock::time_point> m_applied_sample;
  std::array<std::map<int, Pad>, MAX_SEATS> m_co_local;
  std::array<int, MAX_SEATS> m_lead{0, 1, 2, 3};
  std::array<bool, MAX_SEATS> m_group_known{};
  std::array<bool, MAX_SEATS> m_local_retired{};
  std::array<unsigned, MAX_SEATS> m_retired_co_leads{};
  std::array<int, MAX_SEATS> m_departed_owner{-1, -1, -1, -1};
  std::array<int, MAX_SEATS> m_local_co_until{NEVER, NEVER, NEVER, NEVER};
  std::map<int, DepartedInputs> m_co_prefix_replies;
  std::array<std::map<int, Pad>, MAX_SEATS> m_remote;
  std::array<int, MAX_SEATS> m_received{-1, -1, -1, -1};
  std::map<int, Pads> m_used;
  std::array<int, MAX_SEATS> m_acked{-1, -1, -1, -1};
  std::array<int, MAX_SEATS> m_remote_frame{0, 0, 0, 0};

  std::map<int, u64> m_local_checksums;
  std::map<std::pair<int, int>, u64> m_peer_checksums;
  int m_last_checksum_frame = 0;
  std::optional<int> m_pending_checksum;
  int m_last_sent_newest = -1;
  bool m_stalling = false;
  bool m_confirmed_only = false;
  // Buttons down in refused local pads and not yet seen in a stored one (Stats::local_lost_presses).
  u16 m_refused_bits = 0;
  std::optional<std::chrono::steady_clock::time_point> m_last_stored_time;
  int m_last_saved = -1;
  std::set<int> m_saved;
  int m_snapshot_every = 1;

  int m_delay;
  std::optional<int> m_fixed_delay;
  bool m_fixed_delay_automatic = false;
  std::optional<int> m_guard_delay;
  int m_guard_saved_delay = 0;
  bool m_guard_skip_window = false;
  int m_window_start = 0;
  int m_guessed_frames = 0;
  int m_window_resimulated = 0;
  int m_last_resimulated = -1;
  int m_link_stalls = 0;
  std::array<int, SPARED_FRAMES> m_spared{};
  double m_stall_began_ms = 0;
  double m_stall_ended_ms = -1;
  std::array<int, MAX_SEATS> m_peer_stalls{0, 0, 0, 0};
  std::array<int, MAX_SEATS> m_peer_stalls_seen{0, 0, 0, 0};
  std::array<std::array<int, SPARED_FRAMES>, MAX_SEATS> m_peer_spared{};
  std::array<int, MAX_SEATS> m_stalls_by_seat{};
  std::array<int, MAX_SEATS> m_spared_by_seat{};
  std::vector<int> m_stall_seats;
  std::array<std::optional<std::array<int, MAX_SEATS>>, MAX_SEATS> m_peer_stalls_by_seat;
  std::array<std::optional<std::array<int, MAX_SEATS>>, MAX_SEATS> m_peer_spared_by_seat;
  std::array<std::array<int, SPARED_FRAMES>, MAX_SEATS> m_peer_spared_seen{};
  std::array<bool, MAX_SEATS> m_peer_reports_spared{};
  std::array<int, MAX_SEATS> m_peer_stall_delay{INT_MAX, INT_MAX, INT_MAX, INT_MAX};
  std::deque<std::pair<int, int>> m_delay_marks;
  int m_window_peer_reach = 0;
  std::array<int, NEED_WINDOWS> m_need_history{};
  int m_evidence_windows = 0;
  std::array<int, MAX_SEATS> m_edge_frame{INT_MIN / 2, INT_MIN / 2, INT_MIN / 2, INT_MIN / 2};
  int m_last_peer_stall_frame = INT_MIN / 2;
  bool m_delay_from_link = false;
  int m_link_below_windows = 0;
  int m_quiet_windows = 0;
  int m_hold_windows;
  int m_windows_since_lower = INT_MAX / 2;
  int m_stall_frame = 0;
  bool m_stall_after_input = false;
  int m_hitches = 0;
  std::array<int, MAX_SEATS> m_peer_hitches{0, 0, 0, 0};
  int m_last_hitch_frame = INT_MIN / 2;

  std::deque<int> m_rtts;
  std::optional<int> m_typical_rtt;
  std::array<std::optional<int>, MAX_SEATS> m_peer_rtt;
  std::optional<int> m_player_ping;
  std::array<std::optional<int>, MAX_SEATS> m_peer_player_ping;
  bool m_early_read = false;

  std::array<std::optional<double>, MAX_SEATS> m_advantage;
  std::array<int, MAX_SEATS> m_late_sum{};
  std::array<int, MAX_SEATS> m_late_samples{};
  std::array<int, MAX_SEATS> m_late_windows{};
  std::array<int, MAX_SEATS> m_clean_windows{};
  std::array<bool, MAX_SEATS> m_late{};
  int m_late_window_start = 0;
  std::array<std::optional<double>, MAX_SEATS> m_smoothed_advantage;
  std::array<std::optional<double>, MAX_SEATS> m_remote_advantage;
  double m_balance_sum = 0;
  int m_balance_samples = 0;
  int m_sync_start = 0;
  bool m_wait_pending = false;
  double m_speed_scale = 1.0;
  bool m_waiting = false;

  int m_send_sequence = 0;
  std::array<int, MAX_SEATS> m_peer_sequence{0, 0, 0, 0};
  std::array<int, MAX_SEATS> m_peer_checksum_frame{-1, -1, -1, -1};

  std::array<SeatPlan, MAX_SEATS> m_plan{};
  int m_log_base = 0;
  std::vector<Pads> m_log;
  std::array<int, MAX_SEATS> m_history_sent{-1, -1, -1, -1};
  std::array<int, MAX_SEATS> m_history_acked{-1, -1, -1, -1};
  std::array<int, MAX_SEATS> m_history_stuck{0, 0, 0, 0};
  std::array<int, MAX_SEATS> m_own_live_from{NEVER, NEVER, NEVER, NEVER};
  bool m_leaving = false;
  std::array<int, MAX_SEATS> m_values_required{-1, -1, -1, -1};
  std::array<int, MAX_SEATS> m_values_acked{-1, -1, -1, -1};
  int m_values_held = -1;

  std::vector<std::string> m_delay_notes;

  Stats m_stats;
  Step5Counts m_step5;  // log only (Step5Counts above)
  std::string m_error;
  bool m_error_from_peer = false;
};
}
