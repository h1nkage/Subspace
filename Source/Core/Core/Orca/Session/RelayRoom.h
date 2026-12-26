// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <picojson.h>

#include "Common/CommonTypes.h"
#include "Core/Orca/Session/Session.h"

namespace Orca::Engine
{
struct GameResult;
}

namespace Orca::Net
{
struct RoomOptions
{
  std::string room_code;
  std::string compatibility;
  std::string player_name = "Player";
  std::string mode = "orca-test";
  bool joining = false;
  bool join_if_taken = false;
  bool friends_room = true;
  bool recovery_enabled = true;
  std::vector<u8> controls;
  std::vector<u8> queue;
  bool ask_app_for_room = true;
};

struct KeyframeInfo
{
  int frame = -1;
  std::string id;
  u64 size = 0;
  std::string hash;
  std::string key;
  struct Name
  {
    int seat = 0;
    int from = 0;
    std::string name;
    std::vector<u8> controls;
    std::vector<u8> queue;
    bool operator==(const Name&) const = default;
  };
  std::vector<Name> names;
  int names_version = 0;
  bool shared = false;
  std::vector<u8> inline_blob;
};

constexpr size_t INLINE_KEYFRAME_MAX = 32 * 1024;
constexpr size_t INLINE_KEYFRAME_MAX_TEXT = (INLINE_KEYFRAME_MAX + 2) / 3 * 4;
bool InlineKeyframe(u64 size);
std::string EncodeInlineKeyframe(const std::vector<u8>& blob);
std::optional<std::vector<u8>> DecodeInlineKeyframe(std::string_view text, u64 size);

constexpr size_t MAX_CONTROLS = 1536;
constexpr size_t MAX_QUEUE = 32;

struct PeerEvent
{
  enum class Kind
  {
    Arrived,
    Left,
    Keyframe,
    Names,
    Hold,
    CoSeatArrived,
    CoSeatLeft,
  };
  Kind kind = Kind::Arrived;
  int seat = -1;
  bool host = false;
  std::string name;
  std::vector<u8> controls;
  KeyframeInfo keyframe;
  std::string reason;
  std::vector<u8> queue;
  bool holding = false;
  bool recovering = false;
  bool doubles = false;
  std::vector<int> co_seats;
  int lead = -1;
};

// Match-start sync (roadmap step 3, Rollback::MatchSync): a small text message between the
// players of a room, outside the input stream. Kind "ms" on the relay socket (reliable while
// connected); never on the direct link, whose packets top out near 1.1 KB.
constexpr size_t MAX_SYNC_BODY = 16 * 1024;
struct SyncMessage
{
  int seat = -1;     // who sent it (set on receipt)
  int match = 0;     // the fight's number in the room: a late message of the last fight is told apart
  std::string type;  // short tag, [a-z0-9-], at most 16 characters
  std::string body;
};

// Chat between the players of a room (chat and saving, 2026-12-22): {"k":"chat","v":1,"n":<counter>,
// "m":"<text>"} through the room's relay. Builds without it ignore the kind. The words are never
// logged, only the sender's seat and the length.
constexpr int CHAT_MAX_CHARS = 200;   // code points, after cleaning
constexpr size_t CHAT_MAX_BYTES = 800;
constexpr size_t CHAT_MAX_RAW = 4000;  // before cleaning: longer is not looked at
constexpr int CHAT_RATE_LINES = 5;
constexpr std::chrono::milliseconds CHAT_RATE_WINDOW{5000};
// What is really sent keeps to this longer window, so lines the network bunches together are not
// too many for the receiver's own count.
constexpr std::chrono::milliseconds CHAT_SEND_WINDOW{5500};
constexpr std::chrono::seconds CHAT_STALE{10};
constexpr size_t CHAT_QUEUE = 8;
constexpr size_t CHAT_REPEATS_KEPT = 16;

struct ChatText
{
  bool valid = false;  // it was UTF-8
  std::string text;    // cleaned; may be empty
  int chars = 0;       // code points in `text`
};
// Control characters and line / paragraph separators become spaces; direction marks and zero-width
// characters are removed; spaces at both ends are cut.
ChatText CleanChatText(std::string_view raw);

// At most CHAT_RATE_LINES in any `window`. A refused line does not count.
class ChatRate
{
public:
  bool Allow(std::chrono::steady_clock::time_point now,
             std::chrono::milliseconds window = CHAT_RATE_WINDOW);

private:
  std::deque<std::chrono::steady_clock::time_point> m_times;
};

struct DirectSummary
{
  int transport = 0;
  int rtt_ms = -1;
  std::array<int, MAX_SEATS> seat_rtt_ms{-1, -1, -1, -1};
  std::string line = "relay";
};

struct GameReport
{
  enum class Kind
  {
    Win,
    Draw,
    Void,
  };
  Kind kind = Kind::Void;
  int winner_seat = -1;
  std::string why;
  std::string detail;
  int start = -1;
  bool from_set_block = false;
  int number = 0;
  int set_done = 0;
  int set_winner_seat = -1;
  // Decided at game set (GameResult::early): the game counts now, but whatever its verdict would end
  // (the set by its record, or by the room's own tally) waits for ReportSetEnd.
  bool early = false;
};

GameReport FromGameResult(const Engine::GameResult& result,
                          const std::optional<std::map<int, int>>& doubles_teams = std::nullopt);

enum class RoomState
{
  Connecting,
  Waiting,
  Ended,
};

struct RoomTestStep;
struct RoomTestSnapshot;

class RelayRoom final : public Transport
{
public:
  explicit RelayRoom(RoomOptions options);
  ~RelayRoom() override;

  RoomState GetState() const;
  int Seat() const;
  std::vector<int> CoSeats() const;
  std::optional<std::vector<int>> CoSeatsForSolo() const;
  void SetSessionActive(bool active);
  bool TryStartSession(const std::vector<int>& co_seats);
  int LocalIndex(int seat, bool only_mine = false) const;
  std::vector<int> GroupOf(int seat) const;
  std::optional<bool> Joining() const;
  std::vector<PeerEvent> TakePeerEvents();
  bool ArrivalPending() const;
  bool InputHoldFor(const std::string& id) const;
  std::optional<std::chrono::steady_clock::time_point> HostAwayDeadline() const;
  void RetryPeer(int seat);
  bool HoldInputSilence(std::chrono::steady_clock::time_point since,
                        std::chrono::steady_clock::time_point now,
                        std::optional<std::vector<int>> missing = std::nullopt);
  bool RoomRecovering(std::chrono::steady_clock::time_point now) const;

  bool HostLeftPending() const;
  std::vector<int> LeftSeatsPending() const;
  void OfferKeyframe(int seat, const KeyframeInfo& info);
  void BroadcastNames(const std::vector<KeyframeInfo::Name>& names, int version);
  void DropPeer(int seat, const std::string& reason);
  void HoldJoins(bool holding, bool fight = false);
  // To every player heard from. False when it can't be queued (too long, a bad tag, 64 waiting).
  bool SendSync(const SyncMessage& message);
  std::vector<SyncMessage> TakeSyncMessages();
  // A chat line of this PC's player, from the launcher. "" when it waits to be sent (the room thread
  // answers `counter` with a "chat-sent" message once it went out or got stale); else why it is
  // refused: not-text, too-long, no-room, too-fast. `test`: a made-up line of ORCA_TEST_CHAT_AT, with
  // no limit of its own and no answer. Any thread.
  std::string QueueChat(int counter, const std::string& text, bool test = false);
  bool FreshTicket(bool fresh, std::string* ticket, std::string* store_url, std::string* error);
  // The ticket the room holds now ("" when it has none). Never asks the server for one.
  std::string HeldTicket() const;
  std::string Code() const;
  // Read-only, for the replay upload (2026-12-22). MatchId: the room's current match id, or the
  // last one it had once the room said the match is over ("" when it never had one). Site: the
  // service origin (ORCA_SITE without a trailing slash).
  std::string MatchId() const;
  std::string Site() const;
  // The replay id and link the room server reserved for this room's next game ("" when it named
  // none). They change each time a game's replay is stored.
  std::string ReplayId() const;
  std::string ReplayLink() const;
  // The id ReplayId() replaced, the last time it replaced one ("" when it never did). After a
  // game's replay is stored, this is the id that was announced for that game.
  std::string ReplayIdBefore() const;
  u64 Generation() const;
  std::string SeatName(int seat) const;
  std::vector<u8> HelloControls() const;
  std::vector<u8> HelloQueue() const;
  std::string Status() const;
  std::string ErrorCode() const;
  int RoundTripMs(u32* sequence = nullptr) const;
  std::vector<int> RecentRoundTrips(u32* sequence) const;
  DirectSummary Direct() const;
  void TestDirect(const std::string& command);

  std::string Queue() const;
  std::string PlayQueue() const;
  bool Doubles() const;
  std::map<int, int> Teams() const;
  bool RoomRecovery() const;
  bool MatchLive() const;
  bool SetOver() const;
  void SetOpponentPlugged(bool plugged);
  void ReportGame(GameReport report);
  void ReportGameStart(int start);
  // See Online.h. Queued behind the reports. "finish" goes out once per set: at once when the game's
  // verdict was seen, else when it comes.
  void ReportSetEnd(int start, int set_done, int set_winner_seat);
  int KnownSetGames() const;
  void ReportDesync();
  void ReportStall();
  void ReportFault();
  void KeepAlive();
  void SendReplayStream(const std::vector<u8>& bytes);
  // One live-feed block (ReplayCapture's tag, length, payload, hash) as {"t":"fd","b":base64},
  // sent in order by the room thread. False when it is not queued: its message would reach
  // 60000 characters, or this feed already passed 2 MiB waiting (the next HEAD block starts
  // sending again). The blocks sent since the feed's HEAD are kept (up to 2 MiB) and queued
  // again from the HEAD when the room socket is replaced.
  bool SendFeedBlock(const std::vector<u8>& block);
  // Live feed v2 (see Online.h). FeedOpen / FeedClosed are called by the game thread; the room
  // thread does the sending.
  bool FeedAccept() const;
  bool FeedV2() const;
  void FeedOpen(const std::string& u, int n, const std::string& key, const std::vector<u8>& head);
  void FeedClosed(const std::string& u, int n);
  // True once the welcome's queue field was read (Queue() is "private" until then).
  bool QueueKnown() const;
  void SendReplayPacked(const std::vector<std::vector<u8>>& pieces, int frames);

  void Send(const Packet& packet) override;
  void SendToSeats(const std::map<int, Packet>& packets) override;
  std::vector<Packet> Receive() override;
  bool Connected() const override;

  void Leave();
  void SetLeaveReason(std::string reason);
  void TestDropConnection(std::chrono::seconds ticket_age = {});

private:
  RelayRoom(RoomOptions options, bool start_io);
  friend std::vector<RoomTestSnapshot> TraceRoomForTest(const RoomOptions&,
                                                      const std::vector<RoomTestStep>&,
                                                      const std::function<void(RelayRoom&)>&);
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

class SetTally
{
public:
  static constexpr int SET_WINS = 2;
  static constexpr int SET_GAMES = 7;
  struct End
  {
    std::string winner;
    std::string why;
  };
  std::optional<End> Game(const std::string& winner);
  int Wins(const std::string& id) const;
  int Games() const { return m_games; }
  void Reset();

private:
  std::map<std::string, int> m_wins;
  int m_games = 0;
  bool m_ended = false;
};

bool ParseRoomJson(const std::string& text, picojson::value* value);
bool DropKeepsRoom(const std::string& queue, bool match_live, bool set_over);
constexpr std::chrono::milliseconds KEEP_ALIVE_EVERY{2000};
bool KeepAliveDue(std::chrono::steady_clock::time_point now,
                  std::optional<std::chrono::steady_clock::time_point> wanted,
                  std::optional<std::chrono::steady_clock::time_point> sent);
std::string FinishMessage(const std::string& match, const std::string& winner);
int RememberKnownSetGames(const std::string& match, int known);
std::string GameStartMessage(const std::string& queue, const std::string& match, bool decided,
                             int start);
std::string EncodePacket(const Packet& packet);
std::string EncodeDirectPacket(const Packet& packet);
bool DecodePacket(const std::string& json, Packet* packet);
picojson::value NamesToJson(const std::vector<KeyframeInfo::Name>& names);
std::vector<KeyframeInfo::Name> NamesFromJson(const picojson::object& message);
picojson::object KeyframeOfferToJson(const KeyframeInfo& info);
std::optional<KeyframeInfo> KeyframeOfferFromJson(const picojson::object& message);
bool DecodeDirectPacket(const std::string& payload, int slot, Packet* packet);
bool TicketAllowsDirect(const picojson::object& reply);
std::string RefusalReason(const std::string& connect_error);
std::string RefusalCode(const std::string& connect_error);
void CoalescePacket(std::optional<Packet>* outgoing, const Packet& packet);
void CoalesceBroadcast(std::optional<Packet>* outgoing,
                       std::map<int, std::optional<Packet>>* addressed, const Packet& packet);
void CoalesceToSeats(std::optional<Packet>* outgoing,
                     std::map<int, std::optional<Packet>>* addressed,
                     const std::map<int, Packet>& packets);
struct RoomTestStep
{
  enum class Kind
  {
    Message,
    DirectInput,
    DirectPacket,
    LinkPeer,
    Tick,
    SocketClose,
    RetryPeer,
    PollReconnect,
    ConnectFailure,
    InitialConnectFailure,
    InputSilence,
    SocketConnected,
    SendFailure,
    ReportGame,
    GameStart,
    Stall,
    PageEvent,
    SessionActive,
    Tournament,
    OfferKeyframe,
    AppCaps,
    SocketMessage,
    FlushHeld,
    Chat,  // QueueChat(close_code, text)
  };
  Kind kind;
  int milliseconds = 0;
  std::string text;
  unsigned close_code = 0;
};
struct RoomTestSnapshot
{
  RoomState state;
  std::vector<PeerEvent> events;
  std::vector<Packet> packets;
  std::optional<std::chrono::steady_clock::time_point> host_away_until;
  bool reconnecting = false;
  bool reconnect_started = false;
  std::vector<std::string> sent;
  unsigned reconnect_attempts = 0;
  std::optional<std::chrono::steady_clock::time_point> reconnect_at;
  std::vector<std::string> notices;
  std::string status;
  std::string error_code;
  bool recovery = false;
  int known_games = 0;
  std::vector<std::string> results;
  std::optional<std::chrono::steady_clock::time_point> public_deadline;
  bool session_recovering = false;
  std::optional<bool> input_held;
  int seat = -1;
  std::vector<int> co_seats;
  std::array<int, MAX_SEATS> local_indices{-1, -1, -1, -1};
  std::array<std::vector<int>, MAX_SEATS> groups;
  std::vector<int> linked_seats;
  std::optional<std::chrono::steady_clock::time_point> host_input_deadline;
  std::map<int, int> teams;
  std::optional<int> ticket_local_seats = 1;
  picojson::object mirror;
  std::string published_mirror;
  unsigned mirror_serializations = 0;
  std::vector<std::string> probe_lines;
};
std::vector<RoomTestSnapshot> TraceRoomForTest(const RoomOptions& options,
                                             const std::vector<RoomTestStep>& steps,
                                             const std::function<void(RelayRoom&)>& observe = {});
}
