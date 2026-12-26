// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <string>

#include "Common/CommonTypes.h"

struct ImDrawList;

namespace Orca::UX::Widgets
{
enum class Tone : int;
}

namespace Orca::UX::SetEnd
{
class RatingCount
{
public:
  static constexpr double WAIT_MS = 10000;
  static constexpr double COUNT_MS = 1000;
  static constexpr double POP_MS = 450;
  static constexpr float POP_SCALE = 0.28f;

  enum class Phase
  {
    None,
    Updating,
    Counting,
    Landed,
    Gone,
  };
  struct View
  {
    Phase phase = Phase::None;
    int shown = -1;
    bool has_delta = false;
    int delta = 0;
    float pop = 1;
    float badge_pop = 1;
    bool operator==(const View&) const = default;
  };

  void Start(int before, double now);
  void Arrive(int after, double now, int before = -1);
  bool Started() const { return m_started; }
  bool Arrived() const { return m_after >= 0; }
  int Before() const { return m_before; }
  int After() const { return m_after; }
  double LandsAt() const;
  View At(double now) const;

private:
  bool m_started = false;
  double m_start = 0;
  int m_before = -1;
  int m_from = -1;
  int m_after = -1;
  double m_arrived = -1;
};

int SecondsLeft(double deadline_ms, double now_ms);

enum class Outcome
{
  Won,
  Lost,
  Draw,
  Void,
};

struct Notice
{
  std::string title;
  std::string line;
  int seconds = -1;
  float fraction = 0;
  Widgets::Tone tone{};
  float alpha = 1;
  float scale = 1;
  bool operator==(const Notice&) const = default;
};
struct Panel
{
  bool ranked = true;
  Outcome out = Outcome::Won;
  std::string title;
  std::string score;
  std::string detail;
  bool show_rating = false;
  RatingCount::View rating;
  // The line "Register your account to protect your ladder rating!" under the new rating.
  bool register_hint = false;
  float alpha = 1;
  float scale = 1;
  bool operator==(const Panel&) const = default;
};
struct Hint
{
  std::string text;
  float progress = 0;
  bool operator==(const Hint&) const = default;
};
struct View
{
  std::optional<Notice> notice;
  std::optional<Panel> panel;
  std::optional<Hint> hint;
  bool hides_waiting = false;
  bool Empty() const { return !notice && !panel && !hint; }
};

// Whose word the result of a room's games is.
enum class LeaveRoom
{
  Ranked,   // the server's verdict, with both ratings
  Casual,   // the server's verdict
  Friends,  // no server verdict: the game's own result, or the one who stayed after the wait
};

// The other player of a two-player room is gone.
struct Leaving
{
  LeaveRoom room = LeaveRoom::Friends;
  bool lost = false;      // the connection went, no leave message: they may come back
  bool match = false;     // Ranked, Casual: a match runs or is over (Friends: the Model knows)
  bool decided = false;   // the result is known to the room, or on its way there
  double wait_ms = 0;     // what is left of the wait; 0: all of it
  std::string self;       // this player's name
  std::string opponent;   // empty: the one MatchBegan gave
  bool in_chat = false;   // the launcher's chat has "[name] left." already (the room's "peer-left")
};

// The launcher's "leavechat": the messages after a leave go to its chat (Status::Ui "notice") and
// the overlay draws only those no launcher took, and the result. Off at the start. Any thread.
void SetLeaveInChat(bool on);
bool LeaveInChat();
// Tests: takes the chat's lines in the launcher's place; nullptr: the launcher again.
using LeaveChatSink = bool (*)(const std::string& text);
void SetLeaveChatSinkForTest(LeaveChatSink sink);

// Whether this player's name is registered (has a password), as the launcher said it: at the
// start by ORCA_ACCOUNT_REGISTERED (1 or 0), later by its "registered 1|0|-" line. Nothing said:
// not known. Only the drawing of the register line under a new rating reads it (Core/Orca/
// Account/RegisterHint.h); it is this program's own memory, not the game's: no part of a saved
// or rolled-back state, of a replay, or of what the players' programs agree on. Any thread.
void SetRegistered(std::optional<bool> registered);
std::optional<bool> Registered();

class Model
{
public:
  // The messages after a leave: every time of them. (The server's: FORFEIT_GRACE and
  // LEAVE_REPORT_WAIT in Tools/subspace-server/subspace-server.py.) Their texts: LeaveSaysAt.
  static constexpr double LOST_WAIT_MS = 30000;
  static constexpr double LEFT_WAIT_MS = 10000;
  static constexpr double LEAVE_SHOW_MS = 5000;
  static constexpr double LEFT_SOON_MS = 5000;
  // A result this soon after the leave came with it: no word of waiting for it.
  static constexpr double WITH_LEAVE_MS = 400;
  // "[name] left." alone, before a result that is known already.
  static constexpr double LEFT_ALONE_MS = 2500;
  static constexpr double LEAVE_RESULT_MS = 8000;
  // A friends' game decided on the last frames before the leave is confirmed a little after it.
  static constexpr double LATE_RESULT_MS = 2000;
  // How long the leave is the reason of what else the app would say of the player being gone.
  static constexpr double COVERS_MS = 120000;

  static constexpr double LEAVE_FORFEIT_MS = 15000;
  static constexpr double STALL_FORFEIT_MS = 10000;
  static constexpr double STALL_NOTICE_MS = 1500;
  static constexpr double NO_VERDICT_MS = 20000;
  static constexpr double FORFEITED_MS = 2500;
  static constexpr double PANEL_MS = 7000;
  static constexpr double PANEL_AFTER_LAND_MS = 3000;
  static constexpr double PANEL_MAX_MS = 15000;
  static constexpr double CASUAL_MS = 6000;
  static constexpr double NOTICE_MS = 4000;
  static constexpr double ENTER_MS = 220;
  static constexpr double FADE_MS = 400;

  void MatchBegan(bool ranked, std::string opponent, double now);
  void BlockSetOver(u32 key, bool won, int mine, int theirs, int rating_before, double now,
                    bool rated = true);
  void SetVerdict(Outcome out, bool forfeit, int mine, int theirs, int before, int after,
                  int rating_before, double now, int their_before = -1, int their_after = -1);
  // The other player is gone, by the room's word. Ignored when this leave is known already, unless
  // a lost connection has become a leave: nobody can come back then.
  void PeerLeft(const Leaving& leaving, double now);
  // This player leaves the room (a live ranked set: SelfLeft): no more waiting for its result.
  void SelfLeftRoom(double now);
  // Another player, or the same one anew, is in the room.
  void PeerArrived(double now);
  // True while a leave that PeerLeft was told of says what happened: no other "left" text then.
  bool CoversLeave(double now) const;
  // A friends' room's own games.
  void FriendsGameBegan(double now);
  void FriendsGameOver(Outcome out, double now);
  void FriendsNoGame();
  void CasualGame(Outcome out, int mine, int theirs, double now);
  void QueueRating(int rating, double now);
  void GameBegan(double now);
  void OpponentLeft(double now);
  void OpponentBack(double now);
  void Stall(int stalled_ms, double now);
  void StallOver(bool resumed, double now);
  void RoomHold(std::optional<double> deadline_ms);
  void OpponentDropped(double now);
  void CasualOpponentLeft(double now);
  void SelfLeft(bool no_show, double now);
  void NoVerdict(double now);
  void SetOver(double now);
  void OpponentLeftAfterSet(double now);
  void LeaveHint(bool shown, bool opponent_gone, float progress);
  void LeavingSetRoom(double now);
  bool InSetOver() const;

  View At(double now) const;
  std::string Opponent() const;

private:
  struct Leave
  {
    Leaving is;
    double at = 0;
    double gone_at = 0;  // before `at` when a lost connection became a leave
    double deadline = 0;
    bool stopped = false;  // no verdict came
  };
  struct Verdict
  {
    LeaveRoom room = LeaveRoom::Ranked;
    Outcome out = Outcome::Void;
    double at = 0;
    int before = -1, after = -1, their_before = -1, their_after = -1;
  };
  struct LeaveSays
  {
    std::optional<Notice> notice;
    double from = 0, end = 0;
    const char* why = "";
    bool over = false;     // nothing more to say of this leave
    bool waiting = false;  // for them, or for the result
    bool result = false;   // the notice is the result: it takes the panel's place
    bool left = false;     // the notice's title is "[name] left."
  };
  std::optional<double> LeaveResultAt() const;
  std::optional<Outcome> LeaveOutcome() const;
  std::string LeaveRatings() const;
  LeaveSays LeaveSaysAt(double now) const;
  void LogLeave(const LeaveSays& says, double now) const;

  void ResetLocked();
  void OpenPanel(bool ranked, Outcome out, int mine, int theirs, bool forfeit, int rating_before,
                 double now);
  std::optional<Notice> NoticeAt(double now, bool* hides_waiting) const;
  std::optional<Panel> PanelAt(double now) const;
  std::string Name() const;

  mutable std::mutex m_lock;
  std::string m_opponent;
  bool m_ranked_live = false;
  bool m_casual_live = false;
  bool m_game_began = false;
  std::optional<double> m_room_hold;

  std::optional<double> m_left_at;
  std::optional<double> m_stall_at;
  bool m_dropped = false;
  std::optional<double> m_forfeited_at;

  bool m_panel = false;
  bool m_panel_ranked = true;
  Outcome m_out = Outcome::Won;
  int m_mine = 0, m_theirs = 0;
  bool m_by_forfeit = false;
  double m_panel_at = -1;
  u32 m_block_key = 0;
  bool m_block_key_set = false;
  RatingCount m_rating;
  bool m_rating_from_room = false;

  std::string m_note_title, m_note_line;
  Widgets::Tone m_note_tone{};
  double m_note_at = -1;
  double m_self_left_at = -1;
  bool m_note_after_set = false;

  bool m_set_over = false;
  bool m_set_over_leaving = false;
  bool m_hint = false;
  bool m_hint_alone = false;
  float m_hint_progress = 0;

  std::optional<Leave> m_leave;
  std::optional<Verdict> m_verdict;  // of the last game or set, until the next one begins
  bool m_unrated = false;
  bool m_friends_game = false;
  mutable std::string m_leave_said;
  // LeaveInChat: the text of m_leave_said is in the launcher's chat, and the last title sent there.
  mutable bool m_leave_in_chat = false;
  mutable std::string m_leave_chat_title;
};

Model& Current();
double NowMs();

void Draw(ImDrawList* dl, float unit, float pic_x, float pic_y, float pic_w, float pic_h,
          const View& view);

double DemoFrame(double now);
}
