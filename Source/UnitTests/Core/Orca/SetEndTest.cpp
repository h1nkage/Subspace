// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <imgui.h>

#include "Core/Orca/UX/SetEnd.h"
#include "Core/Orca/UX/Widgets.h"

using namespace Orca::UX::SetEnd;
using Phase = RatingCount::Phase;
using Orca::UX::Widgets::Tone;

TEST(OrcaSetEndRating, UpdatingUntilTheNewNumberThenGoneAfterTheWait)
{
  RatingCount r;
  EXPECT_EQ(r.At(0).phase, Phase::None);
  r.Start(1532, 1000);
  RatingCount::View v = r.At(1000);
  EXPECT_EQ(v.phase, Phase::Updating);
  EXPECT_EQ(v.shown, 1532);
  EXPECT_FALSE(v.has_delta);
  EXPECT_EQ(r.At(1000 + RatingCount::WAIT_MS - 1).phase, Phase::Updating);
  EXPECT_EQ(r.At(1000 + RatingCount::WAIT_MS).phase, Phase::Gone);
  EXPECT_EQ(r.At(1000 + RatingCount::WAIT_MS).shown, -1);
}

TEST(OrcaSetEndRating, CountsFromOldToNewThenPopsAndSettles)
{
  RatingCount r;
  r.Start(1532, 0);
  r.Arrive(1548, 2000);
  EXPECT_DOUBLE_EQ(r.LandsAt(), 2000 + RatingCount::COUNT_MS);
  int last = 1532;
  for (double t = 2000; t < 2000 + RatingCount::COUNT_MS; t += 25)
  {
    const RatingCount::View v = r.At(t);
    ASSERT_EQ(v.phase, Phase::Counting) << t;
    EXPECT_GE(v.shown, last) << t;
    EXPECT_LE(v.shown, 1548) << t;
    EXPECT_EQ(v.badge_pop, 0) << t;
    EXPECT_TRUE(v.has_delta);
    EXPECT_EQ(v.delta, 16);
    last = v.shown;
  }
  EXPECT_EQ(r.At(2000).shown, 1532);
  const double land = r.LandsAt();
  RatingCount::View v = r.At(land);
  EXPECT_EQ(v.phase, Phase::Landed);
  EXPECT_EQ(v.shown, 1548);
  float biggest = 1;
  for (double t = land; t < land + RatingCount::POP_MS; t += 10)
    biggest = std::max(biggest, r.At(t).pop);
  EXPECT_GT(biggest, 1.2f);
  EXPECT_LE(biggest, 1 + RatingCount::POP_SCALE + 1e-4f);
  v = r.At(land + RatingCount::POP_MS);
  EXPECT_FLOAT_EQ(v.pop, 1);
  EXPECT_FLOAT_EQ(v.badge_pop, 1);
  EXPECT_EQ(v.shown, 1548);
}

TEST(OrcaSetEndRating, ALossCountsDownAndTheChangeIsNegative)
{
  RatingCount r;
  r.Start(1532, 0);
  r.Arrive(1517, 100);
  EXPECT_EQ(r.At(100 + RatingCount::COUNT_MS / 2).delta, -15);
  int last = 1532;
  for (double t = 100; t <= 100 + RatingCount::COUNT_MS; t += 50)
  {
    EXPECT_LE(r.At(t).shown, last);
    last = r.At(t).shown;
  }
  EXPECT_EQ(r.At(5000).shown, 1517);
}

TEST(OrcaSetEndRating, NoChangeOrNoNumberBeforeShowsAtOnceWithoutAnimation)
{
  RatingCount same;
  same.Start(1500, 0);
  same.Arrive(1500, 300);
  RatingCount::View v = same.At(300);
  EXPECT_EQ(v.phase, Phase::Landed);
  EXPECT_TRUE(v.has_delta);
  EXPECT_EQ(v.delta, 0);
  EXPECT_FLOAT_EQ(v.pop, 1);
  EXPECT_FLOAT_EQ(v.badge_pop, 1);

  RatingCount unknown;
  unknown.Start(-1, 0);
  EXPECT_EQ(unknown.At(0).shown, -1);
  EXPECT_EQ(unknown.At(0).phase, Phase::Updating);
  unknown.Arrive(1210, 500);
  v = unknown.At(500);
  EXPECT_EQ(v.phase, Phase::Landed);
  EXPECT_EQ(v.shown, 1210);
  EXPECT_FALSE(v.has_delta);
  EXPECT_FLOAT_EQ(v.pop, 1);

  RatingCount room;
  room.Start(1500, 0);
  room.Arrive(1530, 0, 1510);
  EXPECT_EQ(room.At(5000).delta, 20);
  EXPECT_EQ(room.At(0).shown, 1510);
}

TEST(OrcaSetEndRating, AnotherNumberCountsOnFromWhereTheCountStands)
{
  RatingCount r;
  r.Start(1500, 0);
  r.Arrive(1600, 0);
  const int mid = r.At(500).shown;
  EXPECT_GT(mid, 1500);
  EXPECT_LT(mid, 1600);
  r.Arrive(1600, 600);
  EXPECT_DOUBLE_EQ(r.LandsAt(), RatingCount::COUNT_MS);
  r.Arrive(1550, 500);
  EXPECT_EQ(r.At(500).shown, mid);
  EXPECT_EQ(r.At(500 + RatingCount::COUNT_MS).shown, 1550);
  EXPECT_EQ(r.At(500 + RatingCount::COUNT_MS).delta, 50);
}

TEST(OrcaSetEndCountdown, SecondsLeftRoundUp)
{
  EXPECT_EQ(SecondsLeft(10000, 0), 10);
  EXPECT_EQ(SecondsLeft(10000, 1000), 9);
  EXPECT_EQ(SecondsLeft(10000, 1001), 9);
  EXPECT_EQ(SecondsLeft(10000, 1999), 9);
  EXPECT_EQ(SecondsLeft(10000, 2000), 8);
  EXPECT_EQ(SecondsLeft(10000, 9999), 1);
  EXPECT_EQ(SecondsLeft(10000, 10000), 0);
  EXPECT_EQ(SecondsLeft(10000, 25000), 0);
  EXPECT_EQ(SecondsLeft(10000, std::nan("")), 0);
  char buffer[16];
  EXPECT_EQ(Orca::UX::Widgets::ClockText(9, buffer), "0:09");
  EXPECT_EQ(Orca::UX::Widgets::ClockText(65, buffer), "1:05");
  EXPECT_EQ(Orca::UX::Widgets::ClockText(-3, buffer), "0:00");
}

TEST(OrcaSetEndCountdown, ALeaveCountsTheRoomsGraceThenTheForfeitWinsTheSet)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(500);
  m.OpponentLeft(1000);
  View v = m.At(1000);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "bo disconnected");
  EXPECT_EQ(v.notice->line, "They forfeit in 0:15");
  EXPECT_EQ(v.notice->seconds, 15);
  EXPECT_EQ(v.notice->tone, Tone::Warning);
  EXPECT_TRUE(v.hides_waiting);
  EXPECT_FALSE(v.panel);
  EXPECT_EQ(m.At(2000).notice->seconds, 14);
  EXPECT_NEAR(m.At(2000).notice->fraction, 14.0 / 15, 1e-6);
  EXPECT_EQ(m.At(15999).notice->seconds, 1);
  EXPECT_EQ(m.At(16000).notice->seconds, 0);
  EXPECT_EQ(m.At(16000).notice->line, "They forfeit now");
  EXPECT_EQ(m.At(7001).notice->line, "They forfeit in 0:09");
  EXPECT_EQ(m.At(16500).notice->seconds, 0);
  m.OpponentLeft(5000);
  EXPECT_EQ(m.At(6000).notice->seconds, 10);

  m.SetVerdict(Outcome::Won, true, 1, 0, -1, -1, 1532, 16400);
  v = m.At(16400);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "bo forfeited");
  EXPECT_EQ(v.notice->line, "You win the set");
  EXPECT_EQ(v.notice->tone, Tone::Win);
  EXPECT_EQ(v.notice->seconds, -1);
  EXPECT_FALSE(v.panel);
  const double panel_at = 16400 + Model::FORFEITED_MS;
  v = m.At(panel_at);
  EXPECT_FALSE(v.notice);
  ASSERT_TRUE(v.panel);
  EXPECT_EQ(v.panel->title, "VICTORY");
  EXPECT_EQ(v.panel->score, "1–0");
  EXPECT_EQ(v.panel->detail, "vs bo · by forfeit");
  EXPECT_TRUE(v.panel->show_rating);
  EXPECT_EQ(v.panel->rating.phase, Phase::Updating);
  EXPECT_EQ(v.panel->rating.shown, 1532);
  m.QueueRating(1549, panel_at + 500);
  EXPECT_EQ(m.At(panel_at + 500 + RatingCount::COUNT_MS).panel->rating.shown, 1549);
  EXPECT_EQ(m.At(panel_at + 500 + RatingCount::COUNT_MS).panel->rating.delta, 17);
}

TEST(OrcaSetEndCountdown, AStallCountsTheSessionsLimitAndGoesIfTheyComeBack)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.Stall(static_cast<int>(Model::STALL_NOTICE_MS) - 1, 10000);
  EXPECT_FALSE(m.At(10000).notice);
  m.Stall(static_cast<int>(Model::STALL_NOTICE_MS), 10001);
  View v = m.At(10001);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->seconds, 9);
  m.Stall(5000, 13501);
  EXPECT_EQ(m.At(13501).notice->seconds, 5);
  m.StallOver(true, 13600);
  EXPECT_FALSE(m.At(13600).notice);
  m.Stall(2000, 30000);
  m.StallOver(false, 36000);
  EXPECT_EQ(m.At(36000).notice->seconds, 2);
  m.OpponentDropped(38000);
  EXPECT_EQ(m.At(38000).notice->seconds, 0);
  m.StallOver(true, 38100);
  ASSERT_TRUE(m.At(38100).notice);
  EXPECT_TRUE(m.At(38000 + Model::NO_VERDICT_MS).notice);
  EXPECT_FALSE(m.At(38001 + Model::NO_VERDICT_MS).notice);
}

TEST(OrcaSetEndCountdown, ALeaveDuringAStallCountsFromTheLeave)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.Stall(3000, 5000);
  EXPECT_EQ(m.At(5000).notice->seconds, 7);
  m.OpponentLeft(5000);
  EXPECT_EQ(m.At(5000).notice->seconds, 15);
  m.OpponentDropped(12000);
  EXPECT_EQ(m.At(12000).notice->seconds, 8);
  Model n;
  n.MatchBegan(true, "bo", 0);
  n.OpponentDropped(1000);
  EXPECT_EQ(n.At(1000).notice->seconds, 0);
}

TEST(OrcaSetEndCountdown, BeforeTheFirstGameTheCountdownIsToNoContest)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.OpponentLeft(1000);
  View v = m.At(1000);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "bo disconnected");
  EXPECT_EQ(v.notice->line, "No contest in 0:15");
  EXPECT_EQ(v.notice->seconds, 15);
  EXPECT_EQ(v.notice->tone, Tone::Warning);
  EXPECT_EQ(m.At(16000).notice->line, "No contest now");
  m.SetVerdict(Outcome::Void, false, 0, 0, -1, -1, 1532, 16100);
  v = m.At(16100);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "No contest");
  EXPECT_EQ(v.notice->line, "This set doesn't count");
  EXPECT_FALSE(v.panel);

  Model n;
  n.MatchBegan(true, "bo", 0);
  n.Stall(static_cast<int>(Model::STALL_NOTICE_MS), 10000);
  ASSERT_TRUE(n.At(10000).notice);
  EXPECT_EQ(n.At(10000).notice->line, "No contest in 0:09");
  n.GameBegan(11000);
  EXPECT_EQ(n.At(11000).notice->line, "They forfeit in 0:08");

  Model r;
  r.MatchBegan(true, "bo", 0);
  r.GameBegan(100);
  r.MatchBegan(true, "cy", 200);
  r.OpponentLeft(300);
  EXPECT_EQ(r.At(300).notice->line, "No contest in 0:15");
}

TEST(OrcaSetEndCountdown, BackInTheRoomTakesTheNoticeAway)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.OpponentLeft(0);
  m.OpponentBack(4000);
  EXPECT_FALSE(m.At(4000).notice);
  EXPECT_FALSE(m.At(4000).hides_waiting);
}

TEST(OrcaSetEndCountdown, OnlyMidRankedSet)
{
  Model none;
  none.OpponentLeft(0);
  none.Stall(5000, 0);
  EXPECT_TRUE(none.At(0).Empty());

  Model casual;
  casual.MatchBegan(false, "bo", 0);
  casual.OpponentLeft(0);
  casual.Stall(5000, 0);
  casual.OpponentDropped(0);
  EXPECT_TRUE(casual.At(0).Empty());

  Model over;
  over.MatchBegan(true, "bo", 0);
  over.BlockSetOver(100, true, 2, 0, 1500, 1000);
  over.OpponentLeft(1200);
  EXPECT_FALSE(over.At(1300).notice);
  ASSERT_TRUE(over.At(1300).panel);
}

TEST(OrcaSetEndPanel, TheBlockOpensVictoryOnceAndTheRoomsRatingCountsIn)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.BlockSetOver(4321, true, 2, 1, 1532, 1000);
  View v = m.At(1000);
  ASSERT_TRUE(v.panel);
  EXPECT_FALSE(v.notice);
  EXPECT_TRUE(v.panel->ranked);
  EXPECT_EQ(v.panel->title, "VICTORY");
  EXPECT_EQ(v.panel->score, "2–1");
  EXPECT_EQ(v.panel->detail, "vs bo");
  EXPECT_TRUE(v.panel->show_rating);
  EXPECT_EQ(v.panel->rating.phase, Phase::Updating);
  EXPECT_LT(v.panel->scale, 1.0f);
  EXPECT_FLOAT_EQ(m.At(1000 + Model::ENTER_MS).panel->scale, 1.0f);
  m.BlockSetOver(4321, true, 2, 1, 1532, 3000);
  ASSERT_TRUE(m.At(1100).panel);
  EXPECT_FLOAT_EQ(m.At(3000).panel->scale, 1.0f);
  m.SetVerdict(Outcome::Won, false, 2, 1, 1530, 1546, 1532, 2000);
  v = m.At(2000 + RatingCount::COUNT_MS);
  EXPECT_EQ(v.panel->rating.shown, 1546);
  EXPECT_EQ(v.panel->rating.delta, 16);
  m.QueueRating(1546, 3500);
  m.QueueRating(1532, 3600);
  EXPECT_EQ(m.At(5000).panel->rating.shown, 1546);
  const double land = 2000 + RatingCount::COUNT_MS;
  const double end = std::max(1000 + Model::PANEL_MS, land + Model::PANEL_AFTER_LAND_MS);
  EXPECT_TRUE(m.At(end - 1).panel);
  EXPECT_FALSE(m.At(end).panel);
}

TEST(OrcaSetEndPanel, DefeatWithThePagesRatingAndNoneAfterTheWait)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.BlockSetOver(77, false, 1, 2, 1532, 0);
  EXPECT_EQ(m.At(0).panel->title, "DEFEAT");
  EXPECT_EQ(m.At(0).panel->score, "1–2");
  m.QueueRating(1532, 500);
  EXPECT_EQ(m.At(600).panel->rating.phase, Phase::Updating);
  m.QueueRating(1517, 1500);
  EXPECT_EQ(m.At(1500 + RatingCount::COUNT_MS).panel->rating.shown, 1517);
  EXPECT_EQ(m.At(1500 + RatingCount::COUNT_MS).panel->rating.delta, -15);

  Model quiet;
  quiet.MatchBegan(true, "bo", 0);
  quiet.BlockSetOver(78, false, 0, 2, 1532, 0);
  EXPECT_TRUE(quiet.At(RatingCount::WAIT_MS - 1).panel);
  EXPECT_EQ(quiet.At(RatingCount::WAIT_MS - 1).panel->rating.phase, Phase::Updating);
  EXPECT_FALSE(quiet.At(RatingCount::WAIT_MS).panel);
  quiet.QueueRating(1500, RatingCount::WAIT_MS + 10);
  EXPECT_FALSE(quiet.At(RatingCount::WAIT_MS + 10).panel);
}

TEST(OrcaSetEndPanel, TheVerdictAloneOpensItAndAVoidSetSaysSo)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.SetVerdict(Outcome::Lost, false, 0, 2, -1, -1, 1400, 0);
  ASSERT_TRUE(m.At(0).panel);
  EXPECT_EQ(m.At(0).panel->title, "DEFEAT");

  Model v;
  v.MatchBegan(true, "bo", 0);
  v.BlockSetOver(5, true, 2, 0, 1500, 0);
  v.SetVerdict(Outcome::Void, false, 0, 0, -1, -1, 1500, 100);
  const View view = v.At(200);
  EXPECT_FALSE(view.panel);
  ASSERT_TRUE(view.notice);
  EXPECT_EQ(view.notice->title, "No contest");
  EXPECT_EQ(view.notice->line, "This set doesn't count");
}

TEST(OrcaSetEndPanel, ANewMatchClearsEverything)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.BlockSetOver(5, true, 2, 0, 1500, 0);
  m.OpponentLeft(10);
  m.MatchBegan(true, "cy", 100);
  EXPECT_TRUE(m.At(100).Empty());
  EXPECT_EQ(m.Opponent(), "cy");
  m.BlockSetOver(5, false, 0, 2, 1500, 200);
  EXPECT_EQ(m.At(200).panel->title, "DEFEAT");
  EXPECT_EQ(m.At(200).panel->detail, "vs cy");
}

TEST(OrcaSetEndNotice, LeavingARankedSetSaysItCountsAsALoss)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(500);
  m.SelfLeft(false, 1000);
  View v = m.At(1000);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "You left");
  EXPECT_EQ(v.notice->line, "This set counts as a loss");
  EXPECT_EQ(v.notice->tone, Tone::Loss);
  EXPECT_TRUE(m.At(1000 + Model::NOTICE_MS - 1).notice);
  EXPECT_FALSE(m.At(1000 + Model::NOTICE_MS).notice);

  m.SelfLeft(true, 1100);
  EXPECT_EQ(m.At(1100).notice->title, "You left");
}

TEST(OrcaSetEndNotice, LeavingBeforeTheFirstGameSaysItDoesNotCount)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.SelfLeft(false, 1000);
  View v = m.At(1000);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "You left");
  EXPECT_EQ(v.notice->line, "This set doesn't count");
  EXPECT_EQ(v.notice->tone, Tone::Neutral);
  EXPECT_FALSE(m.At(1000 + Model::NOTICE_MS).notice);

  Model n;
  n.MatchBegan(true, "bo", 0);
  n.SelfLeft(true, 0);
  n.SelfLeft(false, 100);
  EXPECT_EQ(n.At(100).notice->title, "Time's up");
  EXPECT_EQ(n.At(100).notice->line, "You didn't pick in time · This set doesn't count");
  EXPECT_EQ(n.At(100).notice->tone, Tone::Neutral);

  Model o;
  o.MatchBegan(true, "bo", 0);
  o.GameBegan(50);
  o.SelfLeft(true, 100);
  EXPECT_EQ(o.At(100).notice->line, "You didn't pick in time · This set counts as a loss");
  EXPECT_EQ(o.At(100).notice->tone, Tone::Loss);
}

TEST(OrcaSetEndNotice, CasualGamesAndTheOpponentLeaving)
{
  Model m;
  m.MatchBegan(false, "bo", 0);
  m.CasualGame(Outcome::Won, 2, 1, 1000);
  View v = m.At(1000);
  ASSERT_TRUE(v.panel);
  EXPECT_FALSE(v.panel->ranked);
  EXPECT_EQ(v.panel->title, "YOU WON");
  EXPECT_EQ(v.panel->score, "2–1");
  EXPECT_EQ(v.panel->detail, "vs bo");
  EXPECT_FALSE(v.panel->show_rating);
  EXPECT_FALSE(m.At(1000 + Model::CASUAL_MS).panel);
  m.CasualGame(Outcome::Lost, 2, 2, 20000);
  EXPECT_EQ(m.At(20000).panel->title, "YOU LOST");
  m.CasualOpponentLeft(21000);
  v = m.At(21000);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "bo left");
  EXPECT_EQ(v.notice->line, "Searching again");
  EXPECT_FALSE(v.hides_waiting);
  m.CasualGame(Outcome::Void, 2, 2, 30000);
  EXPECT_EQ(m.At(30000).notice->line, "That game didn't count");
}

TEST(OrcaSetEndSetOver, NothingIsAForfeitAndTheOpponentLeavingIsOnlyThat)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.BlockSetOver(9, true, 2, 1, 1532, 1000);
  m.SetVerdict(Outcome::Won, false, 2, 1, 1530, 1546, 1532, 1500);
  EXPECT_FALSE(m.InSetOver());
  m.SetOver(1500);
  EXPECT_TRUE(m.InSetOver());
  m.OpponentLeft(2000);
  m.Stall(5000, 2000);
  m.OpponentDropped(2000);
  View v = m.At(2100);
  EXPECT_FALSE(v.notice);
  EXPECT_FALSE(v.hides_waiting);
  ASSERT_TRUE(v.panel);
  EXPECT_EQ(v.panel->title, "VICTORY");
  m.OpponentLeftAfterSet(3000);
  v = m.At(3000);
  ASSERT_TRUE(v.notice);
  EXPECT_EQ(v.notice->title, "bo left");
  EXPECT_EQ(v.notice->line, "");
  EXPECT_EQ(v.notice->tone, Tone::Neutral);
  EXPECT_EQ(v.notice->seconds, -1);
  EXPECT_FALSE(v.hides_waiting);
  EXPECT_FALSE(m.At(3000 + Model::NOTICE_MS).notice);

  m.OpponentLeftAfterSet(4000);
  m.LeaveHint(true, true, 0);
  ASSERT_TRUE(m.At(4100).notice);
  ASSERT_TRUE(m.At(4100).hint);
  m.LeavingSetRoom(4200);
  EXPECT_FALSE(m.At(4200).notice);
  EXPECT_FALSE(m.At(4200).hint);
  m.LeaveHint(true, true, 0);
  m.OpponentLeftAfterSet(4300);
  EXPECT_FALSE(m.At(4300).notice);
  EXPECT_FALSE(m.At(4300).hint);
}

TEST(OrcaSetEndSetOver, OnlyAfterTheRoomSaysSo)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.OpponentLeftAfterSet(100);
  m.LeaveHint(true, false, 0.5f);
  EXPECT_TRUE(m.At(100).Empty());
  m.OpponentLeft(200);
  EXPECT_EQ(m.At(200).notice->title, "bo disconnected");
  m.SetOver(300);
  m.MatchBegan(true, "cy", 400);
  EXPECT_FALSE(m.InSetOver());
  m.LeaveHint(true, false, 0);
  EXPECT_TRUE(m.At(400).Empty());
}

TEST(OrcaSetEndSetOver, TheLeaveHintAndBsHold)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.SetOver(0);
  m.LeaveHint(true, false, 0);
  View v = m.At(10);
  ASSERT_TRUE(v.hint);
  EXPECT_EQ(v.hint->text, "Hold B to leave");
  EXPECT_FLOAT_EQ(v.hint->progress, 0.0f);
  EXPECT_FALSE(v.Empty());
  m.LeaveHint(true, false, 0.4f);
  EXPECT_FLOAT_EQ(m.At(20).hint->progress, 0.4f);
  EXPECT_EQ(m.At(20).hint->text, "Hold B to leave");
  m.LeaveHint(true, false, 3.0f);
  EXPECT_FLOAT_EQ(m.At(30).hint->progress, 1.0f);
  m.LeaveHint(true, true, 0);
  EXPECT_EQ(m.At(40).hint->text, "Press Start to continue · Hold B to leave");
  m.LeaveHint(false, true, 0.7f);
  EXPECT_FALSE(m.At(50).hint);
  EXPECT_TRUE(m.At(50).Empty());
}

namespace
{
constexpr const char* KEEP_OPEN =
    "Keep the game window open: Results will be updated in 10 seconds.";

Leaving Gone(LeaveRoom room, bool lost, bool decided = false)
{
  Leaving leaving;
  leaving.room = room;
  leaving.lost = lost;
  leaving.match = true;
  leaving.decided = decided;
  leaving.self = "cy";
  leaving.opponent = "bo";
  return leaving;
}

// "title" or "title|line"; "" with no notice.
std::string Said(const Model& m, double now)
{
  const View v = m.At(now);
  if (!v.notice)
    return "";
  EXPECT_EQ(v.notice->seconds, -1);
  return v.notice->line.empty() ? v.notice->title : v.notice->title + "|" + v.notice->line;
}
}

TEST(OrcaSetEndLeave, ALostConnectionCountsAt30And20And10ThenTheVerdictWithBothRatings)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 1000);
  EXPECT_EQ(Said(m, 1000), "bo left and has 30 seconds to reconnect!");
  EXPECT_EQ(Said(m, 5999), "bo left and has 30 seconds to reconnect!");
  EXPECT_EQ(Said(m, 6000), "");
  EXPECT_TRUE(m.At(8000).hides_waiting);
  EXPECT_EQ(Said(m, 10999), "");
  EXPECT_EQ(Said(m, 11000), "bo has 20 seconds left.");
  EXPECT_EQ(Said(m, 15999), "bo has 20 seconds left.");
  EXPECT_EQ(Said(m, 16000), "");
  EXPECT_EQ(Said(m, 21000), "bo has 10 seconds left.");
  EXPECT_EQ(Said(m, 26000), "");
  EXPECT_EQ(Said(m, 31000), "");
  // The game's other words for it stay away.
  m.Stall(5000, 12000);
  m.OpponentLeft(12000);
  m.OpponentDropped(12000);
  EXPECT_EQ(Said(m, 12000), "bo has 20 seconds left.");
  EXPECT_EQ(Said(m, 17000), "");
  EXPECT_FALSE(m.CoversLeave(999));
  EXPECT_TRUE(m.CoversLeave(31000));

  m.SetVerdict(Outcome::Won, true, 1, 0, 1532, 1549, 1532, 31100, 1506, 1489);
  EXPECT_EQ(Said(m, 31100), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
  EXPECT_EQ(m.At(31100).notice->tone, Tone::Win);
  for (double t = 31100; t < 60000; t += 100)
    EXPECT_FALSE(m.At(t).panel) << t;
  EXPECT_EQ(Said(m, 31100 + Model::LEAVE_RESULT_MS), "");
  EXPECT_FALSE(m.At(60000).hides_waiting);
}

TEST(OrcaSetEndLeave, WithLessTimeLeftTheRealNumberIsSaid)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  Leaving leaving = Gone(LeaveRoom::Ranked, true);
  leaving.wait_ms = 23400;
  m.PeerLeft(leaving, 0);
  EXPECT_EQ(Said(m, 0), "bo left and has 24 seconds to reconnect!");
  EXPECT_EQ(Said(m, 3400), "bo has 20 seconds left.");
  EXPECT_EQ(Said(m, 13400), "bo has 10 seconds left.");

  Model n;
  n.MatchBegan(true, "bo", 0);
  leaving.wait_ms = 15000;
  n.PeerLeft(leaving, 0);
  EXPECT_EQ(Said(n, 0), "bo left and has 15 seconds to reconnect!");
  EXPECT_EQ(Said(n, 5000), "bo has 10 seconds left.");
}

TEST(OrcaSetEndLeave, ComingBackStopsTheMessagesAtOnce)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 0);
  m.OpponentBack(3000);
  for (double t = 3000; t < 60000; t += 250)
    EXPECT_TRUE(m.At(t).Empty()) << t;
  EXPECT_FALSE(m.CoversLeave(3000));
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 70000);
  EXPECT_EQ(Said(m, 70000), "bo left and has 30 seconds to reconnect!");

  Model friends;
  friends.FriendsGameBegan(0);
  friends.PeerLeft(Gone(LeaveRoom::Friends, true), 1000);
  friends.OpponentBack(25000);
  EXPECT_TRUE(friends.At(31500).Empty());
  friends.FriendsGameOver(Outcome::Lost, 40000);
  friends.PeerLeft(Gone(LeaveRoom::Friends, false), 41000);
  EXPECT_EQ(Said(friends, 41500), "bo left.");
  EXPECT_EQ(Said(friends, 41000 + Model::LEFT_ALONE_MS), "bo defeated cy!");
}

TEST(OrcaSetEndLeave, LeavingAnUndecidedSetWaitsForTheVerdict)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, false), 1000);
  EXPECT_EQ(Said(m, 1000), "bo left.");
  EXPECT_EQ(Said(m, 1000 + Model::WITH_LEAVE_MS), std::string("bo left.|") + KEEP_OPEN);
  EXPECT_EQ(Said(m, 5999), std::string("bo left.|") + KEEP_OPEN);
  EXPECT_EQ(Said(m, 6000), "Results will be updated in 5 seconds.");
  EXPECT_EQ(Said(m, 10999), "Results will be updated in 5 seconds.");
  EXPECT_EQ(Said(m, 11000), "");
  EXPECT_TRUE(m.At(11000).hides_waiting);
  // The same leave told again (the roster, after the message) starts nothing anew.
  m.PeerLeft(Gone(LeaveRoom::Ranked, false), 7000);
  EXPECT_EQ(Said(m, 7000), "Results will be updated in 5 seconds.");
  // The verdict, also sooner.
  m.SetVerdict(Outcome::Won, true, 1, 0, 1532, 1549, 1532, 7100, 1506, 1489);
  EXPECT_EQ(Said(m, 7100), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
  m.SetOver(7100);
  m.NoVerdict(7200);
  EXPECT_EQ(Said(m, 9000), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
}

TEST(OrcaSetEndLeave, WithTheResultInOnlyTheLeaveIsSaidThenTheResult)
{
  // The verdict comes with the leave.
  Model with;
  with.MatchBegan(true, "bo", 0);
  with.PeerLeft(Gone(LeaveRoom::Ranked, false), 1000);
  with.SetVerdict(Outcome::Won, false, 2, 0, 1532, 1549, 1532, 1050, 1506, 1489);
  for (double t = 1000; t < 1000 + Model::LEFT_ALONE_MS; t += 100)
    EXPECT_EQ(Said(with, t), "bo left.") << t;
  EXPECT_EQ(Said(with, 1000 + Model::LEFT_ALONE_MS),
            "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");

  // Decided at game set, the verdict on its way: the block's panel stays away.
  Model game_set;
  game_set.MatchBegan(true, "bo", 0);
  game_set.PeerLeft(Gone(LeaveRoom::Ranked, false, true), 1000);
  EXPECT_EQ(Said(game_set, 2000), "bo left.");
  EXPECT_EQ(Said(game_set, 7000), "");
  game_set.BlockSetOver(9, true, 2, 1, 1532, 7500);
  EXPECT_FALSE(game_set.At(7500).panel);
  game_set.SetVerdict(Outcome::Won, false, 2, 1, 1532, 1549, 1532, 8000, 1506, 1489);
  EXPECT_EQ(Said(game_set, 8000), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
  EXPECT_FALSE(game_set.At(8000).panel);

  // After the set, on the results screen: also when the connection went.
  for (const bool lost : {false, true})
  {
    Model after;
    after.MatchBegan(true, "bo", 0);
    after.BlockSetOver(9, true, 2, 1, 1532, 1000);
    after.SetVerdict(Outcome::Won, false, 2, 1, 1532, 1549, 1532, 1500, 1506, 1489);
    after.SetOver(1500);
    ASSERT_TRUE(after.At(2000).panel);
    EXPECT_EQ(Said(after, 2000), "");
    after.PeerLeft(Gone(LeaveRoom::Ranked, lost, true), 3000);
    after.OpponentLeftAfterSet(3000);
    EXPECT_EQ(Said(after, 3000), "bo left.");
    EXPECT_TRUE(after.At(3000).panel);
    const double result = 3000 + Model::LEFT_ALONE_MS;
    EXPECT_EQ(Said(after, result), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
    EXPECT_FALSE(after.At(result).panel);
    EXPECT_TRUE(after.At(result + Model::LEAVE_RESULT_MS).Empty());
  }
}

TEST(OrcaSetEndLeave, TheOneWhoLeftCanBeTheWinner)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, false, true), 0);
  m.SetVerdict(Outcome::Lost, false, 1, 2, 1532, 1517, 1532, 100, 1506, 1521);
  EXPECT_EQ(Said(m, Model::LEFT_ALONE_MS), "bo defeated cy!|bo 1506 -> 1521\ncy 1532 -> 1517");
  EXPECT_EQ(m.At(Model::LEFT_ALONE_MS).notice->tone, Tone::Loss);
}

TEST(OrcaSetEndLeave, WithoutBothRatingsNoneIsShown)
{
  const auto said = [](int before, int after, int their_before, int their_after, bool rated) {
    Model m;
    m.MatchBegan(true, "bo", 0);
    m.PeerLeft(Gone(LeaveRoom::Ranked, false), 0);
    m.BlockSetOver(1, true, 2, 0, before, 500, rated);
    m.SetVerdict(Outcome::Won, true, 2, 0, before, after, 1532, 9000, their_before, their_after);
    return Said(m, 9000);
  };
  EXPECT_EQ(said(1532, 1549, 1506, 1489, true), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
  EXPECT_EQ(said(-1, -1, -1, -1, true), "cy defeated bo!");
  EXPECT_EQ(said(1532, 1549, -1, -1, true), "cy defeated bo!");
  EXPECT_EQ(said(1532, 1549, 1506, 1489, false), "cy defeated bo!");
  EXPECT_EQ(said(1532, 1532, 1506, 1506, true), "cy defeated bo!");
}

TEST(OrcaSetEndLeave, AVoidSetIsNoContestAndNoVerdictIsNoResult)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 0);
  m.SetVerdict(Outcome::Void, false, 0, 0, -1, -1, 1532, 30100);
  EXPECT_EQ(Said(m, 30100), "No contest|This set doesn't count");
  EXPECT_FALSE(m.At(30100).panel);
  EXPECT_TRUE(m.At(30100 + Model::NOTICE_MS).Empty());

  Model with;
  with.MatchBegan(true, "bo", 0);
  with.PeerLeft(Gone(LeaveRoom::Ranked, false), 0);
  with.SetVerdict(Outcome::Void, false, 0, 0, -1, -1, 1532, 50);
  EXPECT_EQ(Said(with, 1000), "bo left.");
  EXPECT_EQ(Said(with, Model::LEFT_ALONE_MS), "No contest|This set doesn't count");

  Model none;
  none.MatchBegan(true, "bo", 0);
  none.PeerLeft(Gone(LeaveRoom::Ranked, false), 0);
  none.NoVerdict(6000);
  EXPECT_TRUE(none.At(6000).Empty());
  EXPECT_TRUE(none.At(60000).Empty());

  // The room's match hadn't begun.
  Model early;
  Leaving leaving = Gone(LeaveRoom::Ranked, false);
  leaving.match = false;
  early.PeerLeft(leaving, 0);
  EXPECT_EQ(Said(early, 1000), "bo left.");
  EXPECT_TRUE(early.At(Model::LEAVE_SHOW_MS).Empty());
  EXPECT_TRUE(early.At(20000).Empty());
}

TEST(OrcaSetEndLeave, CasualHasTheVerdictWithoutRatings)
{
  Model m;
  m.MatchBegan(false, "bo", 0);
  m.PeerLeft(Gone(LeaveRoom::Casual, false), 0);
  m.CasualOpponentLeft(0);
  EXPECT_EQ(Said(m, 1000), std::string("bo left.|") + KEEP_OPEN);
  EXPECT_EQ(Said(m, 12000), "");
  m.CasualGame(Outcome::Won, 1, 0, 12000);
  EXPECT_EQ(Said(m, 12000), "cy defeated bo!");
  EXPECT_FALSE(m.At(12000).panel);
}

TEST(OrcaSetEndLeave, AFriendsGameIsWonByWhoStaysUnlessItWasDecided)
{
  for (const bool lost : {false, true})
  {
    const double wait = lost ? Model::LOST_WAIT_MS : Model::LEFT_WAIT_MS;
    Model m;
    m.FriendsGameBegan(0);
    m.PeerLeft(Gone(LeaveRoom::Friends, lost), 1000);
    EXPECT_EQ(Said(m, 2000), lost ? "bo left and has 30 seconds to reconnect!" :
                                    std::string("bo left.|") + KEEP_OPEN);
    // What the game decides with nobody there is no result.
    m.FriendsGameOver(Outcome::Lost, 5000);
    m.FriendsNoGame();
    EXPECT_NE(Said(m, 999 + wait), "cy defeated bo!");
    EXPECT_EQ(Said(m, 1000 + wait), "cy defeated bo!");
    EXPECT_TRUE(m.At(1000 + wait + Model::LEAVE_RESULT_MS).Empty());

    // Decided on the last frames before the leave.
    Model late;
    late.FriendsGameBegan(0);
    late.PeerLeft(Gone(LeaveRoom::Friends, lost), 1000);
    late.FriendsGameOver(Outcome::Lost, 2500);
    EXPECT_EQ(Said(late, 2500), "bo defeated cy!");

    // Decided before it.
    Model over;
    over.FriendsGameBegan(0);
    over.FriendsGameOver(Outcome::Won, 500);
    over.PeerLeft(Gone(LeaveRoom::Friends, lost), 1000);
    EXPECT_EQ(Said(over, 2000), "bo left.");
    EXPECT_EQ(Said(over, 1000 + Model::LEFT_ALONE_MS), "cy defeated bo!");

    // A draw has no winner.
    Model draw;
    draw.FriendsGameBegan(0);
    draw.FriendsGameOver(Outcome::Draw, 500);
    draw.PeerLeft(Gone(LeaveRoom::Friends, lost), 1000);
    EXPECT_EQ(Said(draw, 2000), "bo left.");
    EXPECT_TRUE(draw.At(1000 + Model::LEFT_ALONE_MS).Empty());
  }
}

TEST(OrcaSetEndLeave, WithNoFriendsGameThereIsNoResult)
{
  Model none;
  none.PeerLeft(Gone(LeaveRoom::Friends, false), 0);
  EXPECT_EQ(Said(none, 1000), "bo left.");
  EXPECT_TRUE(none.At(6000).Empty());
  EXPECT_TRUE(none.At(11000).Empty());

  Model lost;
  lost.PeerLeft(Gone(LeaveRoom::Friends, true), 0);
  EXPECT_EQ(Said(lost, 0), "bo left and has 30 seconds to reconnect!");
  EXPECT_EQ(Said(lost, 20000), "bo has 10 seconds left.");
  EXPECT_TRUE(lost.At(30100).Empty());

  // Back on the menus the last game is old; a ranked set before this room is no result here.
  Model menus;
  menus.FriendsGameBegan(0);
  menus.FriendsGameOver(Outcome::Won, 100);
  menus.FriendsNoGame();
  menus.PeerLeft(Gone(LeaveRoom::Friends, false), 1000);
  EXPECT_EQ(Said(menus, 2000), "bo left.");
  EXPECT_TRUE(menus.At(12000).Empty());
  Model ranked;
  ranked.MatchBegan(true, "ann", 0);
  ranked.SetVerdict(Outcome::Won, false, 2, 0, 1532, 1549, 1532, 100, 1506, 1489);
  ranked.PeerLeft(Gone(LeaveRoom::Friends, false), 60000);
  EXPECT_EQ(Said(ranked, 61000), "bo left.");
  EXPECT_TRUE(ranked.At(71000).Empty());

  // The next player's arrival ends the last one's messages.
  Model next;
  next.FriendsGameBegan(0);
  next.PeerLeft(Gone(LeaveRoom::Friends, false), 1000);
  next.PeerArrived(4000);
  EXPECT_TRUE(next.At(4000).Empty());
  EXPECT_TRUE(next.At(11000).Empty());
}

TEST(OrcaSetEndLeave, ALostConnectionThatBecomesALeavePromisesNoMoreTime)
{
  Model m;
  m.FriendsGameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Friends, true), 1000);
  // Decided with nobody there: no result, also not once they have left for good.
  m.FriendsGameOver(Outcome::Lost, 5000);
  m.PeerLeft(Gone(LeaveRoom::Friends, false), 6000);
  EXPECT_EQ(Said(m, 7000), std::string("bo left.|") + KEEP_OPEN);
  m.FriendsGameOver(Outcome::Lost, 7000);
  EXPECT_EQ(Said(m, 11000), "Results will be updated in 5 seconds.");
  EXPECT_EQ(Said(m, 16000), "cy defeated bo!");
  // With the result shown, their leave is no news.
  m.PeerLeft(Gone(LeaveRoom::Friends, false), 17000);
  EXPECT_EQ(Said(m, 17000), "cy defeated bo!");

  Model late;
  late.FriendsGameBegan(0);
  late.PeerLeft(Gone(LeaveRoom::Friends, true), 0);
  late.PeerLeft(Gone(LeaveRoom::Friends, false), 31000);
  EXPECT_EQ(Said(late, 31000), "cy defeated bo!");

  Model menus;
  menus.PeerLeft(Gone(LeaveRoom::Friends, true), 0);
  menus.PeerLeft(Gone(LeaveRoom::Friends, false), 5000);
  EXPECT_EQ(Said(menus, 6000), "bo left.");
  EXPECT_TRUE(menus.At(20000).Empty());
}

TEST(OrcaSetEndLeave, ThisPlayerLeavingTooEndsTheWaitButNotAResult)
{
  for (const bool lost : {false, true})
  {
    Model m;
    m.FriendsGameBegan(0);
    m.PeerLeft(Gone(LeaveRoom::Friends, lost), 1000);
    m.SelfLeftRoom(4000);
    for (double t = 4000; t < 60000; t += 250)
      EXPECT_TRUE(m.At(t).Empty()) << t;
  }
  Model over;
  over.FriendsGameBegan(0);
  over.FriendsGameOver(Outcome::Won, 500);
  over.PeerLeft(Gone(LeaveRoom::Friends, false), 1000);
  over.SelfLeftRoom(2000);
  EXPECT_EQ(Said(over, 1000 + Model::LEFT_ALONE_MS), "cy defeated bo!");
}

namespace
{
std::vector<std::string> s_chat_lines;
bool s_chat_listening = false;

// "Leave messages in the chat" on, with a launcher that takes the lines or not.
struct LeaveChat
{
  explicit LeaveChat(bool listening)
  {
    s_chat_lines.clear();
    s_chat_listening = listening;
    SetLeaveChatSinkForTest([](const std::string& text) {
      if (s_chat_listening)
        s_chat_lines.push_back(text);
      return s_chat_listening;
    });
    SetLeaveInChat(true);
  }
  ~LeaveChat()
  {
    SetLeaveInChat(false);
    SetLeaveChatSinkForTest(nullptr);
  }
};
}

TEST(OrcaSetEndLeaveChat, WithNoLauncherTheOverlayIsAsBefore)
{
  EXPECT_FALSE(LeaveInChat());
  LeaveChat chat(false);
  EXPECT_TRUE(LeaveInChat());
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 1000);
  EXPECT_EQ(Said(m, 1000), "bo left and has 30 seconds to reconnect!");
  EXPECT_EQ(Said(m, 5999), "bo left and has 30 seconds to reconnect!");
  EXPECT_TRUE(m.At(5999).hides_waiting);
  EXPECT_EQ(Said(m, 6000), "");
  EXPECT_TRUE(m.At(8000).hides_waiting);
  EXPECT_EQ(Said(m, 11000), "bo has 20 seconds left.");
  EXPECT_TRUE(s_chat_lines.empty());

  // The real path: no launcher listens to a test.
  SetLeaveChatSinkForTest(nullptr);
  Model real;
  real.MatchBegan(true, "bo", 0);
  real.GameBegan(0);
  real.PeerLeft(Gone(LeaveRoom::Ranked, true), 1000);
  EXPECT_EQ(Said(real, 1000), "bo left and has 30 seconds to reconnect!");
  EXPECT_EQ(Said(real, 5999), "bo left and has 30 seconds to reconnect!");
}

TEST(OrcaSetEndLeaveChat, ALostConnectionIsSaidInTheChatAndOnlyTheResultIsDrawn)
{
  LeaveChat chat(true);
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 1000);
  EXPECT_EQ(Said(m, 1000), "");
  EXPECT_FALSE(m.At(1000).hides_waiting);
  EXPECT_EQ(Said(m, 5999), "");
  EXPECT_FALSE(m.At(8000).hides_waiting);
  ASSERT_EQ(s_chat_lines.size(), 1u);
  EXPECT_EQ(s_chat_lines[0], "bo left and has 30 seconds to reconnect!");
  EXPECT_EQ(Said(m, 11000), "");
  EXPECT_EQ(Said(m, 16000), "");
  EXPECT_EQ(Said(m, 21000), "");
  ASSERT_EQ(s_chat_lines.size(), 3u);
  EXPECT_EQ(s_chat_lines[1], "bo has 20 seconds left.");
  EXPECT_EQ(s_chat_lines[2], "bo has 10 seconds left.");
  EXPECT_TRUE(m.CoversLeave(31000));

  // The result is drawn (it stands for the panel) and said in the chat too.
  m.SetVerdict(Outcome::Won, true, 1, 0, 1532, 1549, 1532, 31100, 1506, 1489);
  EXPECT_EQ(Said(m, 31100), "cy defeated bo!|cy 1532 -> 1549\nbo 1506 -> 1489");
  EXPECT_TRUE(m.At(31100).hides_waiting);
  EXPECT_FALSE(m.At(31100).panel);
  ASSERT_EQ(s_chat_lines.size(), 4u);
  EXPECT_EQ(s_chat_lines[3], "cy defeated bo! cy 1532 -> 1549, bo 1506 -> 1489");
  EXPECT_EQ(Said(m, 31100 + Model::LEAVE_RESULT_MS), "");
  EXPECT_EQ(s_chat_lines.size(), 4u);
}

TEST(OrcaSetEndLeaveChat, ALeaveIsOneLineAndNotTheRoomsAgain)
{
  LeaveChat chat(true);
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, false), 1000);
  EXPECT_EQ(Said(m, 1000), "");
  EXPECT_EQ(Said(m, 1000 + Model::WITH_LEAVE_MS), "");
  EXPECT_EQ(Said(m, 6000), "");
  EXPECT_FALSE(m.At(6000).hides_waiting);
  ASSERT_EQ(s_chat_lines.size(), 3u);
  EXPECT_EQ(s_chat_lines[0], "bo left.");
  EXPECT_EQ(s_chat_lines[1], KEEP_OPEN);
  EXPECT_EQ(s_chat_lines[2], "Results will be updated in 5 seconds.");

  // The room's "peer-left" put "[name] left." in the chat already.
  s_chat_lines.clear();
  Leaving told = Gone(LeaveRoom::Ranked, false);
  told.in_chat = true;
  Model after;
  after.MatchBegan(true, "bo", 0);
  after.GameBegan(0);
  after.PeerLeft(told, 1000);
  EXPECT_EQ(Said(after, 1000), "");
  EXPECT_FALSE(after.At(1000).hides_waiting);
  EXPECT_TRUE(s_chat_lines.empty());
  EXPECT_EQ(Said(after, 1000 + Model::WITH_LEAVE_MS), "");
  ASSERT_EQ(s_chat_lines.size(), 1u);
  EXPECT_EQ(s_chat_lines[0], KEEP_OPEN);
}

TEST(OrcaSetEndLeaveChat, TurnedOffOrNotTakenTheOverlayHasTheNextMessage)
{
  LeaveChat chat(true);
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.GameBegan(0);
  m.PeerLeft(Gone(LeaveRoom::Ranked, true), 1000);
  EXPECT_EQ(Said(m, 1000), "");
  // The launcher is gone: its next line is drawn.
  s_chat_listening = false;
  EXPECT_EQ(Said(m, 11000), "bo has 20 seconds left.");
  EXPECT_TRUE(m.At(11000).hides_waiting);
  s_chat_listening = true;
  EXPECT_EQ(Said(m, 21000), "");
  // Turned off: drawn at once.
  SetLeaveInChat(false);
  EXPECT_EQ(Said(m, 22000), "bo has 10 seconds left.");
  EXPECT_EQ(s_chat_lines.size(), 2u);
}

TEST(OrcaSetEndLeave, WithNobodyLeavingThePanelIsAsBefore)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  m.BlockSetOver(9, false, 1, 2, 1532, 1000);
  m.SetVerdict(Outcome::Lost, false, 1, 2, 1532, 1517, 1532, 1500, 1506, 1521);
  m.SetOver(1500);
  const View v = m.At(3000);
  EXPECT_FALSE(v.notice);
  ASSERT_TRUE(v.panel);
  EXPECT_EQ(v.panel->title, "DEFEAT");
  EXPECT_EQ(v.panel->rating.shown, 1517);
}

class OrcaSetEndDraw : public ::testing::Test
{
protected:
  void SetUp() override
  {
    m_context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.BackendFlags |=
        ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    io.Fonts->AddFontDefault();
  }
  void TearDown() override { ImGui::DestroyContext(m_context); }
  static int Frame(float width, float height, const View& view)
  {
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(width, height);
    io.DeltaTime = 1.0f / 60;
    ImGui::NewFrame();
    Draw(ImGui::GetForegroundDrawList(), height / 100, 0, 0, width, height, view);
    ImGui::Render();
    return ImGui::GetDrawData()->TotalVtxCount;
  }
  ImGuiContext* m_context = nullptr;
};

TEST_F(OrcaSetEndDraw, EveryScreenDrawsWithoutAnImGuiAssert)
{
  Model victory;
  victory.MatchBegan(true, "bo", 0);
  victory.BlockSetOver(1, true, 2, 1, 1532, 0);
  victory.QueueRating(1548, 1500);
  Model forfeit;
  forfeit.MatchBegan(true, "bo", 0);
  forfeit.OpponentLeft(0);
  Model forfeited;
  forfeited.MatchBegan(true, "bo", 0);
  forfeited.SetVerdict(Outcome::Won, true, 1, 0, -1, -1, 1532, 0);
  Model left;
  left.MatchBegan(true, "bo", 0);
  left.SelfLeft(false, 0);
  Model casual;
  casual.MatchBegan(false, "bo", 0);
  casual.CasualGame(Outcome::Lost, 0, 1, 0);
  casual.CasualOpponentLeft(0);
  Model stay;
  stay.MatchBegan(true, "bo", 0);
  stay.BlockSetOver(1, false, 1, 2, 1488, 0);
  stay.SetOver(0);
  stay.OpponentLeftAfterSet(0);
  stay.LeaveHint(true, true, 0.6f);
  Model hint_only;
  hint_only.MatchBegan(true, "bo", 0);
  hint_only.SetOver(0);
  hint_only.LeaveHint(true, false, 0);
  for (const float h : {100.0f, 480.0f, 720.0f, 2160.0f})
  {
    for (double t = 0; t < 6000; t += 125)
    {
      SCOPED_TRACE(testing::Message() << h << " at " << t);
      for (const Model* m : {&victory, &forfeit, &forfeited, &left, &casual, &stay, &hint_only})
      {
        const View view = m->At(t);
        const int vertices = Frame(h * 16 / 9, h, view);
        if (view.Empty())
          EXPECT_EQ(vertices, 0);
        else
          EXPECT_GT(vertices, 0);
      }
    }
  }
  EXPECT_EQ(Frame(1280, 720, View{}), 0);
}

TEST_F(OrcaSetEndDraw, TheMessagesOfALeaveFitThePicture)
{
  Model m;
  m.MatchBegan(true, "bo", 0);
  Leaving leaving = Gone(LeaveRoom::Ranked, false);
  leaving.self = "a name of twenty-two c";
  leaving.opponent = "another name as long 2";
  m.PeerLeft(leaving, 0);
  m.SetVerdict(Outcome::Won, true, 1, 0, 1532, 1549, 1532, 10100, 1506, 1489);
  Model waiting;
  waiting.MatchBegan(true, "bo", 0);
  waiting.PeerLeft(leaving, 0);
  for (const float h : {100.0f, 240.0f, 480.0f, 1080.0f})
  {
    for (const float aspect : {1.0f, 4.0f / 3, 16.0f / 9})
    {
      SCOPED_TRACE(testing::Message() << h << " x " << aspect);
      for (const Model* model : {&waiting, &m})
      {
        const View view = model->At(model == &m ? 12000 : 2000);
        ASSERT_TRUE(view.notice);
        const float w = h * aspect;
        ASSERT_GT(Frame(w, h, view), 0);
        for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
        {
          for (const ImDrawVert& v : list->VtxBuffer)
          {
            EXPECT_GE(v.pos.x, -1.0f);
            EXPECT_LE(v.pos.x, w + 1.0f);
          }
        }
      }
    }
  }
}

TEST(OrcaSetEndPanel, AuthoritativeOutcomeCanWaitForGameReceiptsWithoutAPartialScore)
{
  for (const bool forfeit : {false, true})
  {
    for (const int wins : {0, 2})
    {
      Model m;
      m.MatchBegan(true, "bo", 0);
      m.BlockSetOver(1, true, 1, 0, 1500, 0);
      m.SetVerdict(Outcome::Won, forfeit, -1, -1, -1, -1, 1500, 1000);
      m.BlockSetOver(2, true, 1, 0, 1500, 2000);
      const auto pending = m.At(4000);
      ASSERT_TRUE(pending.panel);
      EXPECT_EQ(pending.panel->out, Outcome::Won);
      EXPECT_EQ(pending.panel->score, "Score pending");
      m.SetVerdict(Outcome::Won, forfeit, wins, 0, -1, -1, 1500, 4100);
      const auto complete = m.At(7000);
      ASSERT_TRUE(complete.panel);
      EXPECT_EQ(complete.panel->score, wins ? "2–0" : "0–0");
    }
  }
}

// ---- The register line: "Register your account to protect your ladder rating!" ----

#include <algorithm>
#include <optional>

#include "Core/Orca/Account/RegisterHint.h"

namespace
{
// What the launcher said of this player, for one test; not known again after it.
struct Account
{
  explicit Account(std::optional<bool> registered) { SetRegistered(registered); }
  ~Account() { SetRegistered(std::nullopt); }
};

// A ranked set won, `before` -> `after`; the new rating comes at 500 and has landed by 1500.
void WinSet(Model* m, int before, int after)
{
  m->MatchBegan(true, "bo", 0);
  m->BlockSetOver(1, true, 2, 1, before, 0);
  m->SetVerdict(Outcome::Won, false, 2, 1, before, after, before, 500);
}

bool HintAt(const Model& m, double now)
{
  const View v = m.At(now);
  return v.panel && v.panel->register_hint;
}
}

TEST(OrcaRegisterHint, TheRuleIsAGuestAt1100OrMoreWithBothKnown)
{
  using Orca::Account::ShowRegisterHint;
  EXPECT_STREQ(Orca::Account::REGISTER_HINT_TEXT,
               "Register your account to protect your ladder rating!");
  EXPECT_EQ(Orca::Account::REGISTER_HINT_RATING, 1100);
  // rating, registered, known
  EXPECT_TRUE(ShowRegisterHint(1100, false, true));
  EXPECT_TRUE(ShowRegisterHint(1101, false, true));
  EXPECT_TRUE(ShowRegisterHint(2400, false, true));
  EXPECT_FALSE(ShowRegisterHint(1099, false, true));
  EXPECT_FALSE(ShowRegisterHint(1000, false, true));
  EXPECT_FALSE(ShowRegisterHint(0, false, true));
  EXPECT_FALSE(ShowRegisterHint(-1, false, true));
  // A registered player: never.
  EXPECT_FALSE(ShowRegisterHint(1100, true, true));
  EXPECT_FALSE(ShowRegisterHint(2400, true, true));
  // The rating or the account not known (no answer, an old server, no launcher): never.
  EXPECT_FALSE(ShowRegisterHint(1100, false, false));
  EXPECT_FALSE(ShowRegisterHint(2400, false, false));
  EXPECT_FALSE(ShowRegisterHint(1100, true, false));
  static_assert(ShowRegisterHint(1100, false, true) && !ShowRegisterHint(1099, false, true));
}

TEST(OrcaRegisterHint, WhatTheLauncherSaidIsKeptAndNothingSaidIsNotKnown)
{
  EXPECT_FALSE(Registered().has_value());
  {
    const Account guest(false);
    EXPECT_EQ(Registered(), std::optional<bool>(false));
    SetRegistered(true);
    EXPECT_EQ(Registered(), std::optional<bool>(true));
  }
  EXPECT_FALSE(Registered().has_value());
}

TEST(OrcaRegisterHint, AGuestsPanelHasTheLineFromTheNewRatingOnAt1100AndNotAt1099)
{
  const Account guest(false);
  Model at_1100, at_1099, above, lost;
  WinSet(&at_1100, 1085, 1100);
  WinSet(&at_1099, 1084, 1099);
  WinSet(&above, 1090, 1105);
  // A set lost that leaves the guest at 1100 or more: the rating is as much at risk.
  lost.MatchBegan(true, "bo", 0);
  lost.BlockSetOver(1, false, 1, 2, 1130, 0);
  lost.SetVerdict(Outcome::Lost, false, 1, 2, 1130, 1114, 1130, 500);
  // The new rating is not in yet ("Rating updating"): no line.
  EXPECT_FALSE(HintAt(at_1100, 400));
  EXPECT_EQ(at_1100.At(400).panel->rating.phase, Phase::Updating);
  // Counting up to it, and landed on it.
  EXPECT_EQ(at_1100.At(1000).panel->rating.phase, Phase::Counting);
  EXPECT_TRUE(HintAt(at_1100, 1000));
  EXPECT_EQ(at_1100.At(2000).panel->rating.shown, 1100);
  EXPECT_TRUE(HintAt(at_1100, 2000));
  EXPECT_TRUE(HintAt(above, 2000));
  EXPECT_TRUE(HintAt(lost, 2000));
  EXPECT_EQ(at_1099.At(2000).panel->rating.shown, 1099);
  EXPECT_FALSE(HintAt(at_1099, 1000));
  EXPECT_FALSE(HintAt(at_1099, 2000));
  // The line changes nothing else of the panel.
  Panel with = *above.At(2000).panel;
  EXPECT_TRUE(with.show_rating);
  with.register_hint = false;
  {
    const Account registered(true);
    EXPECT_EQ(with, *above.At(2000).panel);
  }
}

TEST(OrcaRegisterHint, ARegisteredPlayerAndAnUnknownOneNeverHaveTheLine)
{
  Model m;
  WinSet(&m, 1090, 1105);
  // Nothing said by a launcher (an old launcher, a game started without one).
  EXPECT_FALSE(HintAt(m, 2000));
  {
    const Account registered(true);
    for (double t = 0; t < 8000; t += 125)
      EXPECT_FALSE(HintAt(m, t)) << t;
  }
  {
    const Account unknown(std::nullopt);
    for (double t = 0; t < 8000; t += 125)
      EXPECT_FALSE(HintAt(m, t)) << t;
  }
}

TEST(OrcaRegisterHint, TheLineGoesWhenTheGuestRegistersWhileItShows)
{
  const Account guest(false);
  Model m;
  WinSet(&m, 1090, 1105);
  EXPECT_TRUE(HintAt(m, 2000));
  SetRegistered(true);  // the launcher's "registered 1"
  ASSERT_TRUE(m.At(2100).panel);
  EXPECT_FALSE(HintAt(m, 2100));
  EXPECT_EQ(m.At(2100).panel->rating.shown, 1105);
}

TEST(OrcaRegisterHint, NoRatingShownNoLine)
{
  const Account guest(false);
  // A casual game: no rating.
  Model casual;
  casual.MatchBegan(false, "bo", 0);
  casual.CasualGame(Outcome::Won, 1, 0, 0);
  ASSERT_TRUE(casual.At(1000).panel);
  EXPECT_FALSE(casual.At(1000).panel->show_rating);
  EXPECT_FALSE(HintAt(casual, 1000));
  // The server does not answer: the old rating waits ("Rating updating"), then goes.
  Model silent;
  silent.MatchBegan(true, "bo", 0);
  silent.BlockSetOver(1, true, 2, 1, 1500, 0);
  for (double t = 0; t < 12000; t += 125)
    EXPECT_FALSE(HintAt(silent, t)) << t;
  EXPECT_EQ(silent.At(5000).panel->rating.shown, 1500);
  // The verdict comes without ratings.
  silent.SetVerdict(Outcome::Won, false, 2, 1, -1, -1, 1500, 600);
  EXPECT_FALSE(HintAt(silent, 2000));
  // A tournament set: not rated.
  Model cup;
  cup.MatchBegan(true, "bo", 0);
  cup.BlockSetOver(1, true, 2, 1, 1500, 0, false);
  ASSERT_TRUE(cup.At(1000).panel);
  EXPECT_FALSE(cup.At(1000).panel->show_rating);
  EXPECT_FALSE(HintAt(cup, 1000));
}

TEST(OrcaRegisterHint, TheResultAfterALeaveHasTheLineUnderTheRatingsAndTheChatHasNot)
{
  const std::string hint = std::string("\n") + Orca::Account::REGISTER_HINT_TEXT;
  const auto left = [](Model* m, int before, int after) {
    m->MatchBegan(true, "bo", 0);
    m->PeerLeft(Gone(LeaveRoom::Ranked, false), 0);
    m->SetVerdict(Outcome::Won, true, 1, 0, before, after, before, 10100, 1110, 1095);
  };
  Model m, low;
  left(&m, 1090, 1105);
  left(&low, 1080, 1095);
  const std::string plain = "cy defeated bo!|cy 1090 -> 1105\nbo 1110 -> 1095";
  EXPECT_EQ(Said(m, 12000), plain);  // not known
  {
    const Account guest(false);
    EXPECT_EQ(Said(m, 12000), plain + hint);
    EXPECT_EQ(Said(low, 12000), "cy defeated bo!|cy 1080 -> 1095\nbo 1110 -> 1095");
    SetRegistered(true);
    EXPECT_EQ(Said(m, 12000), plain);
  }
  // The launcher's chat gets the result without the line.
  const Account guest(false);
  LeaveChat chat(true);
  Model told;
  left(&told, 1090, 1105);
  EXPECT_EQ(Said(told, 12000), plain + hint);
  ASSERT_FALSE(s_chat_lines.empty());
  for (const std::string& line : s_chat_lines)
    EXPECT_EQ(line.find("Register"), std::string::npos) << line;
}

TEST_F(OrcaSetEndDraw, TheRegisterLineIsUnderTheRatingInsideThePictureAt4To3AndWide)
{
  Model m;
  WinSet(&m, 1090, 1105);
  struct Box
  {
    float left = 1e9f, top = 1e9f, right = -1e9f, bottom = -1e9f;
    int vertices = 0;
  };
  const auto draw = [&](float w, float h, double now) {
    Box box;
    box.vertices = Frame(w, h, m.At(now));
    for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
    {
      for (const ImDrawVert& v : list->VtxBuffer)
      {
        box.left = std::min(box.left, v.pos.x);
        box.right = std::max(box.right, v.pos.x);
        box.top = std::min(box.top, v.pos.y);
        box.bottom = std::max(box.bottom, v.pos.y);
      }
    }
    return box;
  };
  for (const float h : {100.0f, 240.0f, 480.0f, 720.0f, 1080.0f})
  {
    for (const float aspect : {1.0f, 4.0f / 3, 16.0f / 9})
    {
      SCOPED_TRACE(testing::Message() << h << " x " << aspect);
      const float w = h * aspect;
      // The count (1000) and the landed rating (3000: its pop is over).
      for (const double now : {1000.0, 3000.0})
      {
        Box without, with;
        {
          const Account registered(true);
          ASSERT_FALSE(m.At(now).panel->register_hint);
          without = draw(w, h, now);
        }
        {
          const Account guest(false);
          ASSERT_TRUE(m.At(now).panel->register_hint);
          with = draw(w, h, now);
        }
        // More is drawn, all of it inside the picture.
        EXPECT_GT(with.vertices, without.vertices);
        EXPECT_GE(with.left, -1.0f);
        EXPECT_LE(with.right, w + 1.0f);
        EXPECT_GE(with.top, -1.0f);
        EXPECT_LE(with.bottom, h + 1.0f);
        // The panel begins where it began (title, score and rating keep their places: they are
        // laid out from the top) and grows down by the line; it stays above the "Hold B" hint.
        // (To a hundredth of a pixel: the plate's corner arcs are computed from its centre.)
        EXPECT_NEAR(with.top, without.top, 0.01f);
        EXPECT_GT(with.bottom, without.bottom + 0.02f * h);
        EXPECT_LT(with.bottom, 0.88f * h);
      }
    }
  }
}
