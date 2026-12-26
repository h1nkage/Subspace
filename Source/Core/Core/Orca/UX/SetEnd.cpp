// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/SetEnd.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <numbers>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <imgui.h>
#include <picojson.h>

#include "Common/Logging/Log.h"
#include "Core/Orca/Account/RegisterHint.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/Widgets.h"
#include "Core/Rollback/Harness.h"

namespace Orca::UX::SetEnd
{
namespace
{
const char* OutcomeName(Outcome out)
{
  switch (out)
  {
  case Outcome::Won:
    return "won";
  case Outcome::Lost:
    return "lost";
  case Outcome::Draw:
    return "draw";
  default:
    return "void";
  }
}

const char* RoomName(LeaveRoom room)
{
  return room == LeaveRoom::Ranked ? "ranked" : room == LeaveRoom::Casual ? "casual" : "friends";
}

bool HasWinner(std::optional<Outcome> out)
{
  return out == Outcome::Won || out == Outcome::Lost;
}

std::atomic<bool> s_leave_in_chat{false};
std::atomic<LeaveChatSink> s_leave_chat_sink{nullptr};

// 1 registered, 0 a guest, -1 not known, -2 the start's variable was not looked at yet.
std::atomic<int> s_registered{-2};

// The register line goes with a rating that is this player's new one.
bool RegisterHintFor(int new_rating)
{
  const std::optional<bool> registered = Registered();
  return new_rating >= 0 && Orca::Account::ShowRegisterHint(new_rating, registered.value_or(true),
                                                            registered.has_value());
}

// True when a launcher took the line.
bool SendLeaveChat(const std::string& text)
{
  if (const LeaveChatSink sink = s_leave_chat_sink.load(std::memory_order_relaxed))
    return sink(text);
  return Orca::Status::Ui(
      "notice", picojson::value(picojson::object{{"text", picojson::value(text)}}).serialize());
}

double Progress(double now, double from, double length)
{
  return length > 0 ? std::clamp((now - from) / length, 0.0, 1.0) : 1.0;
}

float Entrance(double t)
{
  if (t >= 1)
    return 1;
  const double eased = 1 - std::pow(1 - t, 3);
  return static_cast<float>(0.86 + 0.14 * eased + 0.05 * std::sin(std::numbers::pi * t));
}

float FadeIn(double now, double at)
{
  return static_cast<float>(0.25 + 0.75 * Progress(now, at, Model::ENTER_MS));
}

float Alpha(double now, double at, double end)
{
  const double in = FadeIn(now, at);
  const double out = end > now ? std::clamp((end - now) / Model::FADE_MS, 0.0, 1.0) : 0.0;
  return static_cast<float>(std::min(in, out));
}
}

void RatingCount::Start(int before, double now)
{
  *this = RatingCount{};
  m_started = true;
  m_start = now;
  m_before = before;
  m_from = before;
}

void RatingCount::Arrive(int after, double now, int before)
{
  if (after < 0)
    return;
  if (!m_started)
    Start(before, now);
  if (m_after < 0)
  {
    if (before >= 0)
    {
      m_before = before;
      m_from = before;
    }
    m_after = after;
    m_arrived = now;
    return;
  }
  if (after == m_after)
    return;
  m_from = At(now).shown;
  m_after = after;
  m_arrived = now;
}

double RatingCount::LandsAt() const
{
  if (m_after < 0)
    return -1;
  if (m_from < 0 || m_from == m_after)
    return m_arrived;
  return m_arrived + COUNT_MS;
}

RatingCount::View RatingCount::At(double now) const
{
  View v;
  if (!m_started)
    return v;
  if (m_after < 0 || now < m_arrived)
  {
    if (now - m_start >= WAIT_MS)
    {
      v.phase = Phase::Gone;
      return v;
    }
    v.phase = Phase::Updating;
    v.shown = m_before;
    v.badge_pop = 0;
    return v;
  }
  v.has_delta = m_before >= 0;
  v.delta = v.has_delta ? m_after - m_before : 0;
  const double land = LandsAt();
  if (now < land)
  {
    v.phase = Phase::Counting;
    const double t = Progress(now, m_arrived, COUNT_MS);
    const double eased = 1 - std::pow(1 - t, 3);
    v.shown = m_from + static_cast<int>(std::lround((m_after - m_from) * eased));
    v.badge_pop = 0;
    return v;
  }
  v.phase = Phase::Landed;
  v.shown = m_after;
  const bool moved = v.has_delta && v.delta != 0;
  const double u = Progress(now, land, POP_MS);
  if (moved && u < 1)
  {
    const double s = std::sin(std::numbers::pi * u);
    v.pop = static_cast<float>(1 + POP_SCALE * s);
    v.badge_pop = static_cast<float>(u < 0.4 ? (u / 0.4) * (1 + POP_SCALE) :
                                               1 + POP_SCALE * (1 - (u - 0.4) / 0.6));
  }
  return v;
}

int SecondsLeft(double deadline_ms, double now_ms)
{
  const double left = deadline_ms - now_ms;
  if (!(left > 0))
    return 0;
  return static_cast<int>(std::ceil(left / 1000 - 1e-9));
}

std::string Model::Name() const
{
  return m_opponent.empty() ? std::string("Your opponent") : m_opponent;
}

std::string Model::Opponent() const
{
  std::lock_guard lk(m_lock);
  return m_opponent;
}

void Model::ResetLocked()
{
  m_opponent.clear();
  m_ranked_live = false;
  m_casual_live = false;
  m_game_began = false;
  m_room_hold.reset();
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  m_forfeited_at.reset();
  m_panel = false;
  m_panel_ranked = true;
  m_out = Outcome::Won;
  m_mine = m_theirs = 0;
  m_by_forfeit = false;
  m_panel_at = -1;
  m_block_key = 0;
  m_block_key_set = false;
  m_rating = RatingCount{};
  m_rating_from_room = false;
  m_note_title.clear();
  m_note_line.clear();
  m_note_tone = Widgets::Tone::Neutral;
  m_note_at = -1;
  m_self_left_at = -1;
  m_note_after_set = false;
  m_set_over = false;
  m_set_over_leaving = false;
  m_hint = false;
  m_hint_alone = false;
  m_hint_progress = 0;
  m_leave.reset();
  m_verdict.reset();
  m_unrated = false;
  m_friends_game = false;
  m_leave_said.clear();
}

void Model::MatchBegan(bool ranked, std::string opponent, double now)
{
  std::lock_guard lk(m_lock);
  (void)now;
  ResetLocked();
  m_opponent = std::move(opponent);
  m_ranked_live = ranked;
  m_casual_live = !ranked;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: a {} match against {} began", ranked ? "ranked" : "casual",
                 Name());
}

void Model::OpenPanel(bool ranked, Outcome out, int mine, int theirs, bool forfeit,
                      int rating_before, double now)
{
  m_panel = true;
  m_panel_ranked = ranked;
  m_out = out;
  m_mine = mine;
  m_theirs = theirs;
  m_by_forfeit = forfeit;
  m_panel_at = now;
  m_rating = RatingCount{};
  m_rating_from_room = false;
  if (ranked)
    m_rating.Start(rating_before, now);
}

void Model::BlockSetOver(u32 key, bool won, int mine, int theirs, int rating_before, double now,
                         bool rated)
{
  std::lock_guard lk(m_lock);
  if (m_block_key_set && m_block_key == key)
    return;
  m_block_key_set = true;
  m_block_key = key;
  m_ranked_live = false;
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  m_unrated = !rated;
  if (m_leave && !m_leave->stopped)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: {} {}–{} against {} (the match block): no panel, the "
                   "messages after the leave say the result",
                   won ? "VICTORY" : "DEFEAT", mine, theirs, Name());
    return;
  }
  if (m_panel && m_panel_ranked)
    return;
  OpenPanel(true, won ? Outcome::Won : Outcome::Lost, mine, theirs, false, rating_before, now);
  if (!rated)
  {
    m_rating = RatingCount{};
    NOTICE_LOG_FMT(ROLLBACK, "Set end: {} {}–{} against {} (the match block), tournament mode, "
                   "not rated",
                   won ? "VICTORY" : "DEFEAT", mine, theirs, Name());
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {} {}–{} against {} (the match block), rating {} going in",
                 won ? "VICTORY" : "DEFEAT", mine, theirs, Name(), rating_before);
}

void Model::SetVerdict(Outcome out, bool forfeit, int mine, int theirs, int before, int after,
                       int rating_before, double now, int their_before, int their_after)
{
  std::lock_guard lk(m_lock);
  const bool was_gone = m_left_at || m_stall_at || m_leave;
  m_verdict = Verdict{LeaveRoom::Ranked, out,   m_verdict ? m_verdict->at : now, before, after,
                      their_before,      their_after};
  m_room_hold.reset();
  m_ranked_live = false;
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: the room's verdict: {}{} {}{}{}", OutcomeName(out),
                 forfeit ? " by forfeit" : "",
                 mine < 0 || theirs < 0 ? "score pending" : fmt::format("{}–{}", mine, theirs),
                 after >= 0 ? fmt::format(", rating {} -> {} (theirs {} -> {})", before, after,
                                          their_before, their_after) :
                              std::string(),
                 was_gone ? " (the opponent was gone)" : "");
  if (out == Outcome::Void || out == Outcome::Draw)
  {
    m_panel = false;
    m_note_title = "No contest";
    m_note_line = "This set doesn't count";
    m_note_tone = Widgets::Tone::Neutral;
    m_note_at = m_leave ? LeaveResultAt().value_or(now) : now;
    m_note_after_set = false;
    return;
  }
  // The message after the leave says it, in place of the forfeit's notice and panel.
  if (m_leave)
    return;
  if (forfeit && out == Outcome::Won)
  {
    m_forfeited_at = now;
    OpenPanel(true, out, mine, theirs, true, rating_before, now + FORFEITED_MS);
  }
  else if (!m_panel || !m_panel_ranked || forfeit)
  {
    OpenPanel(true, out, mine, theirs, forfeit, rating_before, now);
  }
  else
  {
    m_out = out;
    if (mine < 0 || theirs < 0 || m_mine < 0 || m_theirs < 0 || mine + theirs > 0)
    {
      m_mine = mine;
      m_theirs = theirs;
    }
  }
  if (after >= 0)
  {
    m_rating.Arrive(after, std::max(now, m_panel_at), before);
    m_rating_from_room = true;
  }
}

void Model::CasualGame(Outcome out, int mine, int theirs, double now)
{
  std::lock_guard lk(m_lock);
  m_casual_live = false;
  m_room_hold.reset();
  m_verdict = Verdict{.room = LeaveRoom::Casual, .out = out, .at = now};
  if (m_leave)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: the room's verdict on the casual game: {} (the opponent was "
                   "gone)",
                   OutcomeName(out));
  }
  if (out == Outcome::Void)
  {
    m_note_title = "No contest";
    m_note_line = "That game didn't count";
    m_note_tone = Widgets::Tone::Neutral;
    m_note_at = m_leave ? LeaveResultAt().value_or(now) : now;
    m_note_after_set = false;
    return;
  }
  if (m_leave && HasWinner(out))
    return;
  OpenPanel(false, out, mine, theirs, false, -1, now);
  NOTICE_LOG_FMT(ROLLBACK, "Set end: casual game {} against {}, {}–{} so far", OutcomeName(out),
                 Name(), mine, theirs);
}

void Model::QueueRating(int rating, double now)
{
  std::lock_guard lk(m_lock);
  if (!m_panel || !m_panel_ranked || !m_rating.Started() || m_rating_from_room ||
      now - m_panel_at >= PANEL_MAX_MS)
  {
    return;
  }
  if (!m_rating.Arrived() && rating == m_rating.Before())
    return;
  if (m_rating.At(now).phase == RatingCount::Phase::Gone)
    return;
  m_rating.Arrive(rating, std::max(now, m_panel_at));
  NOTICE_LOG_FMT(ROLLBACK, "Set end: the page's rating {} (was {})", rating, m_rating.Before());
}

void Model::GameBegan(double now)
{
  std::lock_guard lk(m_lock);
  (void)now;
  if (!m_ranked_live || m_game_began)
    return;
  m_game_began = true;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: the set's first game began: leaving it from here on loses it");
}

void Model::OpponentLeft(double now)
{
  std::lock_guard lk(m_lock);
  if (!m_ranked_live || m_left_at || m_leave)
    return;
  m_left_at = now;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {} left the room mid-set: {} in {:.0f} s", Name(),
                 m_game_began ? "their forfeit" : "no contest", LEAVE_FORFEIT_MS / 1000);
}

void Model::OpponentBack(double now)
{
  std::lock_guard lk(m_lock);
  if (m_leave)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: {} came back {:.1f} s after the leave: its messages stop{}",
                   m_leave->is.opponent, (now - m_leave->at) / 1000,
                   LeaveResultAt() && now >= *LeaveResultAt() ? " (WARNING: a result was shown)" :
                                                                "");
    m_leave.reset();
    m_leave_said.clear();
  }
  if (!m_left_at && !m_stall_at)
    return;
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {} is back in the room", Name());
}

void Model::Stall(int stalled_ms, double now)
{
  std::lock_guard lk(m_lock);
  if (m_room_hold || !m_ranked_live || m_dropped || m_stall_at || stalled_ms < STALL_NOTICE_MS ||
      m_leave)
  {
    return;
  }
  m_stall_at = now - stalled_ms;
  NOTICE_LOG_FMT(
      ROLLBACK, "Set end: {} stopped sending inputs {} ms ago: {}", Name(), stalled_ms,
      m_left_at ? fmt::format("{} is the leave's", m_game_began ? "their forfeit" : "no contest") :
                  fmt::format("{} in {:.1f} s", m_game_began ? "their forfeit" : "no contest",
                              (STALL_FORFEIT_MS - stalled_ms) / 1000));
}

void Model::StallOver(bool resumed, double now)
{
  std::lock_guard lk(m_lock);
  (void)now;
  if (!resumed || !m_stall_at || m_dropped)
    return;
  m_stall_at.reset();
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {}'s inputs came again", Name());
}

void Model::RoomHold(std::optional<double> deadline_ms)
{
  std::lock_guard lk(m_lock);
  m_room_hold = deadline_ms;
  if (deadline_ms)
  {
    m_left_at.reset();
    m_stall_at.reset();
    m_dropped = false;
  }
}

void Model::OpponentDropped(double now)
{
  std::lock_guard lk(m_lock);
  if (!m_ranked_live || m_dropped || m_leave)
    return;
  m_dropped = true;
  if (!m_left_at && !m_stall_at)
    m_stall_at = now - STALL_FORFEIT_MS;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {} unplugged after the stall: waiting for the verdict",
                 Name());
}

void Model::CasualOpponentLeft(double now)
{
  std::lock_guard lk(m_lock);
  m_casual_live = false;
  if (m_leave)
    return;
  m_note_title = fmt::format("{} left", Name());
  m_note_line = "Searching again";
  m_note_tone = Widgets::Tone::Neutral;
  m_note_at = now;
  m_note_after_set = false;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {} left the casual room", Name());
}

void Model::SelfLeft(bool no_show, double now)
{
  std::lock_guard lk(m_lock);
  if (m_self_left_at >= 0 && now - m_self_left_at < NOTICE_MS)
    return;
  m_ranked_live = false;
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  m_panel = false;
  m_leave.reset();
  m_leave_said.clear();
  const char* const counts = m_game_began ? "This set counts as a loss" : "This set doesn't count";
  m_note_title = no_show ? "Time's up" : "You left";
  m_note_line = no_show ? fmt::format("You didn't pick in time · {}", counts) : std::string(counts);
  m_note_tone = m_game_began ? Widgets::Tone::Loss : Widgets::Tone::Neutral;
  m_note_at = now;
  m_self_left_at = now;
  m_note_after_set = false;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: this player left the set{}: {}", no_show ? " (no pick)" : "",
                 m_game_began ? "a loss" : "before its first game, no contest");
}

void Model::NoVerdict(double now)
{
  std::lock_guard lk(m_lock);
  (void)now;
  const bool was_gone = m_left_at || m_stall_at;
  m_room_hold.reset();
  m_ranked_live = false;
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  if (was_gone)
    NOTICE_LOG_FMT(ROLLBACK, "Set end: no verdict came: the countdown goes");
  if (m_leave && !m_verdict && m_leave->is.room != LeaveRoom::Friends &&
      !std::exchange(m_leave->stopped, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: no verdict came {:.1f} s after {} left: no result is shown",
                   (now - m_leave->at) / 1000, m_leave->is.opponent);
  }
}

void Model::SetOver(double now)
{
  std::lock_guard lk(m_lock);
  (void)now;
  if (m_set_over)
    return;
  m_set_over = true;
  m_ranked_live = false;
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: set over: the room stays open until the players leave it");
}

void Model::OpponentLeftAfterSet(double now)
{
  std::lock_guard lk(m_lock);
  if (!m_set_over || m_set_over_leaving || m_leave)
    return;
  m_note_title = fmt::format("{} left", Name());
  m_note_line.clear();
  m_note_tone = Widgets::Tone::Neutral;
  m_note_at = now;
  m_note_after_set = true;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: {} left the set's room (set over: not a forfeit)", Name());
}

void Model::LeaveHint(bool shown, bool opponent_gone, float progress)
{
  std::lock_guard lk(m_lock);
  m_hint = shown && m_set_over && !m_set_over_leaving;
  m_hint_alone = opponent_gone;
  m_hint_progress = m_hint ? std::clamp(progress, 0.0f, 1.0f) : 0.0f;
}

void Model::LeavingSetRoom(double now)
{
  std::lock_guard lk(m_lock);
  (void)now;
  if (!m_set_over || m_set_over_leaving)
    return;
  m_set_over_leaving = true;
  m_hint = false;
  m_hint_progress = 0;
  if (m_note_at >= 0 && m_note_after_set)
    m_note_at = -1;
}

bool Model::InSetOver() const
{
  std::lock_guard lk(m_lock);
  return m_set_over;
}

void Model::PeerLeft(const Leaving& leaving, double now)
{
  std::lock_guard lk(m_lock);
  if (m_set_over_leaving && leaving.room == LeaveRoom::Ranked)
    return;
  Leave leave{.is = leaving, .at = now, .gone_at = now};
  Leaving& is = leave.is;
  const bool named = !is.opponent.empty();
  if (!named)
    is.opponent = Name();
  if (is.self.empty())
    is.self = "You";
  const bool known = m_leave && m_leave->is.opponent == is.opponent;
  // With the result known, or the wait for it over, a leave changes nothing.
  const bool now_left = known && m_leave->is.lost && !is.lost && !m_leave->stopped && !m_verdict &&
                        !m_leave->is.decided && (!m_leave->is.match || now < m_leave->deadline);
  if (known && !now_left)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: {} is gone ({}): known since {:.1f} s, nothing new to say",
                   is.opponent, is.lost ? "connection lost" : "left",
                   (now - m_leave->at) / 1000);
    return;
  }
  // A result of another kind of room, or of a set before this one.
  if (m_verdict && (m_verdict->room != is.room || (is.room != LeaveRoom::Friends && !is.match)))
    m_verdict.reset();
  if (is.room == LeaveRoom::Friends)
    is.match = m_friends_game || m_verdict;
  if (now_left)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: {}'s lost connection became a leave after {:.1f} s: no more "
                             "time to reconnect",
                   is.opponent, (now - m_leave->at) / 1000);
    leave.gone_at = m_leave->gone_at;
    is.match = is.match || m_leave->is.match;
  }
  is.decided = is.decided || m_verdict;
  const double wait = is.lost ? LOST_WAIT_MS : LEFT_WAIT_MS;
  leave.deadline = now + (is.wait_ms > 0 ? std::min(is.wait_ms, wait) : wait);
  m_left_at.reset();
  m_stall_at.reset();
  m_dropped = false;
  m_forfeited_at.reset();
  m_leave_said.clear();
  m_leave_in_chat = false;
  m_leave_chat_title.clear();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Set end: {} {}: {} room, {}, {}; this player is {}; the wait ends in {:.1f} s",
                 is.opponent, is.lost ? "lost the connection" : "left by their own choice",
                 RoomName(is.room), is.match ? "a game or set runs or is over" : "no game yet",
                 m_verdict ? fmt::format("result in: {}", OutcomeName(m_verdict->out)) :
                 is.decided ? std::string("decided, the verdict is on its way") :
                              std::string("not decided"),
                 is.self, (leave.deadline - now) / 1000);
  if (!named)
    NOTICE_LOG_FMT(ROLLBACK, "Set end: the room gave no name for the player who is gone");
  m_leave = std::move(leave);
}

void Model::SelfLeftRoom(double now)
{
  std::lock_guard lk(m_lock);
  m_friends_game = false;
  // A result that is in stands, whoever leaves after it.
  if (!m_leave || m_verdict || now >= LeaveResultAt().value_or(now + 1))
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Set end: this player leaves too, {:.1f} s after {} went: the messages "
                           "stop, no result is shown",
                 (now - m_leave->at) / 1000, m_leave->is.opponent);
  m_leave.reset();
  m_leave_said.clear();
}

void Model::PeerArrived(double now)
{
  std::lock_guard lk(m_lock);
  if (m_leave)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: a player arrived {:.1f} s after {} went: the messages stop",
                   (now - m_leave->at) / 1000, m_leave->is.opponent);
    m_leave.reset();
    m_leave_said.clear();
  }
  m_friends_game = false;
  if (m_verdict && m_verdict->room == LeaveRoom::Friends)
    m_verdict.reset();
}

bool Model::CoversLeave(double now) const
{
  std::lock_guard lk(m_lock);
  return m_leave && now >= m_leave->at && now < m_leave->at + COVERS_MS;
}

void Model::FriendsGameBegan(double now)
{
  std::lock_guard lk(m_lock);
  m_friends_game = true;
  if (m_leave && m_leave->is.room == LeaveRoom::Friends && !m_leave->is.match &&
      now - m_leave->gone_at <= LATE_RESULT_MS)
  {
    m_leave->is.match = true;
    NOTICE_LOG_FMT(ROLLBACK, "Set end: a friends' game had begun before the leave");
    return;
  }
  m_verdict.reset();
  if (m_leave)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: another game began: the messages after the leave stop");
    m_leave.reset();
    m_leave_said.clear();
  }
}

void Model::FriendsGameOver(Outcome out, double now)
{
  std::lock_guard lk(m_lock);
  m_friends_game = false;
  if (m_leave)
  {
    // What this player's game decides once the other one is gone is not that game's result.
    const bool taken = m_leave->is.room == LeaveRoom::Friends && m_leave->is.match &&
                       !m_leave->is.decided && !m_verdict && out != Outcome::Void &&
                       now - m_leave->gone_at <= LATE_RESULT_MS;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Set end: the friends' game's own result {:.1f} s after the leave: {}{}",
                   (now - m_leave->at) / 1000, OutcomeName(out), taken ? "" : " (not taken)");
    if (!taken)
      return;
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: the friends' game's own result: {}", OutcomeName(out));
  }
  m_verdict = Verdict{.room = LeaveRoom::Friends, .out = out, .at = now};
}

void Model::FriendsNoGame()
{
  std::lock_guard lk(m_lock);
  m_friends_game = false;
  if (!m_leave && m_verdict && m_verdict->room == LeaveRoom::Friends)
    m_verdict.reset();
}

std::optional<Outcome> Model::LeaveOutcome() const
{
  if (m_verdict)
    return m_verdict->out;
  // No server verdict there: the one who stayed wins the game the other one abandoned.
  if (m_leave->is.room == LeaveRoom::Friends && m_leave->is.match && !m_leave->is.decided)
    return Outcome::Won;
  return std::nullopt;
}

std::optional<double> Model::LeaveResultAt() const
{
  if (m_verdict)
  {
    const bool with_leave =
        m_leave->is.decided || (!m_leave->is.lost && m_verdict->at < m_leave->at + WITH_LEAVE_MS);
    return with_leave ? std::max(m_verdict->at, m_leave->at + LEFT_ALONE_MS) : m_verdict->at;
  }
  return LeaveOutcome() ? std::optional(m_leave->deadline) : std::nullopt;
}

std::string Model::LeaveRatings() const
{
  if (!m_verdict || m_verdict->room != LeaveRoom::Ranked || m_unrated)
    return {};
  const Verdict& v = *m_verdict;
  if (v.before < 0 || v.after < 0 || v.their_before < 0 || v.their_after < 0 ||
      (v.before == v.after && v.their_before == v.their_after))  // a set that isn't rated
  {
    return {};
  }
  const std::string mine = fmt::format("{} {} -> {}", m_leave->is.self, v.before, v.after);
  const std::string theirs =
      fmt::format("{} {} -> {}", m_leave->is.opponent, v.their_before, v.their_after);
  return v.out == Outcome::Won ? mine + "\n" + theirs : theirs + "\n" + mine;
}

// Every text after a leave.
Model::LeaveSays Model::LeaveSaysAt(double now) const
{
  const Leaving& is = m_leave->is;
  const double at = m_leave->at, deadline = m_leave->deadline;
  const std::optional<double> result = LeaveResultAt();
  LeaveSays says;
  const auto say = [&](double from, double end, std::string title, std::string line,
                       Widgets::Tone tone, const char* why) {
    Notice n;
    n.title = std::move(title);
    n.line = std::move(line);
    n.tone = tone;
    n.alpha = Alpha(now, from, end);
    n.scale = Entrance(Progress(now, from, ENTER_MS));
    says.notice = std::move(n);
    says.why = why;
  };
  if (result && now >= *result)
  {
    const std::optional<Outcome> out = LeaveOutcome();
    const double end = *result + LEAVE_RESULT_MS;
    says.over = !HasWinner(out) || now >= end;
    if (says.over)
      return says;
    says.waiting = true;
    says.result = true;
    const bool won = out == Outcome::Won;
    say(*result, end,
        fmt::format("{} defeated {}!", won ? is.self : is.opponent, won ? is.opponent : is.self),
        LeaveRatings(), won ? Widgets::Tone::Win : Widgets::Tone::Loss,
        !m_verdict                            ? "the wait is over, the one who stayed wins" :
        m_verdict->room == LeaveRoom::Friends ? "the game's own result" :
                                                "the room's verdict");
    return says;
  }
  if (m_leave->stopped && !m_verdict)
  {
    says.over = true;
    return says;
  }
  const bool undecided = !is.decided && !m_verdict;
  if (is.lost && undecided && (is.match || is.room == LeaveRoom::Friends))
  {
    says.waiting = now <= deadline + (is.match ? NO_VERDICT_MS : 0);
    double from = at;
    for (const double mark : {20000.0, 10000.0})
    {
      if (deadline - at > mark && now >= deadline - mark)
        from = deadline - mark;
    }
    const double end = std::min(from + LEAVE_SHOW_MS, deadline);
    if (now >= end)
      return says;
    const int seconds = SecondsLeft(deadline, from);
    const char* const unit = seconds == 1 ? "second" : "seconds";
    say(from, end,
        from == at ?
            fmt::format("{} left and has {} {} to reconnect!", is.opponent, seconds, unit) :
            fmt::format("{} has {} {} left.", is.opponent, seconds, unit),
        {}, Widgets::Tone::Warning, "connection lost, waiting for them");
    return says;
  }
  const bool results_wait = undecided && is.match;
  says.waiting = results_wait && now <= deadline + NO_VERDICT_MS;
  if (now < at + LEAVE_SHOW_MS)
  {
    const bool tell = results_wait && now >= at + WITH_LEAVE_MS;
    says.left = true;
    say(at, std::min(at + LEAVE_SHOW_MS, result.value_or(deadline)),
        fmt::format("{} left.", is.opponent),
        tell ? fmt::format("Keep the game window open: Results will be updated in {} seconds.",
                           SecondsLeft(deadline, at)) :
               std::string(),
        Widgets::Tone::Neutral,
        tell ? "left, the result is not in yet" :
        results_wait ? "left" :
        is.match     ? "left, the result is decided" :
                       "left, no game to decide");
  }
  else if (results_wait && now >= deadline - LEFT_SOON_MS && now < deadline)
  {
    say(deadline - LEFT_SOON_MS, deadline,
        fmt::format("Results will be updated in {} seconds.",
                    SecondsLeft(deadline, deadline - LEFT_SOON_MS)),
        {}, Widgets::Tone::Neutral, "left, the result is not in yet");
  }
  return says;
}

void Model::LogLeave(const LeaveSays& says, double now) const
{
  std::string text;
  if (says.notice)
  {
    text = says.notice->title;
    if (!says.notice->line.empty())
      text += " / " + says.notice->line;
    std::replace(text.begin(), text.end(), '\n', '|');
  }
  if (text == m_leave_said)
    return;
  if (text.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: {:.1f} s after the leave: the message goes{}",
                   (now - m_leave->at) / 1000,
                   says.over ? ", nothing more to say" : ", the next one waits");
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Set end: {:.1f} s after the leave ({:.1f} s of the wait left): shown: '{}' "
                   "({}, {} room{})",
                   (now - m_leave->at) / 1000, std::max(0.0, m_leave->deadline - now) / 1000, text,
                   says.why, RoomName(m_leave->is.room),
                   m_verdict ? fmt::format(", verdict {}, ratings {} -> {} and {} -> {}{}",
                                           OutcomeName(m_verdict->out), m_verdict->before,
                                           m_verdict->after, m_verdict->their_before,
                                           m_verdict->their_after, m_unrated ? ", not rated" : "") :
                               std::string(", no verdict"));
    m_leave_in_chat = false;
    if (LeaveInChat())
    {
      // One chat line per text. "[name] left." is not said twice: not after the room's
      // "peer-left", and not again with the line that joins it a moment later.
      const Notice& n = *says.notice;
      const bool title_said =
          (says.left && m_leave->is.in_chat) || n.title == m_leave_chat_title;
      std::string chat = title_said ? n.line : n.line.empty() ? n.title : n.title + " " + n.line;
      for (size_t at = chat.find('\n'); at != std::string::npos; at = chat.find('\n', at))
        chat.replace(at, 1, ", ");
      const bool sent = !chat.empty() && SendLeaveChat(chat);
      m_leave_in_chat = chat.empty() ? title_said : sent;
      if (sent)
        m_leave_chat_title = n.title;
      NOTICE_LOG_FMT(ROLLBACK, "Set end: leave messages in the chat: this one {}{}",
                     chat.empty() ? "is there already (the room's peer-left), nothing sent" :
                     sent         ? "went to the launcher's chat" :
                                    "was not taken by a launcher, the overlay shows it",
                     says.result ? "; the result is drawn too" : "");
    }
  }
  m_leave_said = std::move(text);
}

std::optional<Notice> Model::NoticeAt(double now, bool* hides_waiting) const
{
  if (m_room_hold)
  {
    Notice n;
    n.title = "Reconnecting…";
    n.seconds = SecondsLeft(*m_room_hold, now);
    char clock[16];
    n.line = Widgets::ClockText(n.seconds, clock);
    n.fraction = static_cast<float>(std::clamp((*m_room_hold - now) / 90000.0, 0.0, 1.0));
    n.tone = Widgets::Tone::Warning;
    *hides_waiting = true;
    return n;
  }
  if (m_leave)
  {
    LeaveSays says = LeaveSaysAt(now);
    LogLeave(says, now);
    *hides_waiting = says.waiting;
    // In the launcher's chat: nothing is drawn but the result (it stands for the panel), and the
    // waiting indicator stays.
    if (!says.over && !says.result && m_leave_in_chat && LeaveInChat())
    {
      *hides_waiting = false;
      return std::nullopt;
    }
    if (!says.over)
    {
      // The result after a leave shows the new rating in its line ("You 1090 -> 1105"): the
      // register line goes under it, on a line of its own. Drawn only: the chat line and the log
      // above have the text without it.
      if (says.result && says.notice && !says.notice->line.empty() && m_verdict &&
          m_verdict->room == LeaveRoom::Ranked && RegisterHintFor(m_verdict->after))
      {
        says.notice->line += "\n";
        says.notice->line += Orca::Account::REGISTER_HINT_TEXT;
      }
      return std::move(says.notice);
    }
  }
  if (m_forfeited_at && now < *m_forfeited_at + FORFEITED_MS)
  {
    Notice n;
    n.title = fmt::format("{} forfeited", Name());
    n.line = "You win the set";
    n.tone = Widgets::Tone::Win;
    n.alpha = Alpha(now, *m_forfeited_at, *m_forfeited_at + FORFEITED_MS);
    n.scale = Entrance(Progress(now, *m_forfeited_at, ENTER_MS));
    *hides_waiting = true;
    return n;
  }
  if (m_ranked_live && (m_left_at || m_stall_at))
  {
    const bool left = m_left_at.has_value();
    const double total = left ? LEAVE_FORFEIT_MS : STALL_FORFEIT_MS;
    const double deadline = (left ? *m_left_at : *m_stall_at) + total;
    if (now <= deadline + NO_VERDICT_MS)
    {
      Notice n;
      n.title = fmt::format("{} disconnected", Name());
      n.seconds = SecondsLeft(deadline, now);
      char clock[16];
      const char* const what = m_game_began ? "They forfeit" : "No contest";
      n.line = n.seconds > 0 ? fmt::format("{} in {}", what, Widgets::ClockText(n.seconds, clock)) :
                               fmt::format("{} now", what);
      n.fraction = static_cast<float>(std::clamp((deadline - now) / total, 0.0, 1.0));
      n.tone = Widgets::Tone::Warning;
      const double shown_at = left ? *m_left_at : *m_stall_at + STALL_NOTICE_MS;
      n.alpha = FadeIn(now, shown_at);
      n.scale = Entrance(Progress(now, shown_at, ENTER_MS));
      *hides_waiting = true;
      return n;
    }
  }
  if (m_note_at >= 0 && now >= m_note_at && now < m_note_at + NOTICE_MS)
  {
    Notice n;
    n.title = m_note_title;
    n.line = m_note_line;
    n.tone = m_note_tone;
    n.alpha = Alpha(now, m_note_at, m_note_at + NOTICE_MS);
    n.scale = Entrance(Progress(now, m_note_at, ENTER_MS));
    return n;
  }
  return std::nullopt;
}

std::optional<Panel> Model::PanelAt(double now) const
{
  if (!m_panel || now < m_panel_at)
    return std::nullopt;
  // The message after a leave has the result, and takes the panel's place.
  if (m_leave && HasWinner(LeaveOutcome()) && LeaveResultAt() && now >= *LeaveResultAt())
    return std::nullopt;
  double end;
  if (m_panel_ranked)
  {
    const double land = m_rating.LandsAt();
    end = land >= 0 ? std::max(m_panel_at + PANEL_MS, land + PANEL_AFTER_LAND_MS) :
                      m_panel_at + std::max(PANEL_MS, RatingCount::WAIT_MS);
    end = std::min(end, m_panel_at + PANEL_MAX_MS);
  }
  else
  {
    end = m_panel_at + CASUAL_MS;
  }
  if (now >= end)
    return std::nullopt;
  Panel p;
  p.ranked = m_panel_ranked;
  p.out = m_out;
  if (m_panel_ranked)
    p.title = m_out == Outcome::Won ? "VICTORY" : "DEFEAT";
  else
    p.title = m_out == Outcome::Won ? "YOU WON" : m_out == Outcome::Lost ? "YOU LOST" : "DRAW";
  p.score = m_mine < 0 || m_theirs < 0 ? "Score pending" :
                                       fmt::format("{}–{}", m_mine, m_theirs);
  const std::string vs = m_opponent.empty() ? std::string() : "vs " + m_opponent;
  p.detail = m_by_forfeit ? (vs.empty() ? std::string("by forfeit") : vs + " · by forfeit") : vs;
  if (m_panel_ranked)
  {
    p.rating = m_rating.At(now);
    p.show_rating = p.rating.phase != RatingCount::Phase::None &&
                    p.rating.phase != RatingCount::Phase::Gone &&
                    (p.rating.shown >= 0 || p.rating.phase == RatingCount::Phase::Updating);
    // From the moment the new rating is in (counting up to it, or landed on it).
    p.register_hint = p.show_rating &&
                      (p.rating.phase == RatingCount::Phase::Counting ||
                       p.rating.phase == RatingCount::Phase::Landed) &&
                      RegisterHintFor(m_rating.After());
  }
  p.alpha = Alpha(now, m_panel_at, end);
  p.scale = Entrance(Progress(now, m_panel_at, ENTER_MS));
  return p;
}

View Model::At(double now) const
{
  std::lock_guard lk(m_lock);
  View v;
  v.notice = NoticeAt(now, &v.hides_waiting);
  v.panel = PanelAt(now);
  if (m_hint)
  {
    Hint h;
    h.progress = m_hint_progress;
    h.text = m_hint_alone ? "Press Start to continue · Hold B to leave" : "Hold B to leave";
    v.hint = std::move(h);
  }
  return v;
}

Model& Current()
{
  static Model s_model;
  return s_model;
}

void SetLeaveInChat(bool on)
{
  if (s_leave_in_chat.exchange(on, std::memory_order_relaxed) != on)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: leave messages go to {}",
                   on ? "the launcher's chat (the overlay keeps the result)" : "the overlay");
  }
}

bool LeaveInChat()
{
  return s_leave_in_chat.load(std::memory_order_relaxed);
}

void SetLeaveChatSinkForTest(LeaveChatSink sink)
{
  s_leave_chat_sink.store(sink, std::memory_order_relaxed);
}

void SetRegistered(std::optional<bool> registered)
{
  const int now = registered ? (*registered ? 1 : 0) : -1;
  if (s_registered.exchange(now, std::memory_order_relaxed) != now)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Set end: the launcher says this player is {}",
                   now == 1 ? "registered: no register line" :
                   now == 0 ? "a guest: the register line is drawn under a new rating of 1100 "
                              "or more" :
                              "not known to be registered or not: no register line");
  }
}

std::optional<bool> Registered()
{
  int now = s_registered.load(std::memory_order_relaxed);
  if (now == -2)
  {
    const char* const v = std::getenv("ORCA_ACCOUNT_REGISTERED");
    const int said = v && !std::strcmp(v, "1") ? 1 : v && !std::strcmp(v, "0") ? 0 : -1;
    // A line of the launcher that came first stands.
    if (s_registered.compare_exchange_strong(now, said, std::memory_order_relaxed))
    {
      now = said;
      NOTICE_LOG_FMT(ROLLBACK, "Set end: at the start this player is {}",
                     now == 1 ? "registered" : now == 0 ? "a guest" : "not known to be registered or not");
    }
  }
  return now < 0 ? std::nullopt : std::optional<bool>(now == 1);
}

double NowMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

namespace
{
using Widgets::Tone;

Tone ToneOf(Outcome out)
{
  return out == Outcome::Won ? Tone::Win : out == Outcome::Lost ? Tone::Loss : Tone::Neutral;
}

float DrawPanel(ImDrawList* dl, float unit, float cx, float top, float max_w, const Panel& p)
{
  const float u = unit * p.scale;
  const float a = p.alpha;
  const Tone tone = ToneOf(p.out);
  const float pad = 2.2f * u;
  const ImVec2 title_s = p.ranked ? Widgets::MeasureTitle(u, p.title) :
                                    Widgets::Measure(Widgets::HEADING_SIZE * u, p.title);
  const float title_h = title_s.y, title_w = title_s.x;
  const float score_size = (p.ranked ? Widgets::HEADING_SIZE : Widgets::LINE_SIZE * 1.2f) * u;
  const std::string score_line =
      p.ranked || p.detail.empty() ? p.score : fmt::format("{}  {}", p.score, p.detail);
  const ImVec2 score_s = Widgets::Measure(score_size, score_line);
  const ImVec2 detail_s = p.ranked && !p.detail.empty() ?
                              Widgets::Measure(Widgets::LINE_SIZE * u, p.detail) :
                              ImVec2(0, 0);
  const float number_h = Widgets::MeasureNumber(u, "0").y;
  const float small_h = Widgets::Measure(Widgets::SMALL_SIZE * u, "R").y;
  // The register line: under the rating, on lines of its own, in the panel's small text. The
  // panel grows down and, if it must, sideways for it; nothing above it moves. In a narrow
  // picture the line is broken so that the panel stays inside it.
  const float hint_size = Widgets::SMALL_SIZE * u;
  const float hint_gap = 0.8f * u;
  std::vector<std::string> hint_lines;
  float hint_w = 0, hint_h = 0;
  if (p.show_rating && p.register_hint)
  {
    hint_lines = Widgets::Wrap(hint_size, Orca::Account::REGISTER_HINT_TEXT,
                               std::max(1.0f, max_w - 6 * u));
    for (const std::string& text : hint_lines)
    {
      const ImVec2 s = Widgets::Measure(hint_size, text);
      hint_w = std::max(hint_w, s.x);
      hint_h += s.y;
    }
  }
  float height = pad + title_h + 0.4f * u + score_s.y;
  if (detail_s.y > 0)
    height += 0.3f * u + detail_s.y;
  if (p.show_rating)
  {
    height += 1.6f * u + 0.3f * u;
    if (p.rating.shown >= 0)
      height += number_h;
    if (p.rating.phase == RatingCount::Phase::Updating)
      height += 0.4f * u + small_h;
    if (!hint_lines.empty())
      height += hint_gap + hint_h;
  }
  height += pad;
  const float width =
      std::max({title_w + 8 * u, score_s.x + 6 * u, detail_s.x + 6 * u, (p.ranked ? 46 : 30) * u,
                hint_lines.empty() ? 0.0f : hint_w + 6 * u});
  const ImVec2 min(cx - width / 2, top), max(cx + width / 2, top + height);
  Widgets::Panel(dl, min, max, u, tone, a);
  float y = top + pad;
  if (p.ranked)
    Widgets::Title(dl, cx, y, u, p.title, tone, a);
  else
    Widgets::Line(dl, cx, y, Widgets::HEADING_SIZE * u, p.title, tone, a);
  y += title_h + 0.4f * u;
  Widgets::Line(dl, cx, y, score_size, score_line, Tone::Neutral, a);
  y += score_s.y;
  if (detail_s.y > 0)
  {
    y += 0.3f * u;
    Widgets::Line(dl, cx, y, Widgets::LINE_SIZE * u, p.detail, Tone::Neutral, a * 0.85f);
    y += detail_s.y;
  }
  if (p.show_rating)
  {
    y += 0.8f * u;
    dl->AddLine(ImVec2(min.x + 4 * u, y), ImVec2(max.x - 4 * u, y),
                IM_COL32(255, 255, 255, static_cast<int>(60 * std::clamp(a, 0.0f, 1.0f))),
                std::max(1.0f, 0.25f * u));
    y += 0.8f * u + 0.3f * u;
    const RatingCount::View& r = p.rating;
    if (r.shown >= 0)
    {
      const bool badge = r.has_delta && r.phase == RatingCount::Phase::Landed && r.badge_pop > 0;
      const ImVec2 badge_s = badge ? Widgets::DeltaBadgeSize(u, r.delta) : ImVec2(0, 0);
      char digits[16];
      std::snprintf(digits, sizeof(digits), "%d", r.shown);
      const float number_w = Widgets::MeasureNumber(u, digits).x;
      const float gap = badge ? 2.0f * u : 0;
      const float left = cx - (number_w + gap + badge_s.x) / 2;
      const float na = r.phase == RatingCount::Phase::Updating ? a * 0.55f : a;
      Widgets::BigNumber(dl, left + number_w / 2, y, u, r.shown, na, r.pop);
      if (badge)
      {
        const float number_right = left + number_w / 2 + number_w * r.pop / 2;
        const float badge_left = number_right + gap + badge_s.x * (r.badge_pop - 1) / 2;
        Widgets::DeltaBadge(dl, badge_left, y + number_h / 2, u, r.delta, a, r.badge_pop);
      }
      y += number_h;
    }
    if (r.phase == RatingCount::Phase::Updating)
    {
      y += 0.4f * u;
      Widgets::Line(dl, cx, y, Widgets::SMALL_SIZE * u, "Rating updating…", Tone::Neutral,
                    a * 0.75f);
      y += small_h;
    }
    if (!hint_lines.empty())
    {
      y += hint_gap;
      for (const std::string& text : hint_lines)
        y += Widgets::Line(dl, cx, y, hint_size, text, Tone::Neutral, a).y;
    }
  }
  return max.y;
}

float DrawNotice(ImDrawList* dl, float unit, float cx, float top, float max_w, const Notice& n)
{
  const float u = unit * n.scale;
  const float a = n.alpha;
  const float pad = 2.0f * u, side = 3.2f * u;
  const float title_size = Widgets::HEADING_SIZE * u, line_size = Widgets::LINE_SIZE * u;
  const bool ring = n.seconds >= 0;
  const float r = ring ? Widgets::CountdownRadius(u) : 0;
  const float gap = ring ? 3.0f * u : 0;
  const float room_w = std::max(1.0f, max_w - gap - 2 * r - 2 * side);
  const std::vector<std::string> titles = Widgets::Wrap(title_size, n.title, room_w);
  const std::vector<std::string> lines = Widgets::Wrap(line_size, n.line, room_w);
  float text_h = lines.empty() ? 0 : 0.4f * u, text_w = 0;
  const auto measure = [&](float size, const std::vector<std::string>& texts) {
    for (const std::string& text : texts)
    {
      const ImVec2 s = Widgets::Measure(size, text);
      text_h += s.y;
      text_w = std::max(text_w, s.x);
    }
  };
  measure(title_size, titles);
  measure(line_size, lines);
  const float inner_h = std::max(text_h, 2 * r);
  const float width = std::max(text_w + gap + 2 * r + 2 * side, 30 * u);
  const float height = inner_h + 2 * pad;
  const ImVec2 min(cx - width / 2, top), max(cx + width / 2, top + height);
  Widgets::Panel(dl, min, max, u, n.tone, a);
  const float block_w = text_w + gap + 2 * r;
  const float text_cx = ring ? cx - block_w / 2 + text_w / 2 : cx;
  float y = top + pad + (inner_h - text_h) / 2;
  for (const std::string& text : titles)
    y += Widgets::Line(dl, text_cx, y, title_size, text, n.tone, a).y;
  y += 0.4f * u;
  for (const std::string& text : lines)
    y += Widgets::Line(dl, text_cx, y, line_size, text, Tone::Neutral, a).y;
  if (ring)
  {
    const ImVec2 c(cx + block_w / 2 - r, top + pad + inner_h / 2);
    Widgets::Countdown(dl, c, u, n.seconds, n.fraction, n.tone, a);
  }
  return max.y;
}
}

void Draw(ImDrawList* dl, float unit, float pic_x, float pic_y, float pic_w, float pic_h,
          const View& view)
{
  if (!dl || !(unit > 0) || view.Empty())
    return;
  const ImVec2 pic_min(pic_x, pic_y), pic_size(pic_w, pic_h);
  const float cx = pic_min.x + pic_size.x / 2;
  float panel_bottom = -1;
  if (view.panel)
  {
    const float top = pic_min.y + pic_size.y * (view.panel->ranked ? 0.15f : 0.20f);
    panel_bottom = DrawPanel(dl, unit, cx, top, 0.92f * pic_size.x, *view.panel);
  }
  if (view.notice)
  {
    const float top = panel_bottom >= 0 ? panel_bottom + 2 * unit : pic_min.y + pic_size.y * 0.30f;
    DrawNotice(dl, unit, cx, top, 0.92f * pic_size.x, *view.notice);
  }
  if (view.hint)
  {
    Widgets::Hint(dl, cx, pic_min.y + pic_size.y * 0.88f, unit, view.hint->text,
                  view.hint->progress, 1.0f);
  }
}

double DemoFrame(double now)
{
  static const std::string s_demo = [] {
    const char* v = std::getenv("ORCA_UX_SETEND_DEMO");
    return v && TestKnobsAllowed() ? std::string(v) : std::string();
  }();
  static const int s_demo_at = [] {
    const char* v = std::getenv("ORCA_UX_SETEND_DEMO_AT");
    return v ? std::atoi(v) : -1;
  }();
  if (s_demo.empty())
    return now;
  if (s_demo_at >= 0)
  {
    const int frame = Rollback::Harness::ShownFrame();
    if (frame < s_demo_at)
      return now;
    now = 1e6 + (frame - s_demo_at) * (1000.0 / 60.0);
  }
  static double s_start = -1;
  static int s_step = 0;
  static int s_loop = -1;
  if (s_start < 0)
    s_start = now;
  const double length = s_demo == "countdown" || s_demo == "casual" ? 42000 : 16000;
  const int loop = static_cast<int>((now - s_start) / length);
  const double t = std::fmod(now - s_start, length);
  Model& m = Current();
  if (loop != s_loop)
  {
    s_loop = loop;
    s_step = 0;
    m.MatchBegan(s_demo != "casual", "bo", now);
    m.GameBegan(now);
  }
  const auto at = [&](int step, double when) {
    if (s_step == step && t >= when)
    {
      ++s_step;
      return true;
    }
    return false;
  };
  if (s_demo == "victory" || s_demo == "defeat")
  {
    const bool won = s_demo == "victory";
    if (at(0, 500))
      m.BlockSetOver(static_cast<u32>(loop + 1), won, won ? 2 : 1, won ? 1 : 2, 1532, now);
    if (at(1, 2500))
      m.QueueRating(won ? 1548 : 1517, now);
  }
  else if (s_demo == "countdown")
  {
    // A ranked set's opponent loses the connection and doesn't come back.
    if (at(0, 500))
      m.PeerLeft({LeaveRoom::Ranked, true, true, false, 0, "cy", "bo"}, now);
    if (at(1, 500 + Model::LOST_WAIT_MS))
      m.SetVerdict(Outcome::Won, true, 1, 0, 1532, 1549, 1532, now, 1506, 1489);
  }
  else if (s_demo == "casual")
  {
    if (at(0, 500))
      m.CasualGame(Outcome::Won, 2, 1, now);
    // The opponent leaves an undecided game: the wait, then the one who stayed won it.
    if (at(1, 8000))
      m.FriendsGameBegan(now);
    if (at(2, 8500))
      m.PeerLeft({LeaveRoom::Friends, false, false, false, 0, "cy", "bo"}, now);
    // The winner leaves once the next game is over.
    if (at(3, 28000))
      m.FriendsGameBegan(now);
    if (at(4, 28500))
      m.FriendsGameOver(Outcome::Lost, now);
    if (at(5, 29000))
      m.PeerLeft({LeaveRoom::Friends, false, false, false, 0, "cy", "bo"}, now);
  }
  else if (s_demo == "left")
  {
    if (at(0, 500))
      m.SelfLeft(false, now);
  }
  else if (s_demo == "stay")
  {
    if (at(0, 500))
    {
      m.BlockSetOver(static_cast<u32>(loop + 1), true, 2, 1, 1532, now);
      m.SetVerdict(Outcome::Won, false, 2, 1, -1, -1, 1532, now);
      m.SetOver(now);
    }
    if (at(1, 2000))
      m.QueueRating(1548, now);
    const bool alone = t >= 11000;
    if (alone && at(2, 11000))
      m.OpponentLeftAfterSet(now);
    const float held = t >= 8000 && t < 9500 ? static_cast<float>((t - 8000) / 1500) : 0.0f;
    m.LeaveHint(t >= 500 && t < 15500, alone, held);
  }
  return now;
}
}
