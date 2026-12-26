// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/OnlineMatch.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>
#include <xxh3.h>

#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/HookableEvent.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Common/Timer.h"
#include "AudioCommon/AudioCommon.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/Statistics.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/IOS/IOS.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/BrawlStages.h"
#include "Core/Orca/Games/Brawl/NameTags.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Perf.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Keyframe.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Session/RoomResilience.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/LoadCover.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/MenuEvents.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/Search.h"
#include "Core/Orca/UX/SetEnd.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/MatchSync.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/Rollback/SoundDiag.h"
#include "Core/Rollback/TakeOver.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace Rollback::OnlineMatch
{
namespace
{
using Orca::Net::Pad;
using Orca::Net::Pads;
using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start)
{
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct KeyframeJob
{
  std::thread thread;
  std::atomic<bool> done{false};
  bool ok = false;
  int frame = -1;
  Orca::Net::KeyframeInfo info;
  double capture_ms = 0, pack_ms = 0, put_ms = 0;
  u64 raw_size = 0;
  u64 generation = 0;
  std::string error;
  std::string refusal;
  ~KeyframeJob()
  {
    if (thread.joinable())
      thread.join();
  }
};

struct Download
{
  std::thread thread;
  std::atomic<bool> done{false};
  std::atomic<int> percent{0};
  std::atomic<bool> cancel{false};
  bool ok = false;
  std::string error;
  std::string refusal;
  Orca::Net::KeyframeInfo info;
  int frame = -1;
  Orca::Net::ReplayArchive replay;
  double transfer_ms = 0, unpack_ms = 0;
  ~Download()
  {
    cancel = true;
    if (thread.joinable())
      thread.join();
  }
};

struct Arrival
{
  std::string name;
  std::vector<u8> controls;
  std::vector<u8> queue;
  bool recovering = false;
  bool doubles = false;
  Clock::time_point arrived_at = Clock::now();
  u64 arrived_boundary = 0;
  int next_keyframe_notice = 15;
  int lead = -1;
};

// The ports of players who left after game set (TakeOver.h): the state at the newest frames, kept by
// frame so a re-run frame starts from the frame before it.
struct TakeOverTrack
{
  static constexpr std::size_t KEPT = 64;  // more than any rollback goes back
  std::map<int, TakeOver::State> states;
  u32 taken = 0;        // the seats played on for someone in the newest frame served
  int last_taken = -1;  // the newest frame with any
  // Local menus: the player is back in the room and their pads of the results screen arrive.
  bool peer_on_results = false;
  u32 said_taken = 0;
  int said_source = -1;
  bool said_results = false;

  TakeOver::State At(int frame) const
  {
    const auto it = states.find(frame);
    return it == states.end() ? TakeOver::State{} : it->second;
  }
  Pads Serve(int frame, const Pads& raw);
};

// What a session's pads go through on their way to the game: every frame it runs or re-runs.
class ServedPort final : public Orca::Net::Game
{
public:
  ServedPort(RingPort& port, TakeOverTrack& track) : m_port(port), m_track(track) {}
  bool Save(int frame) override { return m_port.Save(frame); }
  bool Load(int frame) override { return m_port.Load(frame); }
  void SetPads(int frame, const Pads& pads) override
  {
    m_port.SetPads(frame, m_track.Serve(frame, pads));
  }
  void SetResimulating(bool resimulating) override { m_port.SetResimulating(resimulating); }
  void SetFinalResimFrame(bool final_frame) override { m_port.SetFinalResimFrame(final_frame); }
  std::optional<u64> SnapshotChecksum(int frame) override { return m_port.SnapshotChecksum(frame); }
  void ResetPacing() override { m_port.ResetPacing(); }
  void SetSpeedScale(double scale) override { m_port.SetSpeedScale(scale); }
  double SaveMs() const override { return m_port.SaveMs(); }
  double NowMs() const override { return m_port.NowMs(); }
  const RingPort* Port() const { return &m_port; }

private:
  RingPort& m_port;
  TakeOverTrack& m_track;
};

struct Match
{
  bool started = false;
  bool finished = false;
  bool stale = false;
  std::unique_ptr<RingPort> port;
  TakeOverTrack take_over;
  std::unique_ptr<ServedPort> served;  // the session's game: before it, so it outlives it
  std::unique_ptr<Orca::Net::Session> session;
  std::unique_ptr<Orca::Net::KeyframeStore> store;
  bool joining = false;
  bool fast_boot = false;
  bool reopen_join = false;
  int local_seat = 0;
  std::vector<int> co_seats;
  int running = -1;

  int log_base = 0;
  std::vector<Pads> log;
  std::array<std::deque<Pad>, Orca::Net::MAX_SEATS> queued_local{};
  std::unique_ptr<KeyframeJob> job;
  std::optional<Orca::Net::KeyframeInfo> keyframe;
  u64 keyframe_generation = 0;
  double keyframe_capture_ms = 0;
  bool keyframe_wanted = false;
  int recovery_keyframe_from = -1;
  // Nobody joins from an earlier frame: the session's log lacks the ports played on for players who
  // left after game set (TakeOver.h). -1: none.
  int joinable_from = -1;
  int header_waited = 0;
  std::map<int, Arrival> waiting;
  std::map<int, Arrival> menu_waiting;
  u64 host_boundaries = 0;
  std::set<int> seated;
  std::set<int> plugging;
  FriendsBatch batch;
  bool doubles = false;
  std::set<int> doubles_seats;
  std::vector<Orca::Net::KeyframeInfo> shared_keyframes;
  bool holding = false;
  bool fight_holding = false;
  bool fight_let_in = false;
  bool room_lost = false;
  bool reopen_gave_up = false;
  bool unstable_reopening = false;
  std::optional<Clock::time_point> unstable_hosted_since;
  unsigned reopen_attempts = 0;
  std::optional<Clock::time_point> network_failure_since;
  Clock::time_point room_lost_at{}, reopen_at{};
  std::chrono::seconds reopen_backoff{0};
  std::string home_code;
  std::optional<Clock::time_point> reopen_pending;
  bool tell_no_room = false;

  std::unique_ptr<Download> download;
  std::unique_ptr<Download> replaying;
  MachineImage origin;
  std::vector<Orca::Net::NandEntry> origin_nand;
  int origin_frame = -1;
  u64 origin_hash = 0;
  u64 origin_ticks = 0;
  int menu_built_streak = 0;
  int origin_words_streak = 0;
  OriginRule origin_rule = OriginRule::Menu;
  bool origin_failed = false;
  Orca::Net::ReplayArchive replay;
  Clock::time_point replay_heartbeat{};
  int host_seat = 0;
  std::string host_name;
  bool host_here = false;
  Orca::Net::HostRoomWait host_room_wait;
  bool host_holding = false;
  bool host_hold_fight = false;
  HoldMessageTimer host_hold_message;
  Clock::time_point boot_time{}, offered_time{}, loaded_time{};
  double load_ms = 0;
  bool joined = false;
  int leave_at = -1;
  bool leave_requested = false;
  bool opponent_no_show = false;
  std::string join_status;

  int last_percent = -1;

  u32 round_trip_sequence = 0;
  std::optional<Clock::time_point> last_return;
  Common::EventHook on_state_changed;

  bool join_in_play = false;
  std::string join_error_code, join_error;

  Clock::time_point stats_time{};
  int stats_frame = -1;
  int stats_held = 0;
  Orca::Net::Stats stats_last{};
  int stats_rbmax = 0;
  double stats_stall_ms = 0;
  Orca::Events::InputAge stats_input{};
  StallBudget stall_budget;

  std::map<int, std::vector<Orca::Net::KeyframeInfo::Name>> port_names;
  int names_version = 0;
  std::optional<Orca::Net::KeyframeInfo> later_names;
  std::vector<Orca::Events::PortInfo> told_ports;
  std::optional<std::string> host_gone;
  int idle_frames = 0;

  std::optional<Clock::time_point> linger_until;
  std::optional<Clock::time_point> tournament_close_at;
  bool friend_left_told = false;

  struct QueueImage
  {
    int frame = 0;
    int local_seat = 0;
    std::vector<int> co_seats;
    Clock::time_point loaded_time{};
    MachineImage image;
    std::vector<Orca::Net::NandEntry> nand;
    Orca::Net::ReplayArchive replay;
    bool armed = false;
    Clock::time_point taken{};
  };
  std::unique_ptr<QueueImage> queue_image;
  std::unique_ptr<QueueImage> before_join;
  bool want_queue_image = false;
  // This player left the room (Leave): their own game comes back at once (HoldsQueueImage).
  bool leave_chosen = false;
  bool queue_image_held = false;
  bool ranked_fought = false;

  std::optional<u8> fresh_pending;
  std::optional<Clock::time_point> fresh_join_warned_at;
  bool fresh_queue_armed = false;
  std::string fresh_room;
  bool friends_in_place = false;
  struct Fresh
  {
    enum class Phase
    {
      Tail,
      Hold,
      Steer,
    };
    Phase phase = Phase::Tail;
    FreshKind kind = FreshKind::Menu;
    u8 exit = 0;
    bool queue = false;
    std::string room;
    int css_streak = 0;
    Clock::time_point started{};
    bool unseen = false;
    int unseen_frames = 0;
    Clock::time_point tail_end{};
  };
  std::optional<Fresh> fresh;
  bool fast = false;
  bool fast_spent = false;

  std::optional<Orca::UX::OnlinePick> lobby_pick;
  std::optional<Orca::UX::OnlinePick> kept_pick;
  std::optional<Orca::UX::OnlinePick> friends_pick;
  bool friends_pick_played = false;
  bool set_over_left = false;
  bool set_over_hint = false;
  std::optional<Clock::time_point> set_over_hold_since;
  u16 set_over_buttons = 0xFFFF;
  std::unique_ptr<ReplayStream::Writer> replay_out;
  std::unique_ptr<ReplayStream::Player> replay_play;

  // Local menus (Orca::LocalMenus(); roadmap step 3, the "Local menus" section below).
  struct LocalMenus
  {
    enum class Phase
    {
      Menus,      // no fight: each PC in its own menus, the other's port fed from its pad stream
      Entered,    // the fight scene is loading; the barrier stands at its first simulated frame
      Countdown,  // past the barrier: fixed input until the session's first frame
      Running,    // the fight's session
      Refused,    // this fight is not played together (the reason was logged and shown)
    };
    Phase phase = Phase::Menus;
    int peer_seat = -1;
    std::string peer_name;
    u32 fight = 0;       // the fight's number with this peer: the sync messages' match number
    u32 seed = 0;        // the fight's seed (the host's)
    // The number both PCs put in the ranked set block for the fight's start, in place of each
    // PC's own frame count: the host's frame at the fight's entry, sent with its setup.
    u32 fight_id = 0;
    // The same number, kept after the fight scene is left (the result is read on the results
    // screen); zero from a fight's entry until its number is known.
    u32 report_id = 0;
  // The fight's last session frame, the same number on both PCs. A result read off the results
  // screen is reported with it: the screen itself comes up at each PC's own frame, a frame apart
  // in 4 of 13 fights (runs 150440 and 151256: "f" 7891 here, 7890 there).
  int report_end = 0;
    // The first frame of this fight's session (-1 from a fight's entry until its session starts):
    // the frame a partial replay's recording must have reached to be this fight's.
    int session_first = -1;
    std::string why;     // Refused: the reason
    // The other player's pads outside fights, in the order they were read on their PC.
    struct RemotePad
    {
      u32 serial = 0;     // their count of scene entries
      std::string scene;  // their scene when the pad was read
      u32 index = 0;      // the frame of that scene it was read in, counted from the scene's first
      Pad pad{};
    };
    std::deque<RemotePad> remote;
    Pad remote_last{};
    // This PC's scene, tracked on every frame outside fights, with or without the other player
    // (kept when they arrive or leave): its name, the count of entries, the frame within it.
    std::string scene;
    u32 scene_serial = 0;
    u32 scene_frame = 0;
    // Their pads play at the scene frame they were read in, never earlier (run 053705: played
    // early, their presses fell in this PC's scene fade-in and were lost). `align` is taken off
    // their frame numbers for the entry `align_serial` when they were in the scene long before.
    u32 align_serial = 0xffffffff;
    s64 align = 0;
    u64 pads_early = 0;
    std::vector<Pad> outbox;
    u32 outbox_index = 0;  // the scene frame of the outbox's first pad
    std::vector<Orca::Net::SyncMessage> inbox;  // every message that is not a pad
    u64 pads_sent = 0, pads_received = 0, pads_used = 0, pads_starved = 0, pads_idle_skipped = 0,
        pads_scene_dropped = 0, pads_ahead = 0, pad_messages = 0, pad_send_failed = 0;
    u64 menu_frames = 0;
    u32 fights_played = 0, fights_refused = 0;
    // Stage 3d slice 2: the other PC's last scene change (from their "scene" message), cleared
    // when this PC changes scene itself; whether they have left their stage select for the
    // fight, and with which stage.
    std::string peer_from, peer_to;
    bool peer_fight_bound = false;
    u16 peer_stage = 0;
    u8 peer_variant = 0;
    Clock::time_point peer_bound_at{};
    // Frames in a row with none of their pads left for this PC's scene.
    u32 no_pads_frames = 0;
    u32 follow_hold = 0;
    u32 follows = 0, follows_failed = 0;
    // Following out of the stage select: A is pressed for them (LmSoloPads) until the game
    // takes a stage, which is then made theirs.
    bool follow_press = false;
    u32 follow_press_frames = 0;
    bool follow_stage_written = false;
    // Stage 3d slice 3 (lock-in): this PC's own panel as last read on the character select (sent
    // with the "scene" message that leaves it), and the other player's own from theirs.
    MatchSync::CssPanel own_panel, peer_panel;
    u32 panel_writes = 0;
    // Stage 3d-5. When anything of theirs was last heard (they send pads on every menu frame),
    // and whether their silence has been said.
    Clock::time_point last_heard{};
    // Nothing of theirs counts as silence before their first message: their game sends none
    // until it is in its own menus (runs 132538/134349: 5-8 s after every arrival).
    bool heard_any = false;
    // The idle limit was reached: this game leaves the room at the loop's next command step (a
    // leave request goes through the app, and a game without the app never takes it).
    bool idle_leave = false;
    bool silent = false;
    Clock::time_point silent_since{}, silent_shown{};
    u32 silences = 0;
    // This player's last input in the menus with the other player in the room (the idle limit).
    Clock::time_point own_active{};
    bool idle_warned = false;
    // This player's saved tags and controls as last sent to the other PC, and theirs waiting for
    // this PC to be back in its menus.
    bool controls_sent_once = false;
    std::vector<u8> controls_sent;
    std::optional<std::vector<u8>> peer_controls_pending;
    u32 controls_sends = 0, controls_taken = 0;
  };
  LocalMenus lm;
  // The last loop top saw the fight scene (current or queued). Outside `lm`: a player arriving
  // in the middle of this PC's own fight must not look like a fight's start.
  bool lm_fight_scene = false;
  // The start a game decided at game set was reported with: what comes later of it goes by the same
  // number (outside `lm`: the other player may have left since). -1: none.
  int decided_start = -1;
  // The last loop top was in the fight scene itself.
  bool lm_in_match = false;
  // Stage 3d: this PC's own rules, held while the host's stand in their place for a fight; put
  // back when the fight scene ends (outside `lm`: the other player may leave in the fight).
  std::vector<u8> lm_own_rule;
};

int s_desyncs = 0;

// Desync blocks (ORCA_DESYNC_BLOCKS=<file>; test runs): where the session checks a frame by a
// whole-memory checksum (before the first fight, outside one), keep a hash of every 64 KiB block of
// MEM1 and MEM2 at the last few checked frames (60 apart, as the session checks them; a re-run
// records over its frame). On a desync both PCs write them with the game's heaps and the sound
// memory as named ranges, so comparing the two files names the memory that differed
// (summarize-phase0.ps1). About 88 MB hashed once a second, only in those menus.
constexpr std::size_t DESYNC_BLOCK = 64 * 1024;
constexpr std::size_t DESYNC_FRAMES_KEPT = 10;
constexpr int DESYNC_EVERY = 60;
struct BlockFrame
{
  int frame = 0;
  std::vector<u64> mem1, mem2;
};
std::deque<BlockFrame> s_block_frames;
bool s_desync_reported = false;
// FightEndBlocks wrote this match's set blocks (cleared by the match-end stats line).
bool s_fight_end_blocks = false;

const std::string& DesyncBlocksPath()
{
  static const std::string path = Orca::GetEnv("ORCA_DESYNC_BLOCKS");
  return path;
}

std::vector<u64> BlockHashes(const u8* data, std::size_t size)
{
  std::vector<u64> hashes;
  if (!data)
    return hashes;
  hashes.reserve(size / DESYNC_BLOCK + 1);
  for (std::size_t at = 0; at < size; at += DESYNC_BLOCK)
    hashes.push_back(XXH3_64bits(data + at, std::min(DESYNC_BLOCK, size - at)));
  return hashes;
}

void RecordDesyncBlocks(Core::System& system, int frame)
{
  if (DesyncBlocksPath().empty() || frame % DESYNC_EVERY != 0 || RegionMatchPlayed() ||
      SoundDiag::Active())
  {
    return;
  }
  while (!s_block_frames.empty() && s_block_frames.back().frame >= frame)
    s_block_frames.pop_back();
  auto& memory = system.GetMemory();
  BlockFrame record;
  record.frame = frame;
  record.mem1 = BlockHashes(memory.GetRAM(), memory.GetRamSize());
  record.mem2 = BlockHashes(memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0);
  s_block_frames.push_back(std::move(record));
  while (s_block_frames.size() > DESYNC_FRAMES_KEPT)
    s_block_frames.pop_front();
}

// A desync (or a failed drop-in check): the sound side to the log, and the blocks to the file.
// Also at a match's end with no desync reported (why "match end, ..."): the two PCs' set blocks
// can then be compared even when the checksum's fields never differed.
// guest = false: emulation may have stopped (run 085702: reading the game's memory then crashed
// every copy), so nothing here reads it; the file has no heap map and no sound ranges.
void ReportDesync(Core::System& system, const std::string& why, bool guest = true)
{
  if (std::exchange(s_desync_reported, true))
    return;
  std::string path = DesyncBlocksPath();
  if (!guest && path.empty())
    return;
  // ORCA_DESYNC_BLOCKS=auto (a game started from the desktop app, where nothing names a file):
  // a new file in this copy's Logs folder for every report, so a second fight of one session
  // doesn't write over the first. The log line below gives the name.
  if (path == "auto")
  {
    static const long long started = static_cast<long long>(std::time(nullptr));
    static int count = 0;
    path = fmt::format("{}set-blocks-{}-{}.txt", File::GetUserPath(D_LOGS_IDX), started, ++count);
  }
  const std::vector<SoundDiag::NamedRange> ranges =
      guest ? SoundDiag::DesyncReport(system.GetMemory()) : std::vector<SoundDiag::NamedRange>{};
  if (path.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Desync report ({}): no memory blocks (ORCA_DESYNC_BLOCKS not set)",
                   why);
    return;
  }
  File::IOFile file(path, "w");
  if (!file)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Desync report ({}): couldn't write {}", why, path);
    return;
  }
  std::string text = fmt::format("why {}\nblock {}\nheaps {}\n", why, DESYNC_BLOCK,
                                 guest ? Harness::HeapMap(system) : std::string());
  for (const SoundDiag::NamedRange& r : ranges)
    text += fmt::format("range {:08x} {:x} {}\n", r.address, r.size, r.name);
  for (const BlockFrame& f : s_block_frames)
  {
    for (const auto& [name, hashes] : {std::pair{"mem1", &f.mem1}, std::pair{"mem2", &f.mem2}})
    {
      text += fmt::format("frame {} {}", f.frame, name);
      for (const u64 h : *hashes)
        text += fmt::format(" {:016x}", h);
      text += '\n';
    }
  }
  // In a fight: the rollback set's blocks (Rollback::SetBlocksText), same line format.
  text += Rollback::SetBlocksText();
  file.WriteString(text);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Desync report ({}): memory blocks of the last {} checked frames ({}-{}) and "
                 "rollback set blocks of {} in-fight frames written to {}",
                 why, s_block_frames.size(),
                 s_block_frames.empty() ? -1 : s_block_frames.front().frame,
                 s_block_frames.empty() ? -1 : s_block_frames.back().frame,
                 Rollback::SetBlockFrames(), path);
}

void ReplayFrameHook(Core::System& system, Match& match, int frame, bool resimulating,
                     const std::vector<Orca::Events::PortInfo>& ports, bool read_own,
                     const FrameHook& on_frame, bool restored = false)
{
  auto& replay = match.replay;
  if (restored)
    replay.checksums.erase(replay.checksums.lower_bound(frame), replay.checksums.end());
  // The replay feed sends a record once its frame can no longer be re-run.
  Orca::UX::ReplayCapture::SetFinalEnd(
      match.session ? std::min(frame + 1, match.session->FinalFrame()) : frame + 1);
  // The feed's struggle rules read these totals on the room thread.
  if (match.session && !resimulating)
  {
    const Orca::Net::Stats& stats = match.session->GetStats();
    Orca::UX::ReplayCapture::SetHealth(
        {stats.rollbacks, stats.resimulated_frames, stats.stalls, stats.hitches});
  }
  if (!resimulating)
    Orca::Online::TestChatFrame(frame);
  on_frame(frame, resimulating, ports, read_own);
  RecordDesyncBlocks(system, frame);
  if (frame % 60 == 0 && replay.first_frame >= 0)
  {
    auto& memory = system.GetMemory();
    replay.checksums[frame] = RamChecksum(
        {memory.GetRAM(), memory.GetRamSize()},
        {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0});
  }
}

std::optional<Orca::Net::Pad> s_local_pad;

std::atomic<bool> s_solo_idle{false};
std::atomic<bool> s_pausing{false};
std::atomic<s64> s_paused_since_ns{0};
std::atomic<s64> s_paused_ns{0};
std::atomic<s64> s_paused_total_ns{0};

s64 NowNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
      .count();
}

void AddName(Match& match, Orca::Net::KeyframeInfo::Name name);
std::vector<Orca::Net::KeyframeInfo::Name> AllNames(const Match& match);
void SetNames(Match& match, const Orca::Net::KeyframeInfo& from_host);
void RefreshOwnValues(Match& match, int frame);
std::vector<Orca::Events::PortInfo> PortsAt(Match& match, int frame);
void Leave(Match& match);
bool HoldsQueueImage(const Match& match);
void JoinInPlay(Match& match, const std::string& code, bool keep_room = false);

Match& TheMatch()
{
  static Match match;
  return match;
}

int LeadSeat(const Match& match)
{
  return match.session ? match.session->LocalSeat() : match.local_seat;
}

bool IsLocal(const Match& match, int seat)
{
  return match.session ? match.session->IsLocal(seat) :
      seat == match.local_seat || std::ranges::find(match.co_seats, seat) != match.co_seats.end();
}

const bool s_subspace_delay_wanted = [] {
  const char* env = std::getenv("ORCA_TEST_SUBSPACE_DELAY");
  return env && std::string_view(env) == "1";
}();

bool SubspaceDelay()
{
  return s_subspace_delay_wanted && !Orca::UX::TestSwitchesBlocked();
}

int HostSeat(const Match& match)
{
  if (!match.session)
    return -1;
  if (const int authority = match.session->AuthoritySeat(); authority >= 0)
    return authority;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS && seat < 4; ++seat)
  {
    const int lead = match.session->LeadOf(seat);
    if (lead == seat && match.session->Plugged(lead, match.running))
      return seat;
  }
  return -1;
}

int PlayerPingMs(const Match& match, int room_round_trip_ms)
{
  if (!match.session || room_round_trip_ms <= 0)
    return -1;
  const Orca::Net::DirectSummary direct = Orca::Online::Direct();
  int ping = -1;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS && seat < 4; ++seat)
  {
    const int lead = match.session->LeadOf(seat);
    if (IsLocal(match, seat) || lead < 0 || lead >= Orca::Net::MAX_SEATS ||
        !match.session->Plugged(lead, match.running))
      continue;
    const std::optional<int> theirs = match.session->PeerRoundTrip(lead);
    const int via_room = theirs ? room_round_trip_ms + *theirs : -1;
    const int direct_ms = direct.seat_rtt_ms[lead];
    int seat_ping = -1;
    if (!SubspaceDelay())
      seat_ping = direct_ms > 0 ? direct_ms : via_room;
    else if (direct_ms > 0 && via_room > 0)
      seat_ping = std::min(direct_ms, via_room);
    else
      seat_ping = std::max(direct_ms, via_room);
    ping = std::max(ping, seat_ping);
  }
  return ping;
}

void ClearQueuedLocal(Match& match)
{
  for (auto& queue : match.queued_local)
    queue.clear();
}

bool SoloIdle(const Match& match)
{
  return match.started && !match.finished && match.port && !match.session && !match.joining &&
         !match.download && !match.job && !match.keyframe_wanted && match.waiting.empty() &&
         match.plugging.empty() && !match.port->CatchingUp();
}

bool Stopping(Core::System& system)
{
  return Core::GetState(system) == Core::State::Stopping ||
         system.GetCPU().GetState() != CPU::State::Running;
}

constexpr std::chrono::microseconds HITCH_TIME{33'334};
constexpr auto PEER_SILENCE_LIMIT = Orca::Net::PEER_SILENCE_LIMIT;
constexpr char PEER_SILENT_SENTENCE[] = "Opponent's game stopped responding";
std::string SilentSentence(const std::vector<std::string>& names)
{
  std::vector<std::string> known;
  for (const std::string& name : names)
  {
    if (!name.empty() && name != "your friend")
      known.push_back(name);
  }
  if (known.empty())
    return PEER_SILENT_SENTENCE;
  std::string who = known[0];
  for (std::size_t i = 1; i < known.size(); ++i)
    who += (i + 1 == known.size() ? " and " : ", ") + known[i];
  return fmt::format("{}'s {} stopped responding", who, known.size() == 1 ? "game" : "games");
}
constexpr std::chrono::seconds LEAVE_SILENCE_LIMIT{3};
constexpr int IDLE_GRACE_FRAMES = 12;
constexpr int MAX_ROLLBACK = 10;
constexpr int DEFAULT_ROLLBACK_FRAMES = 7;

int s_rollback_frames = [] {
  if (const char* env = std::getenv("ORCA_ROLLBACK_FRAMES"); env && *env)
  {
    const int frames = std::atoi(env);
    if (frames >= 1)
      return std::min(frames, MAX_ROLLBACK);
  }
  return DEFAULT_ROLLBACK_FRAMES;
}();
bool s_rollback_chosen = [] {
  const char* env = std::getenv("ORCA_ROLLBACK_CHOSEN");
  return env && std::string_view(env) == "1";
}();
constexpr int FIRST_KEYFRAME_FRAME = 300;
int FirstKeyframeFrame()
{
  return Orca::Mod::ActiveMod() ? static_cast<int>(Orca::Mod::FirstKeyframeFrame()) :
                                  FIRST_KEYFRAME_FRAME;
}
constexpr int CATCH_UP_BEHIND = 12;
constexpr std::chrono::seconds JOIN_LIMIT{90};
constexpr auto ROOM_HOLD = Orca::Net::ROOM_HOLD;
constexpr std::chrono::seconds VERDICT_WAIT{30};
constexpr std::chrono::seconds RANKED_STALL_LIMIT{15};
constexpr std::chrono::milliseconds SET_OVER_HOLD{1500};

constexpr int DEFAULT_DELAY = 3;
constexpr std::size_t AUTO_DELAY_SAMPLES = 8;
constexpr std::size_t AUTO_DELAY_KEEP = 32;
constexpr int AUTO_DELAY_REDUCTION = 3;
constexpr int AUTO_WINDOW_RTT_FACTOR = 3;
constexpr int AUTO_DELAY_MIN_FRAMES = 1;
constexpr int AUTO_DELAY_START_FRAMES = 2;
constexpr int AUTO_DELAY_LOW_PING_MS = 100;
constexpr int AUTO_DELAY_ABOVE_LOW_PING_FRAMES = 2;
constexpr double AUTO_FRAME_MS = 1000.0 * 1001.0 / 60000.0;
constexpr double AUTO_ROUND_TRIP_FRAME_MS = 2 * AUTO_FRAME_MS;
constexpr int AUTO_PROFILE_MAX_FRAMES = 9;
constexpr int AUTO_PROFILE_EXTRA_FRAMES = 1;
constexpr int AUTO_DELAY_SHARE_WAIT_FRAMES = 600;

bool s_auto_delay = [] {
  const char* env = std::getenv("ORCA_INPUT_DELAY");
  return env && std::string_view(env) == "auto";
}();
int s_auto_floor = [] {
  const char* env = std::getenv("ORCA_AUTO_DELAY_MIN");
  return env && *env ?
             std::clamp(std::atoi(env), AUTO_DELAY_MIN_FRAMES, Orca::Net::Config{}.max_delay) :
             AUTO_DELAY_MIN_FRAMES;
}();
int s_auto_reduction = [] {
  const char* env = std::getenv("ORCA_AUTO_DELAY_REDUCTION");
  const int value = env && *env ? std::atoi(env) : AUTO_DELAY_REDUCTION;
  return value >= 2 && value <= 4 ? value : AUTO_DELAY_REDUCTION;
}();
// The misprediction test's switches (Orca::Net::TestHooks; PORT_GUIDE roadmap step 2), set once
// from the environment. Both copies of a test get the same values; the seat masks say which copy
// each applies to.
//   ORCA_TEST_NO_PREDICTION=<seat mask>          that copy never guesses, so never rolls back
//   ORCA_TEST_MISPREDICT=<frames>[,<seat mask>]  that copy guesses from an input this much older
const Orca::Net::TestHooks s_test_hooks = [] {
  Orca::Net::TestHooks hooks;
  if (const char* env = std::getenv("ORCA_TEST_NO_PREDICTION"); env && *env)
    hooks.no_prediction_seats = static_cast<unsigned>(std::strtoul(env, nullptr, 0)) & 0xFu;
  if (const char* env = std::getenv("ORCA_TEST_MISPREDICT"); env && *env)
  {
    char* end = nullptr;
    hooks.mispredict_frames = std::clamp(static_cast<int>(std::strtol(env, &end, 10)), 0, 60);
    hooks.mispredict_seats =
        end && *end == ',' ? static_cast<unsigned>(std::strtoul(end + 1, nullptr, 0)) & 0xFu : 0xFu;
    if (hooks.mispredict_frames == 0)
      hooks.mispredict_seats = 0;
  }
  Orca::Net::SetTestHooks(hooks);
  return hooks;
}();
bool TestHooksOn()
{
  return s_test_hooks.no_prediction_seats != 0 || s_test_hooks.mispredict_frames > 0;
}

std::vector<int> s_auto_round_trips;
bool s_auto_decided = false;
std::optional<int> s_auto_own_ping;
int s_auto_own_frame = 0;
bool s_auto_shared = false;
int s_auto_ping = 0;
int s_auto_frames = 0;
std::optional<int> s_auto_window;
std::optional<int> s_start_ping_ms;
const bool s_lobby_ping_expected = [] {
  const char* env = std::getenv("ORCA_SUBSPACE_COMMANDS");
  return env && std::string_view(env) == "1";
}();

int DelayForPing(int ping);

void PollStartPing()
{
  if (const std::optional<int> start = Orca::Online::TakeStartPing())
    s_start_ping_ms = *start + 4 * Orca::TestNetDelayMs().value_or(0);
}

std::optional<int> ChosenDelay()
{
  if (const std::optional<int> chosen = Orca::Online::ChosenDelay())
    return chosen;
  PollStartPing();
  if (s_auto_delay && !SubspaceDelay() && s_start_ping_ms)
    return DelayForPing(*s_start_ping_ms);
  if (s_auto_delay)
    return std::max(AUTO_DELAY_START_FRAMES, s_auto_floor);
  if (const char* env = std::getenv("ORCA_INPUT_DELAY"); env && *env)
  {
    const int frames = std::atoi(env);
    if (frames >= 1)
      return std::min(frames, Orca::Net::Config{}.max_delay);
  }
  return DEFAULT_DELAY;
}

constexpr int DELAY_SWITCH_LEAD = 90;
struct PendingDelay
{
  int frames = 0;
  int at = 0;
  bool automatic = false;
  std::string raised_because;
};
std::optional<PendingDelay> s_pending_delay;
constexpr int STALL_SOURCE_MIN_SPARED = 3;
bool s_stall_seen_fight = false;
bool s_stall_checked = false;
constexpr int SLOWER_MARGIN_MS = 20;
constexpr int SLOWER_FRAMES = 600;
std::vector<int> s_auto_server_samples;
std::optional<int> s_server_baseline;
std::optional<int> s_slower_since;
int s_slower_target = 0;
int s_slower_told = 0;
std::optional<int> s_auto_target;

int AutoNormalFrames(double game_round_trip_ms)
{
  if (game_round_trip_ms < 90)
    return 1;
  if (game_round_trip_ms < 140)
    return 2;
  return game_round_trip_ms < 190 ? 3 : 4;
}

int AutoFramesForDepth(double game_round_trip_ms, double depth)
{
  const double frames = std::ceil(game_round_trip_ms / AUTO_ROUND_TRIP_FRAME_MS - 0.5 - depth);
  return std::clamp(static_cast<int>(frames), 1, AUTO_PROFILE_MAX_FRAMES);
}

int AutoProfileFrames(int reduction, int ping)
{
  const double game_round_trip_ms = ping + AUTO_FRAME_MS;
  const int aggressive = AutoFramesForDepth(game_round_trip_ms, 3);
  const int normal = std::max(AutoNormalFrames(game_round_trip_ms), aggressive);
  int frames = normal;
  if (reduction >= 4)
  {
    frames = std::min(aggressive, normal);
  }
  else if (reduction <= 2)
  {
    frames = std::clamp(std::min(normal + 1, AutoFramesForDepth(game_round_trip_ms, 0)), normal,
                        AUTO_PROFILE_MAX_FRAMES);
  }
  return frames + AUTO_PROFILE_EXTRA_FRAMES;
}

int DelayForPing(int ping)
{
  int frames = 0;
  if (SubspaceDelay())
  {
    const int network_frames = (ping * 3 + 50) / 100;
    const int ping_floor =
        ping > AUTO_DELAY_LOW_PING_MS ? AUTO_DELAY_ABOVE_LOW_PING_FRAMES : AUTO_DELAY_MIN_FRAMES;
    frames = std::max(network_frames - s_auto_reduction, ping_floor);
  }
  else
  {
    frames = AutoProfileFrames(s_auto_reduction, ping);
  }
  return std::max(std::clamp(frames, 1, Orca::Net::Config{}.max_delay), s_auto_floor);
}

void DecideAutoDelay(int ping, bool shared, const char* source = nullptr)
{
  const int frames = DelayForPing(ping);
  s_auto_decided = true;
  s_auto_shared = shared;
  s_auto_ping = ping;
  s_auto_frames = frames;
  s_auto_window = s_rollback_frames;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Subspace: automatic input delay {} (player ping {} ms, {}, room minimum {}, "
                 "reduction {})",
                 frames, ping,
                 source ? source : shared ? "agreed with the other players" : "this side's only",
                 s_auto_floor, s_auto_reduction);
  if (Orca::Online::ChosenDelay() == frames && !s_pending_delay)
  {
    // The player's own number was the same: only whose it is changes.
    if (!Orca::Online::ChosenDelayIsAutomatic())
    {
      Orca::Online::SetChosenDelay(frames, true);
      NOTICE_LOG_FMT(ROLLBACK, "Subspace: input delay stays {}, now the automatic one", frames);
    }
    return;
  }
  s_auto_target = frames;
}

int SharedPlayerPing(const Match& match, int own_ping, bool* all_heard)
{
  *all_heard = true;
  int shared = own_ping;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS && seat < 4; ++seat)
  {
    const int lead = match.session->LeadOf(seat);
    if (IsLocal(match, seat) || lead < 0 || lead >= Orca::Net::MAX_SEATS ||
        !match.session->Plugged(lead, match.running))
      continue;
    if (const std::optional<int> theirs = match.session->PeerPlayerPing(seat))
      shared = std::max(shared, *theirs);
    else
      *all_heard = false;
  }
  return shared;
}

void TakeAutoDelay(Match& match, std::optional<int> server_ping_ms,
                   std::optional<int> player_ping_ms)
{
  if (const std::optional<Orca::Online::AutoDelayRequest> floor =
          Orca::Online::TakeAutoDelayRequest())
  {
    s_auto_delay = true;
    s_auto_floor = std::max(floor->floor, AUTO_DELAY_MIN_FRAMES);
    s_auto_reduction = floor->reduction;
    if (s_auto_decided)
      DecideAutoDelay(s_auto_ping, s_auto_shared);
  }
  PollStartPing();
  if (!s_auto_delay || s_auto_decided)
    return;
  if (!SubspaceDelay())
  {
    const bool fight = Rollback::BoundaryInFight();
    if (s_start_ping_ms)
    {
      DecideAutoDelay(*s_start_ping_ms, true, "measured before the match");
      return;
    }
    if (!s_auto_own_ping)
    {
      if (!player_ping_ms || *player_ping_ms <= 0)
      {
        if (!fight)
          return;
        s_auto_decided = true;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Subspace: no ping measured before the game started; input delay stays at "
                       "{}",
                       match.session->GetStats().delay);
        return;
      }
      s_auto_own_ping = *player_ping_ms;
      s_auto_own_frame = match.running;
      match.session->SetPlayerPing(*s_auto_own_ping);
    }
    if (s_lobby_ping_expected && !fight &&
        match.running - s_auto_own_frame < AUTO_DELAY_SHARE_WAIT_FRAMES)
    {
      return;
    }
    const int host = HostSeat(match);
    if (host < 0 || IsLocal(match, host))
    {
      DecideAutoDelay(*s_auto_own_ping, true, "measured by this side as host");
      return;
    }
    if (const std::optional<int> hosts = match.session->PeerPlayerPing(host))
    {
      DecideAutoDelay(*hosts, true, "the host's");
      return;
    }
    if (fight || match.running - s_auto_own_frame >= AUTO_DELAY_SHARE_WAIT_FRAMES)
      DecideAutoDelay(*s_auto_own_ping, false, "this side's only, the host's never arrived");
    return;
  }
  if (!s_auto_own_ping)
  {
    if (player_ping_ms && *player_ping_ms > 0 && server_ping_ms)
    {
      s_auto_round_trips.push_back(*player_ping_ms);
      s_auto_server_samples.push_back(*server_ping_ms);
      if (s_auto_round_trips.size() > AUTO_DELAY_KEEP)
      {
        s_auto_round_trips.erase(s_auto_round_trips.begin());
        s_auto_server_samples.erase(s_auto_server_samples.begin());
      }
    }
    if (s_auto_round_trips.size() < AUTO_DELAY_SAMPLES)
      return;
    std::vector<int> sorted = s_auto_round_trips;
    std::sort(sorted.begin(), sorted.end());
    s_auto_own_ping = sorted[sorted.size() / 2];
    std::vector<int> server_sorted = s_auto_server_samples;
    std::sort(server_sorted.begin(), server_sorted.end());
    s_server_baseline = server_sorted[server_sorted.size() / 2];
    s_auto_own_frame = match.running;
    match.session->SetPlayerPing(s_auto_own_ping);
  }
  bool all_heard = false;
  const int shared = SharedPlayerPing(match, *s_auto_own_ping, &all_heard);
  if (all_heard || match.running - s_auto_own_frame >= AUTO_DELAY_SHARE_WAIT_FRAMES)
    DecideAutoDelay(shared, all_heard);
}

bool ChosenDelayIsAutomatic()
{
  if (Orca::Online::ChosenDelay())
    return Orca::Online::ChosenDelayIsAutomatic();
  return s_auto_delay;
}

void WatchForSlowerConnection(const Match& match, std::optional<int> server_ping_ms,
                              std::optional<int> player_ping_ms)
{
  if (!SubspaceDelay() || !s_auto_decided || !s_server_baseline || !server_ping_ms ||
      !player_ping_ms || match.session->Resimulating())
    return;
  const int current = match.session->GetStats().delay;
  const int target = DelayForPing(*player_ping_ms);
  if (*server_ping_ms < *s_server_baseline + SLOWER_MARGIN_MS || target <= current)
  {
    s_slower_since.reset();
    return;
  }
  if (!s_slower_since)
  {
    s_slower_since = match.running;
    s_slower_target = target;
    return;
  }
  s_slower_target = std::min(s_slower_target, target);
  if (match.running - *s_slower_since < SLOWER_FRAMES)
    return;
  s_slower_since.reset();
  if (s_slower_target <= current)
    return;
  s_server_baseline = *server_ping_ms;

  const int next = match.running + 1;
  const bool automatic = s_auto_delay && ChosenDelayIsAutomatic();
  if (Orca::Online::StallRaise() && automatic)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Subspace: automatic input delay {} -> {}: this side's connection got slower "
                   "for 10 seconds (server ping {} ms, player ping {} ms)",
                   current, s_slower_target, *server_ping_ms, *player_ping_ms);
    s_auto_frames = s_slower_target;
    s_auto_ping = *player_ping_ms;
    s_pending_delay = PendingDelay{s_slower_target,
                                   match.joining ? next : next + DELAY_SWITCH_LEAD, true,
                                   "your connection got slower"};
    return;
  }
  if (s_slower_target <= s_slower_told)
    return;
  s_slower_told = s_slower_target;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Subspace: this side's connection got slower for 10 seconds (server ping {} ms, "
                 "player ping {} ms), buffer {} would suit it; player told",
                 *server_ping_ms, *player_ping_ms, s_slower_target);
  Core::DisplayMessage(
      fmt::format("Your connection has been slower for 10 seconds ({} ms ping). A buffer of {} "
                  "would suit it: you can raise your buffer in Overrides.",
                  *player_ping_ms, s_slower_target),
      10000);
}

void CheckStallSource(const Match& match)
{
  if (!SubspaceDelay() || s_stall_checked || match.session->Resimulating())
    return;
  if (Rollback::BoundaryInFight())
  {
    s_stall_seen_fight = true;
    return;
  }
  if (!s_stall_seen_fight)
    return;
  s_stall_checked = true;

  const int me = match.session->LocalSeat();
  int caused = 0;
  int spared = 0;
  int theirs = 0;
  int worst_seat = -1;
  int remote_players = 0;
  bool exact = true;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS && seat < 4; ++seat)
  {
    const int lead = match.session->LeadOf(seat);
    if (IsLocal(match, seat) || lead < 0 || lead >= Orca::Net::MAX_SEATS || lead != seat ||
        !match.session->Plugged(lead, match.running))
      continue;
    ++remote_players;
    int seat_caused = 0;
    int seat_spared = 0;
    if (const std::optional<int> by_me = match.session->PeerStallsCausedBy(seat, me))
    {
      seat_caused = *by_me;
      seat_spared = match.session->PeerStallsSparedFor(seat, me).value_or(0);
    }
    else
    {
      seat_caused = match.session->PeerCountedStalls(seat);
      seat_spared = match.session->PeerStallsSparedByOneFrame(seat);
      exact = false;
    }
    const int seat_theirs = match.session->StallsCausedBy(seat);
    if (seat_spared >= STALL_SOURCE_MIN_SPARED && seat_caused > seat_theirs &&
        seat_spared > spared)
    {
      caused = seat_caused;
      spared = seat_spared;
      theirs = seat_theirs;
      worst_seat = seat;
    }
  }
  if (worst_seat < 0)
    return;

  const int port = Orca::Online::SeatPort(worst_seat);
  const std::string who = remote_players <= 1 || port < 0 ?
                              std::string("the other player") :
                              fmt::format("P{}", port + 1);
  const Orca::Net::Stats stats = match.session->GetStats();
  const int next = match.running + 1;
  const bool automatic = s_auto_delay && s_auto_decided && ChosenDelayIsAutomatic();
  const int raised = std::min(stats.delay + 1, Orca::Net::Config{}.max_delay);
  if (Orca::Online::StallRaise() && automatic && raised > stats.delay)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Subspace: automatic input delay {} -> {}: this side's inputs caused {} stalls "
                   "for seat {} in the first game ({} the other way{}), {} would have been spared "
                   "by one more frame",
                   stats.delay, raised, caused, worst_seat, theirs,
                   exact ? "" : ", their version reports totals only", spared);
    s_auto_frames = raised;
    s_pending_delay = PendingDelay{raised, match.joining ? next : next + DELAY_SWITCH_LEAD, true,
                                   fmt::format("your connection made {}'s game pause", who)};
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Subspace: this side's inputs caused {} stalls for seat {} in the first game ({} "
                 "the other way{}), {} would have been spared by one more frame of buffer; player "
                 "told",
                 caused, worst_seat, theirs, exact ? "" : ", their version reports totals only",
                 spared);
  Core::DisplayMessage(
      fmt::format("Your connection made {}'s game pause {} times. One more buffer frame would "
                  "have prevented {} of them: you can raise your buffer in Overrides.",
                  who, caused, spared),
      10000);
}

int WindowFor(bool doubles)
{
  return SubspaceDelay() && doubles && !s_rollback_chosen ? MAX_ROLLBACK : s_rollback_frames;
}

void TakeLobbyRollback(const Match& match)
{
  if (const std::optional<int> frames = Orca::Online::TakeRollbackRequest())
  {
    s_rollback_frames = std::clamp(*frames, 1, MAX_ROLLBACK);
    s_rollback_chosen = Orca::Online::RollbackRequestChosen();
    if (match.session)
      match.session->SetPredictionWindow(WindowFor(match.doubles));
    NOTICE_LOG_FMT(ROLLBACK, "Online match: rollback frames {}", s_rollback_frames);
    if (s_auto_delay && s_auto_decided)
      s_auto_window = s_rollback_frames;
  }
  if (!s_auto_window || !match.session)
    return;
  int window = std::max(*s_auto_window, WindowFor(match.doubles));
  s_auto_window.reset();
  if (!s_auto_delay)
    return;
  while (window < MAX_ROLLBACK &&
         s_auto_ping * AUTO_WINDOW_RTT_FACTOR > (s_auto_frames + window) * 100)
  {
    ++window;
  }
  match.session->SetPredictionWindow(window);
  if (window == s_rollback_frames)
    return;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Online match: rollback frames {} for {} ms ping at buffer {} (room setting {})",
                 window, s_auto_ping, s_auto_frames, s_rollback_frames);
}

constexpr u64 SLOW_PC_MIN_FRAMES = 100;
constexpr u64 SLOW_PC_PERCENT = 25;
bool s_early_fight_seen = false;
bool s_early_logged = false;

void LogPcSpeed(const char* when)
{
  u64 frames = 0;
  u64 over_budget = 0;
  Rollback::SlowFrameShare(&frames, &over_budget);
  if (frames < SLOW_PC_MIN_FRAMES)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Subspace: PC speed {}: only {} fight frames with a 1- or 2-frame rollback, "
                   "too few to judge",
                   when, frames);
    return;
  }
  const bool slow = over_budget * 100 > frames * SLOW_PC_PERCENT;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Subspace: PC speed {}: {} of {} fight frames with a 1- or 2-frame rollback "
                 "took over 16.7 ms ({:.1f}%), this PC {} (over {}% counts as slow)",
                 when, over_budget, frames, over_budget * 100.0 / frames,
                 slow ? "counts as slow" : "keeps up", SLOW_PC_PERCENT);
}

std::optional<bool> ForcedEarlyRead()
{
  if (Orca::UX::TestSwitchesBlocked())
    return std::nullopt;
  const char* env = std::getenv("ORCA_TEST_EARLY_READ");
  if (!env || (*env != '0' && *env != '1'))
    return std::nullopt;
  return *env == '1';
}

void UpdateEarlyRead(Match& match)
{
  const std::optional<bool> forced = ForcedEarlyRead();
  const bool early = forced.value_or(true);
  match.session->SetEarlyRead(early);
  if (!s_early_logged)
  {
    s_early_logged = true;
    NOTICE_LOG_FMT(ROLLBACK, "Subspace: this game reads the controller {} ({})",
                   early ? "early" : "at the frame boundary",
                   forced ? "forced by ORCA_TEST_EARLY_READ" : "the default");
  }
  const bool fight = Rollback::BoundaryInFight();
  if (fight == s_early_fight_seen)
    return;
  s_early_fight_seen = fight;
  if (fight)
    LogPcSpeed("in the games so far");
}

void ResetAutoDelay()
{
  LogPcSpeed("at the end of the session");
  // Safety net: any match totals no other ending wrote.
  Rollback::Diag::CostReport("end of the session");
  s_early_fight_seen = false;
  s_early_logged = false;
  s_start_ping_ms.reset();
  s_auto_round_trips.clear();
  s_auto_decided = false;
  s_auto_own_ping.reset();
  s_stall_seen_fight = false;
  s_stall_checked = false;
  s_auto_server_samples.clear();
  s_server_baseline.reset();
  s_slower_since.reset();
  s_slower_target = 0;
  s_slower_told = 0;
  s_auto_own_frame = 0;
  s_auto_shared = false;
  s_auto_ping = 0;
  s_auto_frames = 0;
  s_auto_window.reset();
  s_auto_target.reset();
  if (s_pending_delay && s_pending_delay->automatic)
    s_pending_delay.reset();
  if (Orca::Online::ChosenDelayIsAutomatic())
    Orca::Online::SetChosenDelay(std::nullopt);
}

void TakeLobbyDelay(const Match& match)
{
  const int next = match.running + 1;
  if (const std::optional<Orca::Online::DelayRequest> request = Orca::Online::TakeDelayRequest())
  {
    s_auto_delay = false;
    s_auto_target.reset();
    PendingDelay pending{request->frames, request->at};
    if (request->at < 0 && !match.joining)
    {
      pending.at = next + DELAY_SWITCH_LEAD;
      std::fputs(fmt::format("orca delay {} {}\n", pending.frames, pending.at).c_str(), stdout);
      std::fflush(stdout);
    }
    else if (request->at < 0)
    {
      pending.at = next;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Subspace: input delay {} from frame {} (next frame {})",
                   pending.frames, pending.at, next);
    s_pending_delay = pending;
  }
  if (s_auto_target && s_auto_delay)
  {
    const bool now = match.joining || (!SubspaceDelay() && Rollback::BoundaryInFight());
    s_pending_delay = PendingDelay{*s_auto_target, now ? next : next + DELAY_SWITCH_LEAD, true};
    s_auto_target.reset();
  }
  if (s_pending_delay && next >= s_pending_delay->at)
  {
    if (next > s_pending_delay->at)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Subspace: input delay {} heard {} frames after frame {}",
                   s_pending_delay->frames, next - s_pending_delay->at, s_pending_delay->at);
    }
    Orca::Online::SetChosenDelay(s_pending_delay->frames, s_pending_delay->automatic);
    if (!s_pending_delay->raised_because.empty())
    {
      Core::DisplayMessage(fmt::format("Buffer raised to {}: {}", s_pending_delay->frames,
                                       s_pending_delay->raised_because),
                           6000);
    }
    else
    {
      Core::DisplayMessage(s_pending_delay->automatic ?
                               fmt::format("Buffer calculated to {}", s_pending_delay->frames) :
                               fmt::format("Buffer changed to {}", s_pending_delay->frames),
                           4000);
    }
    s_pending_delay.reset();
  }
}

void TakeLobbyVolume(Core::System& system)
{
  if (const std::optional<int> volume = Orca::Online::TakeVolumeRequest())
  {
    Config::SetCurrent(Config::MAIN_AUDIO_MUTED, false);
    Config::SetCurrent(Config::MAIN_AUDIO_VOLUME, *volume);
    AudioCommon::UpdateSoundStream(system);
  }
}

bool FightHoldOn()
{
  static const bool off = Orca::GetEnv("ORCA_TEST_FIGHT_HOLD") == "off";
  return !(off && Orca::UX::TestKnobsAllowed());
}
bool JoinFastOfferOn()
{
  static const bool off = Orca::GetEnv("ORCA_TEST_JOIN_FAST_OFFER") == "off";
  return !(off && Orca::UX::TestKnobsAllowed());
}
bool FreshStartsOn()
{
  static const bool off = Orca::GetEnv("ORCA_TEST_FRESH") == "off";
  return !(off && Orca::UX::TestKnobsAllowed());
}
int FreshFriendsAfter()
{
  static const int after = [] {
    const std::string value = Orca::GetEnv("ORCA_TEST_FRESH_AFTER");
    return value.empty() ? -1 : std::max(0, std::atoi(value.c_str()));
  }();
  return after >= 0 && Orca::UX::TestKnobsAllowed() ? after : -1;
}
int FastUntil()
{
  static const int until = std::atoi(Orca::GetEnv("ORCA_TEST_FAST_UNTIL").c_str());
  return until > 0 && Orca::UX::TestKnobsAllowed() ? until : 0;
}

u32 NewHistorySeed()
{
  if (Orca::UX::TestKnobsAllowed())
  {
    static const std::string fixed = Orca::GetEnv("ORCA_TEST_RNG_SEED");
    if (!fixed.empty())
      return static_cast<u32>(std::strtoul(fixed.c_str(), nullptr, 0));
  }
  if (!Orca::Online::Enabled())
    return 0;
  std::random_device device;
  u32 seed = 0;
  while (seed == 0)
    seed = static_cast<u32>(device());
  return seed;
}

bool OriginReady(const Match& match)
{
  return match.origin_frame >= 0;
}

bool CanonicalBoot(const Match& match)
{
  return !OriginReady(match) && !match.origin_failed;
}

bool InTail(const Match& match)
{
  return match.fresh && match.fresh->phase == Match::Fresh::Phase::Tail;
}

bool Unseen(const Match& match)
{
  return match.fresh && match.fresh->unseen && !InTail(match) && match.port &&
         match.port->CatchingUp();
}

void ShowFresh(Match& match, const char* why)
{
  if (!match.fresh || !match.fresh->unseen)
    return;
  Match::Fresh& fresh = *match.fresh;
  fresh.unseen = false;
  if (!InTail(match) && match.port)
    match.port->SetCatchingUp(false);
  match.stats_frame = -1;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Drop-in: the fresh start shows again at frame {} after {} unseen "
                 "frames past its tail ({:.0f} ms){}{}",
                 match.running + 1, fresh.unseen_frames, MsSince(fresh.tail_end), why ? ": " : "",
                 why ? why : "");
}

std::optional<int> NewRoundTrip(u32* last_sequence)
{
  u32 sequence = 0;
  const int round_trip_ms = Orca::Online::RoundTripMs(&sequence);
  if (round_trip_ms < 0 || sequence == *last_sequence)
    return std::nullopt;
  *last_sequence = sequence;
  return round_trip_ms;
}

void SeedRoundTrips(Match& match)
{
  for (const int round_trip_ms : Orca::Online::RecentRoundTrips(&match.round_trip_sequence))
    match.session->OnRoundTrip(round_trip_ms);
}

void ShowJoinMessage(std::string message, u32 ms)
{
  if (std::ranges::all_of(message, Common::IsPrintableCharacter))
    OSD::AddTypedMessage(OSD::MessageType::OrcaJoin, std::move(message), ms);
}

void StopEmulation(Core::System& system, const std::string& message)
{
  Core::DisplayMessage(message, 10000);
  if (!Stopping(system))
    Core::QueueHostJob([](Core::System& host_system) { Core::Stop(host_system); });
}

IOS::HLE::FS::HostFileSystem* HostNand(Core::System& system)
{
  IOS::HLE::EmulationKernel* ios = system.GetIOS();
  return ios ? static_cast<IOS::HLE::FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
}

Orca::Net::Config SessionConfig()
{
  Orca::Net::Config config;
  config.seats = Orca::Net::MAX_SEATS;
  config.per_peer_inputs = Orca::Online::RoomDoubles();
  config.max_rollback = MAX_ROLLBACK;
  config.prediction_window = WindowFor(config.per_peer_inputs);
  config.snapshot_every = Orca::TestSnapshotEvery();
  config.fixed_delay = ChosenDelay();
  config.smooth_time_sync = true;
  // Where the local controller is read. With the screen-refresh boundary: early, a fixed time
  // into the frame. With the old hook boundary: late, at the screen refresh. Gameplay-only
  // rollback's loop-top boundary fell to "late" because it turns the screen-refresh boundary
  // off, and its pads then came unevenly (runs 135535/140902, same matches: 0.1-1.3% of pads
  // under half a frame after the last with the mode off, 7.7-10% with it on; a frame that
  // re-runs frames first reads late, the next on time). It reads early now.
  // ORCA_LATE_INPUT=0: never late. ORCA_LATE_INPUT=1: late in gameplay-only rollback too (the
  // behaviour before this change), for comparing.
  static const std::string late_env = Orca::GetEnv("ORCA_LATE_INPUT");
  const bool late_off = late_env == "0";
  const bool gameplay = Rollback::GameplayLoopTop();
  config.late_local_sample =
      !late_off && !Rollback::ViBoundaryActive() && (!gameplay || late_env == "1");
  static bool s_said = false;
  if (!std::exchange(s_said, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Subspace: local controller read: {} (screen-refresh boundary {}, gameplay-only "
                   "loop top {}, ORCA_LATE_INPUT '{}')",
                   config.late_local_sample ? "late, at the screen refresh" :
                                              "early, a fixed time into the frame",
                   Rollback::ViBoundaryActive() ? "on" : "off", gameplay ? "on" : "off", late_env);
  }
  return config;
}

void StartKeyframe(Core::System& system, Match& match, int frame,
                    std::optional<u64> final_hash = std::nullopt)
{
  for (auto& [seat, arrival] : match.waiting)
    arrival.next_keyframe_notice = 0;
  const auto capture_start = Clock::now();
  auto job = std::make_unique<KeyframeJob>();
  job->frame = frame;
  const Orca::Net::ReplayFrame* boundary = match.replay.At(frame);
  if (!boundary || static_cast<size_t>(frame) > Orca::Net::MAX_REPLAY_FRAMES)
  {
    const bool past_the_hour = static_cast<size_t>(frame) > Orca::Net::MAX_REPLAY_FRAMES;
    job->error = "restart the game to accept more players";
    job->refusal = past_the_hour ? "hour_limit" : "replay_limit";
    job->done = true;
    match.job = std::move(job);
    return;
  }
  Orca::Net::ReplayArchive replay = match.replay;
  replay.boundary = *boundary;
  replay.frames.resize(static_cast<size_t>(frame - replay.first_frame));
  auto& memory = system.GetMemory();
  replay.target_hash = final_hash ? *final_hash :
      RamChecksum({memory.GetRAM(), memory.GetRamSize()},
                  {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0});
  job->capture_ms = MsSince(capture_start);
  KeyframeJob* const raw = job.get();
  Orca::Net::KeyframeStore* const store = match.store.get();
  raw->thread = std::thread([raw, store, captured_replay = std::move(replay)] {
    try
    {
      const auto pack_start = Clock::now();
      std::vector<u8> blob = Orca::Net::PackKeyframe(raw->frame, captured_replay);
      raw->raw_size = captured_replay.frames.size() * sizeof(Orca::Net::ReplayFrame);
      if (blob.empty())
      {
        raw->error = "the game's replay is too large; start a new game to accept more players";
        raw->refusal = "replay_limit";
      }
      if (raw->error.empty() && !Orca::Net::EncryptKeyframe(raw->frame, &blob, &raw->info.key))
        raw->error = "encryption failed";
      raw->pack_ms = MsSince(pack_start);
      if (raw->error.empty())
      {
        raw->info.frame = raw->frame;
        raw->info.size = blob.size();
        raw->info.hash = Orca::Net::KeyframeHash(blob);
        raw->info.id = fmt::format("replay-{}-{}", raw->frame, raw->info.hash.substr(0, 8));
        if (Orca::Net::InlineKeyframe(blob.size()))
        {
          raw->info.inline_blob = std::move(blob);
          raw->ok = true;
        }
        else
        {
          const auto put_start = Clock::now();
          raw->ok = store->Put(raw->info, blob, &raw->error);
          raw->put_ms = MsSince(put_start);
          if (!raw->ok)
            raw->refusal = Orca::Net::LastRefusal();
        }
      }
    }
    catch (const std::exception&)
    {
      raw->error = "couldn't prepare the game's replay";
    }
    raw->done = true;
  });
  match.job = std::move(job);
}

void EndFresh(Match& match, const char* why);
void SetRoomEndedJoinError(Match& match);

Pad FreshPad(Match& match, const Pad& local, int frame)
{
  if (!match.fresh)
    return local;
  Match::Fresh& fresh = *match.fresh;
  using Phase = Match::Fresh::Phase;
  if (fresh.phase != Phase::Tail && fresh.queue &&
      (Orca::Online::RoomEnded() || Orca::Online::Code() != fresh.room))
  {
    EndFresh(match, "the room is gone");
    return local;
  }
  if (fresh.phase == Phase::Hold && Orca::UX::Game().Header().HeaderInPlace())
  {
    const Orca::UX::QueueApp::Identity pick = Orca::UX::QueueApp::OwnIdentity();
    if (Orca::Status::Cap("queue2") && pick.HasPick())
    {
      fresh.phase = Phase::Steer;
      Orca::UX::Game().Css()->ArmOwnPick(pick);
    }
    else
    {
      EndFresh(match, "the room's header is in");
      return local;
    }
  }
  if (fresh.phase == Phase::Steer)
  {
    if (!Orca::UX::Game().Css()->OwnPickArmed())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port 1's pick is back at frame {} ({:.0f} ms after the "
                               "fresh start)",
                     frame, MsSince(fresh.started));
      EndFresh(match, nullptr);
      return local;
    }
    const std::optional<GCPadStatus> steer = Orca::UX::Game().Css()->OwnPickPad();
    return steer ? Orca::Net::EncodePad(*steer) : Pad{};
  }
  return Pad{};
}

void StepTail(Match& match, int frame)
{
  if (!InTail(match))
    return;
  Match::Fresh& fresh = *match.fresh;
  fresh.css_streak = Orca::UX::Game().Read().LastSeen().css ? fresh.css_streak + 1 : 0;
  const int length = frame - match.origin_frame + 1;
  const int offer_from = !fresh.queue && JoinFastOfferOn() &&
                                 FirstKeyframeFrame() < match.origin_frame + FRESH_TAIL_LIMIT ?
                             FirstKeyframeFrame() : 0;
  if (!FreshTailSettled(fresh.kind, fresh.css_streak, length, frame, offer_from))
    return;
  if (fresh.kind == FreshKind::Menu && fresh.css_streak < FRESH_CSS_SETTLE)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the fresh start's tail found no character select in {} "
                           "frames; it ends at frame {}",
                 FRESH_TAIL_LIMIT, frame);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the fresh start's tail ran frames {}-{} in {:.0f} ms",
                 match.origin_frame, frame, MsSince(fresh.started));
  Orca::Events::NoteResync();
  match.stats_frame = -1;
  if (fresh.queue && fresh.kind == FreshKind::Menu)
  {
    fresh.phase = Match::Fresh::Phase::Hold;
    fresh.unseen = FreshUnseen(true, 0);
    fresh.unseen_frames = 0;
    fresh.tail_end = Clock::now();
    if (!fresh.unseen)
      match.port->SetCatchingUp(false);
  }
  else
  {
    match.port->SetCatchingUp(false);
    match.fresh.reset();
  }
}

void StepUnseen(Match& match)
{
  if (!match.fresh || !match.fresh->unseen || InTail(match))
    return;
  Match::Fresh& fresh = *match.fresh;
  ++fresh.unseen_frames;
  if (!FreshUnseen(fresh.queue, fresh.unseen_frames))
    ShowFresh(match, "its unseen frames ran out");
}

// Local menus (the section before Boundary).
bool LocalMenusOn();
void LmSoloPads(Match& match, int frame, Pads* pads);

// The game as the frame about to run begins (on a re-run: as loaded). Reads only.
std::pair<TakeOver::Scene, bool> TakeOverScene()
{
  auto& memory = Core::System::GetInstance().GetMemory();
  if (!memory.IsInitialized())
    return {TakeOver::Scene::Other, false};
  const std::string name = Region::ReadSceneState(memory).name;
  if (name == "scMelee")
    return {TakeOver::Scene::Fight, Region::ReadMatchEnd(memory).game_set};
  return {name == "scMemoryChange" ? TakeOver::Scene::Between :
          name == "scVsResult"     ? TakeOver::Scene::Results :
                                     TakeOver::Scene::Other,
          false};
}

std::string SeatPorts(u32 seats)
{
  std::string text;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (seats & (1u << seat))
      text += fmt::format("{}{}", text.empty() ? "" : ", ", Orca::Online::SeatPort(seat) + 1);
  }
  return text;
}

Pads TakeOverTrack::Serve(int frame, const Pads& raw)
{
  // Everything as before game set decided anything (the A/B switch).
  if (Orca::UX::EarlyResultsOff())
    return raw;
  // An earlier frame than the newest: it, and all after it, run again.
  states.erase(states.lower_bound(frame), states.end());
  if (states.empty())
    last_taken = -1;
  const TakeOver::State before = states.empty() ? TakeOver::State{} : states.rbegin()->second;
  const auto [scene, game_set] = TakeOverScene();
  const TakeOver::State state = TakeOver::Next(before, scene, game_set, raw);
  states[frame] = state;
  while (states.size() > KEPT)
    states.erase(states.begin());
  taken = TakeOver::Taken(state, raw);
  if (taken != 0)
    last_taken = std::max(last_taken, frame);
  if (state.phase == TakeOver::Phase::None)
    peer_on_results = false;

  const bool results = state.phase == TakeOver::Phase::Results;
  const int source = taken == 0 ? -1 : TakeOver::Source(raw);
  if (const u32 ended = said_taken & ~taken; ended != 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Take-over: port {} no longer played on from frame {}: {}",
                   SeatPorts(ended), frame,
                   (TakeOver::Plugged(raw) & ended) == ended ? "its player is back" :
                   TakeOver::Plugged(raw) == 0               ? "no player is left here" :
                   state.phase == TakeOver::Phase::None ? "the results screen or the fight was left" :
                                                          "a re-run frame has it otherwise");
  }
  if (const u32 begun = taken & ~said_taken; begun != 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Take-over: port {} played on from frame {}: its player left after game set; {}",
                   SeatPorts(begun), frame,
                   results ? "on the results screen" :
                   state.phase == TakeOver::Phase::SuddenDeath ?
                             "at rest until the results screen (a sudden death is on)" :
                             "at rest until the results screen");
  }
  if (taken != 0 && results &&
      (!said_results || source != said_source || (taken & ~said_taken) != 0))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Take-over: port {} on the results screen from frame {}: A, Start and the main "
                   "stick copied from port {}, nothing else",
                   SeatPorts(taken), frame, Orca::Online::SeatPort(source) + 1);
  }
  said_taken = taken;
  said_source = source;
  said_results = taken != 0 && results;
  return TakeOver::Apply(state, raw);
}

// The game a new session gets (match.port must exist).
Orca::Net::Game& SessionGame(Match& match)
{
  if (!match.served || match.served->Port() != match.port.get())
    match.served = std::make_unique<ServedPort>(*match.port, match.take_over);
  return *match.served;
}

// A game decided at game set and still on its way to the results screen is followed past a
// NoteResync that leaves the frames running on (the session's end). Call it before the next frame.
void KeepDecided()
{
  if (Orca::UX::Tracker().DecidedGame())
    Orca::UX::Tracker().Adopt(Orca::Events::Resyncs());
}

// Local menus: a player who came back is in their own menus, not on this PC's results screen, where
// their port would wait for them for good. It stays played on until pads of that screen come in.
void LmTakeOver(Match& match, Pads* pads)
{
  auto& track = match.take_over;
  const int seat = match.lm.peer_seat;
  if (!LocalMenusOn() || seat < 0 || track.taken == 0 || (track.taken & (1u << seat)) == 0)
    return;
  if (!track.peer_on_results)
  {
    track.peer_on_results = std::ranges::any_of(
        match.lm.remote, [](const auto& remote) { return remote.scene == "scVsResult"; });
  }
  if (!track.peer_on_results)
    (*pads)[seat] = Orca::Net::UNPLUGGED_PAD;
}

void RunSolo(Match& match, const std::function<Pad(int)>& local_pad)
{
  const auto sample = [&](int seat) {
    auto& queue = match.queued_local[seat];
    if (queue.empty())
      return local_pad(seat);
    const Pad pad = queue.front();
    queue.pop_front();
    return pad;
  };
  Pad pad = sample(match.local_seat);
  const bool mask_start = match.doubles && !match.waiting.empty() &&
                          Orca::UX::Game().Read().OnTheMenus();
  if (mask_start)
    pad[0] &= static_cast<u8>(~(PAD_BUTTON_START >> 8));
  const int frame = match.running + 1;
  if (const int until = FastUntil();
      until > 0 && (!match.fast_spent && frame < until) != match.fast)
  {
    match.fast = !match.fast_spent && frame < until;
    Core::SetIsThrottlerTempDisabled(match.fast);
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: frames run {} from frame {} (ORCA_TEST_FAST_UNTIL)",
                   match.fast ? "unthrottled" : "at their own pace", frame);
  }
  Pads pads;
  if (CanonicalBoot(match))
  {
    pads = CanonicalBootPads();
  }
  else
  {
    pads.fill(Orca::Net::UNPLUGGED_PAD);
    pads[match.local_seat] = FreshPad(match, pad, frame);
    for (const int seat : match.co_seats)
    {
      Pad co_pad = sample(seat);
      if (mask_start)
        co_pad[0] &= static_cast<u8>(~(PAD_BUTTON_START >> 8));
      pads[seat] = match.fresh ? Pad{} : co_pad;
    }
    // Local menus: the other player's port from their pad stream, this player's pad sent on.
    if (LocalMenusOn())
      LmSoloPads(match, frame, &pads);
    if (!match.fresh)
    {
      LmTakeOver(match, &pads);
      // Into the log as served: whoever joins from it plays the same pads.
      pads = match.take_over.Serve(frame, pads);
    }
  }
  match.port->SetPads(frame, pads);
  match.log.push_back(pads);
  match.running = frame;
  StepUnseen(match);
  StepTail(match, frame);
  if (!match.keyframe && !match.job && match.log.size() > 4 * KEYFRAME_FRESH_FRAMES)
  {
    const int drop = static_cast<int>(match.log.size()) - KEYFRAME_FRESH_FRAMES;
    match.log.erase(match.log.begin(), match.log.begin() + drop);
    match.log_base += drop;
  }
}

void DropFriends(Match& match, const std::string& reason, bool announce = true)
{
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (IsLocal(match, seat) || match.session->LeadOf(seat) != seat ||
        match.session->Plan()[seat].live_from == Orca::Net::NEVER)
      continue;
    Orca::Online::DropPeer(seat, reason);
    match.session->DropSeat(seat);
  }
  match.seated.clear();
  match.plugging.clear();
  Orca::Online::SetOpponentPlugged(false);
  if (reason == "desync")
  {
    Orca::Online::ReportDesync();
    ReportDesync(Core::System::GetInstance(), "a friend's game desynced");
  }
  if (announce)
  {
    Orca::Status::State("friend-left " + reason);
    match.friend_left_told = true;
  }
}

void ConfirmResults(Match& match);
// Partial replays (2026-12-22; partial-replay-plan.txt, "CORRECTED PLAN"). A counted game that
// will not finish on this PC is cut here: the part every PC confirmed is written as a replay
// (ReplayCapture::WritePartial). Called by the abnormal ends only, before the session goes; a
// normal end (GoSolo for a finished local-menus fight, "no friends left", a queue move) never
// calls it. `sync`: write on this thread (the shutdown path).
void CutReplay(Match& match, const char* why, const char* caller, bool sync = false);
// The first frame not confirmed by every PC, read from the live session (match.session must
// exist): never past a frame a player of the open game was unplugged at.
int ReplayBound(const Match& match);
// This PC's own frame the open counted game began at (the frame its recording must have reached),
// -1 when it is not known as a frame; `open`: whether a counted game is open at all.
int OpenGameFrame(const Match& match, bool* open);
void LmEndFight(Match& match, const std::string& why, bool keep_result);

void GoSolo(Match& match, const char* why, const char* state = "playing")
{
  ConfirmResults(match);
  // Partial replays: the bound is kept on the recording take while the session still exists, so
  // a later cut with no session never counts the frames played alone from here on. Only the open
  // counted game's own take is stamped.
  {
    bool game_open = false;
    const int game_frame = OpenGameFrame(match, &game_open);
    Orca::UX::ReplayCapture::NoteSessionBound(ReplayBound(match), match.running, why, game_open,
                                              game_frame);
  }
  if (Orca::UX::Tracker().DecidedGame())
    Orca::UX::ReplayCapture::FlushDecided(ReplayBound(match), why, false);
  Orca::Events::NoteResync();
  KeepDecided();
  if (match.take_over.last_taken >= 0)
    match.joinable_from = match.running + 1;
  match.log = match.session->TakeLog(&match.log_base);
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    const auto pending = match.session->PendingLocal(seat);
    match.queued_local[seat].assign(pending.begin(), pending.end());
  }
  std::erase_if(match.co_seats, [&](int seat) { return !match.session->IsLocal(seat); });
  Orca::Net::Stats stats = match.session->GetStats();
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: back to solo play at frame {} ({}): {} rollbacks, {} checksums matched",
                 match.running + 1, why, stats.rollbacks, stats.checksums_matched);
  // The other player left: the match's cost report is written here (a report already written by
  // LogStats, e.g. "host left", leaves nothing to write).
  Rollback::Diag::CostReport(fmt::format("back to solo play ({})", why).c_str());
  match.session.reset();
  Orca::Online::SetSessionActive(false);
  match.plugging.clear();
  match.idle_frames = 0;
  match.port->SetCatchingUp(false);
  match.port->SetResimulating(false);
  if (state)
    Orca::Status::State(state);
}

bool Soft()
{
  return Orca::Status::Cap("join");
}

std::unique_ptr<Orca::Net::KeyframeStore> MakeStore()
{
  return Orca::Net::MakeKeyframeStore(
      [](bool fresh, std::string* ticket, std::string* store_url, std::string* error) {
        return Orca::Online::FreshTicket(fresh, ticket, store_url, error);
      });
}

void DeleteStored(Match& match, const Orca::Net::KeyframeInfo& info)
{
  if (info.shared && match.joining)
    return;
  if (match.store && info.inline_blob.empty())
    match.store->Delete(info.id);
}

void EndFresh(Match& match, const char* why)
{
  if (!match.fresh || InTail(match))
    return;
  if (why)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the fresh start hands port 1 back to the player at frame {} "
                             "({})",
                   match.running + 1, why);
  }
  ShowFresh(match, nullptr);
  if (match.fresh->phase == Match::Fresh::Phase::Steer)
    Orca::UX::Game().Css()->DisarmOwnPick();
  match.fresh.reset();
}

void ResetDropIn(Match& match)
{
  match.opponent_no_show = false;
  match.replaying.reset();
  match.before_join.reset();
  match.fresh_pending.reset();
  match.fresh_join_warned_at.reset();
  match.fresh_queue_armed = false;
  EndFresh(match, "the room is left");
  if (match.keyframe)
    DeleteStored(match, *match.keyframe);
  match.keyframe.reset();
  if (match.store)
    match.store->Cancel();
  match.waiting.clear();
  match.menu_waiting.clear();
  match.batch.Clear();
  match.doubles = false;
  match.doubles_seats.clear();
  for (const auto& shared : match.shared_keyframes)
    DeleteStored(match, shared);
  match.shared_keyframes.clear();
  match.seated.clear();
  match.plugging.clear();
  match.keyframe_wanted = false;
  match.header_waited = 0;
  std::thread([job = std::move(match.job), download = std::move(match.download),
               store = std::move(match.store)]() mutable {
    job.reset();
    download.reset();
    store.reset();
  }).detach();
  match.store = MakeStore();
}

Orca::Engine::Mode QueueMode(const std::string& queue)
{
  if (queue == "casual")
    return Orca::Engine::Mode::Casual;
  if (queue == "ranked")
    return Orca::Engine::Mode::Ranked;
  return Orca::Engine::Mode::None;
}

u8 RoomFlags()
{
  return Orca::Status::Cap("queue2") ? Orca::Engine::FLAG_QUEUE2 : u8{0};
}

bool TournamentRoom()
{
  return Orca::Online::TournamentBestOf() != 0 && !Orca::Online::RoomEnded() &&
         Orca::Online::Seat() >= 0 && Orca::Online::RoomQueue() == "private";
}

std::pair<Orca::Engine::Mode, u8> RoomRules(bool room_open)
{
  if (TournamentRoom())
  {
    const u8 best_of_5 =
        Orca::Online::TournamentBestOf() == 5 ? Orca::Engine::FLAG_BEST_OF_5 : u8{0};
    return {Orca::Engine::Mode::Ranked, static_cast<u8>(RoomFlags() | best_of_5)};
  }
  if (!room_open)
    return {Orca::Engine::Mode::None, RoomFlags()};
  return {QueueMode(Orca::Online::RoomQueue()), RoomFlags()};
}

std::pair<Orca::Engine::Mode, u8> WantedRulesMode(const Match& match)
{
  using Orca::Engine::Mode;
  namespace MB = Orca::Engine;
  // Local menus (stage 3d-3): every PC runs its own menus, so every seated player's game holds
  // the room's header, not only the host's (the joiner no longer gets it in the host's memory).
  // It is the same on every PC: the mode and flags are the room's, the coin and room number come
  // from the room's code.
  const bool local_menus = LocalMenusOn() && match.local_seat >= 0;
  if (match.joining && !local_menus)
    return {Mode::None, 0};
  const auto [mode, flags] = RoomRules(!Orca::Online::RoomEnded());
  if (mode != Mode::None &&
      (match.local_seat == 0 || local_menus ||
       ((match.linger_until || Orca::Online::SetOver()) && mode == Mode::Ranked)))
  {
    return {mode, flags};
  }
  if (mode == Mode::None && Orca::UX::QueueApp::Active() && Orca::Status::Cap("queue2") &&
      match.local_seat == 0 && !match.session && !match.linger_until)
  {
    return {Orca::UX::QueueApp::Ranked() ? Mode::Ranked : Mode::Casual,
            static_cast<u8>(MB::FLAG_SOLO | MB::FLAG_QUEUE2)};
  }
  return {Mode::None, 0};
}

void UpdateWanted(const Match& match)
{
  const auto [mode, flags] = WantedRulesMode(match);
  const bool room = mode != Orca::Engine::Mode::None &&
                    (flags & Orca::Engine::FLAG_SOLO) == 0;
  if (Orca::UX::Game().Header().SetWanted(mode, flags, room ? Orca::Online::Code() : std::string()))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Online rules: header {} flags {:#04x} wanted from frame {}",
                  static_cast<int>(mode), flags, match.running + 1);
  }
}

void DropStaleKeyframe(Match& match)
{
  if (!match.keyframe || match.session ||
      match.keyframe_generation == Orca::UX::Game().Header().WantedGeneration())
  {
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: keyframe of frame {} dropped: made for another header",
                 match.keyframe->frame);
  DeleteStored(match, *match.keyframe);
  match.keyframe.reset();
  if (!match.waiting.empty())
    match.keyframe_wanted = true;
}

bool SoloQuiet(const Match& match)
{
  return match.started && !match.finished && match.port && !match.session && !match.joining &&
         !match.download && !match.job && match.plugging.empty() &&
         (!match.port->CatchingUp() ||
          HeaderFreeWhileCatchingUp(Unseen(match), InTail(match), match.joining));
}

void FailHeaderWait(Match& match)
{
  NOTICE_LOG_FMT(ROLLBACK,
               "Online rules: room {}: this game's header isn't the room's after {} boundaries "
               "with the opponent waiting, frame {}: leaving (mismatch)",
               Orca::Online::Code(), HEADER_FAIL_BOUNDARIES, match.running + 1);
  Orca::Online::SetLeaveReason("mismatch");
  Orca::Status::Report("mismatch", "That match couldn't start");
  Leave(match);
}

void ForgetRoom(Match& match)
{
  match.reopen_join = false;
  match.room_lost = false;
  match.reopen_gave_up = false;
  match.unstable_reopening = false;
  match.unstable_hosted_since.reset();
  match.reopen_attempts = 0;
  match.network_failure_since.reset();
  match.reopen_backoff = {};
  match.home_code.clear();
  match.reopen_pending.reset();
  match.tell_no_room = false;
}

constexpr std::chrono::seconds REOPEN_DELAY{1};

void ReopenRoom(Match& match)
{
  ForgetRoom(match);
  Orca::Online::ShutdownInBackground();
  if (match.local_seat == 0)
    match.reopen_pending = Clock::now() + REOPEN_DELAY;
  else
    match.tell_no_room = true;
}

void Reseat(Match& match)
{
  if (match.local_seat == 0)
    return;
  if (match.local_seat < 0 || match.local_seat >= Orca::Net::MAX_SEATS)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: no seat was assigned; playing on port 1 from frame {}",
                   match.running + 1);
    ClearQueuedLocal(match);
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port {} moves to port 1 from frame {}",
                   Orca::Online::SeatPort(match.local_seat) + 1, match.running + 1);
    auto pending = std::move(match.queued_local[match.local_seat]);
    ClearQueuedLocal(match);
    match.queued_local[0] = std::move(pending);
  }
  match.local_seat = 0;
  match.co_seats.clear();
  Orca::UX::SetLocalPadCount(1);
  match.port_names.clear();
}

void AfterFriendsGone(Match& match)
{
  Orca::Online::SetOpponentPlugged(false);
  const std::string queue = Orca::Online::RoomQueue();
  if (queue == "private" || Orca::Online::RoomEnded() || match.linger_until)
    return;
  if (!std::exchange(match.friend_left_told, true))
    Orca::Status::State("friend-left left");
  if (queue == "ranked" && Orca::Online::SetOver())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the opponent left the set's room (set over): this "
                             "game stays until its player leaves");
    Orca::Status::State("set-over");
    return;
  }
  if (queue == "ranked" && Orca::Online::MatchLive())
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Matchmaking: the opponent went mid-set: waiting for the room's verdict");
    match.linger_until = Clock::now() + VERDICT_WAIT;
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the {} pairing is over: a room of this game's own", queue);
  ResetDropIn(match);
  ReopenRoom(match);
}

void KeepRoomOpen(Match& match, Clock::time_point now = Clock::now())
{
  if (match.local_seat != 0)
    return;
  if (match.reopen_pending)
  {
    if (now < *match.reopen_pending || HoldsQueueImage(match))
      return;
    match.reopen_pending.reset();
    Orca::Online::StartRoom("", false);
    return;
  }
  const auto give_up = [&] {
    match.reopen_gave_up = true;
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: room {} stopped reopening after {} attempts",
                   Orca::Online::Code(), match.reopen_attempts);
    Orca::Status::Report("network", "The room couldn't reconnect. Your game continues solo; "
                                     "start a new game to open a room.");
    Orca::Status::Event("no-room");
  };
  if (!Orca::Online::RoomEnded())
  {
    if (Orca::Online::InRoom())
    {
      if (Orca::Online::Joining().value_or(false))
      {
        if (Pausing())
          return;
        JoinInPlay(match, Orca::Online::Code(), true);
        match.reopen_join = true;
        return;
      }
      if (match.room_lost)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: hosting room {} again", Orca::Online::Code());
        if (Soft())
          Orca::Status::Event("playing");
      }
      match.room_lost = false;
      match.reopen_gave_up = false;
      if (match.unstable_reopening)
      {
        if (!match.unstable_hosted_since)
          match.unstable_hosted_since = now;
        if (now - *match.unstable_hosted_since >= std::chrono::minutes(5))
        {
          match.unstable_reopening = false;
          match.unstable_hosted_since.reset();
        }
      }
      if (!match.unstable_reopening)
      {
        match.reopen_attempts = 0;
        match.network_failure_since.reset();
      }
      match.reopen_backoff = {};
      match.home_code = Orca::Online::Code();
    }
    else if (!match.reopen_gave_up && !match.session && match.network_failure_since &&
             now - *match.network_failure_since >= std::chrono::minutes(5))
    {
      give_up();
      Orca::Online::ShutdownInBackground();
    }
    return;
  }
  match.unstable_hosted_since.reset();
  if (match.session)
    return;
  const std::string code = Orca::Online::RoomErrorCode();
  if (code.empty())
    return;
  if (code == "match-over")
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the room closed after its result; a room of its own");
    Orca::Status::Event("friend-left match-over");
    Orca::UX::Search::End();
    match.linger_until.reset();
    ResetDropIn(match);
    ForgetRoom(match);
    Orca::Online::ShutdownInBackground();
    Orca::Online::StartRoom("", false);
    return;
  }
  if (match.reopen_gave_up)
    return;
  if (code == "room-unstable")
    match.unstable_reopening = true;
  if (code == "network" || match.unstable_reopening)
  {
    if (!match.network_failure_since)
      match.network_failure_since = now;
  }
  else
  {
    match.network_failure_since.reset();
  }
  if (match.reopen_attempts >= 10 ||
      (match.network_failure_since && now - *match.network_failure_since >= std::chrono::minutes(5)))
  {
    give_up();
    return;
  }
  if (!match.room_lost)
  {
    match.room_lost = true;
    match.room_lost_at = now;
    match.reopen_backoff = std::chrono::seconds(2);
    const auto delay = code == "room-unstable" ? std::chrono::seconds(0) : match.reopen_backoff;
    match.reopen_at = now + delay;
    const std::string why = Orca::Online::StatusLine();
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: this game's room ended ({}: {}); another opens in {} s",
                   code, why, delay.count());
    Core::DisplayMessage(why, 6000);
    if (Soft())
    {
      if (code == "room-unstable")
        Orca::Status::Report("network", "The room keeps disconnecting. Opening a new room; "
                                         "send your friend a new invite.");
      else if (Orca::Online::RoomTaken() || code == "room_full")
        Orca::Status::Event("playing");
      else
        Orca::Status::Report("network", fmt::format("{}: your game opens its room again", why));
    }
    ResetDropIn(match);
  }
  match.home_code = RoomReopenCode(match.home_code, Orca::Online::RoomQueue(),
                                   now - match.room_lost_at < ROOM_HOLD,
                                   Orca::Online::RoomTaken() || code == "room_full" ||
                                       code == "room-unstable");
  if (now < match.reopen_at)
    return;
  const std::string reopen = match.home_code;
  ++match.reopen_attempts;
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: reopening room {} attempt={} (previous room={}, ended: {}: {})",
                 reopen.empty() ? "new" : reopen, match.reopen_attempts, Orca::Online::Code(), code,
                 Orca::Online::StatusLine());
  Orca::Online::ShutdownInBackground();
  Orca::Online::StartRoom(reopen, false, true, !reopen.empty());
  match.reopen_backoff = std::min(match.reopen_backoff * 2, std::chrono::seconds(30));
  match.reopen_at = now + match.reopen_backoff;
}

void BecomeSolo(Match& match, const char* why, const char* state, bool own_boot = false,
                bool keep_room = false)
{
  Orca::Events::NoteResync();
  if (match.session)
  {
    GoSolo(match, why, nullptr);
  }
  else
  {
    KeepDecided();
    match.log.clear();
    match.log_base = match.running + 1;
    ClearQueuedLocal(match);
  }
  if (own_boot)
    Reseat(match);
  match.joining = false;
  match.join_in_play = false;
  match.joined = false;
  match.host_here = false;
  match.host_holding = false;
  match.leave_requested = false;
  match.leave_at = -1;
  match.last_percent = -1;
  match.host_room_wait.Back();
  match.later_names.reset();
  OSD::DiscardTypedMessage(OSD::MessageType::OrcaJoin);
  Orca::UX::Search::JoinOver();
  match.port->SetCatchingUp(false);
  ResetDropIn(match);
  if (!keep_room)
    ReopenRoom(match);
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: playing solo on port {} from frame {} ({})",
                 Orca::Online::SeatPort(match.local_seat) + 1, match.running + 1, why);
  if (state)
    Orca::Status::State(state);
}

bool WaitForAwayHost(Match& match)
{
  if (!match.joining || match.leave_requested || Orca::Online::RoomQueue() != "private" ||
      !match.host_room_wait.Start(Clock::now(), Orca::Online::HostAwayDeadline()))
    return false;
  const auto deadline = match.host_room_wait.until;
  BecomeSolo(match, "host room away", nullptr, false, true);
  match.host_room_wait.until = deadline;
  match.joining = true;
  match.join_in_play = true;
  match.host_gone.reset();
  match.boot_time = Clock::now();
  match.offered_time = match.boot_time;
  match.join_status.clear();
  Orca::Online::RetryPeer(match.host_seat);
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: host room away; session ended, staying in room {} for back",
                 Orca::Online::Code());
  Orca::Status::Event("room-away host ended waiting-back");
  return true;
}

bool InQueueRoom();

bool QueueOrSearch()
{
  return Orca::UX::QueueApp::Active() ||
         Orca::UX::Search::Current() != Orca::UX::Search::State::None;
}

void EndQueueForFriend(Match& match, bool arrived, bool invited)
{
  FriendQueueInputs in;
  in.friend_coming = arrived || invited;
  in.queue_or_search = QueueOrSearch();
  in.local_seat = match.local_seat;
  in.joining = match.joining;
  in.friends_room = !Orca::Online::RoomEnded() && Orca::Online::Seat() >= 0 &&
                    Orca::Online::RoomQueue() == "private";
  if (!FriendEndsQueue(in))
    return;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Queue: a friend {} room {} at frame {} while this player is on the {} queue: "
                 "the queue is over (orca menu cancel), so the friend's keyframe carries no queue "
                 "header",
                 arrived ? "arrived in" : "is invited to", Orca::Online::Code(),
                 match.running + 1,
                 (Orca::UX::QueueApp::Active() ? Orca::UX::QueueApp::Ranked() :
                                              Orca::UX::Search::Ranked()) ?
                     "ranked" :
                     "casual");
  if (Orca::UX::QueueApp::Active())
  {
    match.friends_pick =
        Orca::UX::QueueApp::Ranked() ? Orca::UX::OnlinePick::Ranked : Orca::UX::OnlinePick::Casual;
    match.friends_pick_played = false;
  }
  Orca::UX::Search::End();
  Orca::UX::QueueApp::End();
  Orca::Status::Menu("cancel");
}

void RetireReassignedCoSeats(Match& match, Orca::Net::RelayRoom* test_room = nullptr)
{
  if (!match.session || match.joining)
    return;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (match.session->IsLocal(seat) || match.session->LeadOf(seat) == seat)
      continue;
    const auto group = test_room ? test_room->GroupOf(seat) : Orca::Online::GroupOf(seat);
    if (!group.empty() && group.front() != match.session->LeadOf(seat))
    {
      match.session->UnplugSeat(seat);
      match.session->PrepareAdmission(seat);
    }
  }
}

void HostEvents(Core::System& system, Match& match, Orca::Net::RelayRoom* test_room = nullptr,
                std::optional<bool> test_menus = std::nullopt)
{
  ++match.host_boundaries;
  match.doubles = test_room ? test_room->Doubles() : Orca::Online::RoomDoubles();
  bool locals_changed = false;
  if (!match.session && (test_room || Orca::Online::InRoom()))
  {
    if (const auto locals = test_room ? test_room->CoSeatsForSolo() : Orca::Online::CoSeatsForSolo())
    {
      locals_changed = *locals != match.co_seats;
      match.co_seats = *locals;
      Orca::UX::SetLocalPadCount(match.co_seats.empty() ? 1 : 2);
    }
  }
  const bool in_room = test_room ? test_room->Connected() : Orca::Online::InRoom();
  const bool in_queue_room = test_room ? QueueMode(test_room->PlayQueue()) != Orca::Engine::Mode::None :
                                         InQueueRoom();
  if (match.fresh_queue_armed && in_room && !in_queue_room)
    match.fresh_queue_armed = false;
  const bool on_menus = test_menus.value_or(Orca::UX::Game().Read().OnTheMenus());
  if (on_menus)
  {
    match.waiting.merge(match.menu_waiting);
    match.menu_waiting.clear();
  }
  bool arrived = false;
  for (const Orca::Net::PeerEvent& event :
       (test_room ? test_room->TakePeerEvents() : Orca::Online::TakePeerEvents()))
  {
    if (event.kind == Orca::Net::PeerEvent::Kind::Arrived)
    {
      if (event.seat <= 0 || event.seat >= Orca::Net::MAX_SEATS || event.host)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: ignoring a player at seat {}{}", event.seat + 1,
                     event.host ? " that says it hosts" : "");
        continue;
      }
      const bool capable = match.doubles && event.doubles &&
          std::ranges::all_of(match.seated, [&](int seat) {
            return seat == event.seat || match.doubles_seats.contains(seat);
          }) && std::ranges::all_of(match.waiting, [&](const auto& entry) {
            return entry.first == event.seat || entry.second.doubles;
          }) && std::ranges::all_of(match.menu_waiting, [&](const auto& entry) {
            return entry.first == event.seat || entry.second.doubles;
          });
      if ((!event.co_seats.empty() && !capable) ||
          (match.doubles && !event.doubles) || (!capable && (std::any_of(match.seated.begin(), match.seated.end(),
                      [&event](int seat) { return seat != event.seat; }) ||
          std::any_of(match.waiting.begin(), match.waiting.end(),
                      [&event](const auto& waiting) { return waiting.first != event.seat; }) ||
          std::any_of(match.menu_waiting.begin(), match.menu_waiting.end(),
                      [&event](const auto& waiting) { return waiting.first != event.seat; }))))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Drop-in: {} arrived for port {}: room_full",
                       event.name, Orca::Online::SeatPort(event.seat) + 1);
        if (test_room)
          test_room->DropPeer(event.seat, "room_full");
        else
          Orca::Online::DropPeer(event.seat, "room_full");
        continue;
      }
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: {} arrived for port {}", event.name, Orca::Online::SeatPort(event.seat) + 1);
      Core::DisplayMessage(fmt::format("{} is joining in Port {}", event.name, Orca::Online::SeatPort(event.seat) + 1), 4000);
      auto& arrivals = match.doubles && !on_menus && !event.recovering ?
                          match.menu_waiting : match.waiting;
      arrivals[event.seat] = {event.name, event.controls, event.queue, event.recovering,
                              event.doubles, Clock::now(), match.host_boundaries};
      arrivals[event.seat].lead = event.seat;
      for (const int co : event.co_seats)
      {
        arrivals[co] = {test_room ? test_room->SeatName(co) : Orca::Online::SeatName(co), {}, {},
                        event.recovering, event.doubles, Clock::now(), match.host_boundaries};
        arrivals[co].lead = event.seat;
      }
      if (event.recovering)
      {
        if (match.doubles && match.session)
          match.session->DropSeat(event.seat);
        const int from = match.doubles && match.session && !match.session->LocalChecksums().empty() ?
                             match.session->LocalChecksums().rbegin()->first : match.running + 1;
        match.recovery_keyframe_from = std::max(match.recovery_keyframe_from, from);
      }
      match.keyframe_wanted = true;
      arrived = true;
      Orca::Status::State("friend-joining");
    }
    else if (event.kind == Orca::Net::PeerEvent::Kind::CoSeatLeft)
    {
      match.waiting.erase(event.seat);
      match.menu_waiting.erase(event.seat);
      match.plugging.erase(event.seat);
      match.seated.erase(event.seat);
      match.doubles_seats.erase(event.seat);
      if (match.session)
        match.session->UnplugSeat(event.seat);
    }
    else if (event.kind == Orca::Net::PeerEvent::Kind::Left)
    {
      const bool was_waiting = (match.waiting.erase(event.seat) + match.menu_waiting.erase(event.seat)) > 0;
      match.plugging.erase(event.seat);
      match.doubles_seats.erase(event.seat);
      const bool was_playing = match.seated.erase(event.seat) > 0;
      if (match.session)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port {} left the room{}{}", Orca::Online::SeatPort(event.seat) + 1,
                       event.reason.empty() ? "" : ": ", event.reason);
        match.session->DropSeat(event.seat);
      }
      if (was_playing && match.seated.empty())
        Orca::Online::SetOpponentPlugged(false);
      if (was_waiting || was_playing)
      {
        Orca::Status::State("friend-left " +
                            (event.reason.empty() ? std::string("left") : event.reason));
        match.friend_left_told = true;
      }
    }
  }
  if (match.plugging.empty())
  {
    for (const auto& shared : match.shared_keyframes)
      DeleteStored(match, shared);
    match.shared_keyframes.clear();
  }
  const bool invited = Orca::Online::TakePrepareJoin();
  if (match.origin_failed && (!match.waiting.empty() || !match.menu_waiting.empty()))
  {
    for (const auto& [seat, arrival] : match.waiting)
      Orca::Online::DropPeer(seat, "refused");
    for (const auto& [seat, arrival] : match.menu_waiting)
      Orca::Online::DropPeer(seat, "refused");
    match.waiting.clear();
    match.menu_waiting.clear();
    match.keyframe_wanted = false;
    Orca::Status::State("friend-left refused");
    match.friend_left_told = true;
  }
  EndQueueForFriend(match, arrived, invited);
  UpdateWanted(match);

  const auto now = Clock::now();
  for (auto& [seat, arrival] : match.waiting)
  {
    if (match.job)
      arrival.next_keyframe_notice = 0;
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - arrival.arrived_at);
    if (!arrival.next_keyframe_notice || elapsed.count() < arrival.next_keyframe_notice)
      continue;
    const int next = match.running + 1;
    const bool in_place = Orca::UX::Game().Header().HeaderInPlace();
    int waited = match.header_waited;
    const bool header_ready = HeaderWaitAt(&waited, InTail(match), Unseen(match), in_place,
                                           true, in_queue_room) == HeaderWait::Ready;
    const auto capture = ChooseJoinCapture(match.session.get(), match.doubles, next,
        std::max(match.replay.first_frame + 1, match.recovery_keyframe_from));
    const char* fresh_reason = !match.fresh ? "none" :
        InTail(match) ? "tail" : match.fresh->phase == Match::Fresh::Phase::Hold ?
        "queue header hold" : "restoring own pick";
    NOTICE_LOG_FMT(ROLLBACK,
                   "Drop-in: no keyframe yet {} s after {} arrived (wanted={}, header in place={}, "
                   "running frame {}, boundaries since arrival {}, store={}, job={}, header ready={}, "
                   "next={}, first keyframe frame={} (reached={}), recovery_keyframe_from={} "
                   "(reached={}), origin ready={}, replay.first_frame={} (past={}), fresh={} "
                   "(reason={}), capture present={}, fresh pending={}, queue fresh armed={}, "
                   "room ready={}, queue room={}, room queue={}, holding={})",
                   elapsed.count(), arrival.name, match.keyframe_wanted, in_place, match.running,
                   match.host_boundaries - arrival.arrived_boundary, match.store != nullptr,
                   match.job != nullptr, header_ready, next, FirstKeyframeFrame(),
                   next >= FirstKeyframeFrame(), match.recovery_keyframe_from,
                   next >= match.recovery_keyframe_from, OriginReady(match), match.replay.first_frame,
                   next > match.replay.first_frame, match.fresh.has_value(), fresh_reason,
                   capture.has_value(), match.fresh_pending.has_value(), match.fresh_queue_armed,
                   in_room, in_queue_room,
                   test_room ? test_room->Queue() : Orca::Online::RoomQueue(), match.holding);
    arrival.next_keyframe_notice = arrival.next_keyframe_notice == 15 ? 45 : 0;
  }

  if (match.job && match.job->done)
  {
    std::unique_ptr<KeyframeJob> job = std::move(match.job);
    if (job->thread.joinable())
      job->thread.join();
    if (!job->ok && !job->refusal.empty())
    {
      const std::string why = job->refusal == "signed_out" || job->refusal == "replay_limit" ||
                                      job->refusal == "hour_limit" ?
                                  job->refusal : "refused";
      NOTICE_LOG_FMT(ROLLBACK,
                     "Drop-in: keyframe of frame {} refused ({}): {}; {} waiting told; replay "
                     "frames {}-{}, fresh {}",
                     job->frame, job->refusal, job->error, match.waiting.size(),
                     match.replay.first_frame, match.replay.EndFrame(), match.fresh.has_value());
      for (const auto& [seat, arrival] : match.waiting)
        Orca::Online::DropPeer(seat, why);
      if (!match.waiting.empty())
      {
        match.waiting.clear();
        Orca::Status::State("friend-left " + why);
        match.friend_left_told = true;
      }
      match.keyframe_wanted = false;
    }
    else if (!job->ok)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: keyframe of frame {} failed: {}", job->frame, job->error);
      match.keyframe_wanted = !match.waiting.empty();
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Drop-in: keyframe of frame {}: {} bytes raw, {} bytes {}; capture {:.1f} ms, "
                     "pack and encrypt {:.1f} ms, store {:.0f} ms",
                     job->frame, job->raw_size, job->info.size,
                     job->info.inline_blob.empty() ? "stored" : "inline in the room's offer",
                     job->capture_ms, job->pack_ms, job->put_ms);
      if (match.keyframe)
        DeleteStored(match, *match.keyframe);
      match.keyframe = job->info;
      match.keyframe_generation = job->generation;
      if (!match.session && job->frame >= match.log_base &&
          job->frame <= match.log_base + static_cast<int>(match.log.size()))
      {
        match.log.erase(match.log.begin(), match.log.begin() + (job->frame - match.log_base));
        match.log_base = job->frame;
      }
    }
  }

  RetireReassignedCoSeats(match, test_room);

  const bool recovering = !match.waiting.empty() && std::ranges::all_of(match.waiting, [](const auto& entry) {
    return entry.second.recovering;
  });
  const bool batch_ready = !match.doubles || match.batch.Ready(
      on_menus, static_cast<int>(match.waiting.size()),
      static_cast<int>(match.plugging.size()), recovering, Clock::now(),
      1 + static_cast<int>(match.co_seats.size()));
  if (match.waiting.empty())
    match.fight_let_in = false;
  const bool let_in = Orca::Online::TakeLetIn();
  if (let_in && match.fight_holding && !match.waiting.empty())
  {
    match.fight_let_in = true;
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: let-in ends the fight hold at frame {}", match.running + 1);
  }
  FightHoldInputs fight;
  fight.enabled = FightHoldOn();
  fight.fight = Orca::UX::Game().Read().FightInProgress() &&
                !match.fresh && !match.fresh_pending;
  fight.waiting = !match.waiting.empty();
  fight.joining = match.joining;
  fight.session = match.session != nullptr;
  fight.seated_or_plugging = !match.seated.empty() || !match.plugging.empty();
  fight.doubles = match.doubles;
  fight.in_queue_room = in_queue_room || match.fresh_queue_armed;
  fight.let_in = match.fight_let_in;
  fight.recovering = std::ranges::any_of(match.waiting, [](const auto& entry) {
    return entry.second.recovering;
  });
  const bool was_fight_holding = match.fight_holding;
  match.fight_holding = FightJoinHeld(fight);
  // A port is played on for someone who left after game set. A joiner replays the session's own
  // pads, which don't have that: under a session they wait until the results screen is left, and
  // start from a frame after it.
  const bool taken_over = match.take_over.taken != 0;
  if (match.session && match.take_over.last_taken >= 0)
    match.joinable_from = std::max(match.joinable_from, match.take_over.last_taken + 1);
  // The frame count went back (a fresh start): those frames are gone.
  if (match.joinable_from > match.running + 1)
    match.joinable_from = -1;
  if (match.keyframe && match.keyframe->frame < match.joinable_from && !match.waiting.empty())
    match.keyframe_wanted = true;
  const int keyframe_from = std::max(match.recovery_keyframe_from, match.joinable_from);
  const bool hold = !match.waiting.empty() &&
      (Orca::UX::Game().Read().DropInHeld() || !batch_ready || match.fight_holding ||
       (match.session && taken_over));
  const bool notice_hold = hold || !match.menu_waiting.empty();
  if (notice_hold != match.holding ||
      (notice_hold && was_fight_holding != match.fight_holding))
  {
    match.holding = notice_hold;
    if (test_room)
      test_room->HoldJoins(notice_hold, match.fight_holding);
    else
      Orca::Online::HoldJoins(notice_hold, match.fight_holding);
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: {} at frame {}",
                   match.fight_holding ? "the join waits for this match to end" :
                   notice_hold ? "the join waits for the menus or its batch" : "the join goes on",
                   match.running + 1);
    if (match.fight_holding)
    {
      const std::string& name = match.waiting.begin()->second.name;
      Orca::UX::ShowToast(fmt::format("{} joins when this match ends",
                                     name.empty() ? "Your friend" : name));
    }
    if (notice_hold)
      Orca::Status::State("friend-holding");
    else if (!match.waiting.empty())
      Orca::Status::State("friend-joining");
  }
  if (hold || (match.waiting.empty() && !match.menu_waiting.empty()))
    return;

  if (match.waiting.empty())
    match.friends_in_place = false;
  FreshInputs start;
  start.kind = FreshKindForOrigin(match.origin_rule);
  start.enabled = FreshStartsOn() && match.origin_frame > 0;
  start.origin_ready = OriginReady(match);
  start.joining = match.joining;
  start.session = match.session != nullptr;
  start.seated_or_plugging = !match.seated.empty() || !match.plugging.empty();
  start.busy = InTail(match) || match.job != nullptr || match.fresh_pending.has_value();
  start.queue_armed = match.fresh_queue_armed;
  start.in_queue_room = in_queue_room;
  start.waiting = !match.waiting.empty();
  start.in_place = match.friends_in_place ||
                   (!start.in_queue_room && std::ranges::any_of(match.waiting, [](const auto& entry) {
                     return entry.second.recovering;
                   }));
  start.single_player = Orca::UX::Game().Read().DropInHeld();
  start.history_frames = match.running + 1 - match.replay.first_frame;
  const u64 ticks = system.GetCoreTiming().GetTicks();
  start.history_time = std::chrono::duration<double>(
      static_cast<double>(ticks >= match.origin_ticks ? ticks - match.origin_ticks : 0) /
      system.GetSystemTimers().GetTicksPerSecond());
  start.fresh_after = match.fight_let_in ? 0 : FreshFriendsAfter();
  switch (WarnBeforeResetJoin(DecideFreshStart(start), start.kind, start.queue_armed,
                             &match.fresh_join_warned_at, Clock::now()))
  {
  case FreshStep::None:
    match.friends_in_place = !match.waiting.empty();
    break;
  case FreshStep::Hold:
    return;
  case FreshStep::Warn:
    Orca::UX::ShowRestartForJoin(match.waiting.begin()->second.name);
    return;
  case FreshStep::Now:
    if (start.kind == FreshKind::Reset)
    {
      match.fresh_pending = 0;
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: a reset start at the next boundary (frame {})",
                     match.running + 2);
    }
    else if (start.queue_armed)
    {
      match.fresh_pending = Orca::Online::RoomQueue() == "ranked" ? Orca::Net::MENU_EXIT_RANKED :
                                                                    Orca::Net::MENU_EXIT_CASUAL;
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: {} room {}: a fresh start at the next boundary (frame {})",
                     Orca::Online::RoomQueue(), Orca::Online::Code(), match.running + 2);
    }
    else
    {
      const std::optional<Orca::UX::OnlinePick> pick = Orca::UX::Game().Read().CssPick();
      match.fresh_pending = FriendsFreshExit(
          pick ? std::optional(*pick == Orca::UX::OnlinePick::Ranked) : std::nullopt);
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: a friend arrives after {} frames of this game's own: a "
                               "fresh start at the next boundary (frame {}, exit {})",
                     start.history_frames, match.running + 2, *match.fresh_pending);
    }
    return;
  }

  DropStaleKeyframe(match);
  const u64 generation = Orca::UX::Game().Header().WantedGeneration();
  const bool in_place = Orca::UX::Game().Header().HeaderInPlace();
  const HeaderWait header =
      CanonicalBoot(match) ? HeaderWait::Wait :
                             HeaderWaitAt(&match.header_waited, InTail(match), Unseen(match),
                                          in_place, !match.waiting.empty(), in_queue_room);
  if (header == HeaderWait::Fail)
  {
    FailHeaderWait(match);
    return;
  }
  const bool header_ready = header == HeaderWait::Ready;
  if (!in_place && match.keyframe_wanted && match.header_waited % 60 == 1)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Online rules: a keyframe waits for the room's header (frame {}{})",
                   match.running + 1,
                   header_ready ? "; a friends room's, made anyway" : "");
  }

  const int next = match.running + 1;
  const bool usable = match.keyframe && match.keyframe_generation == generation;
  const bool fresh = usable && match.keyframe->frame >= keyframe_from &&
                     next - match.keyframe->frame <= KEYFRAME_FRESH_FRAMES;
  bool capture_failed = false;
  const auto capture = ChooseJoinCapture(match.session.get(), match.doubles, next,
      std::max(match.replay.first_frame + 1, keyframe_from));
  if (match.keyframe_wanted && !match.job && match.store && header_ready)
  {
    if (fresh)
      match.keyframe_wanted = false;
    else if (next >= FirstKeyframeFrame() && next >= keyframe_from &&
             OriginReady(match) && next > match.replay.first_frame &&
             !match.fresh && capture)
    {
      match.keyframe_wanted = false;
      StartKeyframe(system, match, capture->frame, capture->hash);
      if (match.job)
      {
        match.job->generation = generation;
      }
      else
      {
        capture_failed = true;
        match.keyframe_wanted = !match.waiting.empty();
      }
    }
  }
  if (!match.store && !match.waiting.empty())
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: no keyframe store: a friend can't join yet");

  if (!match.keyframe || match.waiting.empty() || match.job || s_pausing ||
      (capture_failed && !match.session) || !header_ready || !usable)
  {
    return;
  }
  if (match.keyframe->frame < keyframe_from)
    return;
  // Playing alone the log has the pads as served, so a joiner comes to the same take-over by
  // itself, once it has replayed one such frame after game set or on the results screen.
  if (!match.session && taken_over)
  {
    const TakeOver::Phase phase = match.take_over.At(match.running).phase;
    if (match.keyframe->frame > match.running ||
        (phase != TakeOver::Phase::GameSet && phase != TakeOver::Phase::Results))
    {
      return;
    }
  }
  if (!match.session && (locals_changed ||
      (match.keyframe->frame >= match.log_base &&
       !(test_room ? test_room->TryStartSession(match.co_seats) :
                     Orca::Online::TryStartSession(match.co_seats)))))
    return;
  int live_from = next;
  if (match.doubles && match.session)
    for (const auto& [seat, arrival] : match.waiting)
      if (match.session->Plan()[seat].unplug_from != Orca::Net::NEVER)
        live_from = std::max(live_from, match.session->Plan()[seat].unplug_from);
  const bool grouped = std::ranges::any_of(match.waiting, [](const auto& entry) {
    return entry.second.lead >= 0 && entry.second.lead != entry.first;
  });
  const bool batch = match.doubles &&
                     (grouped || (!recovering && (match.waiting.size() > 1 || !match.seated.empty())));
  std::vector<int> batch_seats;
  if (batch)
  {
    for (const auto& [seat, arrival] : match.waiting)
    {
      batch_seats.push_back(seat);
      AddName(match, {seat, live_from, arrival.name, arrival.controls, arrival.queue});
    }
  }
  if (match.doubles && match.waiting.size() > 1)
  {
    match.keyframe->shared = true;
    match.shared_keyframes.push_back(*match.keyframe);
  }
  for (auto it = match.waiting.begin(); it != match.waiting.end();)
  {
    const int seat = it->first;
    const int keyframe_frame = match.keyframe->frame;
    if (!match.session)
    {
      if (keyframe_frame < match.log_base)
      {
        ++it;
        continue;
      }
      Orca::Net::Config config = SessionConfig();
      config.per_peer_inputs = match.doubles;
      config.prediction_window = WindowFor(match.doubles);
      config.local_seat = 0;
      config.co_seats = match.co_seats;
      config.authority_seat = 0;
      config.start_frame = next;
      config.start_pad = match.log.empty() ? Pad{} : match.log.back()[0];
      for (const int local : match.co_seats)
        config.start_pads[local] = match.log.empty() ? Pad{} : match.log.back()[local];
      std::array<Orca::Net::SeatPlan, Orca::Net::MAX_SEATS> plan{};
      plan[0] = {0, Orca::Net::NEVER, 0};
      for (const int local : match.co_seats)
        plan[local] = {0, Orca::Net::NEVER, 0};
      config.plan = plan;
      auto* transport = test_room ? test_room : Orca::Online::Transport();
      transport->Receive();
      match.session = std::make_unique<Orca::Net::Session>(config, SessionGame(match),
                                                          *transport);
      match.stall_budget.Clear();
      SeedRoundTrips(match);
      match.session->SetLog(match.log_base, std::move(match.log));
      match.log.clear();
      ClearQueuedLocal(match);
      EndFresh(match, "a session starts");
      match.fast_spent = true;
      if (std::exchange(match.fast, false))
        Core::SetIsThrottlerTempDisabled(false);
      RefreshOwnValues(match, next + 1);
    }
    if (batch && !batch_seats.empty())
    {
      for (const auto& [lead, arrival] : match.waiting)
      {
        if (arrival.lead != lead)
          continue;
        std::vector<int> co;
        for (const auto& [member, member_arrival] : match.waiting)
          if (member != lead && member_arrival.lead == lead)
            co.push_back(member);
        if (!co.empty())
          match.session->SetGroup(lead, co);
      }
      match.session->AddPeerBatch(batch_seats, live_from, keyframe_frame);
      batch_seats.clear();
    }
    else if (!batch)
      match.session->AddPeer(seat, live_from, keyframe_frame);
    match.seated.insert(seat);
    if (it->second.doubles)
      match.doubles_seats.insert(seat);
    match.plugging.insert(seat);
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port {} is {} from frame {}{}", Orca::Online::SeatPort(seat) + 1, it->second.name,
                   live_from, it->second.controls.empty() ? "" : ", with their own controls");
    if (!batch)
      AddName(match, {seat, live_from, it->second.name, it->second.controls, it->second.queue});
    match.session->RequireValues(seat, match.names_version);
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: {}", match.session->Describe());
    Orca::Net::KeyframeInfo offer = *match.keyframe;
    offer.names = AllNames(match);
    offer.names_version = match.names_version;
    if (it->second.lead < 0 || it->second.lead == seat)
    {
      if (test_room)
      {
        test_room->BroadcastNames(offer.names, offer.names_version);
        test_room->OfferKeyframe(seat, offer);
      }
      else
      {
        Orca::Online::BroadcastNames(offer.names, offer.names_version);
        Orca::Online::OfferKeyframe(seat, offer);
      }
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Drop-in: port {} replays from keyframe frame {}, live from frame {}", Orca::Online::SeatPort(seat) + 1,
                   keyframe_frame, live_from);
    it = match.waiting.erase(it);
  }
  if (match.waiting.empty())
  {
    match.keyframe.reset();
    match.recovery_keyframe_from = -1;
    match.batch.Clear();
  }
}

void EndQueueForJoin(Match& match)
{
  const bool queue_or_search = QueueOrSearch();
  if (!JoinEndsQueue(InQueueRoom(), queue_or_search, match.queue_image != nullptr))
    return;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Queue: joined {}'s friends room {}: this player's own queue is over{}{}",
                 match.host_name.empty() ? std::string("a friend") : match.host_name,
                 Orca::Online::Code(), queue_or_search ? " (orca menu cancel)" : "",
                 match.queue_image ? "; the game it kept for after a queue's room is dropped" :
                                     "");
  match.queue_image.reset();
  match.want_queue_image = false;
  match.ranked_fought = false;
  if (!queue_or_search)
    return;
  Orca::UX::Search::End();
  Orca::UX::QueueApp::End();
  Orca::Status::Menu("cancel");
}

void StartDownload(Match& match, const Orca::Net::KeyframeInfo& info)
{
  auto download = std::make_unique<Download>();
  download->info = info;
  Download* const raw = download.get();
  Orca::Net::KeyframeStore* const store = match.store.get();
  raw->thread = std::thread([raw, store] {
    try
    {
      const auto start = Clock::now();
      std::string error;
      std::optional<std::vector<u8>> blob;
      if (!raw->info.inline_blob.empty())
      {
        blob = raw->info.inline_blob;
        raw->percent = 100;
      }
      else
      {
        blob = store->Get(
            raw->info,
            [raw](u64 done, u64 total) {
              raw->percent = static_cast<int>(done * 100 / std::max<u64>(total, 1));
              return !raw->cancel.load();
            },
            &error);
      }
      raw->transfer_ms = MsSince(start);
      if (!blob)
      {
        raw->error = error;
        raw->refusal = Orca::Net::LastRefusal();
        raw->done = true;
        return;
      }
      const auto unpack_start = Clock::now();
      raw->ok = Orca::Net::OpenKeyframe(raw->info, std::move(*blob), &raw->frame, &raw->replay,
                                        &raw->error);
      raw->unpack_ms = MsSince(unpack_start);
    }
    catch (const std::exception&)
    {
      raw->error = "couldn't read the replay";
      raw->ok = false;
    }
    raw->done = true;
  });
  match.download = std::move(download);
}

enum class JoinPump
{
  Waiting,
  Ready,
  Failed,
};

void UpdateJoinCard(const Match& match, bool blocked)
{
  if (match.replay_play)
    return;
  // Local menus: each player is in their own menus and there is no session to join until the fight, so
  // the card goes with the boot's cover.
  const bool own_menus =
      LocalMenusOn() && !CanonicalBoot(match) && !blocked && !Orca::UX::LoadCover::Active();
  if (own_menus && match.joining && !match.joined && match.host_here)
  {
    static bool s_told = false;
    if (!std::exchange(s_told, true))
      NOTICE_LOG_FMT(ROLLBACK, "Join card: gone with the boot's cover (local menus)");
  }
  if (!match.joining || match.joined || !match.host_here || own_menus)
  {
    if (!Orca::UX::LoadCover::Active())
      Orca::UX::ClearJoinCard();
    return;
  }
  const bool named = !match.host_name.empty() && match.host_name != "your friend";
  const std::string title = Orca::UX::LoadCover::Active() ? Orca::UX::LoadCover::Text() :
                                                            std::string("Connected to host.");
  std::string note;
  if (match.host_holding)
  {
    note = fmt::format("{} is in a game--you will join when he/she returns to the menu.",
                       named ? match.host_name : std::string("The host"));
  }
  else
  {
    note = std::string(Orca::UX::LoadCover::SPINNER);
    if (match.last_percent >= 95)
      note += "Link established!!";
    else if (match.last_percent > 0)
      note += fmt::format("Loading...! {}%", match.last_percent);
    else
      note += "Loading...!";
  }
  const bool cover = Orca::UX::LoadCover::Active() || blocked || !match.join_in_play ||
                     (match.port && match.port->CatchingUp());
  Orca::UX::SetJoinCard(title, std::move(note), cover);
  if (cover)
    Orca::UX::RepresentForJoin();
}

JoinPump PumpJoin(Match& match, std::string* last_status)
{
  {
    for (const Orca::Net::PeerEvent& event : Orca::Online::TakePeerEvents())
    {
      if (event.kind == Orca::Net::PeerEvent::Kind::Arrived && event.host)
      {
        if (match.host_room_wait.until)
        {
          match.boot_time = Clock::now();
          NOTICE_LOG_FMT(ROLLBACK, "Drop-in: host back; resuming by keyframe in room {}",
                         Orca::Online::Code());
          Orca::Status::Event("room-back host ended fresh-drop-in");
          Orca::Status::State("joining 0");
        }
        match.host_here = true;
        match.host_seat = event.seat;
        match.host_name = event.name.empty() ? "your friend" : event.name;
      }
      else if (event.kind == Orca::Net::PeerEvent::Kind::Left && event.host)
      {
        if (match.host_room_wait.until && event.reason == "room-away-silent")
          continue;
        if (event.reason == "mismatch")
        {
          NOTICE_LOG_FMT(ROLLBACK, "Online rules: the host left room {}: its game wasn't set up for "
                       "this match (mismatch)", Orca::Online::Code());
          match.join_error_code = "mismatch";
          match.join_error = "That match couldn't start";
          return JoinPump::Failed;
        }
        match.join_error_code = "peer_left";
        match.join_error = "The host left during the join";
        return JoinPump::Failed;
      }
      else if (event.kind == Orca::Net::PeerEvent::Kind::Hold && !match.download)
      {
        const bool fight = event.reason == "fight";
        if (event.holding != match.host_holding ||
            (event.holding && fight != match.host_hold_fight))
        {
          match.host_holding = event.holding;
          match.host_hold_fight = fight;
          match.host_hold_message.Reset();
          NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the host {}",
                         event.holding ? (fight ? "is playing a match: the join waits" :
                                                 "is in a single-player mode: the join waits") :
                                         "is back in the menus: the join goes on");
          if (event.holding)
          {
            Orca::Status::State("friend-waiting");
          }
          else
          {
            Orca::Status::State("joining 0");
            match.last_percent = std::max(match.last_percent, 0);
          }
        }
      }
      else if (event.kind == Orca::Net::PeerEvent::Kind::Names)
      {
        if (!match.later_names || event.keyframe.names_version > match.later_names->names_version)
          match.later_names = event.keyframe;
      }
      else if (event.kind == Orca::Net::PeerEvent::Kind::Keyframe && !match.download)
      {
        match.host_room_wait.Back();
        match.host_holding = false;
        match.offered_time = Clock::now();
        match.host_seat = event.seat;
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the host offers keyframe {} (frame {}, {} bytes, {})",
                       event.keyframe.id, event.keyframe.frame, event.keyframe.size,
                       event.keyframe.inline_blob.empty() ? "from the store" : "inline");
        StartDownload(match, event.keyframe);
      }
    }
    if (Orca::Online::RoomEnded())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the room ended before the join: {}", Orca::Online::StatusLine());
      SetRoomEndedJoinError(match);
      return JoinPump::Failed;
    }
    if (match.host_room_wait.Expired(Clock::now()))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: host back wait ended: room hold expired");
      Orca::Status::Event("room-away host ended hold-expired");
      match.join_error_code = "peer_left";
      match.join_error = "The host stepped away and didn't come back before the hold ran out";
      return JoinPump::Failed;
    }
    if (std::string status = Orca::Online::StatusLine(); status != *last_status)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca: {}", status);
      *last_status = std::move(status);
    }
    if (match.download)
    {
      const int percent = match.download->percent / 2;
      if (percent > match.last_percent)
      {
        match.last_percent = percent;
        Orca::Status::State(fmt::format("joining {}", percent));
      }
      if (match.download->done)
        return JoinPump::Ready;
    }
    if (match.host_holding)
    {
      match.boot_time = Clock::now();
    }
    if (!match.host_room_wait.until && Clock::now() - match.boot_time > JOIN_LIMIT)
    {
      match.join_error_code = "network";
      match.join_error = "The host's game sent nothing within the join time limit";
      return JoinPump::Failed;
    }
  }
  return JoinPump::Waiting;
}

void SetRoomEndedJoinError(Match& match)
{
  if (Orca::Online::RoomErrorCode() == "room_mismatch")
  {
    const std::string status = Orca::Online::StatusLine();
    match.join_error_code = "room_mismatch";
    if (status.starts_with("Room: ranked doubles") ||
        status.starts_with("This room is not a Subspace lobby"))
    {
      match.join_error = fmt::format("Couldn't join: {}", status);
    }
    else
    {
      match.join_error = "Couldn't join: you and the host have different Subspace versions. Both "
                         "players need the same version.";
    }
    return;
  }
  match.join_error_code.clear();
  if (const std::string status = Orca::Online::StatusLine();
      status.starts_with("The host's game has been open for over an hour"))
  {
    match.join_error = status;
    return;
  }
  match.join_error = fmt::format("Couldn't join: Room {}: failed to establish connection",
                                 Orca::Online::Code());
}

void FailJoin(Core::System& system, Match& match)
{
  const std::string sentence =
      match.join_error.empty() ? std::string("Couldn't join your friend's game") : match.join_error;
  std::string code = match.join_error_code;
  if (code.empty())
    code = Orca::Online::RoomErrorCode();
  const bool automatic = std::exchange(match.reopen_join, false);
  if (automatic)
    Orca::Status::Event("playing");
  else
    ReportJoinFailure(code, sentence);
  match.join_error_code.clear();
  match.join_error.clear();
  if (automatic || Soft())
  {
    Core::DisplayMessage(sentence, 6000);
    BecomeSolo(match, "the join failed", "playing", match.loaded_time == Clock::time_point{});
    return;
  }
  StopEmulation(system, sentence);
  End("couldn't join");
}

enum class Load
{
  Done,
  Failed,
  Broken,
};

enum class Restore
{
  Done,
  Failed,
  Broken,
};
Restore RestoreLocal(Core::System& system, Match& match, MachineImage image,
                     const std::vector<Orca::Net::NandEntry>& nand_entries, int frame)
{
  IOS::HLE::FS::HostFileSystem* nand = system.IsWii() ? HostNand(system) : nullptr;
  if (!LocalNandReady(system.IsWii(), nand != nullptr, Core::WiiRootIsTemporary()))
    return Restore::Failed;
  if (nand)
    nand->CloseHostFiles();
  match.port.reset();
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK);
  if (nand)
  {
    if (!Orca::Net::ReplaceNandTree(nand->HostRoot(), nand_entries))
      return Restore::Broken;
    nand->ReloadFst();
  }
  if (!match.port->LoadImage(std::move(image), frame))
    return Restore::Broken;
  Rollback::Harness::Restart();
  return Restore::Done;
}

bool CaptureOrigin(Core::System& system, Match& match, int frame)
{
  const auto start = Clock::now();
  IOS::HLE::FS::HostFileSystem* nand = system.IsWii() ? HostNand(system) : nullptr;
  if (!system.IsWii())
    match.origin_nand.clear();
  if (nand)
    nand->CloseHostFiles();
  const bool nand_ok = LocalNandReady(system.IsWii(), nand != nullptr,
                                      Core::WiiRootIsTemporary()) &&
                       (!system.IsWii() ||
                        Orca::Net::ReadNandTree(nand->HostRoot(), &match.origin_nand));
  if (nand)
    nand->ReopenHostFiles();
  if (!nand_ok || !SnapshotRing::Capture(system, &match.origin, true))
  {
    StopEmulation(system, "Couldn't prepare this game's local replay origin");
    End("replay origin");
    return false;
  }
  match.origin_frame = frame;
  match.origin_ticks = system.GetCoreTiming().GetTicks();
  match.origin_hash = RamChecksum(match.origin.mem1, match.origin.mem2);
  match.replay = {};
  match.replay.origin_hash = match.origin_hash;
  match.replay.first_frame = frame;
  if (match.origin_rule == OriginRule::Menu)
  {
    match.replay.frames.resize(1);
    match.replay.frames[0].seed = NewHistorySeed();
  }
  match.log.clear();
  match.log_base = frame;
  system.GetJitInterface().ClearSafe();
  u64 nand_bytes = 0;
  for (const Orca::Net::NandEntry& e : match.origin_nand)
    nand_bytes += e.data.size();
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: origin at frame {}: RAM {:016x}, NAND {} KB ({:.0f} ms)", frame,
                 match.origin_hash, nand_bytes / 1024, MsSince(start));
  NOTICE_LOG_FMT(ROLLBACK, "Orca origin: rule {} at frame {}: RAM {:016x}",
                 match.origin_rule == OriginRule::Declared ? "declared" :
                 match.origin_rule == OriginRule::Frame0 ? "frame0" : "menu",
                 frame, match.origin_hash);
  return true;
}

std::optional<int> FreshStart(Core::System& system, Match& match)
{
  const FreshKind kind = FreshKindForOrigin(match.origin_rule);
  const u8 exit = std::exchange(match.fresh_pending, std::nullopt).value_or(0);
  if (!OriginReady(match) || match.session || match.joining || match.replaying || match.download ||
      match.job || !match.port || !FreshExitAllowed(kind, exit))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: a fresh start was due at frame {}, but this game isn't solo "
                           "with an origin; skipped",
                 match.running + 1);
    return std::nullopt;
  }
  const auto start = Clock::now();
  const int from = match.running + 1;
  const int frame = match.origin_frame;
  switch (RestoreLocal(system, match, match.origin, match.origin_nand, frame))
  {
  case Restore::Done:
    break;
  case Restore::Failed:
    ERROR_LOG_FMT(ROLLBACK, "Drop-in: no session NAND for a fresh start at frame {}", from);
    return std::nullopt;
  case Restore::Broken:
    StopEmulation(system, "Couldn't restore this game's local boot");
    Orca::Status::Error("internal", "Couldn't restore this game's local boot");
    End("fresh start");
    return std::nullopt;
  }
  system.GetJitInterface().ClearSafe();
  if (match.keyframe)
    DeleteStored(match, *match.keyframe);
  match.keyframe.reset();
  match.keyframe_wanted = !match.waiting.empty();
  match.header_waited = 0;
  match.running = frame - 1;
  Orca::UX::Game().Read().ResetFightHold();
  match.fight_let_in = false;
  match.replay = FreshReplayStart(kind, frame, match.origin_hash, exit,
                                  kind == FreshKind::Menu ? NewHistorySeed() : 0);
  match.log.clear();
  match.log_base = frame;
  ClearQueuedLocal(match);
  match.port_names.clear();
  RefreshOwnValues(match, frame);
  match.stats_frame = -1;
  Match::Fresh fresh;
  fresh.kind = kind;
  fresh.exit = exit;
  fresh.queue = InQueueRoom();
  fresh.room = Orca::Online::Code();
  fresh.started = start;
  match.fresh = fresh;
  if (fresh.queue)
  {
    match.fresh_queue_armed = false;
    match.fresh_room = fresh.room;
  }
  Orca::UX::Game().Css()->DisarmOwnPick();
  match.fast_spent = true;
  if (std::exchange(match.fast, false))
    Core::SetIsThrottlerTempDisabled(false);
  match.port->SetCatchingUp(true);
  Orca::Events::NoteResync();
  Orca::UX::QueueApp::ResetTimeouts();
  Orca::UX::Game().Results().Reset();
  Orca::UX::Game().Header().MemoryReplaced();
  if (kind == FreshKind::Reset && fresh.queue)
    Orca::UX::ShowRestartForMatch();
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: fresh start at frame {}: back to the origin (frame {}) in {:.0f} "
                           "ms, leaving the main menu with exit code {}{}",
                 from, frame, MsSince(start), exit,
                 fresh.queue ? fmt::format(" for {} room {}", Orca::Online::RoomQueue(), fresh.room) :
                               std::string());
  return frame;
}

Load LoadKeyframe(Core::System& system, Match& match, int* frame_out)
{
  std::unique_ptr<Download> download = std::move(match.download);
  if (download->thread.joinable())
    download->thread.join();
  if (!download->ok)
  {
    match.join_error_code = download->refusal == "signed_out" ? "signed_out" : "network";
    match.join_error = "Couldn't download your friend's replay";
    return Load::Failed;
  }
  if (!OriginReady(match) || match.origin.state.empty())
  {
    match.join_error_code = "internal";
    match.join_error = "This game has no local origin to rebuild your friend's game from";
    return Load::Failed;
  }
  if (download->replay.origin_hash != match.origin_hash ||
      download->replay.first_frame != match.origin_frame)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the host's origin is frame {} ({:016x}), this game's frame {} "
                           "({:016x})",
                 download->replay.first_frame, download->replay.origin_hash, match.origin_frame,
                 match.origin_hash);
    match.join_error_code = "room_mismatch";
    match.join_error = "Your friend's game data differs from yours";
    return Load::Failed;
  }
  if (!Orca::Net::HeadersFitRuleset(download->replay,
                                    static_cast<u8>(Orca::UX::Game().ProfileRuleset())))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the host's replay sets another game's rules: refused");
    match.join_error_code = "room_mismatch";
    match.join_error = "Your friend's game data differs from yours";
    return Load::Failed;
  }
  IOS::HLE::FS::HostFileSystem* nand = system.IsWii() ? HostNand(system) : nullptr;
  if (!LocalNandReady(system.IsWii(), nand != nullptr, Core::WiiRootIsTemporary()))
  {
    match.join_error_code = "internal";
    match.join_error = "Couldn't restore this game's local boot";
    return Load::Failed;
  }
  auto before = std::make_unique<Match::QueueImage>();
  before->frame = match.running + 1;
  before->local_seat = match.local_seat;
  before->co_seats = match.co_seats;
  before->loaded_time = match.loaded_time;
  before->replay = match.replay;
  if (!SnapshotRing::Capture(system, &before->image, false))
    return Load::Failed;
  if (nand)
  {
    nand->CloseHostFiles();
    if (!Orca::Net::ReadNandTree(nand->HostRoot(), &before->nand))
    {
      nand->ReopenHostFiles();
      return Load::Failed;
    }
  }
  match.before_join = std::move(before);
  if (RestoreLocal(system, match, match.origin, match.origin_nand, match.origin_frame) !=
      Restore::Done)
  {
    StopEmulation(system, "Couldn't restore this game's local boot");
    End("replay origin");
    return Load::Broken;
  }
  system.GetJitInterface().ClearSafe();
  match.fresh.reset();
  Orca::UX::Game().Css()->DisarmOwnPick();
  match.replay = std::move(download->replay);
  match.running = match.origin_frame - 1;
  match.join_in_play = false;
  match.loaded_time = Clock::now();
  match.replay_heartbeat = {};
  match.replaying = std::move(download);
  match.port->SetCatchingUp(true);
  Orca::UX::QueueApp::ResetTimeouts();
  Orca::UX::Game().Results().Reset();
  Orca::Events::NoteResync();
  Orca::UX::Game().Header().MemoryReplaced();
  Orca::UX::Search::JoinOver();
  *frame_out = match.origin_frame;
  return Load::Done;
}

void FinishReplay(Match& match)
{
  const Download& download = *match.replaying;
  const int frame = download.frame;
  if (!download.info.shared)
    DeleteStored(match, download.info);
  match.local_seat = Orca::Online::Seat();
  match.co_seats = Orca::Online::CoSeats();
  Orca::UX::SetLocalPadCount(match.co_seats.empty() ? 1 : 2);
  if (match.later_names && match.later_names->names_version > download.info.names_version)
    SetNames(match, *match.later_names);
  else
    SetNames(match, download.info);
  match.later_names.reset();
  match.log.clear();
  match.log_base = frame;
  ClearQueuedLocal(match);
  Orca::Net::Config config = SessionConfig();
  config.local_seat = match.local_seat;
  config.co_seats = match.co_seats;
  config.authority_seat = match.host_seat;
  config.start_frame = frame;
  std::array<Orca::Net::SeatPlan, Orca::Net::MAX_SEATS> plan{};
  plan[match.host_seat] = {0, Orca::Net::NEVER, 0};
  config.plan = plan;
  Orca::Online::SetSessionActive(true);
  match.take_over = {};
  match.session = std::make_unique<Orca::Net::Session>(config, SessionGame(match),
                                                       *Orca::Online::Transport());
  match.stall_budget.Clear();
  match.session->SetValuesHeld(match.names_version);
  SeedRoundTrips(match);
  match.running = frame - 1;
  match.stats_frame = -1;
  EndQueueForJoin(match);
  const auto [expected_mode, expected_flags] = RoomRules(true);
  Orca::UX::Game().Header().ExpectHeader(expected_mode, Orca::Online::Code(), expected_flags,
                                         TournamentRoom() ? -1 :
                                                            Orca::Online::KnownSetGames());
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: rebuilt replay frame {} locally in {:.0f} ms", frame,
                 MsSince(match.loaded_time));
  match.replaying.reset();
  match.before_join.reset();
}

bool RestoreBeforeJoin(Core::System& system, Match& match)
{
  auto before = std::move(match.before_join);
  if (!before || RestoreLocal(system, match, std::move(before->image), before->nand,
                              before->frame) != Restore::Done)
  {
    return false;
  }
  system.GetJitInterface().ClearSafe();
  match.running = before->frame - 1;
  match.local_seat = before->local_seat;
  match.co_seats = std::move(before->co_seats);
  Orca::UX::SetLocalPadCount(match.co_seats.empty() ? 1 : 2);
  match.loaded_time = before->loaded_time;
  match.replay = std::move(before->replay);
  match.replaying.reset();
  Orca::Events::NoteResync();
  Orca::UX::QueueApp::ResetTimeouts();
  Orca::UX::Game().Results().Reset();
  Orca::UX::Game().Header().MemoryReplaced();
  return true;
}

enum class ReplayStep { Running, Done, Failed };

ReplayStep AdvanceReplay(Core::System& system, Match& match, const FrameHook& on_frame)
{
  const bool leave = Orca::Status::Cap("leave") && Orca::Online::TakeLeaveRequest();
  const auto join = Orca::Status::Cap("join") ? Orca::Online::TakeJoinRequest() : std::nullopt;
  if (leave || (join && *join != Orca::Online::Code()))
  {
    if (!RestoreBeforeJoin(system, match))
    {
      StopEmulation(system, "Couldn't return to your own game");
      End("replay cancelled");
    }
    else if (join)
      JoinInPlay(match, *join);
    else
      Leave(match);
    return ReplayStep::Failed;
  }
  const int frame = match.running + 1;
  const int target = match.replaying->frame;
  if (MsSince(match.loaded_time) > 180000 || Orca::Online::RoomEnded() ||
      Orca::Online::HostLeftPending())
  {
    if (!RestoreBeforeJoin(system, match))
    {
      StopEmulation(system, "Couldn't return to your own game");
      End("replay failed");
      return ReplayStep::Failed;
    }
    if (Orca::Online::RoomEnded())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the room ended before the join: {}", Orca::Online::StatusLine());
      SetRoomEndedJoinError(match);
    }
    else if (Orca::Online::HostLeftPending())
    {
      match.join_error_code = "peer_left";
      match.join_error = "The host left during the join";
    }
    else
    {
      match.join_error_code = "network";
      match.join_error = "The replay stopped partway for a network reason";
    }
    FailJoin(system, match);
    return ReplayStep::Failed;
  }
  if (Clock::now() - match.replay_heartbeat >= std::chrono::seconds(1))
  {
    Orca::Net::Packet heartbeat;
    heartbeat.seat = Orca::Online::Seat();
    heartbeat.first_frame = target;
    heartbeat.current_frame = target;
    heartbeat.history_ack = target - 1;
    if (auto* transport = Orca::Online::Transport())
      transport->Send(heartbeat);
    match.replay_heartbeat = Clock::now();
  }
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      profile && profile->jit_clear_frame && frame == static_cast<int>(*profile->jit_clear_frame))
  {
    system.GetJitInterface().ClearSafe();
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: JIT cleared at replay frame {}", frame);
  }
  Orca::Net::ReplayFrame* const at = frame < target ? match.replay.At(frame) : nullptr;
  if (frame < target && !at)
  {
    ERROR_LOG_FMT(ROLLBACK, "Drop-in: the replay has no frame {} (frames {}-{})", frame,
                  match.replay.first_frame, target);
    if (!RestoreBeforeJoin(system, match))
    {
      StopEmulation(system, "Couldn't return to your own game");
      End("replay gap");
      return ReplayStep::Failed;
    }
    match.join_error_code = "room_mismatch";
    match.join_error = "The history is missing a frame";
    FailJoin(system, match);
    return ReplayStep::Failed;
  }
  Orca::Net::ReplayFrame& record = at ? *at : match.replay.boundary;
  {
    Orca::Net::ReplayScope scope(&record, true, true);
    ReplayFrameHook(system, match, frame, true, *record.ports, false, on_frame);
  }
  if (frame < target)
  {
    match.port->SetPads(frame, record.pads);
    match.running = frame;
    const int first = match.replay.first_frame;
    if (frame % 60 == 0)
    {
      Orca::Status::State(fmt::format(
          "joining {}", 50 + (target > first ? (frame - first) * 40 / (target - first) : 40)));
    }
    return ReplayStep::Running;
  }
  auto& memory = system.GetMemory();
  const u64 hash = RamChecksum({memory.GetRAM(), memory.GetRamSize()},
                              {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0});
  if (hash != match.replay.target_hash)
  {
    ReportDesync(system, "the drop-in replay's memory checksum didn't match the host's");
    if (!RestoreBeforeJoin(system, match))
    {
      StopEmulation(system, "Couldn't return to your own game");
      End("replay mismatch");
      return ReplayStep::Failed;
    }
    match.join_error_code = "room_mismatch";
    match.join_error = "The replay finished but the memory checksum doesn't match the target";
    FailJoin(system, match);
    return ReplayStep::Failed;
  }
  match.replay.frames.push_back(match.replay.boundary);
  FinishReplay(match);
  return ReplayStep::Done;
}

std::optional<int> StepReplayPlayer(Core::System& system, Match& match, const FrameHook& on_frame)
{
  const auto after_restore = [&system] {
    system.GetJitInterface().ClearSafe();
    Orca::Events::NoteResync();
    Orca::UX::QueueApp::ResetTimeouts();
    Orca::UX::Game().Results().Reset();
    Orca::UX::Game().Header().MemoryReplaced();
  };
  ReplayStream::PlayerHost host;
  host.restore_origin = [&] {
    if (RestoreLocal(system, match, match.origin, match.origin_nand, match.origin_frame) !=
        Restore::Done)
      return false;
    after_restore();
    return true;
  };
  host.restore = [&](MachineImage image, const std::vector<Orca::Net::NandEntry>& nand, int frame) {
    if (RestoreLocal(system, match, std::move(image), nand, frame) != Restore::Done)
      return false;
    after_restore();
    return true;
  };
  host.read_nand = [&system](std::vector<Orca::Net::NandEntry>* nand) {
    IOS::HLE::FS::HostFileSystem* fs = HostNand(system);
    if (!fs)
      return false;
    fs->CloseHostFiles();
    const bool ok = Orca::Net::ReadNandTree(fs->HostRoot(), nand);
    fs->ReopenHostFiles();
    return ok;
  };
  host.set_catching_up = [&match](bool catching) { match.port->SetCatchingUp(catching); };
  host.set_pads = [&match](int frame, const Orca::Net::Pads& pads) {
    match.port->SetPads(frame, pads);
  };
  host.stopping = [&system] { return Stopping(system); };
  host.stop = [&system](const std::string& message) { StopEmulation(system, message); };
  const std::optional<int> rewound = match.replay_play->Step(
      system, host, &match.running, match.origin_hash, match.origin_frame, on_frame);
  if (match.replay_play->Over())
  {
    match.replay_play.reset();
    End("replay over");
  }
  return rewound;
}

std::optional<int> JoinHost(Core::System& system, Match& match)
{
  JoinPump pump = JoinPump::Waiting;
  while (!Stopping(system))
  {
    if (Orca::Status::Cap("leave") && Orca::Online::TakeLeaveRequest())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: left before joining, at the app's request");
      Leave(match);
      return std::nullopt;
    }
    if (Orca::Status::Cap("join"))
    {
      if (const auto code = Orca::Online::TakeJoinRequest(); code && *code != Orca::Online::Code())
      {
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: joining room {} instead", *code);
        OSD::DiscardTypedMessage(OSD::MessageType::OrcaJoin);
        ResetDropIn(match);
        Orca::UX::SetEnd::Current().SelfLeftRoom(Orca::UX::SetEnd::NowMs());
        Orca::Online::ShutdownInBackground();
        Orca::Online::StartRoom(*code, true, !QueueOrSearch());
        match.boot_time = Clock::now();
        match.offered_time = match.boot_time;
        match.host_here = false;
        match.host_holding = false;
        match.last_percent = -1;
        match.join_status.clear();
        match.later_names.reset();
        Orca::Status::State("joining 0");
      }
    }
    pump = PumpJoin(match, &match.join_status);
    if (pump != JoinPump::Waiting)
      break;
    UpdateJoinCard(match, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (pump == JoinPump::Waiting)
    return std::nullopt;
  if (pump == JoinPump::Failed)
  {
    FailJoin(system, match);
    return std::nullopt;
  }
  int frame = -1;
  switch (LoadKeyframe(system, match, &frame))
  {
  case Load::Done:
    return frame;
  case Load::Failed:
    FailJoin(system, match);
    return std::nullopt;
  case Load::Broken:
    return std::nullopt;
  }
  return std::nullopt;
}

void Leave(Match& match)
{
  match.leave_chosen = true;
  if (std::exchange(match.opponent_no_show, false) &&
      VoidFirst({.queue_room = Orca::Online::RoomQueue() != "private",
                 .match_live = Orca::Online::MatchLive(),
                 .set_over = Orca::Online::SetOver(),
                 .room_ended = Orca::Online::RoomEnded(),
                 .from_peer = true}))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: leaving after the opponent's no-show: reporting the "
                             "match void first");
    Orca::Online::ReportPeerFault();
  }
  if (Orca::Online::RoomQueue() == "ranked" && Orca::Online::MatchLive())
    Orca::UX::SetEnd::Current().SelfLeft(false, Orca::UX::SetEnd::NowMs());
  else
    Orca::UX::SetEnd::Current().SelfLeftRoom(Orca::UX::SetEnd::NowMs());
  Orca::UX::Search::End();
  match.linger_until.reset();
  // Partial replays, local menus: a fight's session has no leaving by unplugging (LmSessionStep
  // never finishes one), so this player's leave ends the fight's session here, cut, and the room
  // is left below as outside a fight. The fight scene goes on alone, as after any abnormal end.
  if (LocalMenusOn() && !CanonicalBoot(match) && match.session)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: this player leaves the room inside fight {} at frame "
                             "{}: the fight's session ends here and the game is cut",
                   match.lm.fight, match.running + 1);
    LmEndFight(match, "this player left the room", false);
    match.lm.phase = Match::LocalMenus::Phase::Refused;
    match.lm.why = "this player left the room";
  }
  else if (!match.session)
  {
    // No session, but a counted game may still be open (local menus: the fight scene is over
    // and its result not yet read): its part is cut with the bound stored on the take.
    CutReplay(match, "this player left the room", "Leave (no session)");
  }
  if (match.joining && match.session && match.session->CatchingUp())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: left while catching up, frame {}", match.running);
    BecomeSolo(match, "left while catching up", nullptr);
    Orca::Status::Event("left");
    return;
  }
  if (match.joining && match.session)
  {
    if (!match.leave_requested)
    {
      match.leave_requested = true;
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: leaving at the app's request, frame {}", match.running);
      match.session->RequestLeave();
    }
    return;
  }
  if (match.joining)
  {
    BecomeSolo(match, "left before joining", nullptr, match.loaded_time == Clock::time_point{});
  }
  else
  {
    if (match.session)
    {
      // Partial replays: the host leaves its own room in the middle of a game: a cut.
      CutReplay(match, "this player left the room", "Leave (host)");
      GoSolo(match, "left", nullptr);
    }
    ResetDropIn(match);
    ReopenRoom(match);
  }
  Orca::Status::Event("left");
}

void JoinInPlay(Match& match, const std::string& code, bool keep_room)
{
  if (code == Orca::Online::Code() && match.joining)
    return;
  if (match.session)
  {
    // Partial replays: leaving a game in play for another room is a cut (nothing when no
    // counted game is open).
    CutReplay(match, "this player left to join another game", "JoinInPlay");
    GoSolo(match, "joining another game", nullptr);
  }
  ResetDropIn(match);
  ForgetRoom(match);
  match.linger_until.reset();
  const bool queued = QueueOrSearch();
  Orca::UX::Search::Matched(false);
  if (queued)
    Orca::UX::Search::JoinStarted();
  if (!keep_room)
  {
    Orca::UX::SetEnd::Current().SelfLeftRoom(Orca::UX::SetEnd::NowMs());
    Orca::Online::ShutdownInBackground();
    Orca::Online::StartRoom(code, true, !queued);
  }
  match.reopen_join = false;
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: joining room {} during play, frame {}", code, match.running + 1);
  match.joining = true;
  match.join_in_play = true;
  match.later_names.reset();
  match.boot_time = Clock::now();
  match.offered_time = match.boot_time;
  match.host_here = false;
  match.host_holding = false;
  match.joined = false;
  match.leave_requested = false;
  match.last_percent = -1;
  match.join_status.clear();
  Orca::Status::State("joining 0");
}

void HostInPlay(Match& match, const std::string& code)
{
  const bool alone = match.port && !match.session && !match.joining && !match.download &&
                     !match.job && !match.keyframe_wanted && match.waiting.empty() &&
                     match.plugging.empty() && match.seated.empty() && !match.port->CatchingUp() &&
                     !Orca::Online::DropInPending();
  if (!alone)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: can't host room {}: this game isn't alone", code);
    Orca::Status::Line("unsupported host");
    return;
  }
  Reseat(match);
  ResetDropIn(match);
  ForgetRoom(match);
  match.linger_until.reset();
  Orca::UX::SetEnd::Current().SelfLeftRoom(Orca::UX::SetEnd::NowMs());
  Orca::Online::ShutdownInBackground();
  Orca::Online::StartRoom(code, false, false);
  Orca::UX::Search::Matched(true);
  match.fresh_queue_armed = code != match.fresh_room;
  NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: hosting room {} from frame {}", code, match.running + 1);
}

bool MaybeRestoreQueueImage(Core::System& system, Match& match);

void TakeCommands(Core::System& system, Match& match)
{
  if (!Orca::Status::Cap("join") && !Orca::Status::Cap("leave") && !Orca::Status::Cap("host"))
    return;
  if (CanonicalBoot(match) || InTail(match))
    return;
  if (match.session &&
      (match.session->Resimulating() || match.session->CurrentFrame() != match.running + 1))
  {
    return;
  }
  if (match.joining && !match.join_in_play && !match.session)
    return;
  if (Orca::Status::Cap("leave") && Orca::Online::TakeLeaveRequest())
    Leave(match);
  const bool restored = MaybeRestoreQueueImage(system, match);
  if (match.finished || !match.port)
    return;
  const bool queue_css =
      Orca::Status::Cap("queue2") && (restored || Orca::UX::QueueApp::OnSoloCss());
  if (Orca::Status::Cap("join"))
  {
    if (const auto code = Orca::Online::TakeJoinRequest())
    {
      match.want_queue_image = queue_css && !match.session && !match.joining;
      JoinInPlay(match, *code);
    }
  }
  if (Orca::Status::Cap("host"))
  {
    if (const auto code = Orca::Online::TakeHostRequest())
    {
      match.want_queue_image = queue_css && !match.session && !match.joining;
      HostInPlay(match, *code);
    }
  }
}

void CaptureQueueImage(Core::System& system, Match& match)
{
  match.want_queue_image = false;
  match.ranked_fought = false;
  auto qi = std::make_unique<Match::QueueImage>();
  qi->frame = match.running + 1;
  qi->replay = match.replay;
  const auto start = Clock::now();
  if (!SnapshotRing::Capture(system, &qi->image, false))
  {
    ERROR_LOG_FMT(ROLLBACK, "Queue: capturing this player's own game failed");
    return;
  }
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
  {
    nand->CloseHostFiles();
    const bool ok = Orca::Net::ReadNandTree(nand->HostRoot(), &qi->nand);
    nand->ReopenHostFiles();
    if (!ok)
    {
      ERROR_LOG_FMT(ROLLBACK, "Queue: reading the NAND for this player's own game failed");
      return;
    }
  }
  qi->taken = Clock::now();
  u64 nand_bytes = 0;
  for (const Orca::Net::NandEntry& e : qi->nand)
    nand_bytes += e.data.size();
  NOTICE_LOG_FMT(ROLLBACK, "Queue: this player's own game kept at frame {} ({:.0f} ms, NAND {} "
                 "KB)",
                 match.running + 1, MsSince(start), nand_bytes / 1024);
  match.queue_image = std::move(qi);
}

bool InQueueRoom()
{
  return !Orca::Online::RoomEnded() && QueueMode(Orca::Online::RoomQueue()) !=
                                           Orca::Engine::Mode::None;
}

// From game set until the results screen is left.
bool PastGameSet(const Match& match)
{
  const TakeOver::Phase phase = match.take_over.At(match.running).phase;
  return phase == TakeOver::Phase::GameSet || phase == TakeOver::Phase::Between ||
         phase == TakeOver::Phase::Results ||
         (phase == TakeOver::Phase::SuddenDeath && Orca::UX::Tracker().DecidedGame());
}

// The other player left after game set: this player plays on to the results screen, and their own
// game comes back when it is left.
bool HoldsQueueImage(const Match& match)
{
  return match.queue_image && match.queue_image->armed && !match.session && !match.joining &&
         !match.leave_chosen && !InQueueRoom() && PastGameSet(match);
}

bool MaybeRestoreQueueImage(Core::System& system, Match& match)
{
  if (!match.leave_requested && !PastGameSet(match))
    match.leave_chosen = false;
  if (!match.queue_image)
    return false;
  Match::QueueImage& qi = *match.queue_image;
  if (!qi.armed && InQueueRoom() &&
      ((match.local_seat == 0 && !match.joining) || (match.joining && match.session)))
  {
    qi.armed = true;
    NOTICE_LOG_FMT(ROLLBACK, "Queue: in room {} ({})", Orca::Online::Code(),
                   Orca::Online::RoomQueue());
  }
  if (!Orca::UX::QueueApp::Active())
  {
    match.queue_image.reset();
    return false;
  }
  const bool holds = HoldsQueueImage(match);
  if (holds != std::exchange(match.queue_image_held, holds))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Queue: this player's own character select {} at frame {}",
                   holds ? "waits until the results screen is left: the room is gone after game set" :
                           "no longer waits for the results screen",
                   match.running + 1);
  }
  if (holds)
    return false;
  if (!qi.armed || match.session || match.joining || match.download || match.job ||
      match.linger_until || !match.waiting.empty() || !match.plugging.empty() || InQueueRoom() ||
      !match.port || match.port->CatchingUp())
  {
    return false;
  }
  std::unique_ptr<Match::QueueImage> image = std::move(match.queue_image);
  const auto start = Clock::now();
  const int frame = image->frame;
  switch (RestoreLocal(system, match, std::move(image->image), image->nand, frame))
  {
  case Restore::Done:
    break;
  case Restore::Failed:
    ERROR_LOG_FMT(ROLLBACK, "Queue: no session NAND to put this player's own game back into");
    return false;
  case Restore::Broken:
    StopEmulation(system, "Couldn't go back to your own game");
    Orca::Status::Error("internal", "Couldn't go back to your own game");
    End("queue image");
    return false;
  }
  match.fresh.reset();
  Orca::UX::Game().Css()->DisarmOwnPick();
  Orca::Events::NoteResync();
  Orca::UX::Game().Header().MemoryReplaced();
  Orca::UX::ResultsSave::Forget();
  match.log.clear();
  match.log_base = frame;
  match.running = frame - 1;
  match.replay = std::move(image->replay);
  ClearQueuedLocal(match);
  match.keyframe.reset();
  Reseat(match);
  if (match.tell_no_room)
  {
    match.tell_no_room = false;
    match.reopen_pending = Clock::now() + REOPEN_DELAY;
  }
  const bool mine = Orca::UX::QueueApp::TakeTimeoutWasMine();
  const bool fought = std::exchange(match.ranked_fought, false);
  const char* why = mine ? "the ready timer ran out on us" : fought ? "a ranked set was played" : "";
  Orca::UX::QueueApp::AfterRestore(!mine && !fought, why);
  NOTICE_LOG_FMT(ROLLBACK, "Queue: back on this player's own character select at frame {} in {:.0f} "
                 "ms ({:.1f} s after the room's game was kept){}",
                 frame, MsSince(start),
                 std::chrono::duration<double>(start - image->taken).count(),
                 *why ? fmt::format("; not ready ({})", why) : std::string());
  return true;
}

void TakeLobbyPickNow(Match& match)
{
  auto pick = Orca::UX::Game().Read().TakeLobbyPick();
  if (pick)
    match.lobby_pick.reset();
  else if (match.lobby_pick)
  {
    pick = std::exchange(match.lobby_pick, std::nullopt);
    if (!Orca::UX::Game().Read().PickStands(*pick))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Online menu: the {} pick that waited for a boundary is stale by "
                               "frame {} (the game went on from it): dropped",
                     Orca::UX::MenuEventText(*pick, true), match.running + 1);
      return;
    }
  }
  if (!pick)
    return;
  const char* const queue = *pick == Orca::UX::OnlinePick::Ranked ? "ranked" : "casual";
  if (match.session &&
      (match.session->Resimulating() || match.session->CurrentFrame() != match.running + 1))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: {} picked mid re-run, frame {}: at the next boundary",
                   queue, match.running + 1);
    match.lobby_pick = pick;
    return;
  }
  LobbyPickInputs in;
  in.joining = match.joining;
  in.local_seat = match.local_seat;
  in.queue_room = InQueueRoom();
  in.host_cap = Orca::Status::Cap("host");
  in.pick_cap = Orca::UX::PickSearchable(*pick);
  in.session = match.session != nullptr;
  in.session_idle = match.session && match.session->Idle();
  in.drop_in_friends =
      !match.waiting.empty() || !match.plugging.empty() || !match.seated.empty();
  in.arrival_pending = Orca::Online::ArrivalPending();
  in.keyframe_kept = match.keyframe || match.job || match.keyframe_wanted;
  const LobbyPickPlan plan = DecideLobbyPick(in);
  match.kept_pick.reset();
  match.friends_pick.reset();
  if (plan.drop_keyframe)
    ResetDropIn(match);
  switch (plan.step)
  {
  case LobbyPickStep::Ignore:
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: {} picked in a game that isn't this player's alone "
                             "({}): nothing to do here",
                   queue, match.joining ? "its host's" : "with friends");
    return;
  case LobbyPickStep::Announce:
    if (!plan.arm)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Online menu: {} picked with friends in room {}, which the page "
                               "can't search now (no pick-{}): staying with them, frame {}",
                     queue, Orca::Online::Code(), queue, match.running + 1);
      match.kept_pick = pick;
    }
    break;
  case LobbyPickStep::Leave:
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: {} picked with friends in room {}: leaving it for the "
                             "queue, frame {}{}",
                   queue, Orca::Online::Code(), match.running + 1,
                   in.arrival_pending ? " (a friend arriving)" : "");
    match.linger_until.reset();
    if (match.session)
      GoSolo(match, "left for the queue", nullptr);
    ResetDropIn(match);
    ReopenRoom(match);
    Core::DisplayMessage(*pick == Orca::UX::OnlinePick::Ranked ? "Left the lobby for Ranked" :
                                                                 "Left the lobby for Casual",
                         4000);
    Orca::Status::Event("left lobby");
    break;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Online menu: orca menu {}{}",
                 Orca::UX::MenuEventText(*pick, Orca::Status::Cap("host")),
                 plan.arm ? "" : " (unarmed)");
  Orca::UX::AnnounceOnlinePick(*pick, plan.arm);
}

void ComeHome(Match& match)
{
  if (match.local_seat == 0 || match.joining || match.session)
    return;
  HomeInputs in;
  in.local_seat = match.local_seat;
  in.joining = match.joining;
  in.session = match.session != nullptr;
  in.room_up = !Orca::Online::RoomEnded();
  in.solo_idle = SoloIdle(match);
  in.drop_in_pending = Orca::Online::DropInPending();
  in.on_menus = Orca::UX::Game().Read().OnTheMenus();
  in.queue_image = match.queue_image != nullptr;
  in.lingering = match.linger_until.has_value();
  if (!MayComeHome(in))
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: back to a game of its own on the menus (frame {}): a room of "
                           "its own opens",
                 match.running + 1);
  Reseat(match);
  ReopenRoom(match);
  const std::optional<Orca::UX::OnlinePick> pick = Orca::UX::Game().Read().CssPick();
  if (AnnounceHomePick(pick.has_value(), Orca::Status::Cap("host"),
                       Orca::UX::QueueApp::Active() ||
                           Orca::UX::Search::Current() != Orca::UX::Search::State::None))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: home on the {} character select: orca menu {}",
                   *pick == Orca::UX::OnlinePick::Ranked ? "ranked" : "casual",
                   Orca::UX::MenuEventText(*pick, true));
    Orca::UX::AnnounceOnlinePick(*pick);
  }
}

void ArmKeptPick(Match& match)
{
  if (!match.kept_pick || (match.session && match.session->Resimulating()))
    return;
  KeptPickInputs in;
  in.stands = Orca::UX::Game().Read().PickStands(*match.kept_pick);
  in.alone = match.local_seat == 0 && !match.joining && match.seated.empty() &&
             AloneAt(match.running + 1, SoloIdle(match), Orca::Online::DropInPending(),
                     match.keyframe ? std::optional(match.keyframe->frame) : std::nullopt);
  in.queue_or_search = Orca::UX::QueueApp::Active() ||
                       Orca::UX::Search::Current() != Orca::UX::Search::State::None;
  const Orca::UX::OnlinePick pick = *match.kept_pick;
  const char* const queue = pick == Orca::UX::OnlinePick::Ranked ? "ranked" : "casual";
  switch (DecideKeptPick(in))
  {
  case KeptPickStep::Wait:
    return;
  case KeptPickStep::Drop:
    match.kept_pick.reset();
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: the {} pick kept with friends is over by frame {}: "
                             "dropped",
                   queue, match.running + 1);
    return;
  case KeptPickStep::Arm:
    match.kept_pick.reset();
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: the {} pick kept with friends, alone now (frame {}): "
                             "orca menu {}",
                   queue, match.running + 1,
                   Orca::UX::MenuEventText(pick, Orca::Status::Cap("host")));
    Orca::UX::AnnounceOnlinePick(pick);
    return;
  }
}

void RearmFriendsPick(Match& match)
{
  if (!match.friends_pick || (match.session && match.session->Resimulating()))
    return;
  if (!match.seated.empty())
    match.friends_pick_played = true;
  FriendsPickInputs in;
  in.played = match.friends_pick_played;
  in.alone = match.local_seat == 0 && !match.joining && match.seated.empty() &&
             AloneAt(match.running + 1, SoloIdle(match), Orca::Online::DropInPending(),
                     match.keyframe ? std::optional(match.keyframe->frame) : std::nullopt);
  in.on_pick_select = Orca::UX::Game().Read().CssPick() == match.friends_pick;
  in.host_cap = Orca::Status::Cap("host") && Orca::UX::PickSearchable(*match.friends_pick);
  in.queue_or_search = QueueOrSearch();
  in.elsewhere = match.joining || match.local_seat != 0;
  const Orca::UX::OnlinePick pick = *match.friends_pick;
  const char* const queue = pick == Orca::UX::OnlinePick::Ranked ? "ranked" : "casual";
  switch (DecideFriendsPick(in))
  {
  case FriendsPickStep::Wait:
    return;
  case FriendsPickStep::Drop:
    match.friends_pick.reset();
    return;
  case FriendsPickStep::Arm:
    match.friends_pick.reset();
    NOTICE_LOG_FMT(ROLLBACK, "Queue: the friends are gone and this game is alone again on the {} "
                             "character select (frame {}): orca menu {}",
                   queue, match.running + 1,
                   Orca::UX::MenuEventText(pick, Orca::Status::Cap("host")));
    Orca::UX::AnnounceOnlinePick(pick);
    return;
  }
}

void TellNoRoom(Match& match)
{
  // Kept while held: a room of its own opens after the restore.
  if (!match.tell_no_room || Orca::Online::RoomsLeaving() || HoldsQueueImage(match))
    return;
  match.tell_no_room = false;
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: no room of its own on port {}", Orca::Online::SeatPort(match.local_seat) + 1);
  Orca::Status::State("no-room");
}

void LeaveOnMismatch(Match& match)
{
  if (match.session && match.session->Resimulating())
    return;
  const auto why = Orca::UX::Game().Header().TakeMismatch();
  if (!why)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Online rules: leaving room {}: {}", Orca::Online::Code(), *why);
  Orca::Online::SetLeaveReason(*why);
  Orca::Status::Report(*why, "That match couldn't start");
  Leave(match);
}

void AddName(Match& match, Orca::Net::KeyframeInfo::Name name)
{
  auto& history = match.port_names[name.seat];
  if (!history.empty() && history.back().from >= name.from)
    history.pop_back();
  history.push_back(std::move(name));
  if (history.size() > 4)
    history.erase(history.begin());
  ++match.names_version;
}

std::vector<Orca::Net::KeyframeInfo::Name> AllNames(const Match& match)
{
  std::vector<Orca::Net::KeyframeInfo::Name> all;
  for (const auto& [seat, history] : match.port_names)
    all.insert(all.end(), history.begin(), history.end());
  return all;
}

void SetNames(Match& match, const Orca::Net::KeyframeInfo& from_host)
{
  match.port_names.clear();
  std::vector<Orca::Net::KeyframeInfo::Name> sorted = from_host.names;
  std::stable_sort(sorted.begin(), sorted.end(),
                   [](const auto& a, const auto& b) { return a.from < b.from; });
  for (auto& name : sorted)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port {} is {} from frame {}{}", Orca::Online::SeatPort(name.seat) + 1, name.name,
                   name.from, name.controls.empty() ? "" : ", with their own controls");
    match.port_names[name.seat].push_back(std::move(name));
  }
  match.names_version = from_host.names_version;
  if (match.session)
    match.session->SetValuesHeld(match.names_version);
}

const Orca::Net::KeyframeInfo::Name* EntryAt(const Match& match, int seat, int frame)
{
  const auto it = match.port_names.find(seat);
  if (it == match.port_names.end())
    return nullptr;
  for (auto entry = it->second.rbegin(); entry != it->second.rend(); ++entry)
  {
    if (frame >= entry->from)
      return &*entry;
  }
  return nullptr;
}

std::string SeatShownName(const Match& match, int seat)
{
  if (const Orca::Net::KeyframeInfo::Name* entry = EntryAt(match, seat, match.running + 1);
      entry && !entry->name.empty())
  {
    return entry->name;
  }
  return Orca::Online::SeatName(seat);
}

std::string HostShownName(const Match& match)
{
  if (!match.host_name.empty() && match.host_name != "your friend")
    return match.host_name;
  return SeatShownName(match, match.host_seat);
}

void RefreshCoValues(Match& match, int frame)
{
  for (const int seat : match.co_seats)
  {
    if (!IsLocal(match, seat))
      continue;
    const auto* now = EntryAt(match, seat, frame);
    std::string name = Orca::Online::SeatName(seat);
    if (name.empty() && now)
      name = now->name;
    if (now ? now->name != name || !now->controls.empty() || !now->queue.empty() : !name.empty())
      AddName(match, {seat, frame, std::move(name), {}, {}});
  }
}

void RefreshOwnValues(Match& match, int frame)
{
  RefreshCoValues(match, frame);
  const Orca::Net::KeyframeInfo::Name* now = EntryAt(match, match.local_seat, frame);
  std::string own = Orca::Online::Seat() == match.local_seat ?
                        Orca::Online::SeatName(match.local_seat) :
                        std::string();
  if (own.empty() && now)
    own = now->name;
  std::vector<u8> controls = Orca::Events::OwnControls();
  std::vector<u8> queue = Orca::Events::OwnQueue();
  if (now ? now->name == own && now->controls == controls && now->queue == queue :
            own.empty() && controls.empty() && queue.empty())
  {
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port {} is {} from frame {}{}", Orca::Online::SeatPort(match.local_seat) + 1, own,
                 frame, controls.empty() ? "" : ", with their own controls");
  AddName(match, {match.local_seat, frame, std::move(own), std::move(controls), std::move(queue)});
}

std::vector<Orca::Events::PortInfo> PortsAt(Match& match, int frame)
{
  if (CanonicalBoot(match))
    return {Orca::Events::PortInfo{Orca::Online::SeatPort(0), "", false, {}, {}}};
  // (Local menus: the joiner too keeps its own name and controls; no host's keyframe brings them.)
  if ((!match.joining || LocalMenusOn()) && !match.session &&
      Orca::Online::Seat() == match.local_seat)
  {
    const Orca::Net::KeyframeInfo::Name* now = EntryAt(match, match.local_seat, frame);
    std::string own = Orca::Online::SeatName(match.local_seat);
    if (own.empty() && now)
      own = now->name;
    std::vector<u8> controls = Orca::Events::OwnControls();
    if (now ? now->name != own || now->controls != controls : !own.empty() || !controls.empty())
    {
      std::vector<u8> queue = now ? now->queue : std::vector<u8>{};
      AddName(match,
              {match.local_seat, frame, std::move(own), std::move(controls), std::move(queue)});
    }
  }
  if (!match.joining && !match.session)
    RefreshCoValues(match, frame);
  const auto port = [&](int seat) {
    Orca::Events::PortInfo info{Orca::Online::SeatPort(seat), "", !IsLocal(match, seat), {}};
    if (const Orca::Net::KeyframeInfo::Name* entry = EntryAt(match, seat, frame))
    {
      info.name = entry->name;
      info.controls = entry->controls;
      info.queue = entry->queue;
    }
    return info;
  };
  std::vector<Orca::Events::PortInfo> ports;
  if (!match.session)
  {
    if (LocalMenusOn() && match.lm.peer_seat >= 0)
    {
      // Local menus: the other player's port is plugged in outside fights too (the game will not
      // start a fight with one player), in seat order as a session lists them, so the list does
      // not change when a fight's session starts or ends.
      std::vector<int> seats{match.local_seat, match.lm.peer_seat};
      seats.insert(seats.end(), match.co_seats.begin(), match.co_seats.end());
      std::ranges::sort(seats);
      for (const int seat : seats)
        ports.push_back(port(seat));
      return ports;
    }
    ports.push_back(port(match.local_seat));
    for (const int seat : match.co_seats)
      ports.push_back(port(seat));
    return ports;
  }
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (match.session->Plugged(seat, frame))
      ports.push_back(port(seat));
  }
  return ports;
}

void PerfBoundary(const Match& match)
{
  Orca::Perf::Boundary boundary;
  boundary.first_run = !Rollback::IsResimulating();
  boundary.excluded = !match.started || match.finished || match.stale ||
                      match.replaying != nullptr || CanonicalBoot(match) || InTail(match) ||
                      Unseen(match) || (match.port && match.port->CatchingUp()) ||
                      Core::GetIsThrottlerTempDisabled();
  boundary.hidden = !Orca::UX::HostVisible();
  boundary.held = LastFrameHeldMs() > 0;
  boundary.held_frames = LastFrameHeldFrames();
  if (match.session)
  {
    for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
    {
      if (!IsLocal(match, seat) && match.session->LeadOf(seat) == seat &&
          match.session->Plugged(seat, match.running))
        ++boundary.peers;
    }
    boundary.rerun_total = static_cast<u64>(match.session->GetStats().resimulated_frames);
  }
  boundary.paused_total = std::chrono::nanoseconds(s_paused_total_ns.load());
  Orca::Perf::OnBoundary(boundary);
}

void PublishStats(Match& match)
{
  if (match.session && match.session->Resimulating())
    return;
  const Orca::Net::Stats stats = match.session ? match.session->GetStats() : Orca::Net::Stats{};
  int peers = 0;
  if (match.session)
  {
    for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
    {
      if (!IsLocal(match, seat) && match.session->LeadOf(seat) == seat &&
          match.session->Plugged(seat, match.running))
        ++peers;
    }
  }
  Orca::Events::LinkStats link;
  link.online = peers > 0;
  link.delay = stats.delay;
  link.deepest_rollback = match.stats_rbmax;
  link.stalls = stats.stalls;
  link.hitches = stats.hitches;
  link.peer_hitches = stats.peer_hitches;
  link.round_trip_ms = Orca::Online::RoundTripMs();
  link.confirmed_frame = stats.confirmed_frame;
  const Orca::Net::DirectSummary direct = Orca::Online::Direct();
  link.transport = direct.transport;
  link.link_rtt_ms = direct.rtt_ms;
  if (match.session)
  {
    const int mine = stats.rtt_median >= 0 ? stats.rtt_median : link.round_trip_ms;
    for (int seat = 0; seat < Orca::Net::MAX_SEATS && seat < 4; ++seat)
    {
      const int lead = match.session->LeadOf(seat);
      if (IsLocal(match, seat) || lead < 0 || lead >= Orca::Net::MAX_SEATS ||
          !match.session->Plugged(lead, match.running))
        continue;
      const std::optional<int> theirs = match.session->PeerRoundTrip(lead);
      int via_room = -1;
      if (mine >= 0)
        via_room = mine + (theirs ? *theirs : 0);
      else if (theirs)
        via_room = *theirs;
      const int direct_ms = direct.seat_rtt_ms[lead];
      const int ms = direct_ms >= 0 && via_room >= 0 ? std::min(direct_ms, via_room) :
                                                       std::max(direct_ms, via_room);
      link.seat_lamp_ms[seat] = std::max(ms, 0);
      link.lamp_ms = std::max(link.lamp_ms, ms);
    }
  }

  const auto now = Clock::now();
  match.stats_time += TakePausedTime();
  if (match.stats_frame < 0)
  {
    match.stats_time = now;
    match.stats_frame = match.running;
    match.stats_held = 0;
    match.stats_last = stats;
    match.stats_input = Orca::Events::GetInputAge();
  }
  const double seconds = std::chrono::duration<double>(now - match.stats_time).count();
  const bool reset = stats.rollbacks < match.stats_last.rollbacks ||
                     stats.stalls < match.stats_last.stalls;
  const Orca::Net::Stats& last = reset ? Orca::Net::Stats{} : match.stats_last;
  if (seconds > 0)
    link.rollbacks_per_second = (stats.rollbacks - last.rollbacks) / seconds;
  Orca::Events::PublishLinkStats(link);
  if (seconds < 1.0)
    return;
  picojson::object o;
  const auto num = [&o](const char* key, double value) { o[key] = picojson::value(value); };
  num("f", match.running);
  num("seat", match.local_seat);
  num("peers", peers);
  num("ping", link.round_trip_ms);
  num("pmed", stats.rtt_median);
  num("fpmed", stats.peer_rtt_median);
  num("delay", stats.delay);
  num("rb", stats.rollbacks - last.rollbacks);
  num("rbf", stats.resimulated_frames - last.resimulated_frames);
  num("rbmax", match.stats_rbmax);
  num("st", stats.stalls - last.stalls);
  num("stms", std::round(match.stats_stall_ms));
  num("ds", s_desyncs);
  num("late", stats.late_seats);
  num("fps",
      std::round((match.running - match.stats_frame + match.stats_held) / seconds * 10) / 10);
  num("hi", stats.hitches);
  num("phi", stats.peer_hitches);
  num("hil", stats.load_hitches);
  num("tx", link.transport);
  num("lrtt", link.link_rtt_ms);
  const Orca::Events::InputAge input = Orca::Events::GetInputAge();
  const Orca::Events::InputAge& input_last =
      input.frames < match.stats_input.frames ? Orca::Events::InputAge{} : match.stats_input;
  const u64 input_changes = input.changes - input_last.changes;
  const u64 input_frames = input.frames - input_last.frames;
  num("pa", input_changes > 0 ?
                std::round((input.age_ms - input_last.age_ms) / input_changes * 10) / 10 :
                -1);
  num("rpf", input_frames > 0 ?
                 std::round(double(input.reports - input_last.reports) / input_frames * 10) / 10 :
                 -1);
  if (!match.co_seats.empty())
    num("local", 1 + std::ranges::count_if(match.co_seats,
        [&](int seat) { return IsLocal(match, seat); }));
  Orca::Status::Stats(picojson::value(o).serialize());
  match.stats_time = now;
  match.stats_frame = match.running;
  match.stats_held = 0;
  match.stats_last = stats;
  match.stats_input = input;
  match.stats_rbmax = 0;
  match.stats_stall_ms = 0;
}

void Linger(Match& match)
{
  if (!match.linger_until)
    return;
  if (Orca::Online::SetOver())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the verdict came (set over): done waiting");
    match.linger_until.reset();
    return;
  }
  const bool over = Orca::Online::RoomEnded();
  if (!over && Clock::now() < *match.linger_until)
  {
    Orca::Online::KeepAlive();
    return;
  }
  match.linger_until.reset();
  if (VoidFirst({.queue_room = Orca::Online::RoomQueue() != "private",
                 .match_live = Orca::Online::MatchLive(),
                 .set_over = Orca::Online::SetOver(),
                 .room_ended = over,
                 .waited_out = true}))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Matchmaking: no verdict in {} s with the set still open: reporting "
                   "it void before leaving",
                   VERDICT_WAIT.count());
    Orca::Online::ReportPeerFault();
  }
  Orca::UX::SetEnd::Current().NoVerdict(Orca::UX::SetEnd::NowMs());
  if (match.local_seat != 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: done waiting in the room ({})",
                   over ? Orca::Online::RoomErrorCode() : "no verdict in time");
    if (over && Orca::Online::RoomErrorCode() == "match-over")
      Orca::Status::Event("host-left match-over");
    Reseat(match);
    ReopenRoom(match);
    return;
  }
  if (!over)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: no verdict in {} s: a room of this game's own",
                   VERDICT_WAIT.count());
    ResetDropIn(match);
    ReopenRoom(match);
  }
}

constexpr auto TOURNAMENT_CLOSE_GUEST = std::chrono::seconds(8);
constexpr auto TOURNAMENT_CLOSE_HOST = std::chrono::seconds(10);

void CloseAfterTournamentSet(Core::System& system, Match& match)
{
  if (!match.tournament_close_at || Clock::now() < *match.tournament_close_at)
    return;
  match.tournament_close_at.reset();
  NOTICE_LOG_FMT(ROLLBACK, "Tournament mode: the set is over, closing the game");
  StopEmulation(system, "The set is over");
  End("tournament set over");
}

// SetEnd's messages say that the other player left, and what comes of it: nothing else does then.
bool LeaveIsSaid(const std::string& instead_of)
{
  if (!Orca::UX::SetEnd::Current().CoversLeave(Orca::UX::SetEnd::NowMs()))
    return false;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: not shown, the messages of the leave say it: '{}'",
                 instead_of);
  return true;
}

// Results ConfirmResults has reported so far (End() and CutReplay log whether a call made one).
u64 s_results_confirmed = 0;

// Which of the frames ConfirmResults reads next may decide a game at game set.
Orca::UX::EarlyGate EarlyGateNow(const Match& match);

// A ranked set is over (its last game's results screen).
void NoteSetEnd(Match& match, int number, int set_done, int set_winner)
{
  NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the set ended with game {}: {}", number,
                 set_done == 1 ? fmt::format("port {} won", set_winner + 1) : std::string("void"));
  if (TournamentRoom() && !match.tournament_close_at)
  {
    match.tournament_close_at =
        Clock::now() + (match.local_seat == 0 ? TOURNAMENT_CLOSE_HOST : TOURNAMENT_CLOSE_GUEST);
  }
}

// What came later of the games that were reported at game set: never a second report.
void DecidedLater(Match& match)
{
  using Kind = Orca::UX::ResultsTracker::DecidedLater::Kind;
  for (auto& later : Orca::UX::Tracker().TakeDecidedLater())
  {
    if (match.decided_start >= 0)
      later.game.start = match.decided_start;
    if (later.kind == Kind::FightLeft)
    {
      // Also with no room left: the replay code holds the room the game was played in.
      Orca::UX::ReplayCapture::GameEnded(later.game);
      continue;
    }
    if (later.set_done)
      NoteSetEnd(match, later.game.number, later.set_done, later.set_winner);
    Orca::Online::ReportSetEnd(later.game.start, later.set_done, later.set_winner);
    match.decided_start = -1;
    if (match.replay_out)
      match.replay_out->SendPacked();
  }
}

void ConfirmResults(Match& match)
{
  if (!match.started || match.finished || !match.port)
    return;
  int confirmed = match.running;
  int plug = INT32_MAX;
  if (match.session)
  {
    if (match.session->Resimulating())
      return;
    // Not a frame a rollback has still to run again, either.
    confirmed = std::min(confirmed, match.session->FinalFrame());
    // Replay trace item 6: every seat's pad for each newly confirmed session frame.
    if (Orca::UX::ReplayCapture::Tracing())
    {
      static const Orca::Net::Session* s_traced_session = nullptr;
      static int s_traced_through = -1;
      if (s_traced_session != match.session.get())
      {
        s_traced_session = match.session.get();
        s_traced_through = -1;
        Orca::UX::ReplayCapture::Trace(fmt::format(
            "CS a session's confirmed inputs start (running frame {}, local seat {})",
            match.running, match.session->LocalSeat()));
      }
      const int through = match.session->ConfirmedFrame();
      for (int f = std::max(s_traced_through + 1, through - 600); f <= through; ++f)
      {
        if (f < 0)
          continue;
        const Orca::Net::Pads pads = match.session->TracePads(f);
        std::string line = fmt::format("C frame={}", f);
        for (int seat = 0; seat < 4 && seat < Orca::Net::MAX_SEATS; ++seat)
        {
          line += fmt::format(" s{}={}", seat + 1,
                              Orca::UX::ReplayCapture::TraceHex(pads[seat].data(),
                                                                pads[seat].size()));
        }
        Orca::UX::ReplayCapture::Trace(line);
      }
      s_traced_through = std::max(s_traced_through, through);
    }
    int plugged = 0, latest = -1;
    for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
    {
      const Orca::Net::SeatPlan& plan = match.session->Plan()[seat];
      if (plan.plug_from == Orca::Net::NEVER || plan.unplug_from != Orca::Net::NEVER)
        continue;
      ++plugged;
      latest = std::max(latest, plan.plug_from);
    }
    if (plugged >= (Orca::Online::RoomDoubles() ? Orca::Net::MAX_SEATS : 2))
      plug = latest;
  }
  // Local menus: there is a session only inside a fight, and a fight's start (its scene's entry)
  // and its result (the results screen) are both read outside it. Runs 100507 and before: with
  // "no session = nobody plugged" no game start and no result was ever reported. With the other
  // player in the room every fight counts; alone, none does.
  const bool lm_report = LocalMenusOn() && !CanonicalBoot(match);
  if (lm_report && !match.session)
    plug = match.lm.peer_seat >= 0 ? -1 : INT32_MAX;
  Orca::UX::QueueApp::ConfirmTimeout(confirmed, match.local_seat);
  if (const auto no_show = Orca::UX::Game().Results().ConfirmNoShow(confirmed))
  {
    const bool mine = *no_show == match.local_seat;
    NOTICE_LOG_FMT(ROLLBACK, "Online rules: port {} didn't pick a character in time{}",
                   *no_show + 1, mine ? ": leaving the set" : "");
    if (mine && Orca::Online::RoomQueue() == "ranked" && plug != INT32_MAX)
    {
      Orca::Online::SetLeaveReason("no-show");
      Orca::UX::SetEnd::Current().SelfLeft(true, Orca::UX::SetEnd::NowMs());
      Orca::Online::RequestLeave();
    }
    else if (!mine)
    {
      match.opponent_no_show = Orca::Online::RoomQueue() == "ranked";
      Core::DisplayMessage("Your opponent didn't pick a character in time", 6000);
    }
  }
  // During-a-frame events: a frame counts only once it can't be run again. Before the tracker's
  // Confirm, so that a press goes to its own game and not to the next one.
  Orca::UX::ResultsSave::Settle(match.session ? match.session->FinalFrame() : match.running + 1);
  std::vector<int> starts;
  Orca::UX::Tracker().SetEarlyGate(EarlyGateNow(match));
  std::vector<Orca::Engine::GameResult> results =
      Orca::UX::Game().Results().Confirm(confirmed, plug, &starts);
  if (match.joining && match.leave_requested)
    starts.clear();
  // Local menus: a game is named to the server by its start, and each PC's own frame count is
  // not the other's. The number agreed at the fight's entry stands in (a ranked game's record
  // already carries it; this covers the games read from the results screen alone).
  if (lm_report && match.lm.report_id != 0 && (!starts.empty() || !results.empty()))
  {
    const int id = static_cast<int>(match.lm.report_id);
    for (int& start : starts)
    {
      if (start != id)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: a game's start is reported as the agreed number {} "
                                 "(this PC's own frame was {})",
                       id, start);
        start = id;
      }
    }
    for (Orca::Engine::GameResult& r : results)
    {
      if (r.start != id)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: a game's result is reported with the agreed start "
                                 "{} (this PC's own was {}{})",
                       id, r.start, r.from_set_block ? "; WARNING: from the set record, which "
                                                       "should carry the agreed number" :
                                                       "");
        r.start = id;
      }
      // Decided at game set: a frame of the session, the same number on both PCs already.
      if (r.early)
        continue;
      if (!r.from_set_block && match.lm.report_end != 0 && r.frame != match.lm.report_end)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: a game's result is reported with the fight's last "
                                 "frame {} (this PC's results screen came up at its own frame {})",
                       match.lm.report_end, r.frame);
        r.frame = match.lm.report_end;
      }
      else if (!r.from_set_block && match.lm.report_end == 0)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: a game's result keeps this PC's own end "
                                 "frame {} (the fight's last frame was not kept)",
                       r.frame);
      }
    }
  }
  else if (lm_report && (!starts.empty() || !results.empty()))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: {} game start(s) and {} result(s) are reported "
                             "with this PC's own frame numbers (no agreed number for the fight)",
                   starts.size(), results.size());
  }
  // A friends' room has no verdicts: the overlay's messages after a leave go by these results.
  const bool friends = Orca::Online::RoomQueue() == "private" && !Orca::Online::RoomDoubles() &&
                       !TournamentRoom();
  if (friends && !starts.empty())
    Orca::UX::SetEnd::Current().FriendsGameBegan(Orca::UX::SetEnd::NowMs());
  for (const int start : starts)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: a game began (the fight from frame {})", start);
    Orca::Online::ReportGameStart(start);
    Orca::UX::ReplayCapture::GameBegan(start);
  }
  if (!starts.empty() || !results.empty())
    Orca::UX::SetEnd::Current().GameBegan(Orca::UX::SetEnd::NowMs());
  for (const Orca::Engine::GameResult& r : results)
  {
    const auto report = Orca::Net::FromGameResult(r, Orca::Online::RoomDoubles() ?
        std::optional(Orca::Online::RoomTeams()) : std::nullopt);
    if (r.set_done)
      NoteSetEnd(match, r.number, r.set_done, r.set_winner);
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: a game ended at frame {}{}: {}{}", r.frame,
                   r.early ? " (decided at game set)" : "",
                   report.kind == Orca::Net::GameReport::Kind::Win ?
                       fmt::format("port {} won, {}", r.winner_port + 1, report.detail) :
                   report.kind == Orca::Net::GameReport::Kind::Draw ?
                       fmt::format("a draw, {}", report.detail) :
                       fmt::format("void ({})", report.why),
                   r.early ? "; report queued" : "");
    Orca::Online::ReportGame(report);
    if (friends)
    {
      using Outcome = Orca::UX::SetEnd::Outcome;
      const bool mine = Orca::Online::PortSeat(r.winner_port) == match.local_seat;
      Orca::UX::SetEnd::Current().FriendsGameOver(
          report.kind == Orca::Net::GameReport::Kind::Win  ? (mine ? Outcome::Won : Outcome::Lost) :
          report.kind == Orca::Net::GameReport::Kind::Draw ? Outcome::Draw :
                                                             Outcome::Void,
          Orca::UX::SetEnd::NowMs());
    }
    ++s_results_confirmed;
    if (r.early)
    {
      match.decided_start = r.start;
      Orca::UX::ReplayCapture::GameDecided(r);
    }
    else if (Orca::Online::InRoom())
      Orca::UX::ReplayCapture::GameEnded(r);
    else
      Orca::UX::ReplayCapture::GameEndedWithoutRoom(r);
    if (match.replay_out)
      match.replay_out->SendPacked();
  }
  // Back on the menus: no game to win, and the last one's result is old.
  if (friends && Orca::UX::Game().Results().LatestScene() == Orca::Engine::SceneKind::Other)
    Orca::UX::SetEnd::Current().FriendsNoGame();
  DecidedLater(match);
}

// Shared menus: what the session's seat plan says of the counted game that began at frame `start`.
// A seat is the game's when it was plugged before the start and not unplugged by then (a friend
// who dropped in mid-fight never was). The game goes on as a counted game while as many seats
// are plugged as ConfirmResults asks for (all four in doubles, else two): `stop_frame` is the
// unplug frame that leaves fewer (NEVER while the game is still counted).
struct SeatLoss
{
  int in_game = 0;
  int needed = 0;
  int lost = 0;
  int stop_frame = Orca::Net::NEVER;
  std::array<bool, Orca::Net::MAX_SEATS> of_game{};
};

SeatLoss GameSeatLoss(const Match& match, int start)
{
  SeatLoss loss;
  loss.needed = Orca::Online::RoomDoubles() ? Orca::Net::MAX_SEATS : 2;
  std::vector<int> unplugs;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    const Orca::Net::SeatPlan& plan = match.session->Plan()[seat];
    if (plan.plug_from == Orca::Net::NEVER || plan.plug_from >= start || plan.unplug_from <= start)
      continue;
    loss.of_game[seat] = true;
    ++loss.in_game;
    if (plan.unplug_from != Orca::Net::NEVER)
      unplugs.push_back(plan.unplug_from);
  }
  std::sort(unplugs.begin(), unplugs.end());
  loss.lost = static_cast<int>(unplugs.size());
  const int spare = std::max(loss.in_game - loss.needed, 0);
  if (loss.lost > spare)
    loss.stop_frame = unplugs[spare];
  return loss;
}

int ReplayBound(const Match& match)
{
  int bound = std::min(match.running + 1, match.session->FinalFrame());
  // Local menus: a fight's session never unplugs a player; it ends.
  if (LocalMenusOn() && !CanonicalBoot(match))
    return bound;
  // The frame the open game stopped being a counted game at: a player of it was unplugged (left,
  // dropped, stalled) and too few are left. The frames from there on were played without them.
  const auto open = Orca::UX::Tracker().OpenGameStart();
  if (!open)
    return bound;
  return std::min(bound, GameSeatLoss(match, open->start).stop_frame);
}

Orca::UX::EarlyGate EarlyGateNow(const Match& match)
{
  Orca::UX::EarlyGate gate;
  if (!match.session)
    return gate;
  gate.session = true;
  gate.final_frame = match.session->FinalFrame();
  gate.seats_plugged = true;
  // Local menus: a fight's session never unplugs a player; it ends.
  if (LocalMenusOn() && !CanonicalBoot(match))
    return gate;
  if (const auto open = Orca::UX::Tracker().OpenGameStart())
  {
    const SeatLoss loss = GameSeatLoss(match, open->start);
    gate.seats_plugged = loss.in_game >= loss.needed;
    if (loss.stop_frame != Orca::Net::NEVER)
      gate.stop_frame = loss.stop_frame;
  }
  return gate;
}

int OpenGameFrame(const Match& match, bool* open_out)
{
  const auto open = Orca::UX::Tracker().OpenGameStart();
  *open_out = open.has_value();
  if (!open)
    return -1;
  // Local menus, a ranked set: the set record's start is the number both PCs agreed on, not a
  // frame of this PC. The fight's session start is (the recording runs through it).
  if (open->from_set && LocalMenusOn() && !CanonicalBoot(match))
    return match.lm.session_first;
  return open->start;
}

void CutReplay(Match& match, const char* why, const char* caller, bool sync)
{
  namespace Capture = Orca::UX::ReplayCapture;
  Capture::PartialCut cut;
  cut.why = why;
  cut.caller = caller;
  cut.sync = sync;
  cut.running = match.running;
  cut.had_session = match.session != nullptr;
  const auto skipped = [&](const char* reason) {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: partial skipped ({}): why '{}', caller {}, match "
                             "frame {}, session existed {}",
                   reason, why, caller, match.running, cut.had_session ? 1 : 0);
  };
  if (!match.started || match.finished || !match.port)
  {
    skipped("no counted game: the match is not running");
    return;
  }
  if (Capture::PlaybackNow())
  {
    skipped("playback: this game plays a replay");
    return;
  }
  if (match.replay_play || match.replaying || Orca::Online::Watching())
  {
    skipped(match.replay_play || Orca::Online::Watching() ? "playback: this game is spectating" :
                                                            "playback: a join's replay is running");
    return;
  }
  if (match.joining && !match.joined && !LocalMenusOn())
  {
    skipped("no counted game: this player had not joined the game yet");
    return;
  }
  const u64 results_before = s_results_confirmed;
  ConfirmResults(match);
  const bool result_made = s_results_confirmed != results_before;
  if (Orca::UX::Tracker().DecidedGame())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: not cut: the game was decided at game set ({}, {})",
                   caller, why);
    return;
  }
  if (match.session)
    cut.bound = ReplayBound(match);
  const bool lm = LocalMenusOn() && !CanonicalBoot(match);
  if (const auto open = Orca::UX::Tracker().OpenGameStart())
  {
    cut.start = open->start;
    cut.start_source = open->source;
    // The frame the game's recording must have reached (before the agreed number stands in).
    bool game_open = false;
    cut.game_frame = OpenGameFrame(match, &game_open);
    // Local menus: the game is named by the number both PCs agreed at the fight's entry, as
    // ConfirmResults reports its start and result.
    if (lm && match.lm.report_id != 0)
    {
      const int id = static_cast<int>(match.lm.report_id);
      cut.start_source = id == cut.start ?
                             fmt::format("{}, equal to the local-menus report id", open->source) :
                             fmt::format("local-menus report id (this PC's own {} was {})",
                                         open->source, cut.start);
      cut.start = id;
    }
    else if (lm)
    {
      cut.start_source = fmt::format("{}; WARNING: local menus with no agreed number for the "
                                     "fight, the other PC's id will differ",
                                     open->source);
    }
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay partial: cut asked: why '{}', caller {}, match frame {}, session {}, "
                 "ConfirmResults made a result {}; bound {} (source: {}); game start {} (source: "
                 "{}), this PC's game start frame {}; local menus {} (phase {}, fight {}, report id "
                 "{}), joining {}, seat {}, room '{}' (in a room {}), write {}",
                 why, caller, match.running,
                 match.session ? fmt::format("exists (current frame {}, confirmed {}, final {}, "
                                             "resimulating {})",
                                             match.session->CurrentFrame(),
                                             match.session->ConfirmedFrame(),
                                             match.session->FinalFrame(),
                                             match.session->Resimulating() ? 1 : 0) :
                                 std::string("none"),
                 result_made ? 1 : 0, cut.bound,
                 match.session ? "live session" : "none here: the one stored on the take is used",
                 cut.start, cut.start_source.empty() ? "no counted game is open" : cut.start_source,
                 cut.game_frame, lm ? 1 : 0, static_cast<int>(match.lm.phase), match.lm.fight,
                 match.lm.report_id,
                 match.joining ? 1 : 0, match.local_seat, Orca::Online::Code(),
                 Orca::Online::InRoom() ? 1 : 0, sync ? "synchronous" : "on the writer thread");
  if (cut.start >= 0)
    Orca::UX::Tracker().CloseEarly(why);
  Capture::WritePartial(cut);
}

// Partial replays, shared menus: a player who leaves or is dropped is unplugged and the session
// goes on without them (HostEvents, DropFriends, the leave by unplugging), so no session end marks
// the moment. This does: the first boundary at or past a seat's unplug frame cuts the open game,
// when that seat was a player of it and the loss leaves too few for a counted game (GameSeatLoss).
// A friend who dropped in mid-fight and left again, or one of three or four whose leaving the
// game survives, cuts nothing: that game finishes and writes its one finished file.
void CutOnSeatLoss(Match& match)
{
  static std::array<int, Orca::Net::MAX_SEATS> s_done{};
  static const Orca::Net::Session* s_session = nullptr;
  if (!match.started || match.finished || !match.session ||
      (LocalMenusOn() && !CanonicalBoot(match)) || match.session->Resimulating())
  {
    return;
  }
  if (std::exchange(s_session, match.session.get()) != match.session.get())
    s_done.fill(Orca::Net::NEVER);
  std::array<bool, Orca::Net::MAX_SEATS> newly{};
  int lost = -1;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    const Orca::Net::SeatPlan& plan = match.session->Plan()[seat];
    if (plan.plug_from == Orca::Net::NEVER || plan.unplug_from == Orca::Net::NEVER)
    {
      s_done[seat] = Orca::Net::NEVER;
      continue;
    }
    if (match.running + 1 < plan.unplug_from || s_done[seat] == plan.unplug_from)
      continue;
    s_done[seat] = plan.unplug_from;
    newly[seat] = true;
    lost = seat;
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: seat {} (port {}{}) is unplugged from frame {} "
                             "(plugged from {}); match frame {}",
                   seat, Orca::Online::SeatPort(seat) + 1,
                   match.session->IsLocal(seat) ? ", this PC's own" : "", plan.unplug_from,
                   plan.plug_from, match.running);
  }
  if (lost < 0)
    return;
  // The newest confirmed frames first (as CutReplay does), so a game that just began is seen.
  ConfirmResults(match);
  if (match.finished || !match.session)
    return;
  if (Orca::UX::Tracker().DecidedGame())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: not cut: the game was decided at game set "
                             "(CutOnSeatLoss, a player was unplugged from the session)");
    return;
  }
  const auto open = Orca::UX::Tracker().OpenGameStart();
  if (!open)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: not cut on the seat's loss: no counted game is open "
                             "(match frame {})",
                   match.running);
    return;
  }
  const SeatLoss loss = GameSeatLoss(match, open->start);
  bool of_game = false;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
    of_game |= newly[seat] && loss.of_game[seat];
  const bool stopped = loss.stop_frame != Orca::Net::NEVER && match.running + 1 >= loss.stop_frame;
  if (!of_game || !stopped)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay partial: not cut on the seat's loss: {}; the game from frame {} ({}) "
                   "has {} seat(s) of its own, {} unplugged, {} needed for a counted game, stops "
                   "being one at frame {}; match frame {}. It goes on and its finished file is "
                   "written as usual",
                   !of_game ? "the seat was not a player of the open game (plugged after its "
                              "start, or unplugged before it)" :
                              "enough players are left for the game to count",
                   open->start, open->source, loss.in_game, loss.lost, loss.needed,
                   loss.stop_frame == Orca::Net::NEVER ? std::string("none") :
                                                         fmt::format("{}", loss.stop_frame),
                   match.running);
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay partial: the seat's loss ends the counted game from frame {} "
                           "({}): {} seat(s) of its own, {} unplugged, {} needed, stopped at frame "
                           "{}; match frame {}",
                 open->start, open->source, loss.in_game, loss.lost, loss.needed, loss.stop_frame,
                 match.running);
  CutReplay(match, "a player was unplugged from the session", "CutOnSeatLoss");
}

void PublishStall(Match& match, double stalled_ms)
{
  Orca::Events::LinkStats link = Orca::Events::GetLinkStats();
  link.stalled_ms = static_cast<int>(stalled_ms);
  link.waiting_seat = -1;
  if (stalled_ms > 0)
  {
    const auto missing = match.session && Orca::Online::RoomDoubles() ?
                             match.session->MissingInputSeats() : std::vector<int>{};
    link.waiting_seat = WaitingFriendSeat(match.local_seat, missing, match.joining, match.host_seat,
                                         {match.seated.begin(), match.seated.end()});
  }
  Orca::Events::PublishLinkStats(link);
}
}

namespace
{
void JoinerEvents(Match& match)
{
  for (const Orca::Net::PeerEvent& event : Orca::Online::TakePeerEvents())
  {
    if (event.kind == Orca::Net::PeerEvent::Kind::Names)
    {
      if (event.keyframe.names_version < match.names_version)
        continue;
      const std::vector<Orca::Net::KeyframeInfo::Name> before = AllNames(match);
      int earliest = INT32_MAX;
      for (const auto& name : event.keyframe.names)
      {
        if (std::find(before.begin(), before.end(), name) != before.end())
          continue;
        const Orca::Net::SeatPlan& plan = match.session->Plan()[name.seat];
        const int from = std::max(name.from, plan.plug_from);
        if (plan.plug_from == Orca::Net::NEVER || from > match.running || from >= plan.unplug_from)
          continue;
        earliest = std::min(earliest, from);
      }
      SetNames(match, event.keyframe);
      if (earliest <= match.running)
      {
        if (match.session->RerunFrom(earliest))
        {
          NOTICE_LOG_FMT(ROLLBACK, "Drop-in: a name for frame {} arrived at frame {}: re-running",
                         earliest, match.running + 1);
        }
        else
        {
          NOTICE_LOG_FMT(ROLLBACK,
                       "Drop-in: a name for frame {} arrived at frame {}, too late to re-run",
                       earliest, match.running + 1);
        }
      }
    }
    else if (event.kind == Orca::Net::PeerEvent::Kind::Left && event.host)
      match.host_gone = event.reason;
  }
}

void CheckOwnValues(Match& match)
{
  if (!match.session || !match.session->Error().empty())
    return;
  OwnValues own;
  if (Orca::Online::Seat() == match.local_seat)
    own.name = Orca::Online::SeatName(match.local_seat);
  own.controls = Orca::Online::HelloControls();
  own.queue = Orca::Online::HelloQueue();
  const int plug_from = match.session->Plan()[match.local_seat].plug_from;
  if (OwnValuesKept(AllNames(match), match.local_seat, plug_from, own))
    return;
  NOTICE_LOG_FMT(ROLLBACK,
               "Drop-in: the host's values for port {} aren't this player's own: the "
               "session ends",
               Orca::Online::SeatPort(match.local_seat) + 1);
  match.session->EndForPeer("The host changed this player's own port values");
}

void FinishLeave(Match& match)
{
  LogStats("at leave");
  if (Orca::Online::RoomQueue() != "ranked")
    Core::DisplayMessage(fmt::format("You left {}'s game", match.host_name), 4000);
  // Partial replays: this player's leave is done (unplugged, or the host went first): a cut.
  CutReplay(match, "this player left the game", "FinishLeave");
  BecomeSolo(match, "left", nullptr);
  Orca::Status::Event("left");
}

bool LeavingPastUnplug(const Match& match)
{
  if (!match.joining || !match.leave_requested || !match.session)
    return false;
  const int unplug = match.session->Plan()[match.local_seat].unplug_from;
  return unplug != Orca::Net::NEVER && match.running >= unplug;
}

void HostGone(Core::System& system, Match& match, const std::function<Pad(int)>& local_pad)
{
  Orca::Net::PeerEvent event;
  event.reason = *std::exchange(match.host_gone, std::nullopt);
  if (Soft() && match.leave_requested && event.reason != "desync")
  {
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: the host left the room as this player left, frame {}",
                   match.running + 1);
    FinishLeave(match);
    RunSolo(match, local_pad);
    return;
  }
  // Partial replays: the host left, dropped or desynced under a game in play: a cut, made while
  // the session still exists (every path below ends it).
  CutReplay(match, fmt::format("the host is gone ({})",
                               event.reason.empty() ? "left" : event.reason).c_str(),
            "HostGone", !Soft());
  LogStats("host left");
  if ((event.reason == "room-away-silent" || event.reason == "room-resume") &&
      WaitForAwayHost(match))
  {
    RunSolo(match, local_pad);
    return;
  }
  if (event.reason == "desync")
  {
    ++s_desyncs;
    ReportDesync(system, "the host's game desynced");
  }
  if (Soft())
  {
    if (event.reason == "desync")
    {
      Orca::Online::ReportDesync();
      Orca::Status::Report("desync", "Your games went out of sync, so the match ended");
    }
    const std::string plays_on = fmt::format("{} left: you play on", match.host_name);
    if (Orca::Online::RoomQueue() == "private" &&
        (event.reason == "desync" || !LeaveIsSaid(plays_on)))
    {
      Core::DisplayMessage(plays_on, 6000);
    }
    const bool linger = Orca::Online::RoomQueue() == "ranked" && Orca::Online::MatchLive() &&
                        !Orca::Online::RoomEnded();
    const bool stay = Orca::Online::RoomQueue() == "ranked" && Orca::Online::SetOver();
    if (stay)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the host left the set's room (set over): this game "
                               "stays until its player leaves");
    }
    BecomeSolo(match, "host left", "host-left", false, linger || stay);
    if (linger)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the host went mid-set: waiting for the verdict");
      match.linger_until = Clock::now() + VERDICT_WAIT;
    }
    RunSolo(match, local_pad);
    return;
  }
  if (event.reason == "desync")
    Orca::Status::Error("desync", "Your games went out of sync, so the match ended");
  else
    Orca::Status::Error("peer_left", "Your friend's game ended");
  End("host left");
  StopEmulation(system, event.reason == "desync" ?
                            "Your games went out of sync, so the match ended" :
                            "Your friend's game ended");
}

std::vector<int> LeftSeatsInPlay(const Match& match)
{
  std::vector<int> seats;
  if (!match.session || (Orca::Online::RoomQueue() == "private" && !Orca::Online::RoomDoubles()))
    return seats;
  for (const int seat : Orca::Online::LeftSeatsPending())
  {
    if (seat >= 0 && seat < Orca::Net::MAX_SEATS && seat != match.local_seat &&
        match.session->Plan()[seat].live_from != Orca::Net::NEVER)
    {
      seats.push_back(seat);
    }
  }
  return seats;
}

// =================================================================================================
// Local menus (roadmap step 3, stages 3b-2 and 3c; port guide "Step 3 (local menus)").
// On when Orca::LocalMenus() says so (Profile.cpp: ORCA_LOCAL_MENUS=1 forces it on and =0 off;
// otherwise ranked rooms only, by ORCA_REPLAY_KIND), which must come out the same on every PC of
// the room; without it nothing here runs.
//
// Outside fights there is no session: every PC, the joiner too, runs its own menus on the RunSolo
// path (no keyframe, no replay of the host's history). The other player's port is plugged in and
// fed from their pad stream: each PC sends the pads its own game was given, tagged with the scene
// they were read in, and the other PC plays them back in order in the same scene.
//
// A fight, in four steps at the main loop's top:
//   1. Scene entry (the fight scene queued or current, before it loads anything): the host sends
//      its seed and init block ("init"); the joiner waits for it and takes the stage-variant byte;
//      both seed the RNG words and set the task id counter (MatchSync::WriteMatchStart).
//   2. The barrier, at the first simulated frame: both send what they hold ("state"); a setup
//      that differs refuses the fight and names the part; the joiner takes the host's sync block
//      and task order and answers ("applied").
//   3. The countdown: fixed (neutral) input on both ports until game frame 120, no session.
//   4. The start barrier: both say "ready"; the host measures the round trip ("ping"/"pong"),
//      picks the session's first frame number (past both PCs' own counts) and says "go"; the
//      joiner starts when it hears it, the host half a round trip later. A symmetric session of
//      the two seats runs from there to the fight scene's end, then both are back in their menus.
// Every wait is 60 s at most; "over" from the other side ends one at once.
//
// On purpose: no held buttons through the countdown (neutral); the frame
// numbers are Subspace's running count, so both PCs jump forward to the agreed number.
// Not here yet (stage 3d): rules, name tags, seats, ranked sets, the queue; a third player.
// =================================================================================================

bool LocalMenusOn()
{
  // One rule for the whole process (Profile.cpp), read once there.
  return Orca::LocalMenus();
}

using LmPhase = Match::LocalMenus::Phase;
constexpr std::chrono::seconds LM_WAIT_LIMIT{60};
constexpr std::size_t LM_PADS_PER_MESSAGE = 3;
// Five minutes of the other player's pads (a joiner still booting holds the host's first menu
// input this long); more means this PC's menus stand still.
constexpr std::size_t LM_REMOTE_MOST = 5 * 60 * 60;
// Their pads are held to their own scene frame unless that is more than this many frames past
// this PC's (they sat in the scene before this PC reached it): then they play from now.
constexpr s64 LM_ALIGN_MOST = 600;
// Their pads wait this many frames here before they play, so a message a few frames late leaves
// no hole in a held direction (133 ms).
constexpr s64 LM_JITTER = 8;
// The session's first frame is this far past the higher of the two PCs' counts.
constexpr int LM_START_MARGIN = 120;

const char* LmPhaseName(LmPhase phase)
{
  switch (phase)
  {
  case LmPhase::Menus:
    return "menus";
  case LmPhase::Entered:
    return "fight loading";
  case LmPhase::Countdown:
    return "countdown";
  case LmPhase::Running:
    return "fight";
  case LmPhase::Refused:
    return "fight refused";
  }
  return "?";
}

std::string LmHex(std::span<const u8> bytes)
{
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const u8 b : bytes)
    out += fmt::format("{:02x}", b);
  return out;
}

std::optional<std::vector<u8>> LmUnhex(std::string_view hex)
{
  if (hex.size() % 2 != 0)
    return std::nullopt;
  const auto digit = [](char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
  };
  std::vector<u8> out;
  out.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2)
  {
    const int high = digit(hex[i]), low = digit(hex[i + 1]);
    if (high < 0 || low < 0)
      return std::nullopt;
    out.push_back(static_cast<u8>(high << 4 | low));
  }
  return out;
}

std::optional<long long> LmNumber(std::string_view text, int base = 10)
{
  long long value = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value, base);
  if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
    return std::nullopt;
  return value;
}

bool LmSendAs(u32 fight, const char* type, std::string body)
{
  const std::size_t size = body.size();
  const bool queued =
      Orca::Online::SendSync({-1, static_cast<int>(fight), type, std::move(body)});
  if (!queued)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: WARNING: message '{}' of fight {} ({} bytes) could not be queued",
                   type, fight, size);
  }
  return queued;
}

bool LmSend(Match& match, const char* type, std::string body)
{
  return LmSendAs(match.lm.fight, type, std::move(body));
}

// A message body's fields (':' between them).
std::vector<std::string_view> LmFields(std::string_view body)
{
  std::vector<std::string_view> out;
  for (;;)
  {
    const std::size_t colon = body.find(':');
    out.push_back(body.substr(0, colon));
    if (colon == std::string_view::npos)
      return out;
    body.remove_prefix(colon + 1);
  }
}

// Stage 3d: a worn name tag on the wire, "<name, UTF-16 big-endian, hex>:<controls hex>"; both
// empty when none is worn.
std::string LmTagText(const Orca::UX::WornTag& tag)
{
  if (!tag.worn)
    return ":";
  std::vector<u8> name;
  for (const char16_t c : tag.name)
  {
    name.push_back(static_cast<u8>(c >> 8));
    name.push_back(static_cast<u8>(c & 0xFF));
  }
  return LmHex(name) + ":" + LmHex(tag.profile);
}

// nullopt: unreadable. A tag that is not worn reads as one.
std::optional<Orca::UX::WornTag> LmTagFrom(std::string_view name_hex, std::string_view profile_hex)
{
  Orca::UX::WornTag tag;
  if (name_hex.empty() && profile_hex.empty())
    return tag;
  const auto name = LmUnhex(name_hex);
  const auto profile = LmUnhex(profile_hex);
  if (!name || !profile || name->empty() || name->size() % 2 != 0 ||
      name->size() > 2 * static_cast<std::size_t>(Orca::UX::TAG_CHARS) ||
      profile->size() != Orca::UX::CONTROLS_PROFILE_SIZE)
  {
    return std::nullopt;
  }
  for (std::size_t i = 0; i < name->size(); i += 2)
    tag.name.push_back(static_cast<char16_t>((*name)[i] << 8 | (*name)[i + 1]));
  tag.profile = *profile;
  tag.worn = true;
  return tag;
}

// For the log: the name's plain characters.
std::string LmTagName(const Orca::UX::WornTag& tag)
{
  if (!tag.worn)
    return "none";
  std::string out = "'";
  for (const char16_t c : tag.name)
    out.push_back(c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '?');
  return out + "'";
}

// Test knobs of stage 3d. ORCA_TEST_LM_PICK=<host|joiner>,<character hex>,<costume hex>: that PC
// changes its own player's pick in its own setup at the fight scene's entry, as if the player had
// picked something the other PC's copy of their button presses did not show.
// ORCA_TEST_LM_STAGE=<stage hex>: the host changes the stage the same way.
struct LmTestPick
{
  bool on = false;
  bool host = false;
  u8 character = 0;
  u8 costume = 0;
};
const LmTestPick& LmTestPickKnob()
{
  static const LmTestPick pick = [] {
    LmTestPick out;
    const std::string value = Orca::GetEnv("ORCA_TEST_LM_PICK");
    const std::vector<std::string_view> fields = [&] {
      std::vector<std::string_view> list;
      std::string_view rest = value;
      for (;;)
      {
        const std::size_t comma = rest.find(',');
        list.push_back(rest.substr(0, comma));
        if (comma == std::string_view::npos)
          return list;
        rest.remove_prefix(comma + 1);
      }
    }();
    if (value.empty() || !Orca::UX::TestKnobsAllowed() || fields.size() != 3 ||
        (fields[0] != "host" && fields[0] != "joiner"))
    {
      return out;
    }
    const auto character = LmNumber(fields[1], 16), costume = LmNumber(fields[2], 16);
    if (!character || *character < 0 || *character > 0x3F || !costume || *costume < 0 ||
        *costume > 0x0F)
    {
      return out;
    }
    out.on = true;
    out.host = fields[0] == "host";
    out.character = static_cast<u8>(*character);
    out.costume = static_cast<u8>(*costume);
    return out;
  }();
  return pick;
}
// ORCA_TEST_LM_DROP=<host|joiner>,<button mask hex>,<scene name or *>: that PC never sees those
// buttons of the other player's in that scene (slice 2: it must follow by the scene message).
struct LmTestDrop
{
  bool on = false;
  bool host = false;
  u16 mask = 0;
  std::string scene;
};
const LmTestDrop& LmTestDropKnob()
{
  static const LmTestDrop drop = [] {
    LmTestDrop out;
    const std::string value = Orca::GetEnv("ORCA_TEST_LM_DROP");
    const std::size_t first = value.find(','), second = value.rfind(',');
    if (value.empty() || !Orca::UX::TestKnobsAllowed() || first == std::string::npos ||
        second == first)
    {
      return out;
    }
    const std::string role = value.substr(0, first);
    const auto mask = LmNumber(std::string_view(value).substr(first + 1, second - first - 1), 16);
    if ((role != "host" && role != "joiner") || !mask || *mask <= 0 || *mask > 0xFFFF)
      return out;
    out.on = true;
    out.host = role == "host";
    out.mask = static_cast<u16>(*mask);
    out.scene = value.substr(second + 1);
    return out;
  }();
  return drop;
}
// ORCA_TEST_LM_STAGE=<stage hex>[,<song hex>]: the song part (the match's song, see
// MatchSync::TestWriteStage).
std::optional<u32> LmTestSongKnob()
{
  static const std::optional<u32> song = []() -> std::optional<u32> {
    const std::string value = Orca::GetEnv("ORCA_TEST_LM_STAGE");
    const std::size_t comma = value.find(',');
    if (comma == std::string::npos || !Orca::UX::TestKnobsAllowed())
      return std::nullopt;
    char* end = nullptr;
    const unsigned long number = std::strtoul(value.c_str() + comma + 1, &end, 16);
    if (end == value.c_str() + comma + 1 || number == 0 || number > 0xFFFFFFFFul)
      return std::nullopt;
    return static_cast<u32>(number);
  }();
  return song;
}
int LmTestStageKnob()
{
  static const int stage = [] {
    const std::string whole = Orca::GetEnv("ORCA_TEST_LM_STAGE");
    const std::string value = whole.substr(0, whole.find(','));
    const auto number = LmNumber(value, 16);
    return !value.empty() && Orca::UX::TestKnobsAllowed() && number && *number > 0 &&
                   *number < 0x100 ?
               static_cast<int>(*number) :
               -1;
  }();
  return stage;
}

// The pad a port reads while the other player's stream has nothing for it: the buttons they
// last held (no new press, no release), the sticks and the D-pad at rest (no cursor movement).
Pad LmPausePad(const Pad& last)
{
  GCPadStatus status = Orca::Net::DecodePad(last);
  status.button &= static_cast<u16>(
      ~(PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT | PAD_BUTTON_UP | PAD_BUTTON_DOWN));
  status.stickX = status.stickY = status.substickX = status.substickY = 128;
  return Orca::Net::EncodePad(status);
}

// Nothing in this pad moves a cursor.
bool LmStill(const Pad& pad)
{
  const GCPadStatus status = Orca::Net::DecodePad(pad);
  return status.stickX == 128 && status.stickY == 128 && status.substickX == 128 &&
         status.substickY == 128 &&
         (status.button &
          (PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT | PAD_BUTTON_UP | PAD_BUTTON_DOWN)) == 0;
}

void LmLogStream(const Match& match, const char* when)
{
  const auto& lm = match.lm;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: pad stream {}: {} menu frames; own pads sent {} in {} messages ({} "
                 "messages not queued); theirs received {}, used {}, timing set again after a gap {} times, dropped "
                 "at a scene change {}, waiting {}; frames with nothing of theirs {} (plus {} "
                 "while they were in another scene, {} held to their timing); scene here '{}' "
                 "(entry {}, frame {}), theirs next '{}'",
                 when, lm.menu_frames, lm.pads_sent, lm.pad_messages, lm.pad_send_failed,
                 lm.pads_received, lm.pads_used, lm.pads_idle_skipped, lm.pads_scene_dropped,
                 lm.remote.size(), lm.pads_starved, lm.pads_ahead, lm.pads_early, lm.scene,
                 lm.scene_serial, lm.scene_frame,
                 lm.remote.empty() ? std::string("(none waiting)") : lm.remote.front().scene);
}

void LmFlushPads(Match& match)
{
  auto& lm = match.lm;
  if (lm.outbox.empty())
    return;
  std::string body = fmt::format("{}:{}:{}:", lm.scene_serial, lm.outbox_index, lm.scene);
  for (const Pad& pad : lm.outbox)
    body += LmHex(pad);
  if (Orca::Online::SendSync({-1, static_cast<int>(lm.fight), "pad", std::move(body)}))
  {
    lm.pads_sent += lm.outbox.size();
    ++lm.pad_messages;
  }
  else if (lm.pad_send_failed++ < 10)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: WARNING: {} pads of scene '{}' could not be queued for the other "
                   "player ({} such so far): their copy of this player's menu input has a gap",
                   lm.outbox.size(), lm.scene, lm.pad_send_failed);
  }
  lm.outbox.clear();
}

// Stage 3d-4, first step (logs only): a casual or ranked room's set state (stage strikes and
// picks, coin, score, the set's results) is each PC's own under local menus. At the two points it
// must be the same on both PCs (going into a fight, leaving the results), each PC sends its bytes
// and compares them with the other's for the same point.
struct LmSetChecks
{
  std::map<std::string, std::string> own, peer;
  std::map<std::string, int> own_count, peer_count;
};
LmSetChecks& LmSets()
{
  static LmSetChecks checks;
  return checks;
}

void LmCompareSet(const std::string& key)
{
  LmSetChecks& c = LmSets();
  const auto own = c.own.find(key), peer = c.peer.find(key);
  if (own == c.own.end() || peer == c.peer.end())
    return;
  if (own->second == peer->second)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: set state at '{}': the same on both PCs ({} bytes)",
                   key, own->second.size() / 2);
  }
  else
  {
    std::string where;
    int differing = 0;
    const std::size_t n = std::min(own->second.size(), peer->second.size()) / 2;
    for (std::size_t i = 0; i < n; ++i)
    {
      if (own->second.compare(i * 2, 2, peer->second, i * 2, 2) != 0 && differing++ < 24)
      {
        where += fmt::format(" +{:#x} {}/{}", i, own->second.substr(i * 2, 2),
                             peer->second.substr(i * 2, 2));
      }
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: WARNING: set state at '{}' DIFFERS between the PCs: {} of {} "
                   "bytes (offset ours/theirs; the stage state is +0x0..+0x3f, the set's results "
                   "from +0x40):{}{}",
                   key, differing, n, where,
                   own->second.size() != peer->second.size() ? "; the sizes differ too" : "");
  }
  c.own.erase(own);
  c.peer.erase(peer);
}

// This PC's set state at a scene change that is one of the two points; empty with no set state.
std::string LmSetStateHex(const std::string& from, const std::string& to, std::string* key)
{
  namespace BS = Orca::UX::BrawlStages;
  const bool fight = from == "scSelStage" && to == "scMemoryChange";
  if (!fight && from != "scVsResult")
    return {};
  auto& memory = Core::System::GetInstance().GetMemory();
  if (memory.Read_U32(BS::kRegion) != BS::kMagic)
    return {};
  std::string hex;
  for (u32 i = 0; i < BS::kRegionSize; ++i)
    hex += fmt::format("{:02x}", memory.Read_U8(BS::kRegion + i));
  for (u32 i = 0; i < 0x80; ++i)
    hex += fmt::format("{:02x}", memory.Read_U8(BS::kResultsSet + i));
  const std::string point = fight ? "into the fight" : "leaving the results";
  *key = fmt::format("{} {}", point, ++LmSets().own_count[point]);
  return hex;
}

// Every room message waiting: the pad stream to its queue, the rest to the inbox the fight's
// steps read.
// Stage 3d-5: the other player's saved tags and controls, sent again when they change them
// (they were taken once, with their arrival). Put in force only in this PC's menus: a fight plays
// on what both PCs held at its entry.
void LmTakePeerControls(Match& match)
{
  auto& lm = match.lm;
  if (!lm.peer_controls_pending || lm.peer_seat < 0)
    return;
  std::vector<u8> controls = std::move(*lm.peer_controls_pending);
  lm.peer_controls_pending.reset();
  const int frame = match.running + 1;
  const Orca::Net::KeyframeInfo::Name* now = EntryAt(match, lm.peer_seat, frame);
  const u64 hash = controls.empty() ? 0 : XXH3_64bits(controls.data(), controls.size());
  if (now ? now->controls == controls : controls.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: {}'s controls came again at frame {} ({} bytes, hash {:016x}): "
                   "the same as held, nothing changed",
                   lm.peer_name, frame, controls.size(), hash);
    return;
  }
  const std::size_t before = now ? now->controls.size() : 0;
  std::string name = now ? now->name : lm.peer_name;
  std::vector<u8> queue = now ? now->queue : std::vector<u8>{};
  const std::size_t size = controls.size();
  AddName(match, {lm.peer_seat, frame, std::move(name), std::move(controls), std::move(queue)});
  ++lm.controls_taken;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: {}'s controls changed: in force here from frame {} ({} bytes, hash "
                 "{:016x}; {} bytes before; {} change(s) taken so far)",
                 lm.peer_name, frame, size, hash, before, lm.controls_taken);
}

void LmTakeMessages(Match& match)
{
  auto& lm = match.lm;
  static u64 s_odd = 0;
  for (Orca::Net::SyncMessage& message : Orca::Online::TakeSyncMessages())
  {
    if (lm.peer_seat >= 0 && message.seat == lm.peer_seat)
    {
      if (!std::exchange(lm.heard_any, true))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Local menus: the first message from {} ('{}') at frame {}, {:.1f} s after "
                       "their arrival; silence counts from here",
                       lm.peer_name, message.type, match.running + 1,
                       lm.last_heard == Clock::time_point{} ?
                           0.0 :
                           std::chrono::duration<double>(Clock::now() - lm.last_heard).count());
      }
      lm.last_heard = Clock::now();
    }
    if (lm.peer_seat >= 0 && message.seat == lm.peer_seat && message.type == "controls")
    {
      const auto bytes = LmUnhex(message.body);
      if (!bytes || bytes->size() > Orca::Net::MAX_CONTROLS)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: a controls message could not be read ({} "
                                 "bytes)",
                       message.body.size());
        continue;
      }
      lm.peer_controls_pending = std::move(*bytes);
      if (lm.phase == LmPhase::Menus && !match.session)
        LmTakePeerControls(match);
      else
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: {}'s controls came in phase {}; held until this "
                                 "PC is back in its menus",
                       lm.peer_name, LmPhaseName(lm.phase));
      continue;
    }
    if (lm.peer_seat < 0 || message.seat != lm.peer_seat)
    {
      if (s_odd++ < 10)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Local menus: message '{}' from seat {} dropped (the other player is seat "
                       "{})",
                       message.type, message.seat, lm.peer_seat);
      }
      continue;
    }
    if (message.type == "set")
    {
      // <point>:<bytes in hex>
      const std::size_t colon = message.body.find(':');
      if (colon == std::string::npos || message.body.size() > 600)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: a set message could not be read ({} "
                                 "bytes)",
                       message.body.size());
        continue;
      }
      const std::string key = message.body.substr(0, colon);
      LmSets().peer[key] = message.body.substr(colon + 1);
      LmCompareSet(key);
      continue;
    }
    if (message.type == "scene")
    {
      // <their scene entry>:<from>:<to>:<chosen stage hex>:<variant hex>
      // and, leaving the character select, :<character>.<colour>.<game kind>.<game file> (hex):
      // the sender's own panel.
      const std::vector<std::string_view> fields = LmFields(message.body);
      const bool sized = fields.size() == 5 || fields.size() == 6;
      const auto stage = sized ? LmNumber(fields[3], 16) : std::nullopt;
      const auto variant = sized ? LmNumber(fields[4], 16) : std::nullopt;
      if (stage && variant && fields.size() == 6)
      {
        std::array<u32, 4> part{};
        std::size_t count = 0;
        std::string_view rest = fields[5];
        bool good = true;
        while (good && count < part.size())
        {
          const std::size_t dot = rest.find('.');
          const auto number = LmNumber(rest.substr(0, dot), 16);
          good = number.has_value();
          if (good)
            part[count++] = static_cast<u32>(*number);
          if (dot == std::string_view::npos)
            break;
          rest.remove_prefix(dot + 1);
        }
        if (good && count == 4 && part[0] <= 0x29 && part[1] < 0x20 && part[2] <= 0xFF &&
            part[3] <= 0xFF)
        {
          lm.peer_panel = {true, 1, part[0], part[1], static_cast<u8>(part[2]),
                           static_cast<u8>(part[3])};
          NOTICE_LOG_FMT(ROLLBACK, "Local menus: the other player's own panel as they left the "
                                   "character select: {}",
                         MatchSync::DescribePanel(lm.peer_panel));
        }
        else
        {
          NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: the panel in a scene message could not "
                                   "be read ('{}')",
                         fields[5].substr(0, 40));
        }
      }
      if (!stage || !variant || fields[1].size() > 40 || fields[2].size() > 40)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: a scene message could not be read ({} "
                                 "bytes)",
                       message.body.size());
        continue;
      }
      lm.peer_from = std::string(fields[1]);
      lm.peer_to = std::string(fields[2]);
      const bool bound = (lm.peer_from == "scSelStage" && lm.peer_to == "scMemoryChange") ||
                         (lm.peer_fight_bound && lm.peer_to == "scMelee");
      if (bound && !lm.peer_fight_bound)
      {
        lm.peer_stage = static_cast<u16>(*stage);
        lm.peer_variant = static_cast<u8>(*variant);
        lm.peer_bound_at = Clock::now();
      }
      lm.peer_fight_bound = bound;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: the other PC went '{}' -> '{}' (their entry {}){}; this game is "
                     "in '{}' at scene frame {}, {} of their pads waiting",
                     lm.peer_from, lm.peer_to, fields[0],
                     bound ? fmt::format(", into the fight on stage {:04x} variant {:#x}",
                                         lm.peer_stage, lm.peer_variant) :
                             std::string(),
                     lm.scene, lm.scene_frame, lm.remote.size());
      continue;
    }
    if (message.type != "pad")
    {
      if (lm.inbox.size() >= 64)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: 64 messages unread; the oldest ('{}' of "
                                 "fight {}) is dropped",
                       lm.inbox.front().type, lm.inbox.front().match);
        lm.inbox.erase(lm.inbox.begin());
      }
      lm.inbox.push_back(std::move(message));
      continue;
    }
    const std::string_view body = message.body;
    // <their scene entry>:<scene frame of the first pad>:<scene name>:<pads in hex>
    const std::size_t npos = std::string_view::npos;
    const std::size_t colon = body.find(':'), last = body.rfind(':');
    const std::size_t first = colon == npos ? npos : body.find(':', colon + 1);
    const bool shaped = first != npos && first < last;
    const auto serial = shaped ? LmNumber(body.substr(0, colon)) : std::nullopt;
    const auto index = shaped ? LmNumber(body.substr(colon + 1, first - colon - 1)) : std::nullopt;
    const auto bytes = shaped ? LmUnhex(body.substr(last + 1)) : std::nullopt;
    const std::size_t pad_size = Pad{}.size();
    if (!serial || *serial < 0 || !index || *index < 0 || *index > 0x7fffffff || !bytes ||
        bytes->empty() || bytes->size() % pad_size != 0 || last - first - 1 > 40)
    {
      if (s_odd++ < 10)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: WARNING: a pad message could not be read ({} bytes)",
                       body.size());
      }
      continue;
    }
    const std::string scene(body.substr(first + 1, last - first - 1));
    for (std::size_t at = 0; at < bytes->size(); at += pad_size)
    {
      Match::LocalMenus::RemotePad entry;
      entry.serial = static_cast<u32>(*serial);
      entry.scene = scene;
      entry.index = static_cast<u32>(*index + static_cast<long long>(at / pad_size));
      std::copy_n(bytes->begin() + at, pad_size, entry.pad.begin());
      // Their port stays plugged in whatever arrives.
      entry.pad[0] &= static_cast<u8>(~Orca::Net::PAD_WIRE_UNPLUGGED);
      lm.remote.push_back(std::move(entry));
      ++lm.pads_received;
    }
    if (lm.remote.size() > LM_REMOTE_MOST)
    {
      const std::size_t drop = lm.remote.size() - LM_REMOTE_MOST;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: WARNING: {} of the other player's pads waiting (scene '{}', this "
                     "game is in '{}'); the oldest {} are dropped",
                     lm.remote.size(), lm.remote.front().scene, lm.scene, drop);
      lm.remote.erase(lm.remote.begin(), lm.remote.begin() + drop);
      lm.pads_scene_dropped += drop;
    }
  }
}

// The first message of this fight with this tag, taken out of the inbox.
std::optional<Orca::Net::SyncMessage> LmTake(Match& match, std::string_view type)
{
  auto& inbox = match.lm.inbox;
  for (auto it = inbox.begin(); it != inbox.end(); ++it)
  {
    if (it->type == type && it->match == static_cast<int>(match.lm.fight))
    {
      Orca::Net::SyncMessage message = std::move(*it);
      inbox.erase(it);
      return message;
    }
  }
  return std::nullopt;
}

// A new other player, or none: everything about the last one goes; this PC's own scene tracking
// stays (their pads are timed against it).
void LmReset(Match::LocalMenus* lm)
{
  Match::LocalMenus fresh;
  fresh.scene = lm->scene;
  fresh.scene_serial = lm->scene_serial;
  fresh.scene_frame = lm->scene_frame;
  *lm = std::move(fresh);
}
void LmEndFight(Match& match, const std::string& why, bool keep_result = false);

// LmPeerGone's reason when it is this player who leaves, by the idle limit.
constexpr const char* LM_IDLE_WHY = "this player was idle";

// The other player is gone (left, or the room ended): this game goes on alone.
void LmPeerGone(Match& match, const std::string& why)
{
  auto& lm = match.lm;
  if (lm.peer_seat < 0)
    return;
  const int seat = lm.peer_seat;
  const std::string name = lm.peer_name;
  const double silent_s =
      lm.last_heard == Clock::time_point{} ?
          0.0 :
          std::chrono::duration<double>(Clock::now() - lm.last_heard).count();
  const bool was_silent = lm.silent || (lm.heard_any && silent_s >= 3.0 &&
                                        lm.phase == LmPhase::Menus && !lm.peer_fight_bound);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: {} (seat {}) is gone at frame {} ({}); phase {}, fight {}, {} fights "
                 "played, {} refused",
                 name, seat, match.running + 1, why, LmPhaseName(lm.phase), lm.fight,
                 lm.fights_played, lm.fights_refused);
  LmLogStream(match, "at the other player's leaving");
  if (match.session)
    LmEndFight(match, "the other player left: " + why);
  LmReset(&lm);
  match.port_names.erase(seat);
  ++match.names_version;
  Orca::Online::SetOpponentPlugged(false);
  Orca::Status::State(match.joining ? "host-left" : "friend-left " + why);
  match.friend_left_told = true;
  // Stage 3d-5: said on the overlay, and as what it was. The room gives no reason for an
  // ordinary leave or a lost connection alike, so a player who had gone silent first counts as
  // disconnected.
  const std::string notice =
      why == LM_IDLE_WHY            ? std::string("You left the room: no input for too long") :
      why == "stalled"              ? fmt::format("{}'s game stopped responding", name) :
      why == "desync"               ? fmt::format("{} left: the games went out of sync", name) :
      why.starts_with("the room ended") ? std::string("The room ended") :
      was_silent                    ? fmt::format("{} disconnected", name) :
                                      fmt::format("{} left", name);
  // Only a plain leave or a lost connection: the other reasons are said as before.
  if (why != LM_IDLE_WHY && why != "stalled" && why != "desync" &&
      !why.starts_with("the room ended") && LeaveIsSaid(notice))
  {
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Local menus: shown on the overlay: '{}' (reason '{}', silent for "
                           "{:.1f} s before)",
                 notice, why, silent_s);
  Orca::UX::ShowToast(notice);
  Core::DisplayMessage(notice, 6000);
}

// Arrivals and leavings, on both PCs (HostEvents and PumpJoin do not run under local menus).
void LmPeerEvents(Match& match)
{
  auto& lm = match.lm;
  using Kind = Orca::Net::PeerEvent::Kind;
  for (const Orca::Net::PeerEvent& event : Orca::Online::TakePeerEvents())
  {
    if (event.kind == Kind::Arrived)
    {
      const bool wrong_side = match.joining ? !event.host : event.host;
      if (event.seat < 0 || event.seat >= Orca::Net::MAX_SEATS || event.seat == match.local_seat ||
          wrong_side || (lm.peer_seat >= 0 && lm.peer_seat != event.seat))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Local menus: ignoring {} at seat {}{} (this game is seat {}, the other "
                       "player seat {}): two players only for now",
                       event.name, event.seat, event.host ? ", who hosts" : "", match.local_seat,
                       lm.peer_seat);
        if (!match.joining && event.seat > 0 && event.seat < Orca::Net::MAX_SEATS &&
            event.seat != lm.peer_seat && !event.host)
        {
          Orca::Online::DropPeer(event.seat, "room_full");
        }
        continue;
      }
      // The same seat again: their game restarted or reconnected. Its counts start over.
      if (lm.peer_seat == event.seat)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: seat {} arrived again (phase {}, fight {})",
                       event.seat, LmPhaseName(lm.phase), lm.fight);
        if (match.session)
          LmEndFight(match, "the other player arrived again");
      }
      LmReset(&lm);
      lm.peer_seat = event.seat;
      lm.peer_name = event.name.empty() ? "your friend" : event.name;
      lm.last_heard = lm.own_active = Clock::now();
      AddName(match, {event.seat, match.running + 1, event.name, event.controls, event.queue});
      if (match.joining)
      {
        match.host_here = true;
        match.host_seat = event.seat;
        match.host_name = lm.peer_name;
      }
      else
      {
        Orca::Online::SetOpponentPlugged(true);
        Orca::UX::Search::End();
        Orca::Status::State("friend-joined");
        match.friend_left_told = false;
      }
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: {} is here on port {} (seat {}{}{}) at frame {}; this game is "
                     "seat {} on port {} ({}); each game keeps its own menus, fights sync at their "
                     "first frame; room {}",
                     lm.peer_name, Orca::Online::SeatPort(event.seat) + 1, event.seat,
                     event.controls.empty() ? "" : ", with their own controls",
                     event.recovering ? ", recovering" : "", match.running + 1, match.local_seat,
                     Orca::Online::SeatPort(match.local_seat) + 1,
                     match.joining ? "joined" : "hosting", Orca::Online::StatusLine());
      Core::DisplayMessage(fmt::format("{} is in Port {}", lm.peer_name,
                                       Orca::Online::SeatPort(event.seat) + 1),
                           4000);
    }
    else if (event.kind == Kind::Left)
    {
      if (event.seat == lm.peer_seat || (match.joining && event.host))
        LmPeerGone(match, event.reason.empty() ? "left" : event.reason);
    }
    else
    {
      // Keyframe offers, join holds, names and co-seats belong to the shared menus.
      static u64 s_other = 0;
      if (s_other++ < 10)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: room event {} from seat {} not used",
                       static_cast<int>(event.kind), event.seat);
      }
    }
  }
}

// Stage 3d-5: the idle limit, the silence notice and this player's controls sent again when they
// change. Once a menu frame with the other player in the room.
//
// Idle limit (PORT_GUIDE gap 3d): in a casual room, five minutes in the menus with
// no input from this player and this game leaves the room, with a warning 30 s before. Not in
// private rooms (friends may wait for each other), not in ranked ones (the set's own timers
// rule there). ORCA_TEST_LM_IDLE=<seconds> (test knobs only) sets the limit and applies it in
// any room.
constexpr std::chrono::seconds LM_IDLE_LIMIT{300};
constexpr std::chrono::seconds LM_IDLE_WARN_BEFORE{30};
constexpr std::chrono::seconds LM_SILENT_AFTER{3};
constexpr std::chrono::seconds LM_SILENT_AGAIN{10};

std::chrono::seconds LmIdleLimit(bool* forced)
{
  static const int knob = [] {
    const std::string value = Orca::GetEnv("ORCA_TEST_LM_IDLE");
    if (value.empty() || !Orca::UX::TestKnobsAllowed())
      return 0;
    const auto seconds = LmNumber(value);
    return seconds && *seconds >= 5 && *seconds <= 3600 ? static_cast<int>(*seconds) : 0;
  }();
  *forced = knob > 0;
  return knob > 0 ? std::chrono::seconds(knob) : LM_IDLE_LIMIT;
}

// A button held, a stick well off its centre or a trigger well down (a stick that rests a little
// off centre is not input).
bool LmPadActive(const Pad& pad)
{
  const auto off = [](u8 value) { return std::abs(static_cast<int>(static_cast<s8>(value))); };
  if (pad[0] & Orca::Net::PAD_WIRE_UNPLUGGED)
    return false;
  return pad[0] != 0 || pad[1] != 0 || off(pad[2]) > 40 || off(pad[3]) > 40 || off(pad[4]) > 40 ||
         off(pad[5]) > 40 || pad[6] > 60 || pad[7] > 60;
}

void LmUpkeep(Match& match, const Pad& own)
{
  auto& lm = match.lm;
  if (lm.peer_seat < 0 || lm.phase != LmPhase::Menus)
    return;
  const auto now = Clock::now();
  const auto seconds = [](Clock::duration d) {
    return std::chrono::duration<double>(d).count();
  };

  // 1. The idle limit.
  if (lm.own_active == Clock::time_point{} || LmPadActive(own))
  {
    if (lm.idle_warned)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: idle limit: input again at frame {} after {:.0f} s; "
                               "the count starts over",
                     match.running + 1, seconds(now - lm.own_active));
    }
    lm.own_active = now;
    lm.idle_warned = false;
  }
  bool forced = false;
  const std::chrono::seconds limit = LmIdleLimit(&forced);
  if ((forced || Orca::Online::RoomQueue() == "casual") && !match.leave_requested)
  {
    const auto idle = now - lm.own_active;
    const auto warn_at = limit - std::min(LM_IDLE_WARN_BEFORE, limit / 2);
    if (idle >= limit)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: idle limit: no input from this player for {:.0f} s in the menus "
                     "(limit {} s{}, room queue '{}', scene '{}', frame {}): leaving the room",
                     seconds(idle), limit.count(), forced ? ", set by the test knob" : "",
                     Orca::Online::RoomQueue(), lm.scene, match.running + 1);
      Orca::Online::SetLeaveReason("idle");
      Orca::Status::Report("idle", "You left the room after a long time without input");
      lm.idle_leave = true;
      lm.own_active = now;
      lm.idle_warned = false;
    }
    else if (!lm.idle_warned && idle >= warn_at)
    {
      lm.idle_warned = true;
      const long long left = std::chrono::duration_cast<std::chrono::seconds>(limit - idle).count();
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: idle limit: no input for {:.0f} s (limit {} s{}); warned, {} s "
                     "left",
                     seconds(idle), limit.count(), forced ? ", set by the test knob" : "", left);
      Orca::UX::ShowToast(fmt::format("No input: you leave the room in {} seconds", left));
    }
  }

  // 2. Their silence. They send pads on every one of their menu frames, so seconds of nothing
  // mean a stalled game or a lost link (their fight's loading sends none: not counted).
  if (lm.last_heard == Clock::time_point{})
    lm.last_heard = now;
  const auto quiet = now - lm.last_heard;
  if (lm.heard_any && quiet >= LM_SILENT_AFTER && !lm.peer_fight_bound)
  {
    if (!lm.silent || now - lm.silent_shown >= LM_SILENT_AGAIN)
    {
      if (!lm.silent)
      {
        lm.silent_since = lm.last_heard;
        ++lm.silences;
      }
      lm.silent = true;
      lm.silent_shown = now;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: nothing heard from {} for {:.1f} s (frame {}, scene '{}' frame "
                     "{}; their last change '{}' -> '{}'; {} of their pads waiting; silence {} "
                     "of this stay)",
                     lm.peer_name, seconds(quiet), match.running + 1, lm.scene, lm.scene_frame,
                     lm.peer_from, lm.peer_to, lm.remote.size(), lm.silences);
      const std::string silence = fmt::format("No signal from {} for {} seconds", lm.peer_name,
                                              static_cast<int>(seconds(quiet)));
      if (!LeaveIsSaid(silence))
        Orca::UX::ShowToast(silence);
    }
  }
  else if (lm.silent && quiet < LM_SILENT_AFTER)
  {
    lm.silent = false;
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: {} is heard again at frame {} after {:.1f} s of nothing",
                   lm.peer_name, match.running + 1, seconds(now - lm.silent_since));
    Orca::UX::ShowToast(fmt::format("{} is back", lm.peer_name));
  }

  // 3. This player's saved tags and controls: sent once after the other player arrived (so both
  // PCs hold the same from then on), and again whenever they change.
  std::vector<u8> controls = Orca::Events::OwnControls();
  if ((!lm.controls_sent_once || controls != lm.controls_sent) &&
      controls.size() <= Orca::Net::MAX_CONTROLS)
  {
    const bool sent = LmSend(match, "controls", LmHex(controls));
    ++lm.controls_sends;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: this player's controls {} at frame {}: {} bytes, hash {:016x} "
                   "({} bytes before; send {} of this stay{})",
                   lm.controls_sent_once ? "CHANGED, sent again" : "sent once after the arrival",
                   match.running + 1, controls.size(),
                   controls.empty() ? 0 : XXH3_64bits(controls.data(), controls.size()),
                   lm.controls_sent.size(), lm.controls_sends,
                   sent ? "" : "; WARNING: the message could not be queued");
    lm.controls_sent = std::move(controls);
    lm.controls_sent_once = true;
  }
  // Theirs that came during a fight.
  if (lm.peer_controls_pending && !match.session)
    LmTakePeerControls(match);
}

// One frame outside a session with the other player in the room (RunSolo): this player's pad to
// their stream, their port from theirs.
void LmSoloPads(Match& match, int frame, Pads* pads)
{
  auto& lm = match.lm;
  if (lm.peer_seat >= 0 && (lm.phase == LmPhase::Countdown || lm.phase == LmPhase::Entered))
  {
    ++lm.menu_frames;
    // Without held buttons: both players' ports connected and at rest, the
    // same on both PCs, whatever either player presses. The same while the fight loads (at
    // rest, no press there can come to differ).
    (*pads)[match.local_seat] = Pad{};
    (*pads)[lm.peer_seat] = Pad{};
    return;
  }
  const std::string scene =
      Region::ReadSceneState(Core::System::GetInstance().GetMemory()).name;
  if (scene != lm.scene)
  {
    LmFlushPads(match);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: scene '{}' -> '{}' at frame {} (entry {}); {} of the other "
                   "player's pads waiting{}",
                   lm.scene, scene, frame, lm.scene_serial + 1, lm.remote.size(),
                   lm.remote.empty() ? std::string() :
                                       fmt::format(", the next from their '{}' (entry {})",
                                                   lm.remote.front().scene,
                                                   lm.remote.front().serial));
    // Stage 3d slice 2: the other PC is told, after the last pads of the scene left (the
    // messages keep their order), so it can follow without the press that did this.
    if (lm.peer_seat >= 0)
    {
      const MatchSync::MenuState menu =
          MatchSync::ReadMenuState(Core::System::GetInstance().GetMemory());
      std::string body = fmt::format("{}:{}:{}:{:x}:{:x}", lm.scene_serial + 1, lm.scene, scene,
                                     menu.stage, menu.variant);
      if (lm.scene == "scSelctCharacter" && lm.own_panel.readable &&
          lm.own_panel.player_kind == 1 && lm.own_panel.char_kind != 0x28)
      {
        body += fmt::format(":{:x}.{:x}.{:x}.{:x}", lm.own_panel.char_kind, lm.own_panel.colour,
                            lm.own_panel.gm_kind, lm.own_panel.gm_file);
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: this PC's own panel sent with the scene change: {}",
                       MatchSync::DescribePanel(lm.own_panel));
      }
      LmSend(match, "scene", body);
      std::string key;
      if (const std::string hex = LmSetStateHex(lm.scene, scene, &key); !hex.empty())
      {
        LmSend(match, "set", key + ":" + hex);
        LmSets().own[key] = hex;
        NOTICE_LOG_FMT(ROLLBACK, "Local menus: set state at '{}' sent: stage state {}, results {}",
                       key, hex.substr(0, 0x80), hex.substr(0x80, 64));
        LmCompareSet(key);
      }
    }
    // Their panel stays until this PC has left the character select it belongs to (it can
    // arrive before this PC is even on that screen).
    if (lm.scene == "scSelctCharacter")
      lm.peer_panel = {};
    lm.own_panel = {};
    lm.scene = scene;
    ++lm.scene_serial;
    lm.scene_frame = 0;
    lm.align_serial = 0xffffffff;
    // Their last change was about the scene this PC has now left.
    lm.peer_from.clear();
    lm.peer_to.clear();
    lm.no_pads_frames = 0;
    lm.follow_hold = 0;
    lm.follow_press = false;
    lm.follow_press_frames = 0;
    lm.follow_stage_written = false;
  }
  const s64 now = lm.scene_frame++;
  if (lm.peer_seat < 0)
    return;
  LmUpkeep(match, (*pads)[match.local_seat]);
  // The panel is gone by the time the scene change is seen, so it is read while the screen is up.
  if (lm.scene == "scSelctCharacter")
  {
    const MatchSync::CssPanel mine = MatchSync::ReadCssPanel(
        Core::System::GetInstance().GetMemory(),
        static_cast<u32>(Orca::Online::SeatPort(match.local_seat)));
    if (mine.readable)
      lm.own_panel = mine;
  }
  ++lm.menu_frames;
  if (lm.outbox.empty())
    lm.outbox_index = static_cast<u32>(now);
  lm.outbox.push_back((*pads)[match.local_seat]);
  if (lm.outbox.size() >= LM_PADS_PER_MESSAGE)
    LmFlushPads(match);

  auto& queue = lm.remote;
  // Their stream moved on to this scene while pads of an earlier one were left: those go.
  if (!queue.empty() && queue.front().scene != lm.scene)
  {
    const auto mine = std::ranges::find_if(
        queue, [&](const Match::LocalMenus::RemotePad& pad) { return pad.scene == lm.scene; });
    if (mine != queue.end())
    {
      lm.pads_scene_dropped += static_cast<u64>(mine - queue.begin());
      queue.erase(queue.begin(), mine);
    }
  }
  Pad pad = LmPausePad(lm.remote_last);
  if (!queue.empty() && queue.front().scene == lm.scene)
  {
    if (queue.front().serial != lm.align_serial)
    {
      // A new entry of theirs for this scene. Their pads keep their scene frame here; only when
      // they were in the scene long before this PC (a friend arriving) do they start at once.
      // Run 055102: played as they came, a held D-pad direction had one-frame holes wherever a
      // message was a frame late, the cursor's speed-up started over, and it stopped on another
      // character. So every pad of an entry plays at its scene frame plus one fixed number: zero
      // when they are comfortably ahead of this PC, otherwise whatever puts the first one
      // LM_JITTER frames from now. Nothing is skipped; a gap in their stream starts over.
      lm.align_serial = queue.front().serial;
      const s64 ahead = static_cast<s64>(queue.front().index) - now;
      lm.align = ahead >= LM_JITTER && ahead <= LM_ALIGN_MOST ? 0 : ahead - LM_JITTER;
      static u64 s_timing_lines = 0;
      if (++s_timing_lines <= 200)
        NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: their pads of '{}' (their entry {}) start at their scene frame "
                     "{}, this game is at scene frame {}: {}",
                     lm.scene, lm.align_serial, queue.front().index, now,
                     lm.align == 0 ? fmt::format("held {} frames, played at their own scene frame",
                                                 ahead) :
                     lm.align > 0  ? fmt::format("too far ahead, played {} frames early from now on",
                                                 lm.align) :
                                     fmt::format("played {} frames late from now on", -lm.align));
    }
    const auto due = [&](const Match::LocalMenus::RemotePad& entry) {
      return static_cast<s64>(entry.index) - lm.align - now;
    };
    if (due(queue.front()) <= 0)
    {
      pad = queue.front().pad;
      queue.pop_front();
      ++lm.pads_used;
      // Test knob: some of their presses never arrive in this scene.
      if (const LmTestDrop& drop = LmTestDropKnob();
          drop.on && drop.host == !match.joining && (drop.scene == "*" || drop.scene == lm.scene))
      {
        GCPadStatus status = Orca::Net::DecodePad(pad);
        status.button &= static_cast<u16>(~drop.mask);
        pad = Orca::Net::EncodePad(status);
      }
    }
    else
    {
      ++lm.pads_early;
    }
    lm.no_pads_frames = 0;
  }
  else if (queue.empty())
  {
    // A gap in their stream (more than LM_JITTER frames late, or they are in a fight's loading):
    // the next pad sets the timing again.
    if (lm.align_serial != 0xffffffff)
      ++lm.pads_idle_skipped;  // counted as "timing set again" in the stream's totals
    lm.align_serial = 0xffffffff;
    ++lm.pads_starved;
  }
  else
  {
    ++lm.pads_ahead;
  }
  if (queue.empty() || queue.front().scene != lm.scene)
    ++lm.no_pads_frames;
  // Following out of the stage select (LmFollow): their port presses A while the game is still
  // choosing, on even ticks of the stage select's own clock so every press is a new one (as
  // Subspace's stage strikes press it).
  if (lm.follow_press && lm.scene == "scSelStage")
  {
    const MatchSync::MenuState menu =
        MatchSync::ReadMenuState(Core::System::GetInstance().GetMemory());
    GCPadStatus status = Orca::Net::DecodePad(LmPausePad(Pad{}));
    status.button = 0;
    if (menu.sss_task && menu.sss_state == 0 && (menu.sss_clock & 1) == 0)
      status.button |= PAD_BUTTON_A;
    pad = Orca::Net::EncodePad(status);
    ++lm.follow_press_frames;
  }
  (*pads)[lm.peer_seat] = pad;
  lm.remote_last = pad;
  if (lm.menu_frames % 1800 == 0)
    LmLogStream(match, fmt::format("at frame {}", frame).c_str());
}

// The fight is not played together: this game goes on in it alone (the other player's port fed
// from their stream, as in a menu) until its player leaves it.
void LmRefuse(Match& match, const std::string& why)
{
  auto& lm = match.lm;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {} REFUSED at frame {} (phase {}): {}; this game goes on "
                 "without a session until the fight scene ends",
                 lm.fight, match.running + 1, LmPhaseName(lm.phase), why);
  if (lm.peer_seat >= 0)
    LmSend(match, "over", why.substr(0, 200));
  lm.phase = LmPhase::Refused;
  lm.why = why;
  ++lm.fights_refused;
  Core::DisplayMessage(fmt::format("This match is not played together: {}", why), 10000);
  if (match.port)
    match.port->ResetPacing();
}

enum class LmWait
{
  Got,
  TimedOut,
  Gone,
  Stopped,
  PeerOver,
};

const char* LmWaitText(LmWait wait)
{
  switch (wait)
  {
  case LmWait::Got:
    return "arrived";
  case LmWait::TimedOut:
    return "nothing from the other player in time";
  case LmWait::Gone:
    return "the other player left";
  case LmWait::Stopped:
    return "this game is stopping";
  case LmWait::PeerOver:
    return "the other player's game gave this fight up";
  }
  return "?";
}

// Holds the game at the loop top until `ready` (no guest code runs; the room's own thread keeps
// the connection going), reading arrivals, leavings and messages meanwhile.
LmWait LmWaitFor(Core::System& system, Match& match, Clock::time_point since, const char* what,
                 const std::function<bool()>& ready,
                 std::chrono::seconds limit = LM_WAIT_LIMIT)
{
  // Read gaps (log only): the whole hold counts as the fight barrier's.
  const Rollback::GapTime gap_time(Rollback::GapCause::FightBarrier);
  auto next_note = std::chrono::seconds(5);
  for (;;)
  {
    if (!Orca::Online::RoomEnded())
    {
      LmPeerEvents(match);
      LmTakeMessages(match);
    }
    if (ready())
      return LmWait::Got;
    if (match.lm.peer_seat < 0 || Orca::Online::RoomEnded())
      return LmWait::Gone;
    if (LmTake(match, "over"))
      return LmWait::PeerOver;
    if (Stopping(system))
      return LmWait::Stopped;
    const auto waited = Clock::now() - since;
    if (waited > limit)
      return LmWait::TimedOut;
    if (waited > next_note)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: still waiting for {} after {} s ({} "
                               "messages unread)",
                     match.lm.fight, what, next_note.count(), match.lm.inbox.size());
      next_note += std::chrono::seconds(5);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

// Step 1, scene entry. `pending`: the fight scene is queued, not yet current.
void LmEnterFight(const Core::CPUThreadGuard& guard, Match& match, bool pending)
{
  auto& lm = match.lm;
  Core::System& system = guard.GetSystem();
  const auto since = Clock::now();
  lm.report_id = 0;
  lm.report_end = 0;
  lm.session_first = -1;
  LmFlushPads(match);
  LmTakeMessages(match);
  // Earlier fights' messages are done with. The host numbers the fights; its "over" tells the
  // joiner a fight it never entered has gone by.
  const u32 fight_before = lm.fight;
  for (const Orca::Net::SyncMessage& message : lm.inbox)
  {
    if (message.type == "over" && match.joining && message.match > 0)
      lm.fight = std::max(lm.fight, static_cast<u32>(message.match));
  }
  if (!match.joining)
  {
    // The joiner's picks that were followed by its giving a fight up are of that fight.
    std::size_t last_over = lm.inbox.size();
    for (std::size_t i = 0; i < lm.inbox.size(); ++i)
    {
      if (lm.inbox[i].type == "over")
        last_over = i;
    }
    std::size_t stale = 0;
    for (std::size_t i = last_over < lm.inbox.size() ? last_over : 0; i-- > 0;)
    {
      if (lm.inbox[i].type == "picks")
      {
        lm.inbox.erase(lm.inbox.begin() + static_cast<std::ptrdiff_t>(i));
        ++stale;
      }
    }
    if (stale > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: {} set(s) of the joiner's picks were of a fight it "
                               "gave up; dropped",
                     stale);
    }
  }
  // (The joiner's picks stay whatever their number: it numbers by guess, and the ones of a fight
  // it gave up have just gone.)
  std::erase_if(lm.inbox, [&](const Orca::Net::SyncMessage& message) {
    return message.match <= static_cast<int>(lm.fight) && message.type != "picks";
  });
  // The host gave up a fight this game never entered: most likely this one, reached too late.
  // Its next fight's setup may still be on the way, so a short wait and not the long one.
  const bool given_up = lm.fight > fight_before;
  if (given_up)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: the host's game gave up fight {} before this game entered a "
                   "fight (the last here was {}); waiting 3 s for a newer one's setup",
                   lm.fight, fight_before);
  }
  // Stage 3d, the setup by message. What a player picked is theirs to say, not what their button
  // presses happened to do on the other PC: each PC reads its own player's entry and worn name
  // tag here, where the menus have just built the setup and the fight scene has read nothing.
  // The joiner sends its own to the host; the host puts them into its setup and sends the whole
  // setup, the rules and its own tag; the joiner takes all of it.
  auto& memory = system.GetMemory();
  const u32 own_port = static_cast<u32>(Orca::Online::SeatPort(match.local_seat));
  const u32 peer_port = static_cast<u32>(Orca::Online::SeatPort(lm.peer_seat));
  if (const LmTestPick& knob = LmTestPickKnob(); knob.on && knob.host == !match.joining)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: TEST: this PC's own pick changed at the entry: {}",
                   MatchSync::TestWritePick(guard, own_port, knob.character, knob.costume));
  }
  if (const int stage = LmTestStageKnob(); stage >= 0 && !match.joining)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: TEST: the host's stage changed at the entry: {}",
                   MatchSync::TestWriteStage(guard, static_cast<u16>(stage), LmTestSongKnob()));
  }
  const std::vector<u8> own_entry = MatchSync::PlayerEntry(memory, own_port);
  const u32 own_slot = MatchSync::NameTagOf(memory, own_port);
  const Orca::UX::WornTag own_tag = Orca::UX::ReadWornTag(guard, own_slot);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: this PC's own picks at the entry (frame {}, the fight scene {}): "
                 "P{} entry {}; name-tag slot {} ({}{}{}); P{}'s entry as their button presses "
                 "left it here {} (name-tag slot {})",
                 match.running + 1, pending ? "queued" : "current", own_port + 1,
                 LmHex(own_entry), own_slot, LmTagName(own_tag), own_tag.worn ? ", controls " : "",
                 own_tag.worn ? LmHex(own_tag.profile) : std::string(), peer_port + 1,
                 LmHex(MatchSync::PlayerEntry(memory, peer_port)),
                 MatchSync::NameTagOf(memory, peer_port));
  // Their worn tag into this game: a slot of this PC's own table that holds it, written as their
  // entry's name-tag number.
  const auto wear_theirs = [&](const Orca::UX::WornTag& tag) {
    u32 slot = MatchSync::NO_NAME_TAG;
    std::string note = "they wear none";
    if (tag.worn)
    {
      const int lent = Orca::UX::LendTag(guard, static_cast<int>(peer_port), tag, &note);
      if (lent >= 0)
        slot = static_cast<u32>(lent);
      else
        note = "WARNING: " + note + "; their fighter has NO name tag here";
    }
    const u32 before = MatchSync::NameTagOf(memory, peer_port);
    const bool written = MatchSync::WriteNameTag(guard, peer_port, slot);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: P{}'s name tag {}{}{}: {}; their entry's name-tag slot "
                   "{} -> {}{}",
                   lm.fight, peer_port + 1, LmTagName(tag), tag.worn ? ", controls " : "",
                   tag.worn ? LmHex(tag.profile) : std::string(), note, before, slot,
                   written ? "" : " (WARNING: could not be written)");
  };
  std::vector<u8> host_block;
  if (!match.joining)
  {
    ++lm.fight;
    lm.seed = NewHistorySeed();
    std::optional<Orca::Net::SyncMessage> picks;
    const LmWait wait = LmWaitFor(system, match, since, "the joiner's picks", [&] {
      // The last to arrive.
      for (auto it = lm.inbox.begin(); it != lm.inbox.end();)
      {
        if (it->type == "picks")
        {
          picks = std::move(*it);
          it = lm.inbox.erase(it);
        }
        else
        {
          ++it;
        }
      }
      return picks.has_value();
    });
    if (lm.peer_seat < 0)
      return;
    if (wait != LmWait::Got)
    {
      lm.phase = LmPhase::Entered;
      LmRefuse(match, fmt::format("the joiner's game never reached the match ({})",
                                  LmWaitText(wait)));
      return;
    }
    const std::vector<std::string_view> fields = LmFields(picks->body);
    const auto port = fields.size() == 4 ? LmNumber(fields[0]) : std::nullopt;
    const auto entry = fields.size() == 4 ? LmUnhex(fields[1]) : std::nullopt;
    const auto tag = fields.size() == 4 ? LmTagFrom(fields[2], fields[3]) : std::nullopt;
    if (!port || *port != static_cast<long long>(peer_port) || !entry || !tag)
    {
      lm.phase = LmPhase::Entered;
      LmRefuse(match, fmt::format("the joiner's picks could not be read ({} bytes, {} fields, "
                                  "port {})",
                                  picks->body.size(), fields.size(), port.value_or(-1)));
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: the joiner's picks after {:.0f} ms (sent as fight {}): "
                   "P{} entry {}: {}",
                   lm.fight, MsSince(since), picks->match, peer_port + 1, LmHex(*entry),
                   MatchSync::TakePlayerPicks(guard, peer_port, *entry));
    wear_theirs(*tag);
    host_block = MatchSync::InitBlock(memory);
    const std::vector<u8> setup = MatchSync::MatchSetup(memory);
    const std::vector<u8> rule = MatchSync::RuleBlock(memory);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: the host's match setup sent: {} bytes, hash {:016x}; "
                   "rules {}; host's name tag {}",
                   lm.fight, setup.size(), XXH3_64bits(setup.data(), setup.size()), LmHex(rule),
                   LmTagName(own_tag));
    lm.fight_id = static_cast<u32>(match.running + 1) & 0x7FFFFFFFu;
    LmSend(match, "init", fmt::format("{:08x}:{}:{}:{}:{}", lm.seed, LmHex(setup), LmHex(rule),
                                      LmTagText(own_tag), lm.fight_id));
  }
  else
  {
    // The host numbers the fights; this is a guess it does not depend on.
    LmSendAs(lm.fight + 1, "picks",
             fmt::format("{}:{}:{}", own_port, LmHex(own_entry), LmTagText(own_tag)));
    std::optional<Orca::Net::SyncMessage> init;
    const LmWait wait = LmWaitFor(system, match, since, "the host's match setup", [&] {
      // The newest: an older one is a fight the host gave up before this game got here.
      for (auto it = lm.inbox.begin(); it != lm.inbox.end();)
      {
        if (it->type == "init" && it->match > static_cast<int>(lm.fight) &&
            (!init || it->match > init->match))
        {
          init = std::move(*it);
          it = lm.inbox.erase(it);
        }
        else
        {
          ++it;
        }
      }
      return init.has_value();
    }, given_up ? std::chrono::seconds(3) : LM_WAIT_LIMIT);
    if (lm.peer_seat < 0)
      return;
    if (wait != LmWait::Got)
    {
      // (The fight keeps the last number: the host's numbers are the only ones.)
      lm.phase = LmPhase::Entered;
      LmRefuse(match, given_up ? std::string("the host's game had given this match up") :
                                 fmt::format("the host's match setup never arrived ({})",
                                             LmWaitText(wait)));
      return;
    }
    lm.fight = static_cast<u32>(init->match);
    // <seed>:<the whole setup>:<rules>:<host's tag name>:<host's tag controls>:<fight id>
    const std::vector<std::string_view> fields = LmFields(init->body);
    const bool init_sized = fields.size() == 5 || fields.size() == 6;
    const auto seed = init_sized ? LmNumber(fields[0], 16) : std::nullopt;
    const auto setup = init_sized ? LmUnhex(fields[1]) : std::nullopt;
    const auto rule = init_sized ? LmUnhex(fields[2]) : std::nullopt;
    const auto tag = init_sized ? LmTagFrom(fields[3], fields[4]) : std::nullopt;
    const auto fight_id = fields.size() == 6 ? LmNumber(fields[5]) : std::nullopt;
    lm.fight_id = fight_id && *fight_id > 0 && *fight_id <= 0x7FFFFFFF ?
                      static_cast<u32>(*fight_id) :
                      0;
    if (!seed || !setup || setup->size() != MatchSync::MATCH_SETUP_SIZE || !rule || !tag)
    {
      lm.phase = LmPhase::Entered;
      LmRefuse(match, fmt::format("the host's match setup could not be read ({} bytes, {} fields)",
                                  init->body.size(), fields.size()));
      return;
    }
    lm.seed = static_cast<u32>(*seed);
    host_block.assign(setup->begin(), setup->begin() + MatchSync::INIT_BLOCK_SIZE);
    // What the host's game holds for this PC's own player is what this PC sent it, unless the
    // host's game could not take it: said, since the player then fights as something else.
    const std::vector<u8> before = MatchSync::MatchSetup(memory);
    // The game creates the loader for the scenery parts of Lylat Cruise (stage 0x13) and Castle
    // Siege (0x19) only when the stage is one of the two as scMemoryChange runs, which was before
    // this entry with this game's own stage. The host's stage written now would then load without
    // its parts and the fight desync: nothing of the host's is taken, this game plays its own
    // fight alone (the setup's stage kind is the u16 at +0x12, the sub-stage the byte at +0x14).
    constexpr u32 LM_SETUP_STAGE = 0x12;
    const bool stage_readable = before.size() == MatchSync::MATCH_SETUP_SIZE;
    const u16 own_stage = stage_readable ? static_cast<u16>(before[LM_SETUP_STAGE] << 8 |
                                                            before[LM_SETUP_STAGE + 1]) :
                                           u16{0};
    const u16 host_stage =
        static_cast<u16>((*setup)[LM_SETUP_STAGE] << 8 | (*setup)[LM_SETUP_STAGE + 1]);
    const auto has_parts = [](u16 part_stage) { return part_stage == 0x13 || part_stage == 0x19; };
    if (stage_readable && has_parts(host_stage) && !has_parts(own_stage))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: fight {}: STAGE GUARD at frame {}: the host's setup has stage "
                     "{:04x} variant {:#x}, this game's stage select left with stage {:04x} variant "
                     "{:#x}: this game made no loader for that stage's scenery parts (stages 0013 "
                     "and 0019 need it from scMemoryChange on); nothing of the host's setup is "
                     "taken and the fight is refused",
                     lm.fight, match.running + 1, host_stage,
                     (*setup)[MatchSync::INIT_BLOCK_VARIANT], own_stage,
                     before[MatchSync::INIT_BLOCK_VARIANT]);
      lm.phase = LmPhase::Entered;
      LmRefuse(match, fmt::format("this game's stage select left with another stage ({:04x}) "
                                  "than the host's ({:04x}), which can't be loaded this late",
                                  own_stage, host_stage));
      return;
    }
    if (stage_readable && (own_stage != host_stage || before[MatchSync::INIT_BLOCK_VARIANT] !=
                                                          (*setup)[MatchSync::INIT_BLOCK_VARIANT]))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: fight {}: STAGE TAKEN at the entry (frame {}): this game's stage "
                     "select left with stage {:04x} variant {:#x}, the host's setup has stage "
                     "{:04x} variant {:#x}; written after this game's scMemoryChange",
                     lm.fight, match.running + 1, own_stage,
                     before[MatchSync::INIT_BLOCK_VARIANT], host_stage,
                     (*setup)[MatchSync::INIT_BLOCK_VARIANT]);
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: the host's match setup after {:.0f} ms ({} bytes, hash "
                   "{:016x}; this game's was {:016x}): {}",
                   lm.fight, MsSince(since), setup->size(),
                   XXH3_64bits(setup->data(), setup->size()),
                   XXH3_64bits(before.data(), before.size()),
                   MatchSync::TakeHostSetup(guard, *setup));
    const std::vector<u8> own_after = MatchSync::PlayerEntry(memory, own_port);
    if (own_after.size() == own_entry.size() && !own_entry.empty() &&
        (own_after[0] != own_entry[0] || own_after[5] != own_entry[5]))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: fight {}: WARNING: the host's setup has this PC's own player as "
                     "character {:#x} costume {:#x}, not the {:#x} / {:#x} picked here",
                     lm.fight, own_after[0], own_after[5], own_entry[0], own_entry[5]);
    }
    // The host's rules stand in this game's for the fight; this PC's own come back after it.
    if (match.lm_own_rule.empty())
      match.lm_own_rule = MatchSync::RuleBlock(memory);
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: the host's rules {} over this game's {}: {}",
                   lm.fight, LmHex(*rule), LmHex(match.lm_own_rule),
                   MatchSync::WriteRuleBlock(guard, *rule));
    wear_theirs(*tag);
  }
  // The ranked set's record of this fight carries this number on both PCs (RankedSet::Frame
  // writes it over its own frame count while the fight is on; nothing reads it outside a ranked
  // room).
  Orca::UX::RankedSet::SetFightId(lm.fight_id);
  lm.report_id = lm.fight_id;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {}: the fight's id for the set record and the game's report "
                 "is {} ({}; this PC's own frame is {}){}",
                 lm.fight, lm.fight_id, match.joining ? "the host's, from its setup" : "this host's frame",
                 match.running + 1,
                 lm.fight_id == 0 ? "; WARNING: none came with the host's setup, each PC keeps its "
                                    "own frame" :
                                    "");
  const auto seeds = MatchSync::MatchSeeds(lm.seed, lm.fight);
  const std::string start = MatchSync::WriteMatchStart(guard, seeds);
  lm.phase = LmPhase::Entered;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {} entered at frame {} ({}, the fight scene {}; seed {:08x}; "
                 "init block {}; waited {:.0f} ms): {}",
                 lm.fight, match.running + 1, match.joining ? "joiner" : "host",
                 pending ? "queued" : "current", lm.seed, LmHex(host_block), MsSince(since),
                 start);
  if (match.port)
    match.port->ResetPacing();
}

// Step 2, the barrier at the first simulated frame.
void LmBarrier(const Core::CPUThreadGuard& guard, Match& match)
{
  auto& lm = match.lm;
  Core::System& system = guard.GetSystem();
  auto& memory = system.GetMemory();
  const auto since = Clock::now();
  const MatchSync::Snapshot mine = MatchSync::TakeSnapshot(memory);
  const u32 humans = MatchSync::HumanPorts(memory);
  const u64 setup = MatchSync::SetupHash(mine.parts);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {}: at the barrier (frame {}, {}, human ports {:#x}, setup "
                 "{:016x}, {} tasks, order {:016x}); {} pads of theirs unused",
                 lm.fight, match.running + 1, match.joining ? "joiner" : "host", humans, setup,
                 MatchSync::TaskCount(mine.order), MatchSync::TaskOrderHash(mine.order),
                 lm.remote.size());
  // Nothing of an earlier fight's session may reach the next one: neither PC has one now.
  if (Orca::Net::Transport* transport = Orca::Online::Transport())
    transport->Receive();
  LmSend(match, "state", fmt::format("{:x}\n{}", humans, MatchSync::Pack(mine)));

  std::optional<MatchSync::Snapshot> theirs;
  u32 their_humans = 0;
  std::string unreadable;
  LmWait wait = LmWaitFor(system, match, since, "the other player's match state", [&] {
    const auto message = LmTake(match, "state");
    if (!message)
      return false;
    const std::string_view body = message->body;
    const std::size_t line = body.find('\n');
    const auto ports = line == std::string_view::npos ? std::nullopt :
                                                        LmNumber(body.substr(0, line), 16);
    if (ports)
      theirs = MatchSync::UnpackSnapshot(body.substr(line + 1));
    if (!ports || !theirs)
      unreadable = fmt::format("{} bytes", body.size());
    else
      their_humans = static_cast<u32>(*ports);
    return true;
  });
  if (lm.peer_seat < 0)
    return;
  if (wait != LmWait::Got || !theirs)
  {
    LmRefuse(match, wait != LmWait::Got ?
                        fmt::format("the other player's game never reached the match's start ({})",
                                    LmWaitText(wait)) :
                        fmt::format("the other player's match state could not be read ({})",
                                    unreadable));
    return;
  }
  const double state_ms = MsSince(since);
  // The players: both ports human here and there.
  const u32 want = (1u << Orca::Online::SeatPort(match.local_seat)) |
                   (1u << Orca::Online::SeatPort(lm.peer_seat));
  const std::vector<std::string> differ = MatchSync::SetupDifference(mine.parts, theirs->parts);
  std::string problem;
  if ((humans & want) != want || humans != their_humans)
  {
    problem = fmt::format("the match's players differ (human ports {:#x} here, {:#x} there; the "
                          "room's two players are ports {:#x})",
                          humans, their_humans, want);
  }
  else if (!differ.empty())
  {
    problem = "the match setup differs in";
    for (const std::string& name : differ)
      problem += " [" + name + "]";
  }
  if (!problem.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: setup here: {}", lm.fight,
                   MatchSync::DescribeSetup(mine.parts));
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: setup there: {}", lm.fight,
                   MatchSync::DescribeSetup(theirs->parts));
    LmRefuse(match, problem);
    return;
  }
  bool all_same = false;
  const std::string before = MatchSync::Compare(mine, *theirs, &all_same);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {}: the other player's state after {:.0f} ms: {} with this "
                 "game's: {}",
                 lm.fight, state_ms, all_same ? "ALL SAME" : "DIFFERENT", before);
  // Stage 3d: the parts that are not in the key yet, byte by byte, and what the scene built.
  const auto part_of = [](const std::vector<MatchSync::SetupPart>& parts,
                          std::string_view name) -> const std::vector<u8>* {
    for (const MatchSync::SetupPart& part : parts)
    {
      if (part.name == name)
        return &part.bytes;
    }
    return nullptr;
  };
  for (const char* name : {"whole setup", "setup head", "pad layouts"})
  {
    const std::vector<u8>* here = part_of(mine.parts, name);
    const std::vector<u8>* there = part_of(theirs->parts, name);
    std::string text;
    u32 differing = 0;
    if (here && there && here->size() == there->size())
    {
      for (std::size_t i = 0; i < here->size(); ++i)
      {
        if ((*here)[i] == (*there)[i])
          continue;
        if (differing++ < 24)
          text += fmt::format(" +{:#x} {:02x}/{:02x}", i, (*here)[i], (*there)[i]);
      }
    }
    NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: {} (not in the key): {}{}", lm.fight, name,
                   !here || !there ? "MISSING on one side" :
                   here->size() != there->size() ? "DIFFERENT sizes" :
                   differing == 0 ? fmt::format("the same on both PCs ({} bytes)", here->size()) :
                                    fmt::format("{} bytes DIFFER (here/there):", differing),
                   text);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: tasks here: {}", lm.fight,
                 MatchSync::TaskNames(mine.order));
  if (match.joining)
  {
    // The controller layouts the fight plays with: the host's, whatever each game copied from
    // its own name-tag table (the line above says whether they came out the same).
    if (const std::vector<u8>* layouts = part_of(theirs->parts, "pad layouts"))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: joiner took the host's controller layouts: "
                               "{}",
                     lm.fight, MatchSync::WritePadLayouts(guard, *layouts));
    }
    const std::string block = MatchSync::WriteSyncBlock(guard, theirs->block);
    const int relinked = MatchSync::ApplyTaskOrder(guard, theirs->order);
    if (relinked < 0)
    {
      LmRefuse(match, "this game built the match from other tasks than the host's (the task "
                      "lists can't be put in the host's order)");
      return;
    }
    bool same_after = false;
    const std::string after =
        MatchSync::Compare(MatchSync::TakeSnapshot(memory), *theirs, &same_after);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: joiner took the host's sync block ({}) and task order "
                   "({} lists relinked); against the host's now: {}: {}",
                   lm.fight, block, relinked, same_after ? "ALL SAME" : "STILL DIFFERENT", after);
    LmSend(match, "applied", fmt::format("{}:{}", same_after ? 1 : 0, relinked));
  }
  else
  {
    std::string answer;
    wait = LmWaitFor(system, match, since, "the joiner to take this game's state", [&] {
      const auto message = LmTake(match, "applied");
      if (message)
        answer = message->body;
      return message.has_value();
    });
    if (lm.peer_seat < 0)
      return;
    if (wait != LmWait::Got)
    {
      LmRefuse(match, fmt::format("the joiner never took this game's match state ({})",
                                  LmWaitText(wait)));
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: the joiner took this game's state after {:.0f} ms: {} "
                   "(same after : lists relinked = {})",
                   lm.fight, MsSince(since),
                   answer.starts_with("1:") ? "all the same there now" :
                                              "WARNING: something still differs there",
                   answer);
  }
  lm.phase = LmPhase::Countdown;
  match.port->ResetPacing();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {}: barrier passed in {:.0f} ms; both ports at rest until "
                 "game frame {}",
                 lm.fight, MsSince(since), MatchSync::DEFAULT_START_FRAME);
}

// Step 4's end: the fight's session, from the agreed frame number.
bool LmStartSession(Match& match, int start, double waited_ms)
{
  auto& lm = match.lm;
  Orca::Net::Transport* const transport = Orca::Online::Transport();
  if (!transport || start <= match.running || start > (1 << 29))
  {
    LmRefuse(match, !transport ? std::string("no connection to the other player's game") :
                                 fmt::format("the session's first frame {} does not fit this "
                                             "game's frame {}",
                                             start, match.running + 1));
    return false;
  }
  Orca::Net::Config config = SessionConfig();
  config.per_peer_inputs = false;
  config.prediction_window = WindowFor(false);
  config.local_seat = match.local_seat;
  config.co_seats.clear();
  // No authority: neither side sends the other a roster or a history. Both seats play from the
  // session's first frame to its last.
  config.authority_seat = -1;
  config.start_frame = start;
  config.start_pad = Pad{};
  std::array<Orca::Net::SeatPlan, Orca::Net::MAX_SEATS> plan{};
  plan[match.local_seat] = {0, Orca::Net::NEVER, 0};
  plan[lm.peer_seat] = {0, Orca::Net::NEVER, 0};
  config.plan = plan;
  const int delta = start - 1 - match.running;
  match.running = start - 1;
  Harness::ShiftFrames(delta);
  // The results tracker follows frame by frame; without this the jump reads as a break and the
  // fight it was following is dropped (no result reported for it).
  Orca::UX::Tracker().Shift(delta);
  match.log.clear();
  match.log_base = start;
  ClearQueuedLocal(match);
  match.session = std::make_unique<Orca::Net::Session>(config, SessionGame(match), *transport);
  match.stall_budget.Clear();
  SeedRoundTrips(match);
  Orca::Online::SetSessionActive(true);
  match.last_return.reset();
  match.idle_frames = 0;
  match.stats_frame = -1;
  match.port->SetCatchingUp(false);
  match.port->ResetPacing();
  lm.phase = LmPhase::Running;
  lm.session_first = start;
  ++lm.fights_played;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {}: session starts at frame {} (this game's frames moved on "
                 "by {}), game frame {}, seat {} against seat {}, input delay {} ({}), start "
                 "barrier {:.0f} ms; {}",
                 lm.fight, start, delta,
                 MatchSync::GameFrame(Core::System::GetInstance().GetMemory()), match.local_seat,
                 lm.peer_seat, match.session->Delay(), DelaySource(), waited_ms,
                 match.session->Error().empty() ? "no error" : match.session->Error());
  return true;
}

// Step 4, the start barrier at the countdown's last loop top (file loads are done: the caller
// runs after the IO wait).
void LmStartBarrier(const Core::CPUThreadGuard& guard, Match& match)
{
  auto& lm = match.lm;
  Core::System& system = guard.GetSystem();
  const auto since = Clock::now();
  NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: at the start barrier (frame {}, game frame {})",
                 lm.fight, match.running + 1, MatchSync::GameFrame(system.GetMemory()));
  LmSend(match, "ready", fmt::format("{}", match.running));
  int start = 0;
  if (!match.joining)
  {
    std::optional<long long> their_running;
    LmWait wait = LmWaitFor(system, match, since, "the joiner's countdown to end", [&] {
      const auto message = LmTake(match, "ready");
      if (message)
        their_running = LmNumber(message->body);
      return message.has_value();
    });
    if (lm.peer_seat < 0)
      return;
    if (wait != LmWait::Got || !their_running || *their_running < 0 ||
        *their_running > (1 << 29))
    {
      LmRefuse(match, fmt::format("the joiner's game never reached the session's start ({})",
                                  LmWaitText(wait)));
      return;
    }
    const double ready_ms = MsSince(since);
    // The way there and back, measured now: the joiner starts when "go" arrives, this game half
    // of this later.
    const auto ping_sent = Clock::now();
    LmSend(match, "ping", "");
    wait = LmWaitFor(system, match, since, "the joiner's answer",
                     [&] { return LmTake(match, "pong").has_value(); });
    if (lm.peer_seat < 0)
      return;
    if (wait != LmWait::Got)
    {
      LmRefuse(match, fmt::format("the joiner's game stopped answering at the session's start "
                                  "({})",
                                  LmWaitText(wait)));
      return;
    }
    const double round_trip_ms = std::min(MsSince(ping_sent), 5000.0);
    start = std::max(match.running, static_cast<int>(*their_running)) + LM_START_MARGIN + 1;
    LmSend(match, "go", fmt::format("{}", start));
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: go: session frame {} (frame {} here, {} there); the "
                   "joiner was ready after {:.0f} ms; message round trip {:.0f} ms (the room's "
                   "{} ms), this game starts in {:.0f} ms",
                   lm.fight, start, match.running + 1, *their_running + 1, ready_ms, round_trip_ms,
                   Orca::Online::RoundTripMs(), round_trip_ms / 2);
    const Rollback::GapTime gap_time(Rollback::GapCause::FightBarrier);
    std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(round_trip_ms / 2));
  }
  else
  {
    std::optional<long long> go;
    const LmWait wait = LmWaitFor(system, match, since, "the host's go", [&] {
      if (LmTake(match, "ping"))
        LmSend(match, "pong", "");
      const auto message = LmTake(match, "go");
      if (message)
        go = LmNumber(message->body);
      return message.has_value();
    });
    if (lm.peer_seat < 0)
      return;
    if (wait != LmWait::Got || !go)
    {
      LmRefuse(match, fmt::format("the host's game never started the session ({})",
                                  LmWaitText(wait)));
      return;
    }
    start = static_cast<int>(std::clamp<long long>(*go, 0, 1 << 30));
  }
  LmStartSession(match, start, MsSince(since));
}

// A fight's session is over (the fight scene ended, the other player left, or it failed): back
// to this game's own menus, with no session.
// `keep_result`: the fight ran to its end, so the game it opened is still to be read off the
// results screen. Any other end (the other player left or came back, the session failed) drops
// it, as before.
void LmEndFight(Match& match, const std::string& why, bool keep_result)
{
  auto& lm = match.lm;
  if (match.session)
  {
    const Orca::Net::Stats stats = match.session->GetStats();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {} over at frame {} ({}): {} rollbacks, {} checksums made, "
                   "{} matched, mismatch {}; {}",
                   lm.fight, match.running + 1, why, stats.rollbacks, stats.checksums_made,
                   stats.checksums_matched,
                   stats.desync_frame < 0 ? std::string("none") :
                                            fmt::format("at frame {}", stats.desync_frame),
                   match.session->Describe());
    LogStats(fmt::format("ended ({})", why).c_str());
    // Partial replays: a fight that ran to its scene's end (keep_result) is a normal end and is
    // never cut; every other end of a fight's session (the other player left, went silent or
    // came back, this player left, the session failed or desynced) is a cut, made while the
    // session exists.
    if (!keep_result)
      CutReplay(match, why.c_str(), "LmEndFight");
    else
      NOTICE_LOG_FMT(ROLLBACK, "Replay partial: not cut: fight {} ended normally ({}), frame {}",
                     lm.fight, why, match.running + 1);
    GoSolo(match, why.c_str(), nullptr);
    if (keep_result)
    {
      lm.report_end = match.running + 1;
      // GoSolo has done it for a game decided at game set.
      if (!Orca::UX::Tracker().DecidedGame())
        Orca::UX::Tracker().Adopt(Orca::Events::Resyncs());
    }
    // Pads read ahead for the session's later frames are not menu input.
    ClearQueuedLocal(match);
  }
  if (lm.peer_seat >= 0 && !match.joining)
    LmSend(match, "over", "");
  lm.phase = LmPhase::Menus;
  lm.remote_last = Pad{};
}

// Stage 3d slice 2: this game follows the other PC through the menus when the press that moved
// theirs did not move this one. Their "scene" message says where they went; once none of their
// pads are left for this PC's scene for LM_FOLLOW_GRACE frames (so the press has had its chance
// here), this game is moved by the menu's own exit: character select to stage select, stage
// select into the fight on their stage, stage select back to the character select.
constexpr u32 LM_FOLLOW_GRACE = 30;
constexpr u32 LM_FOLLOW_SETTLE = 60;
constexpr u32 LM_FOLLOW_RETRY = 120;
constexpr std::chrono::seconds LM_FOLLOW_FIGHT_MOST{50};

void LmFollow(const Core::CPUThreadGuard& guard, Match& match)
{
  auto& lm = match.lm;
  if (lm.peer_seat < 0 || lm.phase != LmPhase::Menus)
    return;
  // They wait at their fight's entry for 60 s at most: past that, following only starts a fight
  // they have given up.
  const bool bound =
      lm.peer_fight_bound && Clock::now() - lm.peer_bound_at < LM_FOLLOW_FIGHT_MOST;
  enum class Move { None, CssForward, StageForward, StageBack } move = Move::None;
  if (lm.scene == "scSelctCharacter" &&
      (bound || (lm.peer_from == "scSelctCharacter" && lm.peer_to == "scSelStage")))
  {
    move = Move::CssForward;
  }
  else if (lm.scene == "scSelStage" && bound)
  {
    move = Move::StageForward;
  }
  else if (lm.scene == "scSelStage" && lm.peer_from == "scSelStage" &&
           lm.peer_to == "scSelctCharacter")
  {
    move = Move::StageBack;
  }
  // The joiner's stage select does not leave with another stage than the host's when the host's
  // is known while this game still shows its own as taken (the scene has not read it yet): the
  // taken stage is made the host's, as FOLLOW does below, so scMemoryChange asks for that stage's
  // loaders. Nothing is written when the two agree. (0x42: the host chose at random; the stage
  // is then not known here.) A stage select that left before the host's is not covered: the
  // guard at the fight's entry (LmEnterFight) is for that.
  if (match.joining && bound && lm.scene == "scSelStage" && !lm.follow_press &&
      lm.peer_stage != 0 && lm.peer_stage != 0x42)
  {
    const MatchSync::MenuState menu = MatchSync::ReadMenuState(guard.GetSystem().GetMemory());
    if (menu.sss_task && menu.sss_state >= 2 && menu.sss_state != 0xFFFFFFFF &&
        (menu.sss_taken != lm.peer_stage || menu.sss_sel_kind != 1))
    {
      bool done = false;
      const std::string what =
          MatchSync::WriteTakenStage(guard, lm.peer_stage, lm.peer_variant, &done);
      if (!lm.follow_stage_written)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Local menus: STAGE at frame {}: this game's stage select took another stage "
                       "than the host's {:04x} (state {}, scene frame {}); made the host's before "
                       "the scene reads it: {}{}",
                       match.running + 1, lm.peer_stage, menu.sss_state, lm.scene_frame, what,
                       done ? "" : " (WARNING: not written)");
      }
      lm.follow_stage_written = true;
    }
  }
  if (move == Move::None || lm.no_pads_frames < LM_FOLLOW_GRACE ||
      lm.scene_frame < LM_FOLLOW_SETTLE)
  {
    return;
  }
  // Out of the stage select by the game's own way. Run 073014: writing the scene's exit code
  // directly started the fight on the right stage, and 21 s into it the game crashed in the
  // audio library (__AXSyncPBs, __AXServiceVPB): the stage select's own exit (its fade, its
  // music stop) had not run. So A is pressed for them, the game takes whatever tile their cursor
  // is on, and the taken stage is made theirs before the scene reads it.
  if (move == Move::StageForward)
  {
    auto& memory = guard.GetSystem().GetMemory();
    const MatchSync::MenuState menu = MatchSync::ReadMenuState(memory);
    if (!lm.follow_press && lm.follow_hold == 0)
    {
      lm.follow_press = true;
      lm.follow_press_frames = 0;
      lm.follow_stage_written = false;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: FOLLOW at frame {} (scene '{}' frame {}, {} frames with none of "
                     "their pads left for it; they went into the fight on stage {:04x} variant "
                     "{:#x}): stage select into the fight: pressing A for them ({})",
                     match.running + 1, lm.scene, lm.scene_frame, lm.no_pads_frames, lm.peer_stage,
                     lm.peer_variant, MatchSync::DescribeMenu(menu));
    }
    if (lm.follow_hold > 0)
      --lm.follow_hold;
    if (lm.follow_press && menu.sss_task && menu.sss_state >= 2 &&
        menu.sss_state != 0xFFFFFFFF &&
        (menu.sss_taken != lm.peer_stage || menu.sss_sel_kind != 1 || !lm.follow_stage_written))
    {
      bool done = false;
      const std::string what =
          MatchSync::WriteTakenStage(guard, lm.peer_stage, lm.peer_variant, &done);
      if (!lm.follow_stage_written)
      {
        ++(done ? lm.follows : lm.follows_failed);
        NOTICE_LOG_FMT(ROLLBACK,
                       "Local menus: FOLLOW at frame {}: the game took a stage after {} frames of "
                       "pressing; made theirs: {} ({} followed, {} not, so far)",
                       match.running + 1, lm.follow_press_frames, what, lm.follows,
                       lm.follows_failed);
      }
      lm.follow_stage_written = true;
    }
    else if (lm.follow_press && menu.sss_state == 0 && lm.follow_press_frames > 180)
    {
      ++lm.follows_failed;
      lm.follow_press = false;
      lm.follow_hold = 600;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: WARNING: FOLLOW at frame {}: the stage select took no stage in "
                     "{} frames of pressing A for them (their cursor is on no stage here?); tried "
                     "again in 10 s ({})",
                     match.running + 1, lm.follow_press_frames, MatchSync::DescribeMenu(menu));
    }
    return;
  }
  if (lm.follow_hold > 0)
  {
    --lm.follow_hold;
    return;
  }
  const u32 own_port = static_cast<u32>(Orca::Online::SeatPort(match.local_seat));
  const u32 peer_port = static_cast<u32>(Orca::Online::SeatPort(lm.peer_seat));
  // Lock-in: their own panel, as they left with it, goes into this PC's panel for them first, so
  // a coin press of theirs that never came down here (or came down on another character) does
  // not block or change the exit.
  if (move == Move::CssForward && lm.peer_panel.readable)
  {
    const MatchSync::CssPanel here =
        MatchSync::ReadCssPanel(guard.GetSystem().GetMemory(), peer_port);
    // A coin of theirs still on a hand here counts too: the exit would build a random fighter
    // for them even with the right character on the panel.
    if (here.readable && (!here.Same(lm.peer_panel) || here.coin_on_hand))
    {
      bool wrote = false;
      const std::string panel = MatchSync::WriteCssPanel(guard, peer_port, lm.peer_panel, &wrote);
      lm.panel_writes += wrote ? 1 : 0;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: FOLLOW at frame {}: their panel here differs from the one they "
                     "left with; {} ({} panel(s) written so far)",
                     match.running + 1, panel, lm.panel_writes);
    }
  }
  bool done = false;
  const std::string what =
      move == Move::CssForward ?
          MatchSync::ForceCharacterSelectForward(guard, (1u << own_port) | (1u << peer_port),
                                                 peer_port, &done) :
          MatchSync::ForceStageSelectBack(guard, &done);
  ++(done ? lm.follows : lm.follows_failed);
  // Said once a try, and a failed try is tried again: their coin may still come down.
  lm.follow_hold = LM_FOLLOW_RETRY;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: FOLLOW at frame {} (scene '{}' frame {}, {} frames with none of "
                 "their pads left for it; they went '{}' -> '{}'{}): {}: {} ({} followed, {} not, "
                 "so far)",
                 match.running + 1, lm.scene, lm.scene_frame, lm.no_pads_frames, lm.peer_from,
                 lm.peer_to, bound ? ", into the fight" : "",
                 move == Move::CssForward   ? "character select to the stage select" :
                 move == Move::StageForward ? "stage select into the fight" :
                                              "stage select back to the character select",
                 what, lm.follows, lm.follows_failed);
}

// One boundary of a fight's session (Boundary's session code without the drop-in parts).
std::optional<int> LmSessionStep(Core::System& system, Match& match,
                                 const std::function<Pad(int)>& local_pad,
                                 const FrameHook& on_frame,
                                 const std::function<void(int)>& local_pad_waiting,
                                 std::optional<int> rewound_to)
{
  auto& lm = match.lm;
  bool peer_silent = false;
  bool peer_left = false;
  std::chrono::nanoseconds waited{};
  const auto step_start = Clock::now();
  auto stall_published = step_start;
  bool stall_shown = false;
  const int stalls_before = match.session->GetStats().stalls;
  const int running_before = match.running;
  std::optional<Orca::Perf::StepScope> perf_scope;
  perf_scope.emplace();
  const Orca::Net::Step step = StepSession(
      *match.session, *match.port, match.running, local_pad,
      [&] {
        if (local_pad_waiting)
          local_pad_waiting(match.local_seat);
        const auto poll_time = Clock::now();
        if (poll_time - stall_published > std::chrono::milliseconds(10))
        {
          stall_published = poll_time;
          stall_shown = true;
          PublishStall(match, MsSince(step_start));
          Orca::Events::NotifyStall(static_cast<int>(MsSince(step_start)));
          peer_left = match.joining ? Orca::Online::HostLeftPending() :
                                      !Orca::Online::LeftSeatsPending().empty();
        }
        return peer_left || Stopping(system);
      },
      std::chrono::milliseconds{1}, PEER_SILENCE_LIMIT, &peer_silent, &waited, {},
      TestHooksOn() ? nullptr : &match.stall_budget);
  perf_scope.reset();
  Orca::Perf::AddWait(waited);
  Rollback::NoteBoundaryWait(waited);
  Rollback::Diag::NoteInputWait(std::chrono::duration<double, std::milli>(waited).count());
  match.last_return = Clock::now();
  if (stall_shown)
    PublishStall(match, 0);
  for (const std::string& note : match.session->TakeDelayNotes())
    NOTICE_LOG_FMT(ROLLBACK, "Online match: {}", note);
  if (match.session->GetStats().stalls > stalls_before)
    match.stats_stall_ms += MsSince(step_start);
  if (step.kind == Orca::Net::StepKind::Rollback)
  {
    Orca::Perf::NoteRollback(running_before - step.frame + 1);
    match.stats_rbmax = std::max(match.stats_rbmax, running_before - step.frame + 1);
    auto* record = Orca::Net::ReplayRecordingScope::Frame(step.frame);
    auto ports = PortsAt(match, step.frame);
    auto canonical = Orca::Net::SyncedPorts(ports);
    if (record)
    {
      record->ports =
          std::make_shared<const std::vector<Orca::Events::PortInfo>>(std::move(canonical));
    }
    Orca::Net::ReplayScope replay_scope(record, true);
    ReplayFrameHook(system, match, step.frame, true, ports, false, on_frame, true);
  }
  if (step.kind == Orca::Net::StepKind::Run || step.kind == Orca::Net::StepKind::Rollback)
  {
    match.running = step.frame;
    PublishStats(match);
    // The same line on both PCs carries the same hash while they agree (the summary pairs them).
    static int s_chain_logged = 0;
    const auto& chain = match.session->GetStats();
    if (chain.chain_count != s_chain_logged)
    {
      s_chain_logged = chain.chain_count;
      if (chain.chain_count > 0)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Checksum chain: {} checksums through frame {}: {:016x}; {} matched "
                       "against the other side (frames {} to {}), {} of theirs waiting",
                       chain.chain_count, chain.chain_frame, chain.chain_mark,
                       chain.checksums_matched, chain.first_compared_frame,
                       chain.last_compared_frame, chain.peer_checksums_waiting);
      }
    }
    if (step.kind == Orca::Net::StepKind::Run && !match.session->Resimulating() &&
        step.frame % 1800 == 0)
    {
      LogStats(fmt::format("at frame {}", step.frame).c_str());
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: fight {}: {}", lm.fight, match.session->Describe());
    }
    return step.kind == Orca::Net::StepKind::Rollback ? std::optional<int>(step.frame) :
                                                         rewound_to;
  }
  if (step.kind != Orca::Net::StepKind::Ended)
  {
    ERROR_LOG_FMT(ROLLBACK, "Online: unexpected session step {} at frame {}",
                  static_cast<int>(step.kind), step.frame);
    return rewound_to;
  }
  if (Stopping(system))
    return rewound_to;
  // The session ended under the fight: the other player left or went silent, or it failed.
  const std::string error = match.session->Error();
  const bool desync = Orca::Online::IsDesync(error);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Local menus: fight {}: the session ended at frame {}: {}; session state: {}",
                 lm.fight, match.running + 1,
                 !error.empty() ? error :
                 peer_left      ? std::string("the other player left the room") :
                 peer_silent    ? std::string("no word from the other player") :
                                  std::string("no error"),
                 match.session->Describe());
  if (desync)
  {
    ++s_desyncs;
    Orca::Online::ReportDesync();
    ReportDesync(system, fmt::format("this game found the desync ({})", error));
  }
  else if (!error.empty() || peer_silent)
  {
    Orca::Online::ReportSessionEnd(error, match.session->ErrorFromPeer());
  }
  const std::string said = desync      ? "The two games no longer agree: this match is over" :
                           peer_silent ? std::string(PEER_SILENT_SENTENCE) :
                           peer_left   ? fmt::format("{} left", lm.peer_name) :
                                         fmt::format("The match's connection ended: {}",
                                                     error.empty() ? "stopped" : error);
  if (desync || !LeaveIsSaid(said))
    Core::DisplayMessage(said, 6000);
  const std::string why = desync      ? "desync" :
                          peer_left   ? "the other player left" :
                          peer_silent ? "the other player went silent" :
                                        "the session failed";
  LmEndFight(match, why);
  // The fight scene goes on here alone; its next start is a new fight.
  lm.phase = LmPhase::Refused;
  lm.why = why;
  LmLogStream(match, "after the session's end");
  RunSolo(match, local_pad);
  return rewound_to;
}

static std::optional<int> SessionBoundary(
    Core::System& system, Match& match,
    const std::function<Orca::Net::Pad(int)>& local_pad, const FrameHook& on_frame,
    const std::function<void(int)>& local_pad_waiting, std::optional<int> rewound_to,
    bool doubles, const std::function<bool()>& stopping, std::chrono::milliseconds silence_limit,
    const std::function<std::vector<int>()>& left_in_play);

std::optional<int> Boundary(Core::System& system,
                            const std::function<Orca::Net::Pad(int local_seat)>& local_pad,
                            const FrameHook& on_frame,
                            const std::function<void(int local_seat)>& local_pad_waiting)
{
  Match& match = TheMatch();
  if (match.stale)
  {
    if (match.store)
      match.store->Cancel();
    match.session.reset();
    Orca::Online::SetSessionActive(false);
    match.port.reset();
    match.job.reset();
    match.download.reset();
    match = {};
    Orca::UX::Game().Css()->DisarmOwnPick();
    Orca::Perf::NewBoot();
  }
  if (match.finished)
    return std::nullopt;
  match.stats_held += LastFrameHeldFrames();

  std::optional<int> rewound_to;
  if (!match.started)
  {
    match.started = true;
    if (!match.on_state_changed)
    {
      match.on_state_changed = Core::AddOnStateChangedCallback([](Core::State state) {
        if (state != Core::State::Uninitialized)
          return;
        End("emulation stopped");
        TheMatch().stale = true;
      });
    }
    match.store = MakeStore();
    if (const std::string leave = Orca::GetEnv("ORCA_TEST_LEAVE_AT"); !leave.empty())
      match.leave_at = std::atoi(leave.c_str());
    Orca::UX::Game().LoadOwnControls();
    if (ReplayStream::ProductMode())
      match.replay_play = ReplayStream::Player::FromEnv();
    if (!match.replay_play)
      Orca::Online::Start();
    std::optional<bool> joining;
    while (!match.replay_play && !(joining = Orca::Online::Joining()) &&
           !Orca::Online::RoomEnded() && !Stopping(system))
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    match.joining = joining.value_or(false);
    if (match.joining)
    {
      while (Orca::Online::Seat() < 0 && !Orca::Online::RoomEnded() && !Stopping(system))
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      match.local_seat = Orca::Online::Seat();
      if (!match.store)
      {
        StopEmulation(system,
                      "Couldn't join: this Subspace has nowhere to get your friend's game from");
        End("no keyframe store");
        return std::nullopt;
      }
      match.boot_time = Clock::now();
      Orca::Status::State("joining 0");
      match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK);
      match.port->SetCatchingUp(true);
    }
    else
    {
      match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK);
      Orca::Status::State("playing");
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: playing solo on port 1; room {}", Orca::Online::StatusLine());
    }
    if (!match.replay_play)
    {
      match.replay_out = ReplayStream::Writer::ForMatch();
      match.replay_play = match.joining ? nullptr : ReplayStream::Player::FromEnv();
    }
    {
      // The menu mode in force, beside what the room and the launcher say it is. The room's kind
      // arrives with the server's welcome, which a host may not have yet here ("private" until
      // then), so a mismatch is only said, never acted on or waited for.
      const bool local = LocalMenusOn();
      const bool forced = Orca::LocalMenusForced();
      const std::string queue = Orca::Online::RoomQueue();
      const std::string kind = Orca::GetEnv("ORCA_REPLAY_KIND");
      const std::string forced_text = Orca::GetEnv("ORCA_LOCAL_MENUS");
      const bool loop_top = Rollback::GameplayLoopTop();
      NOTICE_LOG_FMT(ROLLBACK,
                     "Menus: {} in force for this match (chosen by {}; ORCA_LOCAL_MENUS={}, "
                     "ORCA_REPLAY_KIND={}); the server's room kind reads '{}' (may be not yet "
                     "known: it comes with the welcome and reads 'private' until then); this game "
                     "is {} seat {}{}; gameplay-only loop top {}; settings '{}'",
                     local ? "local" : "shared", forced ? "ORCA_LOCAL_MENUS" : "the room kind",
                     forced_text.empty() ? "(unset)" : forced_text,
                     kind.empty() ? "(unset)" : kind, queue,
                     match.joining ? "the joiner," : "the host,", match.local_seat,
                     match.replay_play ? ", playing a replay (no room)" : "",
                     loop_top ? "installed" : "NOT installed", Orca::SettingsText());
      if (!match.replay_play)
      {
        if (local && !forced && (queue == "private" || queue == "casual"))
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Menus: WARNING: local menus chosen by ORCA_REPLAY_KIND={} but the "
                         "server's room kind reads '{}' (possibly not yet known at this point; if "
                         "it still reads so later, the launcher and the server disagree and the "
                         "other PC may be on shared menus); nothing changed",
                         kind, queue);
        }
        else if (!local && queue == "ranked")
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Menus: WARNING: shared menus (chosen by {}; ORCA_LOCAL_MENUS={}, "
                         "ORCA_REPLAY_KIND={}) in a room the server calls 'ranked', which should "
                         "run local menus; the other PC may be on local menus; nothing changed",
                         forced ? "ORCA_LOCAL_MENUS" : "the room kind",
                         forced_text.empty() ? "(unset)" : forced_text,
                         kind.empty() ? "(unset)" : kind);
        }
        if (local && !loop_top)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Menus: WARNING: local menus without the gameplay-only loop top "
                         "(ORCA_GAMEPLAY_ROLLBACK={}): the fight gate runs only from that hook, so "
                         "no fight will be synced and no fight session will start; each PC plays "
                         "its own game; nothing changed",
                         Orca::GameplayRollback() ? "1, hook not installed" : "off");
        }
      }
    }
    if (LocalMenusOn() && !match.replay_play)
    {
      // Local menus: the joiner boots to its own main menu like a host (unthrottled, on the
      // boot's fixed pads) and takes no keyframe. No replay is written: the menus are each PC's
      // own and a fight's frames are renumbered at its start.
      const bool recording = match.replay_out != nullptr;
      match.replay_out.reset();
      if (match.joining)
      {
        Orca::Status::State("playing");
        // (Set above for the keyframe join; the fast boot below sets it again for the boot only.)
        match.port->SetCatchingUp(false);
      }
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: ON ({}): this game is {} seat {} on port {}; no "
                     "session outside fights, no keyframe{}; room {}",
                     Orca::LocalMenusForced() ? "ORCA_LOCAL_MENUS=1" :
                                                "ORCA_REPLAY_KIND=ranked",
                     match.joining ? "the joiner," : "the host,", match.local_seat,
                     Orca::Online::SeatPort(match.local_seat) + 1,
                     recording ? "; the match's replay is not written" : "",
                     Orca::Online::StatusLine());
    }
    if (match.replay_play)
      match.port->SetCatchingUp(true);
    system.GetJitInterface().ClearSafe();
    const auto* mod = Orca::Mod::ActiveMod();
    match.origin_rule = SelectOriginRule(mod ? &mod->manifest : nullptr,
                                        Orca::UX::Game().Read().FreshSupported(),
                                        Orca::Mod::GuardsFailed());
    if ((!match.joining || LocalMenusOn()) && !match.replay_play &&
        match.origin_rule != OriginRule::Frame0)
    {
      match.fast_boot = true;
      match.port->SetCatchingUp(true);
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: booting to the main menu unthrottled");
    }
    if (match.origin_rule == OriginRule::Frame0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: this game's main menu isn't read: its origin is its first "
                               "frame, with no fresh starts");
      if (!CaptureOrigin(system, match, 0))
        return std::nullopt;
    }
  }

  if (!Orca::Online::RoomEnded())
  {
    if (const auto reason = RoomRefusal(Orca::Online::RoomQueue(),
                                       Orca::UX::Game().Describe().results);
        !reason.empty())
    {
      Orca::UX::Search::End();
      Orca::UX::QueueApp::End();
      BecomeSolo(match, "ranked unsupported", "playing", true);
      Orca::Status::Report("ranked_unsupported", reason);
      Orca::UX::ShowToast(std::string(reason));
    }
  }

  if (CanonicalBoot(match))
  {
    const int frame = match.running + 1;
    const Orca::Profile* profile = Orca::ActiveProfile();
    const auto* mod = Orca::Mod::ActiveMod();
    if (mod && mod->manifest.builtin != Orca::Mod::Builtin::None)
    {
      const Core::CPUThreadGuard guard(system);
      Orca::Mod::RefreshGuards(guard, frame);
      if (match.origin_rule == OriginRule::Menu && Orca::Mod::GuardsFailed())
        match.origin_rule = SelectOriginRule(&mod->manifest, true, true);
    }
    OriginStep step;
    if (match.origin_rule == OriginRule::Declared && mod && mod->manifest.origin)
    {
      const Core::CPUThreadGuard guard(system);
      const Orca::UX::GuardMemory memory(guard);
      match.origin_words_streak = DeclaredOriginStreak(
          frame, match.origin_words_streak, *mod->manifest.origin, memory);
      step = DecideDeclaredOrigin(frame, match.origin_words_streak, *mod->manifest.origin);
    }
    else if (match.origin_rule == OriginRule::Failed)
      step = OriginStep::Fail;
    else
      step = DecideOrigin(frame, match.menu_built_streak,
                          profile ? profile->jit_clear_frame : std::nullopt);
    switch (step)
    {
    case OriginStep::Wait:
      break;
    case OriginStep::Capture:
      if (!CaptureOrigin(system, match, frame))
        return std::nullopt;
      break;
    case OriginStep::Fail:
      match.origin_failed = true;
      match.origin_rule = OriginRule::Failed;
      auto& memory = system.GetMemory();
      const u64 ram = RamChecksum({memory.GetRAM(), memory.GetRamSize()},
                                  {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0});
      NOTICE_LOG_FMT(ROLLBACK, "Orca origin: rule failed at frame {}: RAM {:016x}", frame, ram);
      if (const auto sentence = OriginFailureReport(mod ? &mod->manifest : nullptr);
          !sentence.empty())
        Orca::Status::Report("no_origin", sentence);
      Orca::Status::WithdrawOnline();
      ERROR_LOG_FMT(ROLLBACK, "Drop-in: no built main menu by frame {}: this game has no origin, so "
                              "it can't take or join players",
                    frame);
      if (match.replay_play)
      {
        ReplayStream::PlayerHost host;
        host.stop = [&system](const std::string& message) { StopEmulation(system, message); };
        match.replay_play->Fail(host, "this game couldn't produce the replay's local origin");
        match.replay_play.reset();
        End("replay origin failed");
        return std::nullopt;
      }
      break;
    }
  }

  if (match.fast_boot && !CanonicalBoot(match))
  {
    match.fast_boot = false;
    match.port->SetCatchingUp(false);
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: boot done at frame {}", match.running + 1);
  }

  if (match.replay_play && OriginReady(match))
    return StepReplayPlayer(system, match, on_frame);
  if (match.replay_out && OriginReady(match) && !match.replaying)
  {
    const int final_end = match.session ? std::min(match.running + 1, match.session->FinalFrame()) :
                                          match.running + 1;
    if (!match.replay_out->Pump(match.replay, final_end, match.running + 1,
                                &match.replay.checksums,
                                match.session != nullptr))
      match.replay_out.reset();
  }

  Orca::Net::ReplayRecordingScope recording(&match.replay);
  bool replay_boundary = false;
  if (match.replaying)
  {
    switch (AdvanceReplay(system, match, on_frame))
    {
    case ReplayStep::Running:
      return std::nullopt;
    case ReplayStep::Failed:
      if (match.finished)
        return std::nullopt;
      rewound_to = match.running + 1;
      RunSolo(match, local_pad);
      return rewound_to;
    case ReplayStep::Done:
      replay_boundary = true;
      rewound_to = match.running + 1;
      break;
    }
  }

  if (match.fresh_pending)
  {
    if (const std::optional<int> origin = FreshStart(system, match))
    {
      rewound_to = origin;
    }
    else if (!match.finished)
    {
      match.friends_in_place = !match.waiting.empty();
      if (std::exchange(match.fresh_queue_armed, false))
        match.fresh_room = Orca::Online::Code();
    }
    if (match.finished)
      return std::nullopt;
  }

  if (MaybeRestoreQueueImage(system, match))
    rewound_to = match.running + 1;
  if (match.finished || !match.port)
    return std::nullopt;

  // The room's header stays as it is while the results screen of its last game is played to.
  const bool holds_header = HoldsQueueImage(match);
  if (!holds_header)
    UpdateWanted(match);
  DropStaleKeyframe(match);
  // Local menus: a joiner's menus are its own too, so its header may be written whenever no
  // fight session is on (SoloQuiet is never true for a joiner).
  const bool lm_menus = LocalMenusOn() && match.joining && match.started && !match.finished &&
                        !match.session && !match.port->CatchingUp();
  {
    static bool s_said = false;
    if (lm_menus && !std::exchange(s_said, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: this joiner's game writes the room's header itself "
                               "from frame {}",
                     match.running + 1);
    }
  }
  Orca::UX::Game().Header().SetHeaderFree(
      !CanonicalBoot(match) && !holds_header &&
      (lm_menus ||
       HeaderFreeAt(match.running + 1, SoloQuiet(match),
                    match.keyframe ? std::optional(match.keyframe->frame) : std::nullopt)));

  if (!replay_boundary)
  {
    const int frame = match.running + 1;
    const bool resimulating = (match.session && match.session->Resimulating()) || InTail(match);
    const std::vector<Orca::Events::PortInfo> ports = PortsAt(match, frame);
    auto* record = Orca::Net::ReplayRecordingScope::Frame(frame);
    if (record)
    {
      auto canonical = Orca::Net::SyncedPorts(ports);
      const Orca::Net::ReplayFrame* previous = match.replay.At(frame - 1);
      if (previous && previous->ports && *previous->ports == canonical)
        record->ports = previous->ports;
      else
        record->ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(std::move(canonical));
    }
    Orca::Net::ReplayScope replay_scope(record, resimulating);
    ReplayFrameHook(system, match, frame, resimulating, ports,
             !resimulating && !CanonicalBoot(match) &&
                 AloneAt(frame, SoloIdle(match), Orca::Online::DropInPending(),
                         match.keyframe ? std::optional(match.keyframe->frame) : std::nullopt),
             on_frame);
    if (!resimulating && ports != match.told_ports)
    {
      match.told_ports = ports;
      Orca::Events::NotifyPlugIn(frame, ports);
    }
    if (CanonicalBoot(match) && match.origin_rule == OriginRule::Menu)
    {
      match.menu_built_streak =
          Orca::UX::Game().Read().LastSeen().menu_built ? match.menu_built_streak + 1 : 0;
    }
  }

  // Stage 3d-5: the idle limit's leave, done here and not by a leave request.
  if (LocalMenusOn() && std::exchange(match.lm.idle_leave, false))
  {
    if (match.session || match.lm.peer_seat < 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Local menus: idle limit: the leave is dropped at frame {} ({})",
                     match.running + 1, match.session ? "a fight began" : "nobody else is here");
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: idle limit: leaving room {} at frame {} (this game is seat {}, "
                     "{}); the other player is told by the room",
                     Orca::Online::Code(), match.running + 1, match.local_seat,
                     match.joining ? "joined" : "hosting");
      LmPeerGone(match, LM_IDLE_WHY);
      Leave(match);
      NOTICE_LOG_FMT(ROLLBACK,
                     "Local menus: idle limit: left; this game is seat {} now, {}, room '{}'",
                     match.local_seat, match.joining ? "still joining" : "on its own",
                     Orca::Online::Code());
    }
  }
  TakeCommands(system, match);
  if (match.finished || !match.port)
    return std::nullopt;
  LeaveOnMismatch(match);
  if (match.want_queue_image)
    CaptureQueueImage(system, match);
  else
  {
    if (MaybeRestoreQueueImage(system, match))
      rewound_to = match.running + 1;
    if (match.finished || !match.port)
      return std::nullopt;
  }
  TakeLobbyPickNow(match);
  ArmKeptPick(match);
  RearmFriendsPick(match);
  ComeHome(match);
  TellNoRoom(match);

  if (LocalMenusOn())
  {
    // Local menus: no keyframe, no join by replay, no drop-in host. Arrivals, leavings and the
    // room's messages are read here on both PCs; with no fight session the game runs on RunSolo,
    // which feeds the other player's port from their pad stream.
    TakeLobbyDelay(match);
    TakeLobbyRollback(match);
    TakeLobbyVolume(system);
    if (!match.joining)
    {
      Linger(match);
      if (!Stopping(system))
        KeepRoomOpen(match);
    }
    if (!Orca::Online::RoomEnded())
    {
      LmPeerEvents(match);
      LmTakeMessages(match);
    }
    else if (match.lm.peer_seat >= 0)
    {
      LmPeerGone(match, "the room ended: " + Orca::Online::RoomErrorCode());
    }
    if (!match.session)
    {
      RunSolo(match, local_pad);
      if (!InTail(match) && !Unseen(match))
        PublishStats(match);
      return rewound_to;
    }
  }
  else if (match.joining && !match.session && match.join_in_play)
  {
    int frame = -1;
    switch (PumpJoin(match, &match.join_status))
    {
    case JoinPump::Waiting:
      RunSolo(match, local_pad);
      PublishStats(match);
      return std::nullopt;
    case JoinPump::Failed:
      FailJoin(system, match);
      break;
    case JoinPump::Ready:
      switch (LoadKeyframe(system, match, &frame))
      {
      case Load::Done:
        rewound_to = frame;
        break;
      case Load::Failed:
        FailJoin(system, match);
        break;
      case Load::Broken:
        return std::nullopt;
      }
      break;
    }
    if (match.finished)
      return std::nullopt;
  }
  else if (match.joining && !match.session && CanonicalBoot(match))
  {
    if (PumpJoin(match, &match.join_status) == JoinPump::Failed)
      FailJoin(system, match);
    if (match.finished || Stopping(system) || !match.port)
      return std::nullopt;
    if (match.joining)
    {
      RunSolo(match, local_pad);
      return std::nullopt;
    }
  }
  else if (match.joining && !match.session)
  {
    if (match.origin_failed)
    {
      match.join_error_code = "internal";
      match.join_error = "This game can't rebuild your friend's game";
      FailJoin(system, match);
    }
    else
    {
      rewound_to = JoinHost(system, match);
    }
    if (!rewound_to && (match.joining || match.finished || Stopping(system)))
      return std::nullopt;
  }

  if (match.replaying)
  {
    const auto step = AdvanceReplay(system, match, on_frame);
    if (step == ReplayStep::Failed && !match.finished)
    {
      rewound_to = match.running + 1;
      RunSolo(match, local_pad);
    }
    if (step != ReplayStep::Done)
      return rewound_to;
  }

  TakeLobbyDelay(match);
  TakeLobbyRollback(match);
  TakeLobbyVolume(system);

  // (Local menus did all of this above and is here only with a fight's session.)
  if (!match.joining && !LocalMenusOn())
  {

    Linger(match);
    if (!Stopping(system))
      KeepRoomOpen(match);
    if (!match.joining && !Orca::Online::RoomEnded() && !match.linger_until)
      HostEvents(system, match);
    if (!match.session)
    {
      RunSolo(match, local_pad);
      if (!InTail(match) && !Unseen(match))
        PublishStats(match);
      return rewound_to;
    }
  }
  if (!match.session)
    return std::nullopt;

  const auto round_trip_ms = NewRoundTrip(&match.round_trip_sequence);
  std::optional<int> player_ping_ms;
  if (round_trip_ms)
  {
    match.session->OnRoundTrip(*round_trip_ms);
    if (const int ping = PlayerPingMs(match, *round_trip_ms); ping > 0)
      player_ping_ms = ping;
  }
  TakeAutoDelay(match, round_trip_ms, player_ping_ms);
  WatchForSlowerConnection(match, round_trip_ms, player_ping_ms);
  UpdateEarlyRead(match);
  CheckStallSource(match);
  match.session->SetFixedDelay(ChosenDelay(), ChosenDelayIsAutomatic());
  const auto now = Clock::now();
  const auto held = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double, std::milli>(LastFrameHeldMs()));
  if (match.last_return && now - *match.last_return > HITCH_TIME && !match.port->CatchingUp())
  {
    if (now - *match.last_return - held > HITCH_TIME)
      match.session->OnLocalHitch();
    else
      match.session->OnLoadHitch();
  }

  // Local menus: the fight's session has no host and no joiner (no roster, no history, no
  // leaving by unplugging); its step is its own.
  if (LocalMenusOn())
    return LmSessionStep(system, match, local_pad, on_frame, local_pad_waiting, rewound_to);

  if (match.joining)
  {
    JoinerEvents(match);
    CheckOwnValues(match);
    if (match.host_gone && !match.session->Resimulating())
    {
      HostGone(system, match, local_pad);
      return rewound_to;
    }
  }

  if (match.joining && match.leave_at >= 0 && match.running >= match.leave_at &&
      !match.leave_requested)
  {
    match.leave_requested = true;
    match.leave_chosen = true;
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: leaving at frame {}", match.running);
    match.session->RequestLeave();
  }

  return SessionBoundary(system, match, local_pad, on_frame, local_pad_waiting, rewound_to,
                         Orca::Online::RoomDoubles(), [&] { return Stopping(system); },
                         LeavingPastUnplug(match) ? LEAVE_SILENCE_LIMIT : PEER_SILENCE_LIMIT,
                         [&] { return LeftSeatsInPlay(match); });
}

static std::optional<int> SessionBoundary(
    Core::System& system, Match& match,
    const std::function<Orca::Net::Pad(int)>& local_pad, const FrameHook& on_frame,
    const std::function<void(int)>& local_pad_waiting, std::optional<int> rewound_to,
    bool doubles, const std::function<bool()>& stopping, std::chrono::milliseconds silence_limit,
    const std::function<std::vector<int>()>& left_in_play)
{
  for (int attempt = 2; attempt > 0;)
  {
    const int players_before = match.session->PlayersInPlay();
    const Common::ScopeGuard spend_attempt([&] {
      if (match.session && match.session->PlayersInPlay() >= players_before)
        --attempt;
    });
    bool peer_silent = false;
    bool host_left = false;
    std::vector<int> left_seats;
    const auto step_start = Clock::now();
    auto stall_published = step_start;
    bool stall_shown = false;
    bool stall_claimed = false;
    const bool catching_up = match.port->CatchingUp() || match.session->CatchingUp();
    const int stalls_before = match.session->GetStats().stalls;
    const int running_before = match.running;
    std::chrono::nanoseconds waited{};
    std::optional<Orca::Perf::StepScope> perf_scope;
    perf_scope.emplace();
    const Orca::Net::Step step = StepSession(
        *match.session, *match.port, match.running, local_pad,
        [&] {
          if (local_pad_waiting)
            local_pad_waiting(match.local_seat);
          RetireReassignedCoSeats(match);
          const auto poll_time = Clock::now();
          if (poll_time - stall_published > std::chrono::milliseconds(10))
          {
            stall_published = poll_time;
            stall_shown = true;
            PublishStall(match, MsSince(step_start));
            Orca::Events::NotifyStall(static_cast<int>(MsSince(step_start)));
            if (Orca::Online::RoomQueue() == "private" || !Orca::Online::RoomRecovery())
              Orca::UX::SetEnd::Current().Stall(static_cast<int>(MsSince(step_start)),
                                                Orca::UX::SetEnd::NowMs());
            if (!match.joining)
              left_seats = left_in_play();
            if (!stall_claimed && poll_time - step_start >= RANKED_STALL_LIMIT &&
                Orca::Online::RoomQueue() == "ranked" && Orca::Online::MatchLive() &&
                !Orca::Online::RoomRecovery())
            {
              stall_claimed = true;
              NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the opponent's inputs stopped for {} s: "
                                     "claiming the set",
                           RANKED_STALL_LIMIT.count());
              Orca::Online::ReportStall();
              Core::DisplayMessage("Your opponent stopped playing: the set is yours", 6000);
            }
          }
          if (match.joining && Orca::Online::HostLeftPending())
            host_left = true;
          return host_left || !left_seats.empty() || stopping();
        },
        std::chrono::milliseconds{1},
        silence_limit, &peer_silent, &waited,
        [&](Clock::time_point poll_time) {
          const auto missing = FriendsMissingInputs(*match.session, doubles);
          return !LeavingPastUnplug(match) &&
                 (WaitForFriendsRoster(*match.session, match.joining, doubles) ||
                  Orca::Online::HoldInputSilence(step_start, poll_time, missing));
        },
        // A copy that never guesses waits a little on every frame, and the other copy on it: the
        // misprediction test runs without the stall budget (15 s in 60 would end the match).
        catching_up || TestHooksOn() ? nullptr : &match.stall_budget,
        [&](Clock::time_point poll_time) {
          return WaitForFriendsRoster(*match.session, match.joining, doubles) ||
                 Orca::Online::RoomRecovering(poll_time);
        });
    perf_scope.reset();
    Orca::Perf::AddWait(waited);
    Rollback::NoteBoundaryWait(waited);
    // Input-wait detail (cost profile): a wait of 4 ms or more for another seat's input, with
    // what had arrived from each seat, so a slow link can be told from a slow peer.
    if (match.session && !catching_up)
    {
      const double waited_ms = std::chrono::duration<double, std::milli>(waited).count();
      Rollback::Diag::NoteInputWait(waited_ms);
      static u64 s_wait_notes = 0;
      if (waited_ms >= 4.0 && Rollback::Diag::CostProfile() &&
          (++s_wait_notes <= 40 || s_wait_notes % 50 == 0))
      {
        // After the wait the inputs are in; what arrived is still worth seeing per remote seat.
        std::string seats;
        for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
        {
          if (match.session->IsLocal(seat) || match.session->Plan()[seat].plug_from ==
                                                  Orca::Net::NEVER)
          {
            continue;
          }
          seats += fmt::format("{}seat {} inputs through frame {}", seats.empty() ? "" : ", ",
                               seat, match.session->InputsKnownThrough(seat));
        }
        const std::vector<int> still_missing = match.session->MissingInputSeats();
        for (std::size_t i = 0; i < still_missing.size(); ++i)
          seats += fmt::format("{}{}", i == 0 ? "; still missing seats " : ",", still_missing[i]);
        const auto& stats = match.session->GetStats();
        NOTICE_LOG_FMT(ROLLBACK,
                       "Input wait #{}: {:.1f} ms at frame {} ({}); {}; confirmed frame {}; frame "
                       "advantage {:.2f}; round trip {} ms; {} stalls so far",
                       s_wait_notes, waited_ms, running_before + 1,
                       step.kind == Orca::Net::StepKind::Rollback ? "then a rollback" :
                       step.kind == Orca::Net::StepKind::Run      ? "then ran" :
                                                                    "no step",
                       seats.empty() ? "no remote seats in play" : seats,
                       match.session->ConfirmedFrame(), stats.frame_advantage,
                       Orca::Online::RoundTripMs(), stats.stalls);
      }
    }
    match.last_return = Clock::now();
    if (stall_shown)
    {
      PublishStall(match, 0);
      Orca::UX::SetEnd::Current().StallOver(step.kind == Orca::Net::StepKind::Run ||
                                                step.kind == Orca::Net::StepKind::Rollback,
                                            Orca::UX::SetEnd::NowMs());
    }
    if (match.session)
    {
      for (const std::string& note : match.session->TakeDelayNotes())
        NOTICE_LOG_FMT(ROLLBACK, "Online match: {}", note);
    }
    if (match.session && match.session->GetStats().stalls > stalls_before)
      match.stats_stall_ms += MsSince(step_start);
    if (step.kind == Orca::Net::StepKind::Rollback)
    {
      Orca::Perf::NoteRollback(running_before - step.frame + 1);
      match.stats_rbmax = std::max(match.stats_rbmax, running_before - step.frame + 1);
      auto* record = Orca::Net::ReplayRecordingScope::Frame(step.frame);
      auto ports = PortsAt(match, step.frame);
      auto canonical = Orca::Net::SyncedPorts(ports);
      if (record)
        record->ports = std::make_shared<const std::vector<Orca::Events::PortInfo>>(std::move(canonical));
      Orca::Net::ReplayScope replay_scope(record, true);
      ReplayFrameHook(system, match, step.frame, true, ports, false, on_frame, true);
    }
    if (step.kind == Orca::Net::StepKind::Run || step.kind == Orca::Net::StepKind::Rollback)
    {
      match.running = step.frame;
      PublishStats(match);
      {
        // Two-PC check: a running hash of this side's checksums. The same line on both PCs
        // carries the same hash while they agree (and began the session together).
        static int s_chain_logged = 0;
        const auto& chain = match.session->GetStats();
        if (chain.chain_count != s_chain_logged)
        {
          s_chain_logged = chain.chain_count;
          if (chain.chain_count > 0)
          {
            NOTICE_LOG_FMT(ROLLBACK,
                           "Checksum chain: {} checksums through frame {}: {:016x}; {} matched "
                           "against the other side (frames {} to {}), {} of theirs waiting",
                           chain.chain_count, chain.chain_frame, chain.chain_mark,
                           chain.checksums_matched, chain.first_compared_frame,
                           chain.last_compared_frame, chain.peer_checksums_waiting);
          }
        }
      }
      if (step.kind == Orca::Net::StepKind::Run && !match.session->Resimulating() &&
          step.frame % 1800 == 0 && !match.port->CatchingUp())
      {
        LogStats(fmt::format("at frame {}", step.frame).c_str());
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: {}", match.session->Describe());
      }
      if (match.joining)
      {
        const int behind = match.session->AuthorityFrame() - step.frame;
        match.port->SetCatchingUp(match.session->CatchingUp() || behind > CATCH_UP_BEHIND);
        if (match.session->CatchingUp())
        {
          const int percent = 50 + std::clamp(50 - behind / 4, 0, 49);
          if (percent > match.last_percent)
          {
            match.last_percent = percent;
            Orca::Status::State(fmt::format("joining {}", percent));
          }
        }
        else if (!match.joined && match.session->Plugged(match.local_seat, step.frame))
        {
          match.joined = true;
          match.reopen_join = false;
          Orca::Status::State("playing");
          const double catch_up = MsSince(match.loaded_time);
          NOTICE_LOG_FMT(ROLLBACK,
                         "Drop-in: plugged into port {} at frame {}: catch-up {:.0f} ms, {:.0f} ms "
                         "since the keyframe was offered, {:.0f} ms since this Orca's first frame",
                         Orca::Online::SeatPort(match.local_seat) + 1, step.frame, catch_up, MsSince(match.offered_time),
                         MsSince(match.boot_time));
          ShowJoinMessage(
              fmt::format("Joined {}'s game in Port {}", match.host_name, Orca::Online::SeatPort(match.local_seat) + 1),
              4000);
        }
        if (match.session->LeftDone() && step.kind == Orca::Net::StepKind::Run &&
            !match.session->Resimulating())
        {
          NOTICE_LOG_FMT(ROLLBACK, "Drop-in: unplugged at frame {}",
                         match.session->Plan()[match.local_seat].unplug_from);
          if (Soft())
          {
            FinishLeave(match);
            return rewound_to;
          }
          LogStats("at leave");
          End("left");
          StopEmulation(system, "You left your friend's game");
          return rewound_to;
        }
      }
      else
      {
        if (step.kind == Orca::Net::StepKind::Run && !match.session->Resimulating() &&
            std::erase_if(match.plugging,
                          [&](int seat) { return match.session->Plugged(seat, step.frame); }) > 0 &&
            match.plugging.empty() && match.waiting.empty())
        {
          Orca::Status::State("friend-joined");
          match.friend_left_told = false;
          bool all_seats = true;
          if (match.doubles)
            for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
              all_seats &= match.session->Plugged(seat, step.frame);
          Orca::Online::SetOpponentPlugged(all_seats);
          Orca::UX::Search::End();
          for (const auto& shared : match.shared_keyframes)
            DeleteStored(match, shared);
          match.shared_keyframes.clear();
        }
        if (match.session->Idle() && match.waiting.empty() && match.menu_waiting.empty())
        {
          if (++match.idle_frames >= IDLE_GRACE_FRAMES)
          {
            // Partial replays: a normal teardown, except when the friends went in the middle of a
            // counted game and CutOnSeatLoss has not run since (nothing is written when no
            // game is open or the cut was already made; the bound stops at their unplug frame).
            CutReplay(match, "no friends left in the session", "SessionBoundary (no friends left)");
            GoSolo(match, "no friends left", match.friend_left_told ? nullptr : "playing");
            AfterFriendsGone(match);
          }
        }
        else
        {
          match.idle_frames = 0;
        }
      }
      if (step.kind == Orca::Net::StepKind::Rollback)
        return step.frame;
      return rewound_to;
    }
    if (step.kind != Orca::Net::StepKind::Ended)
    {
      ERROR_LOG_FMT(ROLLBACK, "Online: unexpected session step {} at frame {}",
                    static_cast<int>(step.kind), step.frame);
      return rewound_to;
    }
    if (stopping())
      return rewound_to;
    const std::string error = match.session->Error();
    if ((!match.joining || Soft()) && Orca::Online::RoomEnded() &&
        Orca::Online::RoomErrorCode() == "match-over" && !Orca::Online::IsDesync(error))
    {
      // Partial replays: the room ended the match under a session; a cut if a game was in play.
      CutReplay(match, "the room ended the match (match-over)", "SessionBoundary (match over)");
      if (match.joining)
        BecomeSolo(match, "match over", "host-left match-over", true);
      else
      {
        DropFriends(match, "network", false);
        GoSolo(match, "match over", nullptr);
      }
      RunSolo(match, local_pad);
      return rewound_to;
    }
    if (host_left && error.empty() && !match.session->Resimulating())
    {
      JoinerEvents(match);
      if (!match.host_gone)
        match.host_gone = "";
      HostGone(system, match, local_pad);
      return rewound_to;
    }
    if (!left_seats.empty() && error.empty() && !match.session->Resimulating())
    {
      for (const int seat : left_seats)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Drop-in: port {} left the room while this game waited on it: "
                                 "unplugged at once, frame {}",
                       Orca::Online::SeatPort(seat) + 1, match.running + 1);
        match.session->DropSeat(seat);
      }
      continue;
    }
    if (!match.joining && match.session->CurrentFrame() == match.running + 1 &&
        (attempt == 2 || !error.empty()))
    {
      const bool room_gone = Orca::Online::RoomEnded();
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: unplugging every friend at frame {}: {}", match.running + 1,
                   peer_silent ? "no word from them" : error);
      const bool ranked_stall = error.empty() && Orca::Online::RoomQueue() == "ranked" &&
                                Orca::Online::MatchLive();
      const bool set_over = error.empty() && Orca::Online::SetOver();
      if (set_over)
        Orca::UX::SetEnd::Current().OpponentLeftAfterSet(Orca::UX::SetEnd::NowMs());
      if (!room_gone && !ranked_stall && !set_over)
      {
        std::vector<std::string> silent;
        if (peer_silent)
        {
          for (const int seat : match.session->MissingInputSeats())
          {
            if (seat != match.local_seat)
              silent.push_back(SeatShownName(match, seat));
          }
        }
        const std::string said =
            peer_silent ? SilentSentence(silent) :
                          fmt::format("Your friend was disconnected: {}", error);
        if (Orca::Online::IsDesync(error) || !LeaveIsSaid(said))
          Core::DisplayMessage(said, 6000);
      }
      if (error.empty())
      {
        std::array<int, Orca::Net::MAX_SEATS> leads{};
        for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
          leads[seat] = match.session->LeadOf(seat);
        const auto missing = DropMissingFriends(*match.session, doubles);
        if (missing)
        {
          for (const int seat : *missing)
          {
            match.seated.erase(seat);
            match.plugging.erase(seat);
            match.doubles_seats.erase(seat);
            if (leads[seat] == seat)
              Orca::Online::DropPeer(seat, "stalled");
          }
          match.friend_left_told = true;
          Orca::Status::State("friend-left stalled");
          if (match.seated.empty())
            Orca::Online::SetOpponentPlugged(false);
          continue;
        }
        if (ranked_stall)
          Orca::UX::SetEnd::Current().OpponentDropped(Orca::UX::SetEnd::NowMs());
        Orca::Online::ReportStall();
        DropFriends(match, "stalled");
        continue;
      }
      if (Orca::Online::IsDesync(error))
        ++s_desyncs;
      if (VoidFirst({.queue_room = Orca::Online::RoomQueue() != "private",
                     .match_live = Orca::Online::MatchLive(),
                     .set_over = Orca::Online::SetOver(),
                     .room_ended = room_gone,
                     .from_peer = match.session->ErrorFromPeer()}))
      {
        Orca::Online::ReportPeerFault();
      }
      // Partial replays: the host's session failed (network, desync): a cut, before the seats
      // are dropped.
      CutReplay(match, fmt::format("the session failed ({})", error).c_str(),
                "SessionBoundary (the session failed)");
      DropFriends(match, Orca::Online::IsDesync(error) ? "desync" : "network",
                  !room_gone && attempt == 2);
      GoSolo(match, "the session failed");
      if (!room_gone)
        AfterFriendsGone(match);
      RunSolo(match, local_pad);
      return rewound_to;
    }
    if (Soft() && match.joining && peer_silent && error.empty() && LeavingPastUnplug(match))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Drop-in: no word from the host for {} s after leaving, frame {}",
                     LEAVE_SILENCE_LIMIT.count(), match.running + 1);
      FinishLeave(match);
      RunSolo(match, local_pad);
      return rewound_to;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Online: session ended at frame {}: {}", match.running + 1,
                 error.empty() ? (peer_silent ? "no word from the host" : "no error") : error);
    NOTICE_LOG_FMT(ROLLBACK, "Drop-in: session state at the end: {}", match.session->Describe());
    // Partial replays: the session ended under this player (the host went silent or away, the
    // connection or the session failed): a cut, while the session exists. Every path below ends
    // it (BecomeSolo, or End, which asks again and finds the part already written).
    CutReplay(match, fmt::format("the session ended ({})",
                                 error.empty() ? (peer_silent ? "no word from the host" :
                                                                "no error") : error).c_str(),
              "SessionBoundary (session ended)");
    if (match.joining && (error.empty() || error == "Connection lost") && WaitForAwayHost(match))
    {
      RunSolo(match, local_pad);
      return rewound_to;
    }
    if (peer_silent)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Online: no word from the host for {} s at frame {}",
                   PEER_SILENCE_LIMIT.count(), match.running);
      Orca::Online::ReportPeerStalled(SilentSentence({HostShownName(match)}));
    }
    const bool survivable = Orca::Online::ReportSessionEnd(error, match.session->ErrorFromPeer());
    if (Orca::Online::IsDesync(error))
    {
      ++s_desyncs;
      // The side that found the mismatch writes its blocks too (two-PC session 2, game 5: only the
      // host, told by this side, wrote a file, so the two PCs' sum and pads lines had no pair).
      ReportDesync(Core::System::GetInstance(), fmt::format("this game found the desync ({})", error));
    }
    if (Soft() && survivable && match.joining && Orca::Online::RoomQueue() == "ranked" &&
        Orca::Online::MatchLive() && !Orca::Online::RoomEnded())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the host went quiet mid-set: waiting for the verdict");
      if (peer_silent)
        Orca::Online::ReportStall();
      Orca::UX::SetEnd::Current().OpponentDropped(Orca::UX::SetEnd::NowMs());
      BecomeSolo(match, "the session ended", "host-left", false, true);
      match.linger_until = Clock::now() + VERDICT_WAIT;
      RunSolo(match, local_pad);
      return rewound_to;
    }
    if (Soft() && survivable && match.joining && Orca::Online::RoomQueue() == "ranked" &&
        Orca::Online::SetOver())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: the host's game ended after the set (set over): "
                               "this game stays until its player leaves");
      Orca::UX::SetEnd::Current().OpponentLeftAfterSet(Orca::UX::SetEnd::NowMs());
      BecomeSolo(match, "the session ended", "host-left", false, true);
      RunSolo(match, local_pad);
      return rewound_to;
    }
    if (Soft() && survivable && match.joining)
    {
      const std::string said = peer_silent ?
                                   SilentSentence({HostShownName(match)}) :
                                   "The connection to your friend's game ended: you play on";
      if (Orca::Online::IsDesync(error) || !LeaveIsSaid(said))
        Core::DisplayMessage(said, 6000);
      BecomeSolo(match, "the session ended", "host-left");
      RunSolo(match, local_pad);
      return rewound_to;
    }
    End("session ended");
    StopEmulation(system, peer_silent ? SilentSentence({HostShownName(match)}) :
                                        fmt::format("Online match ended: {}",
                                                    error.empty() ? "stopped" : error));
    return rewound_to;
  }
  return rewound_to;
}

void NoteRankedFight(Match& match)
{
  if (match.ranked_fought || !match.queue_image || Orca::Online::RoomEnded() ||
      Orca::Online::RoomQueue() != "ranked")
  {
    return;
  }
  if (Orca::UX::Game().Results().LatestScene() == Orca::Engine::SceneKind::Fight)
  {
    match.ranked_fought = true;
    NOTICE_LOG_FMT(ROLLBACK, "Queue: a ranked fight in room {} (frame {}): back not ready after it",
                   Orca::Online::Code(), match.running + 1);
  }
}

void SetOverLeave(Match& match)
{
  Orca::UX::SetEnd::Model& set_end = Orca::UX::SetEnd::Current();
  if (!Orca::Online::SetOver() || match.finished)
  {
    if (std::exchange(match.set_over_hint, false))
      set_end.LeaveHint(false, false, 0);
    match.set_over_left = false;
    match.set_over_hold_since.reset();
    match.set_over_buttons = 0xFFFF;
    return;
  }
  if (match.set_over_left)
    return;
  using Scene = Orca::Engine::SceneKind;
  const std::optional<Scene> final_scene = Orca::UX::Game().Results().FinalScene();
  const bool on_results = Orca::UX::Game().Results().LatestScene() == Scene::Results;
  const bool alone = !match.session;
  const u16 buttons = s_local_pad ? Orca::Net::DecodePad(*s_local_pad).button : u16{0};
  const u16 pressed = static_cast<u16>(buttons & ~match.set_over_buttons);
  match.set_over_buttons = buttons;
  const auto now = Clock::now();
  if (on_results && (buttons & PAD_BUTTON_B))
  {
    if (!match.set_over_hold_since)
      match.set_over_hold_since = now;
  }
  else
  {
    match.set_over_hold_since.reset();
  }
  const float held =
      match.set_over_hold_since ?
          std::min(1.0f, static_cast<float>(std::chrono::duration<double>(
                                                now - *match.set_over_hold_since) /
                                            SET_OVER_HOLD)) :
          0.0f;
  const char* why = nullptr;
  // After game set the game is still on its way there (the other player left, or a forfeit).
  if (final_scene && *final_scene != Scene::Results && !PastGameSet(match))
    why = "the game is off the results screen";
  else if (match.set_over_hold_since && now - *match.set_over_hold_since >= SET_OVER_HOLD)
    why = "B held";
  else if (alone && on_results && (pressed & (PAD_BUTTON_START | PAD_BUTTON_A)))
    why = "the opponent is gone and the player pressed on";
  match.set_over_hint = on_results && !why;
  set_end.LeaveHint(match.set_over_hint, alone, held);
  if (!why)
    return;
  match.set_over_left = true;
  match.set_over_hold_since.reset();
  set_end.LeavingSetRoom(Orca::UX::SetEnd::NowMs());
  NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: set over: leaving room {} ({}), frame {}",
                 Orca::Online::Code(), why, match.running + 1);
  Orca::Online::RequestLeave();
  Orca::Status::State("set-over");
}
}

namespace
{
bool SnapFightInputs()
{
  static const bool off = Orca::GetEnv("ORCA_FIGHT_SNAP") == "0";
  return !off && Orca::UX::Game().Results().LatestScene() == Orca::Engine::SceneKind::Fight;
}

Pad LockedPad(const Pad& pad)
{
  GCPadStatus status = Orca::Net::DecodePad(pad);
  if (!status.isConnected)
    return pad;
  status.button = 0;
  status.stickX = GCPadStatus::MAIN_STICK_CENTER_X;
  status.stickY = GCPadStatus::MAIN_STICK_CENTER_Y;
  status.substickX = GCPadStatus::C_STICK_CENTER_X;
  status.substickY = GCPadStatus::C_STICK_CENTER_Y;
  status.triggerLeft = 0;
  status.triggerRight = 0;
  status.analogA = 0;
  status.analogB = 0;
  return Orca::Net::EncodePad(status);
}

Pad SeenLocalPad(const Match& match, const std::function<Pad(int)>& sample, int seat)
{
  Pad pad = SnapFightInputs() ? Orca::Net::SnapFightPad(sample(seat)) : sample(seat);
  if (Orca::Online::LocalRoom() && !Orca::UX::LoadCover::PlaySceneSeen())
    pad = LockedPad(pad);
  if (seat == LeadSeat(match))
    s_local_pad = pad;
  return pad;
}
}

int IdleDepth()
{
  Match& match = TheMatch();
  if (!match.session || !match.port || match.replaying || match.port->Resimulating() ||
      match.port->CatchingUp())
  {
    return 0;
  }
  return match.session->IdleDepth(match.running);
}

static std::optional<int> IdleRollback(Core::System& system, Match& match,
                                       const FrameHook& on_frame)
{
  if (!match.session || !match.port)
    return std::nullopt;
  const int running_before = match.running;
  const std::optional<Orca::Net::Step> step = match.session->IdleCheck(running_before);
  if (!step || step->kind != Orca::Net::StepKind::Rollback)
    return std::nullopt;
  Orca::Perf::NoteRollback(running_before - step->frame + 1);
  match.stats_rbmax = std::max(match.stats_rbmax, running_before - step->frame + 1);
  auto* record = Orca::Net::ReplayRecordingScope::Frame(step->frame);
  auto ports = PortsAt(match, step->frame);
  auto canonical = Orca::Net::SyncedPorts(ports);
  if (record)
  {
    record->ports =
        std::make_shared<const std::vector<Orca::Events::PortInfo>>(std::move(canonical));
  }
  Orca::Net::ReplayScope replay_scope(record, true);
  ReplayFrameHook(system, match, step->frame, true, ports, false, on_frame, true);
  match.running = step->frame;
  PublishStats(match);
  return step->frame;
}

bool EarlyReadWanted()
{
  const Match& match = TheMatch();
  return match.session && match.port && !match.replaying && match.session->EarlyRead();
}

void OnEarlyRead(const std::function<Orca::Net::Pad(int local_seat)>& local_pad,
                 double ms_after_boundary)
{
  Match& match = TheMatch();
  if (!match.session || !match.port || match.replaying || match.port->Resimulating() ||
      match.port->CatchingUp() || !match.session->EarlySampleDue())
    return;
  Orca::Net::Pads pads{};
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (match.session->IsLocal(seat))
      pads[seat] = SeenLocalPad(match, local_pad, seat);
  }
  match.session->SampleEarly(pads, ms_after_boundary);
}

void OnScreenRefresh(const std::function<Orca::Net::Pad(int local_seat)>& local_pad,
                     double ms_after_boundary)
{
  Match& match = TheMatch();
  if (!match.session || !match.port || match.replaying || match.port->Resimulating() ||
      match.port->CatchingUp() || !match.session->LateSampleDue())
    return;
  Orca::Net::Pads pads{};
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (match.session->IsLocal(seat))
      pads[seat] = SeenLocalPad(match, local_pad, seat);
  }
  match.session->SampleLate(pads, ms_after_boundary);
}

namespace
{
// Test switches for partial replays (off unless set; one process, one leave):
//   ORCA_TEST_LEAVE_FIGHT=<n>    this game leaves the room n game frames after the fight's GO:
//                                the first boundary of a fight in play at which the fight's own
//                                frame counter is at or past 120 + n (120 is where the
//                                countdown's fixed input ends and a local-menus session starts).
//   ORCA_TEST_LEAVE_GAMESET=<n>  n boundaries after the first boundary that shows game set in a
//                                fight that was in play.
// A fight is in play on this PC when the scene is the fight, its frame counter is the fight's own
// and at or past 120, and, with local menus, the fight's session runs (phase Running). The
// counter is the fight's own only once the scene has reset it: g_GameFrame keeps the count the
// menus left through the scene's first boundaries (run 071736: the switch fired at the scene's
// entry, "game frame 1759" at match frame 1759, before any fight), so it counts only after it was
// seen below 120 in this visit of the scene.
// The leave is Leave(match), the call the leave button's request and the idle limit end in (not
// a process exit); it runs after the boundary's step, in a local-menus fight and a shared-menus
// one alike, and waits for a boundary where the session is not re-running. The game keeps
// running afterwards. Reads guest memory only; writes none.
struct LeaveGate
{
  enum class Wait
  {
    NotFightScene,
    MenuCount,
    Countdown,
    NoSession,
    Counting,
    SetCounting,
    SetFirst,
    SuddenCounting,
  };
  struct In
  {
    bool scene = false;       // the current scene is the fight
    u32 frame = 0;            // g_GameFrame's counter (read in the fight scene only)
    bool game_set = false;
    bool local_menus = false;
    bool lm_session = false;  // local menus: phase Running with a session
  };
  static constexpr u32 GO = Rollback::Region::COUNTDOWN_LOADS_DONE;
  bool counter_own = false;  // this visit of the fight scene: the counter was seen below GO
  bool play_seen = false;    // this visit: a fight was in play
  int set_boundaries = -1;   // boundaries since game set showed in a fight in play
  int set_shown = 0;         // of those, how many in a row still showed it, in this visit
  int sudden_boundaries = -1;  // boundaries since a sudden death took it back
  // Shorter than this game set was a wrong guess that a rollback took back, not a tie's "TIME!".
  static constexpr int SET_SHOWN_MIN = 30;
  Wait wait = Wait::NotFightScene;

  // One boundary. 0: nothing fires; 1: ORCA_TEST_LEAVE_FIGHT; 2: ORCA_TEST_LEAVE_GAMESET;
  // 3: ORCA_TEST_CLOSE_GAMESET; 4: ORCA_TEST_LEAVE_SUDDEN.
  constexpr int Step(const In& in, int fight_n, int set_n, int close_n = -1, int sudden_n = -1)
  {
    if (!in.scene)
    {
      counter_own = play_seen = false;
      set_shown = 0;
    }
    else if (in.frame < GO)
      counter_own = true;
    const bool session_ok = !in.local_menus || in.lm_session;
    const bool in_play = in.scene && counter_own && in.frame >= GO && session_ok;
    if (in_play)
      play_seen = true;
    // Game set, once seen, is counted on past the fight scene's end (n may be longer than the
    // end sequence).
    if (set_boundaries >= 0)
      ++set_boundaries;
    else if (in.scene && in.game_set && play_seen)
      set_boundaries = 0;
    if (sudden_boundaries >= 0)
      ++sudden_boundaries;
    else if (in.scene && play_seen && set_boundaries >= 0)
    {
      if (in.game_set)
        ++set_shown;
      else if (set_shown >= SET_SHOWN_MIN)
        sudden_boundaries = 0;
      else
        set_shown = 0;
    }
    if (set_n >= 0 && set_boundaries >= set_n)
      return 2;
    if (close_n >= 0 && set_boundaries >= close_n)
      return 3;
    if (sudden_n >= 0 && sudden_boundaries >= sudden_n)
      return 4;
    if (fight_n >= 0 && set_boundaries < 0 && in_play && in.frame >= GO + static_cast<u32>(fight_n))
      return 1;
    if (sudden_n >= 0 && sudden_boundaries >= 0)
      wait = Wait::SuddenCounting;
    else if (set_boundaries >= 0)
      wait = set_n >= 0 || close_n >= 0 || sudden_n >= 0 ? Wait::SetCounting : Wait::SetFirst;
    else if (!in.scene)
      wait = Wait::NotFightScene;
    else if (!counter_own)
      wait = Wait::MenuCount;
    else if (in.frame < GO)
      wait = Wait::Countdown;
    else if (!session_ok)
      wait = Wait::NoSession;
    else
      wait = Wait::Counting;
    return 0;
  }
};

// The gate against run 071736 and the cases around it (compile-time checks).
constexpr int LeaveGateCase(int which)
{
  using In = LeaveGate::In;
  LeaveGate g;
  switch (which)
  {
  case 0:
  {
    // Run 071736, dc-mid-leave: local menus, the scene's entry with the menus' count 1759.
    if (g.Step(In{false, 0, false, true, false}, 1200, -1) != 0)
      return -1;
    if (g.Step(In{true, 1759, false, true, false}, 1200, -1) != 0)
      return -2;
    if (g.wait != LeaveGate::Wait::MenuCount)
      return -3;
    // The black screen and the countdown: 0..119, no session.
    for (u32 f = 0; f < 120; ++f)
    {
      if (g.Step(In{true, f, false, true, false}, 1200, -1) != 0)
        return -4;
    }
    if (g.wait != LeaveGate::Wait::Countdown)
      return -5;
    // Past GO with no session yet (the start barrier): never.
    if (g.Step(In{true, 2000, false, true, false}, 1200, -1) != 0 ||
        g.wait != LeaveGate::Wait::NoSession)
    {
      return -6;
    }
    // The session runs: 120 + 1200 exactly.
    for (u32 f = 120; f < 1320; ++f)
    {
      if (g.Step(In{true, f, false, true, true}, 1200, -1) != 0)
        return -7;
    }
    if (g.wait != LeaveGate::Wait::Counting)
      return -8;
    return g.Step(In{true, 1320, false, true, true}, 1200, -1);
  }
  case 1:
  {
    // Shared menus: the scene and its own counter are enough; the menus' count is not.
    if (g.Step(In{true, 5000, false, false, false}, 0, -1) != 0)
      return -1;
    if (g.Step(In{true, 0, false, false, false}, 0, -1) != 0)
      return -2;
    if (g.Step(In{true, 119, false, false, false}, 0, -1) != 0)
      return -3;
    return g.Step(In{true, 120, false, false, false}, 0, -1);
  }
  case 2:
  {
    // Run 071736, dc-end-leave: game set at game frame 4030 with the session running, 60
    // boundaries later the scene may be over; it still fires.
    g.Step(In{true, 0, false, true, false}, -1, 60);
    g.Step(In{true, 4029, false, true, true}, -1, 60);
    if (g.Step(In{true, 4030, true, true, true}, -1, 60) != 0 ||
        g.wait != LeaveGate::Wait::SetCounting)
    {
      return -1;
    }
    for (int i = 1; i < 60; ++i)
    {
      if (g.Step(In{i < 30, 4030u + static_cast<u32>(i), i < 30, true, false}, -1, 60) != 0)
        return -2;
    }
    return g.Step(In{false, 0, false, true, false}, -1, 60);
  }
  case 3:
  {
    // Game set shown in a fight scene that was never in play (no session; the menus' count):
    // not counted. The next visit starts clean.
    for (int i = 0; i < 200; ++i)
    {
      if (g.Step(In{true, 3000u + static_cast<u32>(i), true, true, false}, 100, 0) != 0)
        return -1;
    }
    g.Step(In{false, 0, false, true, false}, 100, 0);
    if (g.counter_own || g.play_seen || g.set_boundaries != -1)
      return -2;
    // A second fight whose scene opens on the first one's count: still waits for the reset.
    if (g.Step(In{true, 4000, false, true, true}, 100, 0) != 0)
      return -3;
    return 0;
  }
  case 4:
  {
    // Both set: game set before 120 + n takes the fight switch out; the game set one fires.
    g.Step(In{true, 0, false, false, false}, 5000, 2);
    g.Step(In{true, 300, false, false, false}, 5000, 2);
    if (g.Step(In{true, 301, true, false, false}, 5000, 2) != 0)
      return -1;
    if (g.Step(In{true, 302, true, false, false}, 5000, 2) != 0)
      return -2;
    return g.Step(In{true, 303, true, false, false}, 5000, 2);
  }
  case 5:
  {
    // A tie: game set shows for 200 boundaries, the sudden death takes it back, 60 later it fires.
    g.Step(In{true, 0, false, true, false}, -1, -1, -1, 60);
    g.Step(In{true, 300, false, true, true}, -1, -1, -1, 60);
    for (int i = 0; i < 200; ++i)
    {
      if (g.Step(In{true, 301, true, true, true}, -1, -1, -1, 60) != 0)
        return -1;
    }
    if (g.wait != LeaveGate::Wait::SetCounting)
      return -2;
    for (int i = 0; i < 60; ++i)
    {
      if (g.Step(In{true, 302, false, true, true}, -1, -1, -1, 60) != 0)
        return -3;
    }
    if (g.wait != LeaveGate::Wait::SuddenCounting)
      return -4;
    return g.Step(In{true, 302, false, true, true}, -1, -1, -1, 60);
  }
  case 6:
  {
    // Game set guessed for two boundaries and taken back: no sudden death. The next fight of a
    // rematch isn't one either.
    g.Step(In{true, 0, false, true, false}, -1, -1, -1, 0);
    g.Step(In{true, 300, false, true, true}, -1, -1, -1, 0);
    g.Step(In{true, 301, true, true, true}, -1, -1, -1, 0);
    g.Step(In{true, 302, true, true, true}, -1, -1, -1, 0);
    if (g.Step(In{true, 303, false, true, true}, -1, -1, -1, 0) != 0)
      return -1;
    for (int i = 0; i < 100; ++i)
      g.Step(In{true, 304, true, true, true}, -1, -1, -1, 0);
    g.Step(In{false, 0, false, true, false}, -1, -1, -1, 0);
    g.Step(In{true, 0, false, true, false}, -1, -1, -1, 0);
    return g.Step(In{true, 300, false, true, true}, -1, -1, -1, 0);
  }
  case 7:
  {
    // The close switch counts as the game set one does.
    g.Step(In{true, 0, false, true, false}, -1, -1, 1);
    g.Step(In{true, 300, false, true, true}, -1, -1, 1);
    if (g.Step(In{true, 301, true, true, true}, -1, -1, 1) != 0)
      return -1;
    return g.Step(In{true, 302, true, true, true}, -1, -1, 1);
  }
  default:
    return -100;
  }
}
static_assert(LeaveGateCase(0) == 1, "ORCA_TEST_LEAVE_FIGHT: local menus, only in the session");
static_assert(LeaveGateCase(1) == 1, "ORCA_TEST_LEAVE_FIGHT: shared menus, the fight's own count");
static_assert(LeaveGateCase(2) == 2, "ORCA_TEST_LEAVE_GAMESET: counts on past the scene's end");
static_assert(LeaveGateCase(3) == 0, "no switch fires in a fight scene that was never in play");
static_assert(LeaveGateCase(4) == 2, "game set before 120 + n: the game set switch fires");
static_assert(LeaveGateCase(5) == 4, "ORCA_TEST_LEAVE_SUDDEN: counts from the sudden death's start");
static_assert(LeaveGateCase(6) == 0, "a guessed game set or a rematch is no sudden death");
static_assert(LeaveGateCase(7) == 3, "ORCA_TEST_CLOSE_GAMESET: counts from game set");

void TestLeaveSwitches(Core::System& system, Match& match)
{
  struct Switches
  {
    int fight = -1, game_set = -1, close = -1, sudden = -1;
    bool Any() const { return fight >= 0 || game_set >= 0 || close >= 0 || sudden >= 0; }
  };
  static const Switches s_switches = [] {
    Switches s;
    if (const std::string v = Orca::GetEnv("ORCA_TEST_LEAVE_FIGHT"); !v.empty())
      s.fight = std::max(0, std::atoi(v.c_str()));
    if (const std::string v = Orca::GetEnv("ORCA_TEST_LEAVE_GAMESET"); !v.empty())
      s.game_set = std::max(0, std::atoi(v.c_str()));
    if (const std::string v = Orca::GetEnv("ORCA_TEST_CLOSE_GAMESET"); !v.empty())
      s.close = std::max(0, std::atoi(v.c_str()));
    if (const std::string v = Orca::GetEnv("ORCA_TEST_LEAVE_SUDDEN"); !v.empty())
      s.sudden = std::max(0, std::atoi(v.c_str()));
    if (s.close >= 0 || s.sudden >= 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Test switch armed: ORCA_TEST_CLOSE_GAMESET={} (end this game {} boundaries "
                     "after game set shows), ORCA_TEST_LEAVE_SUDDEN={} (leave the room {} boundaries "
                     "after a sudden death began); -1 = not set",
                     s.close, s.close, s.sudden, s.sudden);
    }
    if (s.fight >= 0 || s.game_set >= 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Test switch armed: ORCA_TEST_LEAVE_FIGHT={} (leave the room at the fight's "
                     "own game frame {} = GO {} + {}), ORCA_TEST_LEAVE_GAMESET={} (leave {} "
                     "boundaries after game set shows); -1 = not set; the first to come fires, "
                     "once; only in a fight in play on this PC: the fight scene current, its "
                     "frame counter reset by the scene (not the count the menus left) and at or "
                     "past GO, and with local menus the fight's session running; why it waits is "
                     "logged at each change and once a second for 10 lines",
                     s.fight, s.fight >= 0 ? static_cast<int>(LeaveGate::GO) + s.fight : -1,
                     LeaveGate::GO, s.fight, s.game_set, s.game_set);
    }
    return s;
  }();
  static bool s_fired = false;
  static LeaveGate s_gate;
  static int s_waited = 0, s_second_lines = 0, s_change_lines = 0;
  static int s_last_wait = -1;
  if (s_fired || !s_switches.Any() || !match.started || match.finished || !match.port)
  {
    return;
  }
  const Rollback::Region::MatchEndSignals now = Rollback::Region::ReadMatchEnd(system.GetMemory());
  const bool lm = LocalMenusOn();
  LeaveGate::In in;
  in.scene = now.in_fight_scene;
  in.frame = now.game_frame;
  in.game_set = now.game_set;
  in.local_menus = lm;
  in.lm_session = match.lm.phase == LmPhase::Running && match.session != nullptr;
  const int fires = s_gate.Step(in, s_switches.fight, s_switches.game_set, s_switches.close,
                                s_switches.sudden);
  static constexpr std::array<const char*, 5> PHASES{"menus", "fight loading", "countdown",
                                                     "running", "refused"};
  const std::size_t phase_index = static_cast<std::size_t>(match.lm.phase);
  const char* const phase = phase_index < PHASES.size() ? PHASES[phase_index] : "?";
  if (fires == 0)
  {
    static constexpr std::array<const char*, 8> WHY{
        "the fight scene is not current (the menus)",
        "the fight scene is current but its frame counter still holds the count the menus left "
        "(not seen below GO in this visit)",
        "the countdown (the fight's frame is below GO)",
        "local menus and the fight's session does not run (phase is not running, or no session)",
        "a fight is in play: counting to the leave frame (or, for the game set switch, waiting "
        "for game set)",
        "game set showed in a fight in play: counting boundaries",
        "game set showed before the fight switch's frame and no game set switch is set: nothing "
        "will fire in this run",
        "a sudden death is on: counting boundaries"};
    const int wait = static_cast<int>(s_gate.wait);
    const bool changed = wait != s_last_wait;
    ++s_waited;
    const bool second = s_waited % 60 == 0 && s_second_lines < 10;
    if ((changed && s_change_lines < 12) || second)
    {
      if (changed)
        ++s_change_lines;
      else
        ++s_second_lines;
      s_last_wait = wait;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Test switch waiting ({}, {} of 10 once-a-second lines, {} of 12 change "
                     "lines): {}; match frame {}, fight scene {}, fight frame {} ({}; GO {}, "
                     "leave at {}), game set {} ({} boundaries counted, leave at {}), local menus "
                     "{} (phase {} = {}, fight {}), session {}, armed for {} boundaries",
                     changed ? "state changed" : "once a second", s_second_lines, s_change_lines,
                     WHY[static_cast<std::size_t>(wait)], match.running, in.scene ? 1 : 0, in.frame,
                     !in.scene ? "not read: 0 outside the fight scene" :
                     s_gate.counter_own ? "the fight's own count" : "the menus' count, not used",
                     LeaveGate::GO,
                     s_switches.fight >= 0 ? static_cast<int>(LeaveGate::GO) + s_switches.fight : -1,
                     now.game_set ? 1 : 0, s_gate.set_boundaries, s_switches.game_set, lm ? 1 : 0,
                     static_cast<int>(match.lm.phase), phase, match.lm.fight,
                     match.session ? "exists" : "none", s_waited);
    }
    return;
  }
  const char* const which = fires == 2 ? "ORCA_TEST_LEAVE_GAMESET" :
                            fires == 3 ? "ORCA_TEST_CLOSE_GAMESET" :
                            fires == 4 ? "ORCA_TEST_LEAVE_SUDDEN" :
                                         "ORCA_TEST_LEAVE_FIGHT";
  if (match.session &&
      (match.session->Resimulating() || match.session->CurrentFrame() != match.running + 1))
  {
    return;
  }
  s_fired = true;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Test switch fired: {} at match frame {}, fight frame {} (the fight's own count "
                 "{}; GO at {}), game set {} ({} boundaries since it showed in a fight in play), "
                 "fight scene {}, session {}, local menus {} (phase {} = {}, fight {}), joining "
                 "{}, seat {}, room '{}': {}",
                 which, match.running, now.game_frame, s_gate.counter_own ? 1 : 0, LeaveGate::GO,
                 now.game_set ? 1 : 0, s_gate.set_boundaries, in.scene ? 1 : 0,
                 match.session ? "exists" : "none", lm ? 1 : 0, static_cast<int>(match.lm.phase),
                 phase, match.lm.fight, match.joining ? 1 : 0, match.local_seat,
                 Orca::Online::Code(),
                 fires == 3 ? "ending this game" : "calling Leave(match); the game keeps running");
  if (fires == 3)
  {
    StopEmulation(system, "Test: closed after game set");
    End("test: closed after game set");
    return;
  }
  Leave(match);
}
}  // namespace

std::optional<int> OnBoundary(Core::System& system,
                              const std::function<Orca::Net::Pad(int local_seat)>& local_pad,
                              const FrameHook& on_frame,
                              const std::function<void(int local_seat)>& local_pad_waiting)
{
  s_solo_idle = false;
  if (Rollback::TakeIdleStep())
  {
    if (const std::optional<int> idle_frame = IdleRollback(system, TheMatch(), on_frame))
      return idle_frame;
    Rollback::FinishIdleWait();
  }
  UpdateJoinCard(TheMatch(), false);
  PerfBoundary(TheMatch());
  const bool was_replaying = TheMatch().replaying != nullptr;
  const std::function<Orca::Net::Pad(int)> seen = [&local_pad](int local_seat) {
    return SeenLocalPad(TheMatch(), local_pad, local_seat);
  };
  const std::optional<int> rewound_to = Boundary(system, seen, on_frame, local_pad_waiting);
  if (TheMatch().replaying || (was_replaying && !TheMatch().session))
  {
    s_solo_idle = SoloIdle(TheMatch());
    return rewound_to;
  }
  // Partial replays: a seat unplugged under a game in play cuts it; then the test switches.
  CutOnSeatLoss(TheMatch());
  TestLeaveSwitches(system, TheMatch());
  ConfirmResults(TheMatch());
  NoteRankedFight(TheMatch());
  SetOverLeave(TheMatch());
  CloseAfterTournamentSet(system, TheMatch());
  Orca::UX::Game().SetLocalPort(Orca::Online::SeatPort(TheMatch().local_seat));
  s_solo_idle = SoloIdle(TheMatch());
  return rewound_to;
}

// A fight has just ended (Rollback.cpp, where region mode ends; the CPU thread, emulation running):
// with no desync reported, the rollback set's blocks go to the blocks file now, so the two PCs'
// sets can be compared even when the checksum's fields never differed.
// A fight has begun (region mode on): the last fight's end-of-fight file no longer stands in for
// this one's. Without this the flag stayed set from fight 1, and a later fight cut short wrote
// nothing at the match's end.
void FightBegan()
{
  s_fight_end_blocks = false;
}

bool LocalMenus()
{
  return LocalMenusOn();
}

void LocalFightGate(const Core::CPUThreadGuard& guard, bool in_match)
{
  Match& match = TheMatch();
  if (!LocalMenusOn() || !match.started || match.finished || !match.port || CanonicalBoot(match))
    return;
  auto& lm = match.lm;
  auto& memory = guard.GetSystem().GetMemory();
  const bool pending = !in_match && MatchSync::NextSceneIsMelee(memory);
  const bool fight_scene = in_match || pending;
  // The fight scene has just ended (the next one may be queued already, a straight rematch), or
  // was never reached: whatever was left of the fight ends here. A session normally ended a
  // moment ago in LocalFightOver.
  const bool left = std::exchange(match.lm_in_match, in_match) && !in_match;
  if ((left || !fight_scene) && lm.phase != LmPhase::Menus)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: fight {}: the fight scene ended at frame {} in phase {}{}{}{}",
                   lm.fight, match.running + 1, LmPhaseName(lm.phase), lm.why.empty() ? "" : " (",
                   lm.why, lm.why.empty() ? "" : ")");
    lm.why.clear();
    LmEndFight(match, "the fight scene ended", true);
  }
  if (left)
  {
    match.lm_fight_scene = false;
    Orca::UX::RankedSet::SetFightId(0);
    lm.fight_id = 0;
    // Stage 3d: what the fight borrowed goes back. The controller layouts are logged for the
    // two PCs' lines to be compared (do they stay the same through a fight?).
    const std::vector<u8> layouts = MatchSync::PadLayouts(memory);
    const std::string rules = match.lm_own_rule.empty() ?
                                  std::string("this PC's own all along") :
                                  "this PC's own put back: " +
                                      MatchSync::WriteRuleBlock(guard, match.lm_own_rule);
    match.lm_own_rule.clear();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: the fight scene left at frame {} (fight {}): controller layouts "
                   "{:016x}; rules {}; {} lent name tag(s) emptied",
                   match.running + 1, lm.fight,
                   layouts.empty() ? 0 : XXH3_64bits(layouts.data(), layouts.size()), rules,
                   Orca::UX::ReturnLentTags(guard));
  }
  const bool entering = fight_scene && !std::exchange(match.lm_fight_scene, fight_scene);
  if (!fight_scene)
  {
    LmFollow(guard, match);
    return;
  }
  if (lm.peer_seat < 0)
    return;
  // A fight starts only at its scene's entry: a player who arrives in the middle of this PC's
  // own fight plays the next one.
  if (entering && lm.phase == LmPhase::Menus)
    LmEnterFight(guard, match, pending);
  else if (entering)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Local menus: WARNING: the fight scene entered at frame {} in phase {} (fight "
                   "{}); no new fight started",
                   match.running + 1, LmPhaseName(lm.phase), lm.fight);
  }
  if (lm.peer_seat < 0 || !in_match)
    return;
  if (lm.phase == LmPhase::Entered && MatchSync::IsSimStart(memory))
    LmBarrier(guard, match);
  if (lm.peer_seat >= 0 && lm.phase == LmPhase::Countdown &&
      MatchSync::GameFrame(memory) + 1 >= MatchSync::DEFAULT_START_FRAME)
  {
    LmStartBarrier(guard, match);
  }
}

void LocalFightOver()
{
  Match& match = TheMatch();
  if (!LocalMenusOn() || !match.started || match.finished || !match.session ||
      match.lm.phase != LmPhase::Running)
  {
    return;
  }
  LmEndFight(match, "the fight scene ended", true);
  LmLogStream(match, "after a fight");
}

void FightEndBlocks(Core::System& system)
{
  if (DesyncBlocksPath().empty() || Rollback::SetBlockFrames() <= 0 || s_desync_reported)
    return;
  ReportDesync(system, "match end, no desync reported (fight ended)");
  // A desync reported later (in the menus) still writes.
  s_desync_reported = false;
  s_fight_end_blocks = true;
}

void LogStats(const char* when)
{
  const Match& match = TheMatch();
  if (!match.session)
    return;
  const Orca::Net::Stats& stats = match.session->GetStats();
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Online match {}: frame {}, {} rollbacks, {} re-run frames, deepest {}, {} stalls ({} "
      "counted), {} waits, {} hitches here ({} more in game loads), {} there, frame advantage "
      "{:.2f} (speed {:.3f}), input delay {}{} "
      "(+{} -{} reverted {}), {} counted stalls a frame more would have spared, {} checksums "
      "matched, confirmed frame {}, round trip {} ms (median {} ms here, {} ms there), link {}, "
      "{} snapshots (every {}, {:.2f} ms each), {} found late, input read late {} times and at "
      "the boundary {} times ({:.2f} ms after the boundary on average), read early {} times "
      "({:.2f} ms after the boundary on average), desync checksums {:.2f} ms each ({:.2f} max){}{}",
      when, match.session->CurrentFrame(), stats.rollbacks, stats.resimulated_frames,
      stats.deepest_rollback, stats.stalls, stats.counted_stalls, stats.waits, stats.hitches,
      stats.load_hitches, stats.peer_hitches, stats.frame_advantage,
      match.session->SpeedScale(), stats.delay,
      stats.delay_fixed ? (stats.delay_automatic ? " (automatic)" : " (chosen)") : "",
      stats.delay_raises, stats.delay_lowers,
      stats.delay_reverts, stats.spared_stalls, stats.checksums_matched, stats.confirmed_frame,
      Orca::Online::RoundTripMs(), stats.rtt_median, stats.peer_rtt_median,
      Orca::Online::Direct().line, stats.saves, stats.snapshot_every,
      match.port ? match.port->SaveMs() : 0.0, stats.late_seats, stats.late_samples,
      stats.boundary_samples,
      stats.late_samples > 0 ? stats.late_sample_ms / stats.late_samples : 0.0,
      stats.early_samples,
      stats.early_samples > 0 ? stats.early_sample_ms / stats.early_samples : 0.0,
      stats.checksums_made > 0 ? stats.checksum_ms / stats.checksums_made : 0.0,
      stats.checksum_max_ms, match.session->Error().empty() ? "" : "; ", match.session->Error());
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Online match {}: checks: seat {} of the session; checksums made {}, matched {} (frames {} "
      "to {}), {} of theirs waiting, chain {:016x} at {} checksums (frame {}); mismatch {}; time "
      "sync: speed least {:.4f} most {:.4f}, off 1.000 in {} of {} steps; pictures presented "
      "this boot {}; shaders made this boot: {} vertex, {} pixel",
      when, match.local_seat + 1, stats.checksums_made, stats.checksums_matched,
      stats.first_compared_frame, stats.last_compared_frame, stats.peer_checksums_waiting,
      stats.chain_mark, stats.chain_count, stats.chain_frame,
      stats.desync_frame < 0 ? std::string("none") :
                               fmt::format("at frame {}: {:016x} here, {:016x} there",
                                           stats.desync_frame, stats.desync_here,
                                           stats.desync_there),
      stats.speed_least, stats.speed_most, stats.speed_steered, stats.speed_steps,
      g_presenter ? g_presenter->FrameCount() : -1, g_stats.num_vertex_shaders_created,
      g_stats.num_pixel_shaders_created);
  // Dropped inputs (Stats::local_stored and on). "lost presses" must be 0 outside the frames after
  // a guard window (countdown, match end), where the drop is by design.
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Online match {}: local input: seat {}; pads stored {}, read again for the same frame {}, "
      "refused {} (their frames were sent already); {} of those two differed from the pad kept, "
      "{} frames given the held pad by a delay rise, {} button "
      "presses the game never saw (last near frame {}); time from one stored pad to the next, in "
      "frames, under 0.5 / 0.5-1.5 / 1.5-2.5 / over 2.5: {}/{}/{}/{}; input delay {}, guard delay {}",
      when, match.session->LocalSeat() + 1, stats.local_stored, stats.local_repolls,
      stats.local_refused, stats.local_refused_changed, stats.local_held_frames, stats.local_lost_presses,
      stats.local_lost_last_frame, stats.local_sample_gaps[0], stats.local_sample_gaps[1],
      stats.local_sample_gaps[2], stats.local_sample_gaps[3], stats.delay, stats.guard_delay);
  if (TestHooksOn())
  {
    const int test_seat = match.session->LocalSeat();
    const bool truth = ((s_test_hooks.no_prediction_seats >> test_seat) & 1u) != 0;
    const bool forced = s_test_hooks.mispredict_frames > 0 &&
                        ((s_test_hooks.mispredict_seats >> test_seat) & 1u) != 0;
    std::string depths;
    for (const int count : stats.rollback_depths)
      depths += fmt::format("{}{}", depths.empty() ? "" : "/", count);
    NOTICE_LOG_FMT(
        ROLLBACK,
        "Online match {}: MISPREDICTION TEST: seat {} is {}; no-prediction seats mask {:x}, guesses "
        "from {} frames back on seats mask {:x}; {} forced guesses so far; {} rollbacks, {} re-run "
        "frames, deepest {}, by depth 1-7 and 8+: {}; {} stalls, {} waits; stall budget off",
        when, test_seat + 1,
        truth ? "the ground truth (never guesses, never rolls back)" :
        forced ? "guessing from older input" : "playing as usual",
        s_test_hooks.no_prediction_seats, s_test_hooks.mispredict_frames,
        s_test_hooks.mispredict_seats, Orca::Net::TestForcedGuesses(), stats.rollbacks,
        stats.resimulated_frames, stats.deepest_rollback,
        depths, stats.stalls, stats.waits);
    if (truth && stats.rollbacks > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Online match {}: MISPREDICTION TEST: WARNING: the ground-truth copy rolled "
                     "back {} times; it is not a ground truth",
                     when, stats.rollbacks);
    }
  }
  NOTICE_LOG_FMT(ROLLBACK, "Online match {}: {}", when, Rollback::DescribeFrameWork());
  Rollback::Diag::CostLog(fmt::format("online match, {}", when).c_str());
  // Leaving or the match ending (not the every-1800-frames line): one report file per match.
  if (!std::string_view(when).starts_with("at frame"))
  {
    Rollback::Diag::CostReport(when);
    // No desync reported: the set blocks still go to the file (does nothing after a report).
    // A desync reported later (in the menus) still writes: the flag goes back.
    // Normally FightEndBlocks has written them already, with the game's memory still there; this
    // is for a fight cut short, and reads none of the game's memory (it may be gone).
    if (Rollback::SetBlockFrames() > 0 && !s_desync_reported && !s_fight_end_blocks)
    {
      ReportDesync(Core::System::GetInstance(),
                   fmt::format("match end, no desync reported ({}; fight cut short)", when), false);
      s_desync_reported = false;
    }
    s_fight_end_blocks = false;
  }
}

void ReportJoinFailure(std::string_view code, std::string_view sentence)
{
  if (code == "host_gone")
    Orca::Status::Event("host-left host_gone");
  else if (code == "match-over")
    Orca::Status::Event("host-left match-over");
  else
    Orca::Status::Report(code.empty() || code == "room-unstable" ? "network" : code, sentence);
}

int LocalSeat()
{
  return LeadSeat(TheMatch());
}

int LocalSeatCount()
{
  const Match& match = TheMatch();
  if (!match.started || match.finished)
    return 1;
  return 1 + static_cast<int>(std::ranges::count_if(match.co_seats,
      [&](int seat) { return IsLocal(match, seat); }));
}

int LocalOrdinal(int seat)
{
  const Match& match = TheMatch();
  if (seat == match.local_seat)
    return 0;
  const auto co = std::ranges::find(match.co_seats, seat);
  return co == match.co_seats.end() ? -1 : static_cast<int>(co - match.co_seats.begin()) + 1;
}

bool Active()
{
  const Match& match = TheMatch();
  return match.started && !match.finished;
}

bool PastOrigin()
{
  return OriginReady(TheMatch());
}

u32 HistorySeed()
{
  const Match& match = TheMatch();
  return match.replay.frames.empty() ? 0 : match.replay.frames[0].seed;
}

bool SetConfirmedOnly(bool on)
{
  Match& match = TheMatch();
  if (!match.session || match.session->ConfirmedOnly() == on)
    return false;
  match.session->SetConfirmedOnly(on);
  return true;
}

bool SetGuardDelay(std::optional<int> frames)
{
  Match& match = TheMatch();
  if (!match.session || match.session->GuardDelay() == frames)
    return false;
  match.session->SetGuardDelay(frames);
  return true;
}

int CurrentDelay()
{
  const Match& match = TheMatch();
  return match.session ? match.session->Delay() : 0;
}

const Orca::Net::Stats* SessionStats()
{
  const Match& match = TheMatch();
  return match.session ? &match.session->GetStats() : nullptr;
}

const Orca::Net::Step5Counts* SessionStep5()
{
  const Match& match = TheMatch();
  return match.session ? &match.session->GetStep5() : nullptr;
}

const char* DelaySource()
{
  const Match& match = TheMatch();
  if (!match.session)
    return "no session";
  if (!match.session->FixedDelay())
    return "adaptive delay";
  if (ChosenDelayIsAutomatic())
    return s_auto_decided ? "automatic buffer" : "automatic buffer, not decided yet";
  if (Orca::Online::ChosenDelay())
    return "My Buffer";
  return "default buffer";
}

void End(const char* reason)
{
  Match& match = TheMatch();
  if (!match.started || match.finished)
    return;
  // Partial replays: before the match is marked finished (ConfirmResults does nothing after
  // that) and before the session and the room go, a game still open is cut and its part
  // written on this thread: the detached writer can lose the race with the process's exit, and
  // ShutdownUploads below gives its upload the usual 2 s. A game that had finished, a replay, a
  // failed join or solo play leave nothing (CutReplay and WritePartial say why).
  {
    const bool finished_before = match.finished;
    const bool had_session = match.session != nullptr;
    const u64 results_before = s_results_confirmed;
    const auto began = Clock::now();
    CutReplay(match, fmt::format("the match ends ({})", reason).c_str(), "End", true);
    // The first version of a game decided at game set is on disk before the process goes.
    Orca::UX::ReplayCapture::FlushDecided(match.session && match.port ? ReplayBound(match) : -1,
                                          "the match ends", true);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay partial: End(): caller reason '{}', thread {}, match.finished before {} "
                   "/ after the cut {} (set to 1 next), session existed {}, ConfirmResults "
                   "produced a result {} ({} in all), the cut took {:.1f} ms, in a room {}, room "
                   "'{}'",
                   reason, std::hash<std::thread::id>{}(std::this_thread::get_id()),
                   finished_before ? 1 : 0, match.finished ? 1 : 0, had_session ? 1 : 0,
                   s_results_confirmed != results_before ? 1 : 0, s_results_confirmed,
                   MsSince(began), Orca::Online::InRoom() ? 1 : 0, Orca::Online::Code());
  }
  // No frame is run again after this: a press in a frame that ran counts.
  if (match.started && !match.finished)
    Orca::UX::ResultsSave::Settle(match.running + 1);
  match.finished = true;
  Orca::UX::SetLocalPadCount(1);
  s_solo_idle = false;
  LogStats(fmt::format("ended ({})", reason).c_str());
  ResetAutoDelay();
  Rollback::ResetFrameWork();
  if (match.store)
    match.store->Cancel();
  match.session.reset();
  Orca::Online::SetSessionActive(false);
  match.port.reset();
  match.download.reset();
  match.replaying.reset();
  match.job.reset();
  if (match.keyframe)
    DeleteStored(match, *match.keyframe);
  for (const auto& shared : match.shared_keyframes)
    DeleteStored(match, shared);
  // Before the room goes: the replay upload's worker uses the room's ticket.
  Orca::UX::ReplayCapture::ShutdownUploads();
  Orca::Online::Shutdown();
}

bool AloneAt(int frame, bool solo_idle, bool drop_in_pending, std::optional<int> stored_keyframe)
{
  return solo_idle && !drop_in_pending &&
         !(stored_keyframe && frame - *stored_keyframe <= KEYFRAME_FRESH_FRAMES);
}

bool HeaderFreeAt(int frame, bool solo_quiet, std::optional<int> stored_keyframe)
{
  return solo_quiet && !(stored_keyframe && frame - *stored_keyframe <= KEYFRAME_FRESH_FRAMES);
}

bool OwnValuesKept(const std::vector<Orca::Net::KeyframeInfo::Name>& names, int seat, int plug_from,
                   const OwnValues& own)
{
  std::vector<const Orca::Net::KeyframeInfo::Name*> mine;
  for (const auto& name : names)
  {
    if (name.seat == seat)
      mine.push_back(&name);
  }
  std::stable_sort(mine.begin(), mine.end(),
                   [](const auto* a, const auto* b) { return a->from < b->from; });
  const auto kept = [&own](const Orca::Net::KeyframeInfo::Name* entry) {
    if (!entry)
      return own.controls.empty() && own.queue.empty();
    return entry->controls == own.controls && entry->queue == own.queue &&
           (own.name.empty() || entry->name == own.name);
  };
  if (plug_from == Orca::Net::NEVER)
    return kept(mine.empty() ? nullptr : mine.back());
  const Orca::Net::KeyframeInfo::Name* in_force = nullptr;
  for (const auto* entry : mine)
  {
    if (entry->from <= plug_from)
      in_force = entry;
    else if (!kept(entry))
      return false;
  }
  return kept(in_force);
}

void StallBudget::Add(Clock::time_point start, Clock::time_point end)
{
  if (end <= start)
    return;
  std::erase_if(m_stalls, [&](const auto& stall) { return stall.second <= end - STALL_WINDOW; });
  m_stalls.emplace_back(start, end);
}

bool StallBudget::ExcuseRecovered(Clock::time_point now)
{
  std::erase_if(m_recoveries, [&](Clock::time_point at) { return at <= now - RECOVERY_WINDOW; });
  if (static_cast<int>(m_recoveries.size()) >= MAX_RECOVERIES)
    return false;
  m_recoveries.push_back(now);
  return true;
}

bool StallBudget::Poll(Clock::time_point now, Clock::time_point step_start, bool recovering)
{
  ObserveRecovery(recovering);
  auto total = Stalled(now);
  if (!m_recovery_seen)
  {
    for (const auto& [start, end] : m_pending_stalls)
      if (end > now - STALL_WINDOW)
        total += end - std::max(start, now - STALL_WINDOW);
    total += now - std::max(step_start, now - STALL_WINDOW);
  }
  return total >= STALL_BUDGET;
}

void StallBudget::FinishStep(std::optional<Clock::time_point> stall_start, Clock::time_point end,
                              bool still_stalled, bool resumed)
{
  if (stall_start && end > *stall_start)
    m_pending_stalls.emplace_back(*stall_start, end);
  if (still_stalled && resumed)
    return;
  bool excused = false;
  if (!m_pending_stalls.empty() && m_recovery_seen && resumed)
  {
    Clock::duration duration{};
    for (const auto& [start, until] : m_pending_stalls)
      duration += until - start;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
    if (duration >= MIN_EXCUSED_STALL)
    {
      excused = ExcuseRecovered(end);
      if (excused)
        NOTICE_LOG_FMT(ROLLBACK,
                       "Online: stall of {} ms excused: recovered outage ({} of {} in {} min)",
                       ms, Recoveries(), MAX_RECOVERIES, RECOVERY_WINDOW.count());
      else
        NOTICE_LOG_FMT(ROLLBACK,
                       "Online: stall of {} ms not excused: recovered outage cap reached "
                       "({} of {} in {} min)",
                       ms, Recoveries(), MAX_RECOVERIES, RECOVERY_WINDOW.count());
    }
  }
  if (!excused)
    for (const auto& [start, until] : m_pending_stalls)
      Add(start, until);
  m_pending_stalls.clear();
  m_recovery_seen = false;
}

StallBudget::Clock::duration
StallBudget::Stalled(Clock::time_point now, std::optional<Clock::time_point> ongoing_since) const
{
  const Clock::time_point from = now - STALL_WINDOW;
  Clock::duration total{};
  const auto add = [&](Clock::time_point start, Clock::time_point end) {
    start = std::max(start, from);
    end = std::min(end, now);
    if (end > start)
      total += end - start;
  };
  for (const auto& [start, end] : m_stalls)
    add(start, end);
  if (ongoing_since)
    add(*ongoing_since, now);
  return total;
}

bool VoidFirst(const VerdictWaitInputs& in)
{
  return in.queue_room && in.match_live && !in.set_over && !in.room_ended &&
         (in.from_peer || in.waited_out);
}

bool MayComeHome(const HomeInputs& in)
{
  return in.local_seat != 0 && !in.joining && !in.session && !in.room_up && in.solo_idle &&
         !in.drop_in_pending && in.on_menus && !in.queue_image && !in.lingering;
}

LobbyPickPlan DecideLobbyPick(const LobbyPickInputs& in)
{
  LobbyPickPlan plan;
  if (in.joining || in.queue_room)
    return plan;
  const bool friends =
      (in.session && !in.session_idle) || in.drop_in_friends || in.arrival_pending;
  if (!friends)
  {
    plan.step = LobbyPickStep::Announce;
    plan.drop_keyframe = in.keyframe_kept && !in.session;
    return plan;
  }
  if (!in.host_cap || in.local_seat != 0)
    return plan;
  if (in.pick_cap)
  {
    plan.step = LobbyPickStep::Leave;
    return plan;
  }
  plan.step = LobbyPickStep::Announce;
  plan.arm = false;
  return plan;
}

bool AnnounceHomePick(bool css_pick, bool host_cap, bool queue_or_search)
{
  return css_pick && host_cap && !queue_or_search;
}

bool FriendEndsQueue(const FriendQueueInputs& in)
{
  return in.friend_coming && in.queue_or_search && in.local_seat == 0 && !in.joining &&
         in.friends_room;
}

bool JoinEndsQueue(bool queue_room, bool queue_or_search, bool queue_image)
{
  return !queue_room && (queue_or_search || queue_image);
}

FriendsPickStep DecideFriendsPick(const FriendsPickInputs& in)
{
  if (in.queue_or_search || in.elsewhere || !in.host_cap)
    return FriendsPickStep::Drop;
  return in.played && in.alone && in.on_pick_select ? FriendsPickStep::Arm : FriendsPickStep::Wait;
}

KeptPickStep DecideKeptPick(const KeptPickInputs& in)
{
  if (!in.stands || in.queue_or_search)
    return KeptPickStep::Drop;
  return in.alone ? KeptPickStep::Arm : KeptPickStep::Wait;
}

Orca::Net::Pads CanonicalBootPads()
{
  Orca::Net::Pads pads;
  pads.fill(Orca::Net::UNPLUGGED_PAD);
  pads[0] = Orca::Net::Pad{};
  return pads;
}

OriginStep DecideOrigin(int frame, int menu_built_streak, std::optional<u32> jit_clear_frame)
{
  if (menu_built_streak >= ORIGIN_SETTLE_FRAMES &&
      (!jit_clear_frame || frame > static_cast<int>(*jit_clear_frame)))
  {
    return OriginStep::Capture;
  }
  return frame >= ORIGIN_DEADLINE ? OriginStep::Fail : OriginStep::Wait;
}

OriginRule SelectOriginRule(const Orca::Mod::Manifest* manifest, bool menu_supported,
                            bool guards_failed)
{
  if (!manifest)
    return menu_supported ? OriginRule::Menu : OriginRule::Frame0;
  if (manifest->builtin != Orca::Mod::Builtin::None && !guards_failed)
    return OriginRule::Menu;
  if (manifest->origin)
    return OriginRule::Declared;
  return manifest->builtin == Orca::Mod::Builtin::None ? OriginRule::Frame0 : OriginRule::Failed;
}

OriginStep DecideDeclaredOrigin(int frame, int streak, const Orca::Mod::OriginDecl& decl)
{
  if (frame < static_cast<int>(decl.frame))
    return OriginStep::Wait;
  if (decl.words.empty())
    return frame == static_cast<int>(decl.frame) ? OriginStep::Capture : OriginStep::Fail;
  if (streak >= static_cast<int>(decl.settle))
    return OriginStep::Capture;
  return frame >= static_cast<int>(decl.frame) + ORIGIN_WORDS_WINDOW ? OriginStep::Fail :
                                                                    OriginStep::Wait;
}

std::string_view OriginFailureReport(const Orca::Mod::Manifest* manifest)
{
  return manifest ? "This pack's game didn't reach the start point its pack names, so friends "
                    "can't join." : "";
}

std::string_view RoomRefusal(std::string_view queue, bool results)
{
  return queue == "ranked" && !results ?
             "This game doesn't report match results, so it can't play Ranked. Try Casual or "
             "With Friends." : "";
}

int DeclaredOriginStreak(int frame, int streak, const Orca::Mod::OriginDecl& decl,
                         const Orca::UX::GuestMemory& memory)
{
  if (frame < static_cast<int>(decl.frame) || decl.words.empty())
    return 0;
  for (const auto& word : decl.words)
  {
    if (!memory.Valid(word.address) || memory.Read32(word.address) != word.word)
      return 0;
  }
  return std::min(streak + 1, static_cast<int>(decl.settle));
}

FreshKind FreshKindForOrigin(OriginRule rule)
{
  return rule == OriginRule::Declared ? FreshKind::Reset : FreshKind::Menu;
}

bool FreshExitAllowed(FreshKind kind, u8 exit)
{
  return kind == FreshKind::Reset ? exit == 0 : Orca::Net::ValidMenuExit(exit);
}

bool FreshTailSettled(FreshKind kind, int css_streak, int length, int frame, int offer_from)
{
  return kind == FreshKind::Reset ||
         ((css_streak >= FRESH_CSS_SETTLE || length >= FRESH_TAIL_LIMIT) && frame >= offer_from);
}

Orca::Net::ReplayArchive FreshReplayStart(FreshKind kind, int frame, u64 origin_hash, u8 exit,
                                         u32 seed)
{
  Orca::Net::ReplayArchive replay;
  replay.origin_hash = origin_hash;
  replay.first_frame = frame;
  if (kind == FreshKind::Menu)
  {
    replay.frames.resize(1);
    replay.frames[0].menu_exit = exit;
    replay.frames[0].seed = seed;
  }
  return replay;
}

bool LocalNandReady(bool is_wii, bool has_host_nand, bool temporary)
{
  return !is_wii || (has_host_nand && temporary);
}

std::string RoomReopenCode(const std::string& previous_code, const std::string& queue,
                            bool held, bool taken)
{
  return held && !taken && QueueMode(queue) == Orca::Engine::Mode::None ? previous_code :
                                                                       std::string();
}

bool PumpRoomReopenForTest()
{
  Match match;
  KeepRoomOpen(match);
  return match.joining && match.reopen_join;
}

std::vector<unsigned> TraceRoomReopenForTest(const std::vector<std::chrono::seconds>& times,
                                              const std::function<void()>& after_step)
{
  Match match;
  std::vector<unsigned> attempts;
  for (const auto time : times)
  {
    KeepRoomOpen(match, Clock::time_point{} + time);
    after_step();
    attempts.push_back(match.reopen_attempts);
  }
  return attempts;
}

std::vector<Pads> PumpSoloSeatsForTest(Core::System& system, const std::vector<int>& co_seats,
    int frames, bool fresh_tail, const std::function<Pad(int)>& sample,
    std::vector<Orca::Events::PortInfo>* ports)
{
  Match match;
  match.co_seats = co_seats;
  match.origin_frame = 0;
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK);
  if (fresh_tail)
    match.fresh.emplace();
  for (int frame = 0; frame < frames; ++frame)
    RunSolo(match, sample);
  if (ports)
    *ports = PortsAt(match, frames);
  return match.log;
}

Pads PumpSoloRoomForTest(Core::System& system, Orca::Net::RelayRoom& room)
{
  const Common::ScopeGuard reset_count([] { Orca::UX::SetLocalPadCount(1); });
  Match match;
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK);
  match.origin_frame = 0;
  HostEvents(system, match, &room, true);
  RunSolo(match, [](int) { return Pad{}; });
  return match.log.back();
}

std::optional<Pad> PumpSeenLocalPadForTest(int lead, const std::vector<int>& co_seats,
    const std::function<Pad(int)>& sample)
{
  const auto previous = std::exchange(s_local_pad, std::nullopt);
  const Common::ScopeGuard restore([&] { s_local_pad = previous; });
  Match match;
  match.local_seat = lead;
  SeenLocalPad(match, sample, lead);
  for (const int seat : co_seats)
    SeenLocalPad(match, sample, seat);
  return s_local_pad;
}

int PumpLeadSeatForTest(std::unique_ptr<Orca::Net::Session> session, int solo_seat)
{
  Match match;
  match.local_seat = solo_seat;
  match.session = std::move(session);
  return LeadSeat(match);
}

std::vector<Pads> PumpJoinerSoloForTest(std::unique_ptr<Orca::Net::Session> session,
    int frames, const std::function<Pad(int)>& sample)
{
  Match match;
  match.local_seat = session->LocalSeat();
  match.origin_frame = 0;
  match.running = session->CurrentFrame() - 1;
  match.port = std::make_unique<RingPort>(Core::System::GetInstance(), MAX_ROLLBACK);
  match.session = std::move(session);
  GoSolo(match, "test match over", nullptr);
  Reseat(match);
  for (int frame = 0; frame < frames; ++frame)
    RunSolo(match, sample);
  return match.log;
}

LaunchJoinBoundaryResult PumpLaunchJoinBoundaryForTest()
{
  Core::System& system = Core::System::GetInstance();
  Match& match = TheMatch();
  match = {};
  const Common::ScopeGuard cleanup([&] { match = {}; });
  match.started = true;
  match.joining = true;
  match.local_seat = Orca::Online::Seat();
  match.boot_time = Clock::now();
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK, true);
  match.port->SetCatchingUp(true);
  Boundary(system, [](int) { return Pad{}; }, [](int, bool, const auto&, bool) {}, {});
  return {match.finished, match.joining, match.port != nullptr, match.running, match.local_seat,
          match.log.empty(), std::ranges::all_of(match.queued_local,
                                               [](const auto& queue) { return queue.empty(); })};
}

ReseatResult PumpReseatForTest(int seat, const std::vector<Pads>& log,
                             const std::vector<int>& co_seats)
{
  Match match;
  match.local_seat = seat;
  match.co_seats = co_seats;
  match.log = log;
  match.log_base = 17;
  for (auto& queue : match.queued_local)
    queue.push_back(Pad{});
  Reseat(match);
  return {match.local_seat, match.running, match.origin_frame, match.log_base, match.log,
          std::ranges::all_of(match.queued_local,
                              [](const auto& queue) { return queue.empty(); }), match.co_seats};
}

int PumpRoomReopenFailureForTest(const std::function<void()>& wait_for_failure)
{
  Core::System& system = Core::System::GetInstance();
  Match match;
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK, true);
  match.running = 0;
  KeepRoomOpen(match);
  if (!match.joining || !match.reopen_join)
    return -1;
  wait_for_failure();
  if (PumpJoin(match, &match.join_status) != JoinPump::Failed)
    return -1;
  FailJoin(system, match);
  if (match.joining || match.finished || !match.reopen_pending)
    return -1;
  RunSolo(match, [](int) { return Pad{}; });
  std::this_thread::sleep_until(*match.reopen_pending);
  KeepRoomOpen(match);
  return match.running;
}

static HostRecoveryResult PumpHostForTest(Core::System& system, Orca::Net::RelayRoom& room,
                                          Orca::Net::Game& game, Orca::Net::ReplayArchive replay,
                                          int current_frame, bool session_alive,
                                          const std::vector<int>& seated, std::optional<bool> menus,
                                          std::unique_ptr<Orca::Net::KeyframeStore> store,
                                          bool host_requested = false,
                                          const std::function<void(const std::function<void()>&)>&
                                              after_admit = {})
{
  const Common::ScopeGuard reset_count([] { Orca::UX::SetLocalPadCount(1); });
  Match match;
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK);
  match.store = std::move(store);
  match.origin_frame = replay.first_frame;
  match.origin_rule = OriginRule::Menu;
  match.running = current_frame - 1;
  match.replay = std::move(replay);
  match.fresh_queue_armed = host_requested;
  if (!match.replay.frames.empty() && match.replay.frames.back().ports)
  {
    for (const auto& port : *match.replay.frames.back().ports)
      AddName(match, {port.port, match.origin_frame, port.name, port.controls, port.queue});
  }
  match.log_base = match.origin_frame;
  match.log.resize(current_frame - match.log_base);
  match.seated.insert(seated.begin(), seated.end());
  match.co_seats = room.CoSeats();
  if (room.Doubles())
    match.doubles_seats = match.seated;
  if (session_alive)
  {
    Orca::Net::Config config;
    config.seats = Orca::Net::MAX_SEATS;
    config.per_peer_inputs = room.Doubles();
    config.local_seat = 0;
    config.co_seats = match.co_seats;
    config.authority_seat = 0;
    config.start_frame = current_frame;
    std::array<Orca::Net::SeatPlan, Orca::Net::MAX_SEATS> plan{};
    plan[0] = {0, Orca::Net::NEVER, 0};
    for (const int local : match.co_seats)
      plan[local] = {0, Orca::Net::NEVER, 0};
    for (const int seat : seated)
      plan[seat] = {0, Orca::Net::NEVER, 0};
    config.plan = plan;
    match.session = std::make_unique<Orca::Net::Session>(config, game, room);
    match.session->SetLog(match.log_base, match.log);
  }
  HostEvents(system, match, &room, menus);
  HostRecoveryResult result;
  if (match.job)
  {
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (!match.job->done && Clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (match.job->done && match.job->ok)
      result.keyframe_frame = match.job->info.frame;
    HostEvents(system, match, &room, menus);
  }
  if (after_admit)
    after_admit([&] { HostEvents(system, match, &room, menus); });
  if (match.session)
  {
    result.plan = match.session->Plan();
    for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
      result.groups[seat] = match.session->LeadOf(seat);
    result.error = match.session->Error();
  }
  result.fresh_start = match.fresh_pending.has_value();
  result.seated = match.waiting.empty() && match.seated.contains(1);
  result.current_frame = match.running + 1;
  result.seats.assign(match.seated.begin(), match.seated.end());
  return result;
}

HostRecoveryResult PumpRecoveryHostForTest(Core::System& system, Orca::Net::RelayRoom& room,
                                          Orca::Net::Game& game, Orca::Net::ReplayArchive replay,
                                          int current_frame, bool session_alive,
                                          std::unique_ptr<Orca::Net::KeyframeStore> store)
{
  return PumpHostForTest(system, room, game, std::move(replay), current_frame, session_alive,
                         {1}, std::nullopt, std::move(store));
}

HostRecoveryResult PumpFriendsHostForTest(Core::System& system, Orca::Net::RelayRoom& room,
                                         Orca::Net::Game& game, Orca::Net::ReplayArchive replay,
                                         int current_frame, const std::vector<int>& seated,
                                         bool on_menus,
                                         std::unique_ptr<Orca::Net::KeyframeStore> store,
                                         bool host_requested,
                                         const std::function<void(const std::function<void()>&)>&
                                             after_admit)
{
  return PumpHostForTest(system, room, game, std::move(replay), current_frame, !seated.empty(),
                         seated, on_menus, std::move(store), host_requested, after_admit);
}

bool PumpHeldFriendsEventsForTest(Orca::Net::RelayRoom& room,
    std::unique_ptr<Orca::Net::Session>& session, const std::vector<int>& seated)
{
  Match match;
  match.running = session->CurrentFrame() - 1;
  match.origin_frame = 0;
  match.session = std::move(session);
  match.seated.insert(seated.begin(), seated.end());
  match.doubles_seats = match.seated;
  HostEvents(Core::System::GetInstance(), match, &room, false);
  session = std::move(match.session);
  return match.holding;
}

int PumpFriendsHostBoundaryForTest(std::unique_ptr<Orca::Net::Session>& session, int completed,
                                   const std::vector<int>& seated,
                                   const std::function<void()>& poll,
                                   const std::function<std::vector<int>()>& left_in_play,
                                   bool joining)
{
  Core::System& system = Core::System::GetInstance();
  Match match;
  match.port = std::make_unique<RingPort>(system, MAX_ROLLBACK, true);
  match.joining = joining;
  match.local_seat = joining ? 1 : 0;
  match.running = completed;
  match.seated.insert(seated.begin(), seated.end());
  match.session = std::move(session);
  SessionBoundary(system, match, [](int) { return Pad{}; }, [](int, bool, const auto&, bool) {},
                  [&](int) { poll(); }, std::nullopt, true, [] { return false; },
                  std::chrono::milliseconds(20), left_in_play);
  session = std::move(match.session);
  return match.running;
}

std::optional<std::vector<int>> FriendsMissingInputs(const Orca::Net::Session& session, bool doubles)
{
  if (!doubles)
    return std::nullopt;
  auto seats = session.MissingInputSeats();
  return seats.empty() ? std::nullopt : std::optional(std::move(seats));
}

std::optional<std::vector<int>> DropMissingFriends(Orca::Net::Session& session, bool doubles)
{
  auto seats = FriendsMissingInputs(session, doubles);
  if (!seats)
    return seats;
  bool grouped = false;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
    grouped |= session.LeadOf(seat) != seat;
  if (!grouped)
  {
    for (const int seat : *seats)
      session.DropSeat(seat);
    return seats;
  }
  std::set<int> leads;
  for (const int seat : *seats)
    if (!session.IsLocal(seat))
      leads.insert(session.LeadOf(seat));
  std::vector<int> group_seats;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
    if (!session.IsLocal(seat) && leads.contains(session.LeadOf(seat)) &&
        session.Plan()[seat].live_from != Orca::Net::NEVER)
      group_seats.push_back(seat);
  for (const int lead : leads)
    session.DropSeat(lead);
  return group_seats;
}

int WaitingFriendSeat(int local_seat, const std::vector<int>& missing, bool joining,
                       int host_seat, const std::vector<int>& seated)
{
  const auto other = [local_seat](int seat) { return seat >= 0 && seat != local_seat; };
  if (const auto seat = std::ranges::find_if(missing, other); seat != missing.end())
    return *seat;
  if (joining && other(host_seat))
    return host_seat;
  if (const auto seat = std::ranges::find_if(seated, other); seat != seated.end())
    return *seat;
  return -1;
}

bool WaitForFriendsRoster(const Orca::Net::Session& session, bool joining, bool doubles)
{
  const auto seats = FriendsMissingInputs(session, doubles);
  return joining && seats && std::ranges::find(*seats, session.AuthoritySeat()) == seats->end();
}

bool FriendsBatch::Ready(bool on_menus, int waiting, int plugging, bool recovering,
                         std::chrono::steady_clock::time_point now, int local_seats)
{
  if (waiting == 0)
  {
    Clear();
    return true;
  }
  if (recovering)
    return true;
  if (!on_menus || plugging != 0)
  {
    Clear();
    return false;
  }
  if (!m_until)
    m_until = now + std::chrono::seconds(2);
  return waiting >= Orca::Net::MAX_SEATS - local_seats || now >= *m_until;
}

std::optional<JoinCapture> ChooseJoinCapture(const Orca::Net::Session* session, bool doubles,
                                            int next, int earliest)
{
  if (next < earliest)
    return std::nullopt;
  if (!session || session->Settled())
    return JoinCapture{next, std::nullopt};
  if (doubles)
  {
    for (auto entry = session->LocalChecksums().rbegin(); entry != session->LocalChecksums().rend();
         ++entry)
    {
      if (entry->first >= earliest && entry->first <= next)
        return JoinCapture{entry->first, entry->second};
    }
  }
  return std::nullopt;
}

bool FightJoinHeld(const FightHoldInputs& in)
{
  return in.enabled && in.fight && in.waiting && !in.joining && !in.session &&
         !in.seated_or_plugging && !in.doubles && !in.in_queue_room && !in.let_in && !in.recovering;
}

FreshStep DecideFreshStart(const FreshInputs& in)
{
  if (!in.enabled || in.joining || in.session || in.seated_or_plugging)
    return FreshStep::None;
  if (in.queue_armed)
  {
    if (!in.origin_ready || in.busy || !in.in_queue_room)
      return FreshStep::Hold;
    return FreshStep::Now;
  }
  if (in.in_queue_room || !in.waiting || in.in_place)
    return FreshStep::None;
  if (!in.origin_ready || in.busy || in.single_player)
    return FreshStep::Hold;
  if (in.fresh_after >= 0)
    return in.history_frames > in.fresh_after ? FreshStep::Now : FreshStep::None;
  const bool due = in.kind == FreshKind::Reset ? in.history_time > FRESH_RESET_FRIENDS_AFTER :
                                                in.history_frames > FRESH_FRIENDS_AFTER;
  return due ? FreshStep::Now : FreshStep::None;
}

FreshStep WarnBeforeResetJoin(FreshStep step, FreshKind kind, bool queue_armed,
                             std::optional<Clock::time_point>* warned_at, Clock::time_point now)
{
  if (step != FreshStep::Now || kind != FreshKind::Reset || queue_armed)
  {
    warned_at->reset();
    return step;
  }
  if (!*warned_at)
  {
    *warned_at = now;
    return FreshStep::Warn;
  }
  return now - **warned_at < FRESH_RESET_JOIN_WARNING ? FreshStep::Hold : FreshStep::Now;
}

u8 FriendsFreshExit(std::optional<bool> css_pick_ranked)
{
  if (!css_pick_ranked)
    return Orca::Net::MENU_EXIT_FRIENDS;
  return *css_pick_ranked ? Orca::Net::MENU_EXIT_RANKED : Orca::Net::MENU_EXIT_CASUAL;
}

bool FreshUnseen(bool queue_room, int frames)
{
  return queue_room && frames < FRESH_UNSEEN_LIMIT;
}

bool HeaderFreeWhileCatchingUp(bool unseen_hold, bool in_tail, bool joining)
{
  return unseen_hold && !in_tail && !joining;
}

HeaderWait HeaderWaitAt(int* waited, bool in_tail, bool unseen, bool in_place, bool someone_waiting,
                        bool queue_room)
{
  if (in_tail || (unseen && !in_place))
    return HeaderWait::Wait;
  return StepHeaderWait(waited, in_place, someone_waiting, queue_room);
}

HeaderWait StepHeaderWait(int* waited, bool in_place, bool someone_waiting, bool queue_room)
{
  if (in_place || !someone_waiting)
  {
    *waited = 0;
    return in_place ? HeaderWait::Ready : HeaderWait::Wait;
  }
  ++*waited;
  if (queue_room)
  {
    if (*waited <= HEADER_FAIL_BOUNDARIES)
      return HeaderWait::Wait;
    *waited = 0;
    return HeaderWait::Fail;
  }
  return *waited > HEADER_WAIT_BOUNDARIES ? HeaderWait::Ready : HeaderWait::Wait;
}

bool SoloPauseAllowed()
{
  if (!Orca::Online::Enabled())
    return true;
  return s_solo_idle && !Orca::Online::DropInPending();
}

bool BeginPause()
{
  const bool was_pausing = s_pausing.exchange(true);
  if (!SoloPauseAllowed())
  {
    if (!was_pausing)
      s_pausing = false;
    return false;
  }
  s64 none = 0;
  s_paused_since_ns.compare_exchange_strong(none, NowNs());
  return true;
}

void EndPause()
{
  s_pausing = false;
  if (const s64 since = s_paused_since_ns.exchange(0); since != 0)
  {
    const s64 paused = NowNs() - since;
    s_paused_ns += paused;
    s_paused_total_ns += paused;
  }
}

bool Pausing()
{
  return s_pausing;
}

void WatchRoomWhilePaused()
{
  Match& match = TheMatch();
  if (!s_pausing || !match.started || match.finished || match.joining || match.session)
    return;
  KeepRoomOpen(match);
}

std::chrono::nanoseconds TakePausedTime()
{
  return std::chrono::nanoseconds(s_paused_ns.exchange(0));
}
}
