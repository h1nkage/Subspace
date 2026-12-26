// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/Results.h"
#include "Core/Orca/Games/Brawl/Rulesets.h"
#include "Core/Orca/Games/Brawl/SetBlock.h"

using namespace Orca::UX;
using SetBlock::GameRecord;
using SetBlock::How;
using SetBlock::Mode;
using SetBlock::NO_PORT;
using SetBlock::Ruleset;
using SetBlock::SetState;
using Scene = Reading::Scene;

namespace
{
class FakeMemory final : public GuestMemory
{
public:
  bool Valid(u32 a) const override { return bytes.contains(a); }
  u8 Read8(u32 a) const override { return bytes.at(a); }
  u16 Read16(u32 a) const override { return static_cast<u16>(Read8(a) << 8 | Read8(a + 1)); }
  u32 Read32(u32 a) const override { return u32(Read16(a)) << 16 | Read16(a + 2); }
  void Write8(u32 a, u8 v) override
  {
    bytes[a] = v;
    ++writes;
  }
  void Write16(u32 a, u16 v) override
  {
    Write8(a, static_cast<u8>(v >> 8));
    Write8(a + 1, static_cast<u8>(v));
  }
  void Write32(u32 a, u32 v) override
  {
    Write16(a, static_cast<u16>(v >> 16));
    Write16(a + 2, static_cast<u16>(v));
  }
  std::map<u32, u8> bytes;
  int writes = 0;
};

FakeMemory Block()
{
  FakeMemory m;
  for (u32 i = 0; i < SetBlock::SIZE; ++i)
    m.bytes[SetBlock::BASE + i] = static_cast<u8>(0x3A + i * 7);
  return m;
}

ResultBlock Result(int place0, int place1, int stocks0 = 1, int stocks1 = 0, int character0 = 0,
                   int character1 = 3)
{
  ResultBlock b;
  b.mode = 1;
  b.stage = 2;
  b.end = 1;
  b.decision = 2;
  b.ports[0] = {true, true, character0, stocks0, place0};
  b.ports[1] = {true, true, character1, stocks1, place1};
  return b;
}

RankedSet::Facts At(Scene scene)
{
  RankedSet::Facts f;
  f.scene = scene;
  return f;
}

SetState Play(SetState s, Ruleset ruleset, u32 start, const ResultBlock& result,
              const std::vector<RankedSet::Live>& live = {}, bool sudden = false)
{
  s = RankedSet::Step(s, ruleset, At(Scene::Other), start - 2);
  s = RankedSet::Step(s, ruleset, At(Scene::Between), start - 1);
  u32 frame = start;
  s = RankedSet::Step(s, ruleset, At(Scene::Fight), frame++);
  for (const RankedSet::Live& l : live)
  {
    RankedSet::Facts f = At(Scene::Fight);
    f.live = l;
    f.live_read = true;
    s = RankedSet::Step(s, ruleset, f, frame++);
  }
  s = RankedSet::Step(s, ruleset, At(Scene::Between), frame++);
  if (sudden)
  {
    s = RankedSet::Step(s, ruleset, At(Scene::Fight), frame++);
    s = RankedSet::Step(s, ruleset, At(Scene::Between), frame++);
  }
  RankedSet::Facts results = At(Scene::Results);
  results.block = result;
  results.decision = static_cast<u8>(result.decision);
  s = RankedSet::Step(s, ruleset, results, frame++);
  s = RankedSet::Step(s, ruleset, results, frame++);
  return s;
}

RankedSet::Live LiveAt(bool time_up, u8 stocks0, u8 stocks1, u16 percent0, u16 percent1,
                       bool ledge0 = false, bool ledge1 = false)
{
  RankedSet::Live l;
  l.valid = true;
  l.time_up = time_up;
  l.stocks = {stocks0, stocks1};
  l.percent = {percent0, percent1};
  l.on_ledge = {ledge0, ledge1};
  return l;
}

std::vector<RankedSet::Live> Grabs(int port, int grabs)
{
  std::vector<RankedSet::Live> out;
  for (int i = 0; i < grabs; ++i)
  {
    out.push_back(LiveAt(false, 3, 3, 0, 0, port == 0, port == 1));
    out.push_back(LiveAt(false, 3, 3, 0, 0));
  }
  return out;
}
}

TEST(OrcaSetBlock, HeaderRoundTripsAndStartsAFreshSet)
{
  FakeMemory m = Block();
  EXPECT_FALSE(SetBlock::ReadHeader(m));
  EXPECT_GT(SetBlock::WriteHeader(m, {Mode::Ranked, Ruleset::Brawl}), 0);
  ASSERT_TRUE(SetBlock::ReadHeader(m));
  EXPECT_EQ(*SetBlock::ReadHeader(m), (SetBlock::Header{Mode::Ranked, Ruleset::Brawl}));
  EXPECT_EQ(SetBlock::ReadSet(m), SetState{});
  SetState s;
  s.games = 1;
  s.wins = {1, 0};
  SetBlock::WriteSet(m, s);
  EXPECT_EQ(SetBlock::WriteHeader(m, {Mode::Ranked, Ruleset::Brawl}), 0);
  EXPECT_EQ(SetBlock::ReadSet(m), s);
  EXPECT_GT(SetBlock::WriteHeader(m, {Mode::Casual, Ruleset::Brawl}), 0);
  EXPECT_EQ(SetBlock::ReadSet(m), SetState{});
  // Only the length differs: still a fresh set.
  EXPECT_GT(SetBlock::WriteHeader(m, {Mode::Ranked, Ruleset::Brawl}), 0);
  SetBlock::WriteSet(m, s);
  const SetBlock::Header five{Mode::Ranked, Ruleset::Brawl, true};
  EXPECT_GT(SetBlock::WriteHeader(m, five), 0);
  ASSERT_TRUE(SetBlock::ReadHeader(m));
  EXPECT_EQ(*SetBlock::ReadHeader(m), five);
  EXPECT_EQ(SetBlock::ReadSet(m), SetState{});
  EXPECT_EQ(SetBlock::WriteHeader(m, five), 0);
  EXPECT_GT(SetBlock::Clear(m), 0);
  EXPECT_FALSE(SetBlock::ReadHeader(m));
  EXPECT_EQ(SetBlock::Clear(m), 0);
}

TEST(OrcaSetBlock, SetRoundTripsAndWritesOnlyWhatChanged)
{
  FakeMemory m = Block();
  SetBlock::WriteHeader(m, {Mode::Ranked, Ruleset::Brawl});
  SetState s;
  s.games = 3;
  s.wins = {2, 1};
  s.done = 1;
  s.winner = 0;
  s.last_winner = 0;
  s.fight_start = 0x12345678;
  s.snap_percent = {123, 456};
  s.ledge = {36, 2};
  s.records[0] = {100, 0, How::Results, 2, false, false, {0, 3}, {1, 0}, {0, 0}};
  s.records[1] = {200, 1, How::Percent, 0x1F, true, true, {0x16, 3}, {1, 1}, {21, 4}};
  EXPECT_GT(SetBlock::WriteSet(m, s), 0);
  EXPECT_EQ(SetBlock::ReadSet(m), s);
  m.writes = 0;
  EXPECT_EQ(SetBlock::WriteSet(m, s), 0);
  EXPECT_EQ(m.writes, 0);
  EXPECT_EQ(s.StagesWonBy(0), u64(1) << 2);
  EXPECT_EQ(s.StagesWonBy(1), u64(1) << 0x1F);
  for (const auto& [a, v] : m.bytes)
    EXPECT_TRUE(a >= SetBlock::BASE && a < SetBlock::BASE + SetBlock::SIZE);
}

TEST(OrcaRankedSet, BestOfThree)
{
  SetState s;
  s = Play(s, Ruleset::Brawl, 1000, Result(0, 1));
  EXPECT_EQ(s.games, 1);
  EXPECT_EQ(s.wins, (std::array<u8, 2>{1, 0}));
  EXPECT_EQ(s.last_winner, 0);
  EXPECT_EQ(s.records[0].start, 1000u);
  EXPECT_EQ(s.records[0].winner, 0);
  EXPECT_EQ(s.records[0].how, How::Results);
  EXPECT_EQ(s.GameNumber(), 2);
  EXPECT_FALSE(s.done);
  s = Play(s, Ruleset::Brawl, 5000, Result(1, 0, 0, 2));
  EXPECT_EQ(s.wins, (std::array<u8, 2>{1, 1}));
  EXPECT_EQ(s.last_winner, 1);
  EXPECT_EQ(s.StagesWonBy(1), u64(1) << 2);
  s = Play(s, Ruleset::Brawl, 9000, Result(1, 0, 0, 1));
  EXPECT_EQ(s.done, 1);
  EXPECT_EQ(s.winner, 1);
  EXPECT_EQ(s.games, 3);
  const SetState after = Play(s, Ruleset::Brawl, 13000, Result(0, 1));
  EXPECT_EQ(after.games, 3);
  EXPECT_FALSE(after.fight);
}

ResultBlock OnPorts(const ResultBlock& two, int low, int high)
{
  ResultBlock b = two;
  b.ports = {};
  b.ports[static_cast<std::size_t>(low)] = two.ports[0];
  b.ports[static_cast<std::size_t>(high)] = two.ports[1];
  return b;
}

TEST(OrcaRankedSet, AnyTwoPortsCountLowerPortFirst)
{
  for (const auto& [low, high] : std::array<std::pair<int, int>, 6>{
           {{0, 1}, {0, 2}, {0, 3}, {1, 2}, {1, 3}, {2, 3}}})
  {
    const ResultBlock first = OnPorts(Result(0, 1), low, high);
    EXPECT_EQ(RankedSet::SidePorts(first), (std::array<int, 2>{low, high}));
    SetState s;
    s = Play(s, Ruleset::Brawl, 1000, first);
    EXPECT_EQ(s.games, 1);
    EXPECT_EQ(s.wins, (std::array<u8, 2>{1, 0}));
    s = Play(s, Ruleset::Brawl, 5000, OnPorts(Result(1, 0, 0, 2), low, high));
    EXPECT_EQ(s.wins, (std::array<u8, 2>{1, 1}));
    EXPECT_EQ(s.records[1].winner, 1);
  }
}

TEST(OrcaRankedSet, ThreePlayersAreNotCounted)
{
  ResultBlock three = Result(0, 1);
  three.ports[3] = three.ports[1];
  EXPECT_FALSE(RankedSet::SidePorts(three).has_value());
  SetState s;
  s = Play(s, Ruleset::Brawl, 1000, three);
  EXPECT_EQ(s.games, 0);
}

TEST(OrcaRankedSet, VoidGamesAreNotRecorded)
{
  SetState s;
  ResultBlock cpu = Result(0, 1);
  cpu.ports[1].human = false;
  s = Play(s, Ruleset::Brawl, 1000, cpu);
  EXPECT_EQ(s.games, 0);
  ResultBlock quit = Result(0, 1);
  quit.end = 2;
  quit.decision = 9;
  s = Play(s, Ruleset::Brawl, 2000, quit);
  EXPECT_EQ(s.games, 0);
  s = RankedSet::Step(s, Ruleset::Brawl, At(Scene::Fight), 3000);
  EXPECT_TRUE(s.fight);
  s = RankedSet::Step(s, Ruleset::Brawl, At(Scene::Other), 3001);
  EXPECT_FALSE(s.fight);
  EXPECT_EQ(s.games, 0);
}

TEST(OrcaRankedSet, BrawlTimeOutLedgeLimitThenStocksThenPercent)
{
  std::vector<RankedSet::Live> live = Grabs(0, 31);
  live.push_back(LiveAt(true, 3, 2, 10, 20));
  SetState s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 3, 2), live);
  EXPECT_EQ(s.records[0].ledge, (std::array<u8, 2>{31, 0}));
  EXPECT_EQ(s.records[0].winner, 1);
  EXPECT_EQ(s.records[0].how, How::Ledge);
  EXPECT_TRUE(s.records[0].timeout);
  live = Grabs(0, 30);
  live.push_back(LiveAt(true, 3, 2, 10, 20));
  s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 3, 2), live);
  EXPECT_EQ(s.records[0].winner, 0);
  EXPECT_EQ(s.records[0].how, How::Stocks);
  live = Grabs(0, 21);
  live.push_back(LiveAt(true, 3, 2, 10, 20));
  s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 3, 2, static_cast<u8>(Rulesets::Brawl2025().meta_knight)), live);
  EXPECT_EQ(s.records[0].how, How::Ledge);
  EXPECT_EQ(s.records[0].winner, 1);
  live = Grabs(0, 20);
  live.push_back(LiveAt(true, 3, 2, 10, 20));
  s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 3, 2, 0x18), live);
  EXPECT_EQ(s.records[0].how, How::Stocks);
  EXPECT_EQ(s.records[0].winner, 0);
  live = Grabs(0, 40);
  for (const auto& l : Grabs(1, 40))
    live.push_back(l);
  live.push_back(LiveAt(true, 2, 3, 10, 20));
  s = Play({}, Ruleset::Brawl, 1000, Result(1, 0, 2, 3), live);
  EXPECT_EQ(s.records[0].how, How::Stocks);
  EXPECT_EQ(s.records[0].winner, 1);
  live = {LiveAt(false, 2, 2, 10, 20), LiveAt(true, 2, 2, 88, 40)};
  s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), live, true);
  EXPECT_EQ(s.records[0].how, How::Percent);
  EXPECT_EQ(s.records[0].winner, 1);
  EXPECT_EQ(s.wins, (std::array<u8, 2>{0, 1}));
  live = {LiveAt(true, 2, 2, 40, 88), LiveAt(true, 1, 2, 300, 300)};
  s = Play({}, Ruleset::Brawl, 1000, Result(1, 0, 0, 1), live, true);
  EXPECT_EQ(s.records[0].how, How::Percent);
  EXPECT_EQ(s.records[0].winner, 0);
}

TEST(OrcaRankedSet, BrawlTieMeansATiebreakGame)
{
  std::vector<RankedSet::Live> live = {LiveAt(true, 2, 2, 50, 50)};
  SetState s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), live, true);
  EXPECT_EQ(s.games, 1);
  EXPECT_EQ(s.records[0].winner, NO_PORT);
  EXPECT_EQ(s.records[0].how, How::Tie);
  EXPECT_TRUE(s.tiebreak);
  EXPECT_EQ(s.tb_streak, 1);
  EXPECT_EQ(s.wins, (std::array<u8, 2>{0, 0}));
  EXPECT_EQ(s.GameNumber(), 1);
  FakeMemory m;
  for (u32 a : {0x805A00E0u, 0x805A00E1u, 0x805A00E2u, 0x805A00E3u})
    m.bytes[a] = 0;
  m.Write32(0x805A00E0, 0x90181300);
  for (u32 i = 0; i < 0x20; ++i)
    m.bytes[0x90181300 + i] = 0;
  m.Write32(0x9018131C, 0x9017F360);
  for (u32 i = 0; i < 0x10; ++i)
    m.bytes[0x9017F360 + i] = 0;
  EXPECT_EQ(RankedSet::WriteSetRules(m, s, Rulesets::Brawl2025()), 3);
  EXPECT_EQ(m.Read8(0x9017F362), 1);
  EXPECT_EQ(m.Read8(0x9017F364), 1);
  EXPECT_EQ(m.Read8(0x9017F368), 3);
  EXPECT_EQ(RankedSet::WriteSetRules(m, s, Rulesets::Brawl2025()), 0);
  live = Grabs(1, 10);
  live.push_back(LiveAt(true, 1, 1, 50, 60));
  const SetState within = Play(s, Ruleset::Brawl, 5000, Result(0, 1, 1, 1), live);
  EXPECT_TRUE(within.records[1].tiebreak);
  EXPECT_EQ(within.records[1].how, How::Percent);
  EXPECT_EQ(within.records[1].winner, 0);
  live = Grabs(1, 11);
  live.push_back(LiveAt(true, 1, 1, 50, 60));
  SetState t = Play(s, Ruleset::Brawl, 5000, Result(0, 1, 1, 1), live);
  EXPECT_TRUE(t.records[1].tiebreak);
  EXPECT_EQ(t.records[1].how, How::Ledge);
  EXPECT_EQ(t.records[1].winner, 0);
  EXPECT_EQ(t.wins, (std::array<u8, 2>{1, 0}));
  EXPECT_FALSE(t.tiebreak);
  EXPECT_EQ(t.tb_streak, 0);
  EXPECT_EQ(t.GameNumber(), 2);
  EXPECT_EQ(RankedSet::WriteSetRules(m, t, Rulesets::Brawl2025()), 2);
  EXPECT_EQ(m.Read8(0x9017F364), 3);
  EXPECT_EQ(m.Read8(0x9017F368), 8);
  SetState u = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), {}, true);
  EXPECT_EQ(u.records[0].how, How::Tie);
  EXPECT_TRUE(u.tiebreak);
  SetState v;
  for (int i = 0; i < Rulesets::Brawl2025().void_after_ties; ++i)
    v = Play(v, Ruleset::Brawl, 1000 + 1000 * i, Result(0, 1, 1, 0), {}, true);
  EXPECT_EQ(v.done, 2);
  EXPECT_EQ(v.winner, NO_PORT);
  EXPECT_FALSE(v.tiebreak);
}

TEST(OrcaRankedSet, BrawlSuddenDeathInTheSameFightScene)
{
  ResultBlock level = Result(0, 1, 1, 0);
  level.end = 2;
  level.decision = 1;
  {
    const RankedSet::Live gone{};
    SetState s = Play({}, Ruleset::Brawl, 1000, level,
                      {LiveAt(true, 1, 1, 12, 5), gone, LiveAt(false, 1, 1, 300, 300)});
    EXPECT_EQ(s.games, 1);
    EXPECT_EQ(s.records[0].how, How::Percent);
    EXPECT_EQ(s.records[0].winner, 1);
  }
  const RankedSet::Live gone{};
  std::vector<RankedSet::Live> live = {LiveAt(false, 2, 2, 10, 20), LiveAt(true, 2, 2, 30, 20),
                                       gone, gone, LiveAt(false, 1, 1, 300, 300)};
  for (const auto& l : Grabs(1, 40))
    live.push_back(l);
  SetState s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), live);
  EXPECT_EQ(s.records[0].how, How::Percent);
  EXPECT_EQ(s.records[0].winner, 1);
  EXPECT_EQ(s.records[0].ledge, (std::array<u8, 2>{0, 0}));
  live = {LiveAt(false, 1, 1, 80, 90), gone, LiveAt(false, 1, 1, 300, 300)};
  s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), live);
  EXPECT_EQ(s.records[0].how, How::Tie);
  EXPECT_TRUE(s.tiebreak);
  live = {LiveAt(false, 1, 1, 80, 90), gone, gone};
  s = Play({}, Ruleset::Brawl, 1000, Result(1, 0, 0, 1), live);
  EXPECT_EQ(s.records[0].how, How::Results);
  EXPECT_EQ(s.records[0].winner, 1);
  live = {gone, gone, LiveAt(false, 3, 3, 0, 0), gone};
  s = Play({}, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), live);
  EXPECT_EQ(s.records[0].how, How::Results);
}

TEST(OrcaRankedSet, BrawlTimeOutWithoutTheClockUsesTheGamesStocks)
{
  ResultBlock r = Result(1, 0, 1, 2);
  r.decision = 1;
  SetState s = Play({}, Ruleset::Brawl, 1000, r);
  EXPECT_EQ(s.records[0].how, How::Stocks);
  EXPECT_EQ(s.records[0].winner, 1);
  EXPECT_TRUE(s.records[0].timeout);
}

TEST(OrcaRankedSet, NoRulesetKeepsTheOldDefaults)
{
  std::vector<RankedSet::Live> live = Grabs(0, 40);
  live.push_back(LiveAt(true, 3, 1, 10, 90));
  ResultBlock timeout = Result(1, 0, 3, 1);
  timeout.decision = 1;
  SetState s = Play({}, Ruleset::None, 1000, timeout, live);
  ASSERT_EQ(s.games, 1);
  EXPECT_EQ(s.records[0].how, How::Results);
  EXPECT_EQ(s.records[0].winner, 1);
  EXPECT_EQ(s.records[0].ledge, (std::array<u8, 2>{0, 0}));
  s = Play(s, Ruleset::None, 5000, Result(1, 0));
  EXPECT_EQ(s.done, 1);
  EXPECT_EQ(s.winner, 1);
  SetState t;
  for (int i = 0; i < 5; ++i)
  {
    t = Play(t, Ruleset::None, 1000 + 1000 * i, Result(0, 0, 1, 1));
    EXPECT_FALSE(t.tiebreak);
  }
  EXPECT_EQ(t.done, 2);
}

TEST(OrcaRankedSet, AGameBeginsWhenItsFightersAreIn)
{
  for (const Ruleset ruleset : {Ruleset::Brawl})
  {
    SCOPED_TRACE(static_cast<int>(ruleset));
    SetState s;
    s = RankedSet::Step(s, ruleset, At(Scene::Between), 99);
    RankedSet::Facts loading = At(Scene::Fight);
    s = RankedSet::Step(s, ruleset, loading, 100);
    loading.live_read = true;
    for (u32 f = 101; f < 270; ++f)
      s = RankedSet::Step(s, ruleset, loading, f);
    EXPECT_TRUE(s.fight);
    EXPECT_EQ(s.fight_start, 100u);
    EXPECT_FALSE(s.fight_flags & SetBlock::FIGHT_SEEN);
    RankedSet::Facts in = At(Scene::Fight);
    in.live = LiveAt(false, 3, 3, 0, 0, true, false);
    in.live_read = true;
    s = RankedSet::Step(s, ruleset, in, 270);
    EXPECT_TRUE(s.fight_flags & SetBlock::FIGHT_SEEN);
    EXPECT_EQ(s.fight_start, 100u);
    s = RankedSet::Step(s, ruleset, loading, 271);
    EXPECT_TRUE(s.fight_flags & SetBlock::FIGHT_SEEN);
    s = RankedSet::Step(s, ruleset, in, 272);
    EXPECT_TRUE(s.fight_flags & SetBlock::FIGHT_SEEN);
    EXPECT_EQ(s.fight_start, 100u);
    if (ruleset == Ruleset::Brawl)
    {
      EXPECT_TRUE(s.fight_flags & SetBlock::FIGHT_SUDDEN);
      EXPECT_EQ(s.ledge[0], 1);
    }
    else
    {
      EXPECT_EQ(s.fight_flags, SetBlock::FIGHT_SEEN);
      EXPECT_EQ(s.ledge, (std::array<u8, 2>{0, 0}));
    }
    s = RankedSet::Step(s, ruleset, At(Scene::Other), 300);
    s = RankedSet::Step(s, ruleset, At(Scene::Fight), 400);
    EXPECT_EQ(s.fight_start, 400u);
    EXPECT_FALSE(s.fight_flags & SetBlock::FIGHT_SEEN);
  }
}

TEST(OrcaRankedSet, ScoreLine)
{
  SetState s;
  EXPECT_EQ(RankedSet::ScoreLine(s, 0), "");
  EXPECT_EQ(RankedSet::ScoreLine(s, 0, true), "");
  s.wins = {1, 0};
  EXPECT_EQ(RankedSet::ScoreLine(s, 0), "");
  EXPECT_EQ(RankedSet::ScoreLine(s, 1), "");
  EXPECT_EQ(RankedSet::ScoreLine(s, 0, true), "Game 1 (1-0)");
  EXPECT_EQ(RankedSet::ScoreLine(s, 1, true), "Game 1 (0-1)");
  s.wins = {1, 1};
  EXPECT_EQ(RankedSet::ScoreLine(s, 0, true), "Game 2 (1-1)");
  EXPECT_EQ(RankedSet::ScoreLine(s, 0), "");
  s.wins = {1, 0};
  s.tiebreak = true;
  EXPECT_EQ(RankedSet::ScoreLine(s, 1), "Tiebreak game (0-1)");
  s.tiebreak = false;
  s.wins = {2, 1};
  s.done = 1;
  EXPECT_EQ(RankedSet::ScoreLine(s, 1), "Set over (1-2)");
  s.done = 2;
  EXPECT_EQ(RankedSet::ScoreLine(s, 0), "Set void (2-1)");
}

TEST(OrcaRankedSet, ResultToast)
{
  EXPECT_EQ(RankedSet::ResultToast("won", 1, 0), "You won (1-0)");
  EXPECT_EQ(RankedSet::ResultToast("lost", 0, 1), "You lost (0-1)");
  EXPECT_EQ(RankedSet::ResultToast("draw", 1, 1), "Draw - played again");
  EXPECT_EQ(RankedSet::ResultToast("void", 1, 0), "That game didn't count");
  EXPECT_EQ(RankedSet::ResultToast("", 0, 0), "That game didn't count");
}

TEST(OrcaRankedSet, DotsFollowTheDecidedGames)
{
  SetState s;
  RankedSet::Dots d = RankedSet::DotsOf(s);
  EXPECT_TRUE(d.on);
  EXPECT_EQ(d.games, (std::array<int, 3>{-1, -1, -1}));
  EXPECT_EQ(d.current, 0);
  s.games = 1;
  s.records[0].winner = 0;
  s.wins = {1, 0};
  d = RankedSet::DotsOf(s);
  EXPECT_EQ(d.games, (std::array<int, 3>{0, -1, -1}));
  EXPECT_EQ(d.current, 1);
  s.games = 3;
  s.records[1].winner = NO_PORT;
  s.records[2].winner = 1;
  s.wins = {1, 1};
  d = RankedSet::DotsOf(s);
  EXPECT_EQ(d.games, (std::array<int, 3>{0, 1, -1}));
  EXPECT_EQ(d.current, 2);
  s.games = 4;
  s.records[3].winner = 0;
  s.wins = {2, 1};
  s.done = 1;
  d = RankedSet::DotsOf(s);
  EXPECT_EQ(d.games, (std::array<int, 3>{0, 1, 0}));
  EXPECT_EQ(d.current, -1);
}

TEST(OrcaRankedSet, TrackerReportsTheBlocksGames)
{
  ResultsTracker t;
  SetState s;
  int frame = 100;
  const auto store = [&](const SetState& set, Scene scene = Scene::Other) {
    Reading r;
    r.scene = scene;
    r.set = set;
    t.Store(frame++, r, 0);
  };
  s = Play(s, Ruleset::Brawl, 50, Result(0, 1));
  store(s);
  EXPECT_TRUE(t.Confirm(frame, 10).empty());
  s = Play(s, Ruleset::Brawl, 2000, Result(1, 0, 0, 1));
  store(s, Scene::Results);
  store(s, Scene::Results);
  std::vector<GameResult> out = t.Confirm(frame, 10);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].kind, GameResult::Kind::Win);
  EXPECT_EQ(out[0].winner_port, 1);
  EXPECT_EQ(out[0].start, 2000);
  EXPECT_EQ(out[0].number, 2);
  EXPECT_EQ(out[0].set_done, 0);
  EXPECT_EQ(out[0].DetailJson(),
            "{\"f\":2000,\"st\":2,\"c\":[0,3],\"s\":[0,1],\"to\":0,\"k\":1,\"lg\":[0,0],\"tb\":0}");
  s = Play(s, Ruleset::Brawl, 3000, Result(0, 1));
  store(s);
  EXPECT_TRUE(t.Confirm(frame - 2, 10).empty());
  out = t.Confirm(frame, 10);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].start, 3000);
  EXPECT_EQ(out[0].set_done, 1);
  EXPECT_EQ(out[0].set_winner, 0);
  ResultsTracker t2;
  SetState a;
  Reading r;
  r.set = a;
  t2.Store(1, r, 0);
  EXPECT_TRUE(t2.Confirm(1, 500).empty());
  a = Play(a, Ruleset::Brawl, 400, Result(0, 1));
  a = Play(a, Ruleset::Brawl, 1000, Result(0, 1, 1, 0), {}, true);
  r.set = a;
  t2.Store(2, r, 0);
  out = t2.Confirm(2, 500);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].kind, GameResult::Kind::Draw);
  EXPECT_EQ(out[0].start, 1000);
  EXPECT_EQ(out[0].how, static_cast<int>(How::Tie));
}

TEST(OrcaRankedSet, TrackerSaysWhenEachGameBegan)
{
  ResultsTracker t;
  SetState s;
  int frame = 0;
  std::vector<int> starts;
  std::vector<GameResult> games;
  const auto run = [&](Scene scene, int frames, const ResultBlock& result = Result(0, 1),
                       bool loading = false) {
    for (int i = 0; i < frames; ++i, ++frame)
    {
      RankedSet::Facts f = At(scene);
      f.block = result;
      f.decision = static_cast<u8>(result.decision);
      if (scene == Scene::Fight)
      {
        f.live_read = true;
        if (!loading)
          f.live = LiveAt(false, 3, 3, 0, 0);
      }
      s = RankedSet::Step(s, Ruleset::Brawl, f, static_cast<u32>(frame));
      Reading r;
      r.scene = scene;
      r.set = s;
      t.Store(frame, r, 0);
      for (GameResult& g : t.Confirm(frame - 3, 10, &starts))
        games.push_back(std::move(g));
    }
  };
  run(Scene::Other, 20);
  run(Scene::Between, 3);
  run(Scene::Fight, 170, Result(0, 1), true);
  EXPECT_TRUE(starts.empty());
  run(Scene::Fight, 3);
  EXPECT_TRUE(starts.empty());
  run(Scene::Fight, 1);
  EXPECT_EQ(starts, std::vector<int>{23});
  run(Scene::Fight, 200);
  run(Scene::Between, 5);
  run(Scene::Fight, 30);
  run(Scene::Between, 5);
  run(Scene::Results, 20, Result(0, 1));
  EXPECT_EQ(starts, std::vector<int>{23});
  ASSERT_EQ(games.size(), 1u);
  EXPECT_EQ(games[0].kind, GameResult::Kind::Draw);
  EXPECT_EQ(games[0].start, 23);
  run(Scene::Other, 40);
  run(Scene::Between, 3);
  run(Scene::Fight, 160, Result(0, 1), true);
  run(Scene::Other, 10);
  EXPECT_EQ(starts, std::vector<int>{23});
  EXPECT_EQ(games.size(), 1u);
  run(Scene::Between, 3);
  const int second = frame;
  run(Scene::Fight, 60);
  run(Scene::Other, 10);
  EXPECT_EQ(starts, (std::vector<int>{23, second}));
  EXPECT_EQ(games.size(), 1u);
  std::vector<int> want{23, second};
  for (int i = 0; i < 2; ++i)
  {
    run(Scene::Other, 20);
    run(Scene::Between, 3);
    want.push_back(frame);
    run(Scene::Fight, 60);
    run(Scene::Between, 3);
    run(Scene::Results, 10, Result(0, 1));
  }
  ASSERT_EQ(s.done, 1);
  run(Scene::Other, 20);
  run(Scene::Between, 3);
  run(Scene::Fight, 60);
  run(Scene::Other, 10);
  EXPECT_EQ(starts, want);
  ASSERT_EQ(games.size(), 3u);
  EXPECT_EQ(games[1].start, want[2]);
  EXPECT_EQ(games[2].start, want[3]);
  EXPECT_EQ(games[2].set_done, 1);
}

TEST(OrcaRankedSet, AGameBeginsOnlyOnFinalFramesAfterThePlugFrame)
{
  const auto fight_from = [](int start, bool in = true) {
    Reading r;
    r.scene = Scene::Fight;
    r.set = SetState{};
    r.set->fight = true;
    r.set->fight_start = static_cast<u32>(start);
    r.set->fight_flags = in ? SetBlock::FIGHT_SEEN : 0;
    return r;
  };
  Reading select;
  select.set = SetState{};
  {
    ResultsTracker t;
    std::vector<int> starts;
    for (int f = 0; f < 10; ++f)
      t.Store(f, select, 0);
    EXPECT_TRUE(t.Confirm(9, -1, &starts).empty());
    for (int f = 10; f < 20; ++f)
      t.Store(f, fight_from(10), 0);
    t.Confirm(9, -1, &starts);
    EXPECT_TRUE(starts.empty());
    for (int f = 10; f < 20; ++f)
      t.Store(f, f < 13 ? select : fight_from(13), 0);
    t.Confirm(19, -1, &starts);
    EXPECT_EQ(starts, std::vector<int>{13});
    t.Store(15, fight_from(10), 0);
    for (int f = 20; f < 30; ++f)
      t.Store(f, fight_from(13), 0);
    t.Confirm(29, -1, &starts);
    EXPECT_EQ(starts, std::vector<int>{13});
  }
  {
    ResultsTracker t;
    std::vector<int> starts;
    int f = 600;
    for (const int start : {400, 501, 502})
    {
      t.Store(f++, select, 0);
      t.Store(f++, fight_from(start), 0);
    }
    t.Confirm(f, 500, &starts);
    EXPECT_EQ(starts, std::vector<int>{502});
  }
  {
    ResultsTracker t;
    std::vector<int> starts;
    for (int f = 30; f < 40; ++f)
      t.Store(f, fight_from(30), 0);
    t.Confirm(39, -1, &starts);
    EXPECT_EQ(starts, std::vector<int>{30});
    for (int f = 50; f < 60; ++f)
      t.Store(f, fight_from(30), 1);
    t.Confirm(59, 50, &starts);
    EXPECT_EQ(starts, std::vector<int>{30});
  }
  {
    ResultsTracker t;
    std::vector<int> starts;
    for (int f = 0; f < 10; ++f)
      t.Store(f, select, 0);
    for (int f = 10; f < 40; ++f)
      t.Store(f, fight_from(10, f >= 35), 0);
    t.Confirm(34, -1, &starts);
    EXPECT_TRUE(starts.empty());
    t.Confirm(39, -1, &starts);
    EXPECT_EQ(starts, std::vector<int>{10});
    ResultsTracker u;
    std::vector<int> none;
    for (int f = 10; f < 40; ++f)
      u.Store(f, fight_from(10, f >= 35), 0);
    for (int f = 35; f < 40; ++f)
      u.Store(f, fight_from(10, false), 0);
    u.Confirm(39, -1, &none);
    EXPECT_TRUE(none.empty());
  }
  {
    ResultsTracker a, b;
    std::vector<int> in_steps, at_once;
    for (int f = 0; f < 200; ++f)
    {
      const Reading r = f < 20 || (f >= 90 && f < 120) ? select : fight_from(f < 90 ? 20 : 120);
      a.Store(f, r, 0);
      b.Store(f, r, 0);
      if (f % 7 == 0)
        a.Confirm(f - 3, -1, &in_steps);
    }
    a.Confirm(1000, -1, &in_steps);
    b.Confirm(1000, -1, &at_once);
    EXPECT_EQ(in_steps, (std::vector<int>{20, 120}));
    EXPECT_EQ(in_steps, at_once);
  }
  {
    ResultsTracker t;
    std::vector<int> starts;
    for (int f = 100; f < 200; ++f)
      t.Rebase(f, fight_from(50), 0);
    for (int f = 200; f < 210; ++f)
      t.Store(f, fight_from(50), 0);
    t.Confirm(209, -1, &starts);
    EXPECT_TRUE(starts.empty());
    for (int f = 210; f < 220; ++f)
      t.Store(f, f < 215 ? select : fight_from(215), 0);
    t.Confirm(219, -1, &starts);
    EXPECT_EQ(starts, std::vector<int>{215});
  }
}

TEST(OrcaRankedSet, MetaKnightTiebreakLimitIsSixAndSevenLoses)
{
  SetState tie;
  tie.tiebreak = true;
  for (const int grabs : {6, 7})
  {
    auto live = Grabs(0, grabs);
    live.push_back(LiveAt(true, 1, 1, 10, 20));
    const SetState result = Play(tie, Ruleset::Brawl, 1000, Result(0, 1, 1, 1, 0x18), live);
    EXPECT_EQ(result.records[0].winner, grabs == 6 ? 0 : 1);
    EXPECT_EQ(result.records[0].how, grabs == 6 ? How::Percent : How::Ledge);
  }
}

namespace
{
constexpr SetBlock::Header RANKED{Mode::Ranked, Ruleset::Brawl};

EndRead GameSet(ResultBlock block)
{
  block.firsts = (block.ports[0].place == 0) + (block.ports[1].place == 0);
  EndRead end;
  end.game_set = true;
  end.decision = block.decision;
  end.block = block;
  return end;
}

// The set as it stands on the last frame of a fight that began at 1000.
SetState Fought(const std::vector<RankedSet::Live>& live)
{
  SetState s = RankedSet::Step({}, Ruleset::Brawl, At(Scene::Fight), 1000);
  u32 frame = 1001;
  for (const RankedSet::Live& l : live)
  {
    RankedSet::Facts f = At(Scene::Fight);
    f.live = l;
    f.live_read = true;
    s = RankedSet::Step(s, Ruleset::Brawl, f, frame++);
  }
  return s;
}
}

TEST(OrcaRankedSet, LedgeGrabsStopCountingAtGameSet)
{
  std::vector<RankedSet::Live> live = Grabs(0, 30);
  RankedSet::Live grab = LiveAt(false, 3, 0, 0, 0, true);
  grab.game_won = true;
  live.push_back(grab);
  const ResultBlock won = Result(0, 1, 3, 0);
  const SetState s = Play({}, Ruleset::Brawl, 1000, won, live);
  EXPECT_EQ(s.records[0].ledge, (std::array<u8, 2>{30, 0}));
  EXPECT_EQ(s.records[0].winner, 0);
  live.back().game_won = false;
  EXPECT_EQ(Play({}, Ruleset::Brawl, 1000, won, live).records[0].how, How::Ledge);
}

TEST(OrcaRankedSet, TheRecordAtGameSetIsTheResultsScreens)
{
  const auto check = [](const std::vector<RankedSet::Live>& live, const ResultBlock& at_game_set,
                        const ResultBlock& at_results, bool sudden) {
    const EndVerdict v = DecideAtGameSet(GameSet(at_game_set), Fought(live), RANKED, 1500);
    ASSERT_EQ(v.kind, EndVerdict::Kind::Decided);
    GameResult late = FromRecord(Play({}, Ruleset::Brawl, 1000, at_results, live, sudden), 0);
    late.early = true;
    late.decided_frame = 1500;
    EXPECT_EQ(v.result, late);
    EXPECT_EQ(v.result.start, 1000);
    EXPECT_EQ(v.result.frame, 1000);
  };
  check({LiveAt(false, 1, 1, 10, 20)}, Result(1, 0, 0, 1), Result(1, 0, 0, 1), false);
  ResultBlock level = Result(0, 0, 2, 2);
  level.decision = 1;
  ResultBlock after = Result(1, 0, 2, 2);
  after.decision = 1;
  check({LiveAt(true, 2, 2, 40, 88)}, level, after, true);
  check({LiveAt(true, 2, 2, 50, 50)}, level, after, true);
  // Both lost their last stock on one frame, port 1 over the ledge limit: a tie, early and late.
  std::vector<RankedSet::Live> live = Grabs(0, 40);
  const EndVerdict v =
      DecideAtGameSet(GameSet(Result(0, 0, 0, 0)), Fought(live), RANKED, 1500);
  ASSERT_EQ(v.kind, EndVerdict::Kind::Decided);
  EXPECT_EQ(v.result.kind, GameResult::Kind::Draw);
  EXPECT_EQ(v.result.how, static_cast<int>(How::Tie));
  check(live, Result(0, 0, 0, 0), Result(1, 0, 0, 0), true);
  // Time up without the snapshot: the results screen decides.
  EXPECT_EQ(DecideAtGameSet(GameSet(level), Fought({LiveAt(false, 2, 2, 40, 88)}), RANKED, 1500).kind,
            EndVerdict::Kind::Undecided);
}

TEST(OrcaRankedSet, AGameNotDecidedEarlyStillHasItsNumbers)
{
  const Orca::Engine::PlayerStats stats{{85, 120, -1, -1}, {3, 1, -1, -1}};
  ResultsTracker t;
  SetState s;
  int frame = 995;
  std::vector<GameResult> out;
  const ResultBlock won = Result(0, 1);
  const auto run = [&](Scene scene, bool game_set) {
    RankedSet::Facts f = At(scene);
    f.block = won;
    f.decision = static_cast<u8>(won.decision);
    if (scene == Scene::Fight)
      f.live = LiveAt(false, 1, 1, 0, 0);
    s = RankedSet::Step(s, Ruleset::Brawl, f, static_cast<u32>(frame));
    Reading r;
    r.scene = scene;
    r.set = s;
    r.header = RANKED;
    if (scene == Scene::Fight)
    {
      r.end = game_set ? GameSet(won) : EndRead{};
      if (game_set)
        r.end->stats = stats;
    }
    t.Store(frame, r, 0);
    for (GameResult& g : t.Confirm(frame, 10))
      out.push_back(std::move(g));
    ++frame;
  };
  for (int i = 0; i < 5; ++i)
    run(Scene::Other, false);
  for (int i = 0; i < 20; ++i)
    run(Scene::Fight, false);
  run(Scene::Fight, true);
  EXPECT_TRUE(out.empty());
  run(Scene::Results, false);
  run(Scene::Results, false);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_TRUE(out[0].from_set_block);
  EXPECT_FALSE(out[0].early);
  EXPECT_EQ(out[0].stats, stats);
}

namespace
{
constexpr u32 FIGHT_ENTRIES = 0x80A00000;
constexpr u32 FIGHT_OWNERS = 0x80B00000;

// A fight whose entries belong to these ports, with `ports.size()` owners of their own.
FakeMemory Fighters(const std::vector<u32>& ports)
{
  constexpr u32 MODULE = 0x80800000, SECTIONS = 0x80801000, BSS = 0x80810000, MANAGER = 0x80820000;
  FakeMemory m;
  m.Write32(0x800030C8, MODULE);
  m.Write32(MODULE, 27);
  m.Write32(MODULE + 0x0C, 7);
  m.Write32(MODULE + 0x10, SECTIONS);
  m.Write32(SECTIONS, 0);
  m.Write32(SECTIONS + 8 * 6, BSS);
  m.Write32(BSS, 0);
  m.Write32(BSS + 0x2E88, MANAGER);
  m.Write32(MANAGER, FIGHT_ENTRIES);
  m.Write32(MANAGER + 4, static_cast<u32>(ports.size()));
  for (u32 i = 0; i < ports.size(); ++i)
  {
    const u32 entry = FIGHT_ENTRIES + 0x244 * i;
    const u32 owner = FIGHT_OWNERS + 0x2000 * i;
    for (u32 at = 0; at < 0x244; ++at)
      m.bytes[entry + at] = 0;
    m.Write32(entry + 0x58, ports[i]);
    m.Write32(entry + 0x28, owner);
    m.Write32(owner, owner + 0x100);
    m.Write32(owner + 0x100, 0);
    m.Write32(owner + 0x100 + 0x24, std::bit_cast<u32>(10.75f * static_cast<float>(i + 1)));
    m.Write32(owner + 0x100 + 0x8F0, i + 1);
  }
  m.writes = 0;
  return m;
}
}

TEST(OrcaRankedSet, ReadsEveryPortsPercentAndEdgeGrabs)
{
  using Orca::Engine::PlayerStats;
  FakeMemory m = Fighters({0, 1});
  EXPECT_EQ(RankedSet::ReadPlayerStats(m), (PlayerStats{{10, 21, -1, -1}, {1, 2, -1, -1}}));
  EXPECT_EQ(m.writes, 0);
  EXPECT_EQ(RankedSet::ReadPlayerStats(Fighters({3, 0, 2, 1})),
            (PlayerStats{{21, 43, 32, 10}, {2, 4, 3, 1}}));
  // A gap in the ports; a port's first entry counts.
  EXPECT_EQ(RankedSet::ReadPlayerStats(Fighters({1, 3, 1})),
            (PlayerStats{{-1, 10, -1, 21}, {-1, 1, -1, 2}}));

  // Port 1's owner can't be followed, port 2's numbers make no sense.
  m.Write32(FIGHT_ENTRIES + 0x28, 0x81234567);
  m.Write32(FIGHT_OWNERS + 0x2000 + 0x100 + 0x24, std::bit_cast<u32>(-1.0f));
  m.Write32(FIGHT_OWNERS + 0x2000 + 0x100 + 0x8F0, 0x80000000);
  EXPECT_EQ(RankedSet::ReadPlayerStats(m), PlayerStats{});
  EXPECT_EQ(RankedSet::ReadPlayerStats(FakeMemory{}), PlayerStats{});
}

TEST(OrcaRankedSet, TheSetsEndWaitsForTheResultsScreen)
{
  for (const bool recorded : {true, false})
  {
    ResultsTracker t;
    const SetState won_one = Play({}, Ruleset::Brawl, 50, Result(0, 1));
    SetState s = won_one;
    int frame = 995;
    std::vector<GameResult> out;
    std::vector<ResultsTracker::DecidedLater> later;
    int plug = 10;
    const auto run = [&](Scene scene, bool game_set, const ResultBlock& block) {
      RankedSet::Facts f = At(scene);
      f.block = block;
      f.decision = static_cast<u8>(block.decision);
      if (scene == Scene::Fight)
        f.live = LiveAt(false, 1, 1, 0, 0);
      s = RankedSet::Step(s, Ruleset::Brawl, f, static_cast<u32>(frame));
      Reading r;
      r.scene = scene;
      r.set = s;
      r.header = RANKED;
      if (scene == Scene::Fight)
        r.end = game_set ? GameSet(block) : EndRead{};
      // The set's own record has no such numbers: they don't make it disagree.
      if (game_set)
        r.end->stats.edge_grabs = {3, 1, -1, -1};
      t.Store(frame, r, 0);
      EarlyGate gate;
      gate.session = gate.seats_plugged = plug == 10;
      gate.final_frame = frame;
      t.SetEarlyGate(gate);
      for (GameResult& g : t.Confirm(frame, plug))
        out.push_back(std::move(g));
      for (auto& l : t.TakeDecidedLater())
        later.push_back(std::move(l));
      ++frame;
    };
    const ResultBlock won = Result(0, 1);
    for (int i = 0; i < 5; ++i)
      run(Scene::Other, false, won);
    for (int i = 0; i < 20; ++i)
      run(Scene::Fight, false, won);
    EXPECT_TRUE(t.OpenGameStart());
    run(Scene::Fight, true, won);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(out[0].early && out[0].from_set_block);
    EXPECT_EQ(out[0].number, 2);
    EXPECT_EQ(out[0].start, 1000);
    EXPECT_EQ(out[0].frame, 1000);
    EXPECT_EQ(out[0].decided_frame, 1020);
    EXPECT_EQ(out[0].set_done, 0);
    EXPECT_FALSE(t.OpenGameStart());
    // The other player leaves: nobody is plugged any more.
    plug = 0x7FFFFFFF;
    run(Scene::Fight, true, won);
    ResultBlock last = won;
    if (!recorded)
      last.decision = 9;
    run(Scene::Results, false, last);
    run(Scene::Results, false, last);
    EXPECT_EQ(out.size(), 1u);
    ASSERT_EQ(later.size(), 2u);
    EXPECT_EQ(later[0].kind, ResultsTracker::DecidedLater::Kind::FightLeft);
    EXPECT_EQ(later[0].game.end_frame, 1022);
    EXPECT_EQ(later[1].kind, ResultsTracker::DecidedLater::Kind::Over);
    EXPECT_EQ(later[1].agrees, recorded);
    EXPECT_EQ(later[1].set_done, 1);
    EXPECT_EQ(later[1].set_winner, 0);
  }
}
