// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/RelayRoom.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/Results.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/UX/MenuEvents.h"
#include "Core/Orca/UX/Search.h"

using namespace Orca::UX;
using Scene = Reading::Scene;
using Kind = GameResult::Kind;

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
  void Fill(u32 a, u32 n)
  {
    for (u32 i = 0; i < n; ++i)
      bytes[a + i] = 0;
  }
  void Text(u32 a, std::string_view s)
  {
    for (size_t i = 0; i < s.size(); ++i)
      bytes[a + static_cast<u32>(i)] = static_cast<u8>(s[i]);
    bytes[a + static_cast<u32>(s.size())] = 0;
  }
  std::map<u32, u8> bytes;
  int writes = 0;
};

constexpr u32 RESULT_INFO = 0x9017F420;
constexpr u32 SET_RULE = 0x9017F360;

FakeMemory Game(std::string_view scene)
{
  FakeMemory m;
  m.Fill(0x805A0060, 4);
  m.Fill(0x80900000, 0x10);
  m.Fill(0x80910000, 4);
  m.Write32(0x805A0060, 0x80900000);
  m.Write32(0x80900004, 0x80910000);
  m.Write32(0x80910000, 0x80920000);
  m.Text(0x80920000, scene);
  m.Fill(0x805A00E0, 4);
  m.Fill(0x90181300, 0x40);
  m.Write32(0x805A00E0, 0x90181300);
  m.Write32(0x90181318, RESULT_INFO);
  m.Write32(0x9018131C, SET_RULE);
  m.Fill(SET_RULE, 0x10);
  m.Write8(SET_RULE + 0x03, 2);
  m.Write8(SET_RULE + 0x04, 3);
  m.Write8(SET_RULE + 0x0C, 1);
  m.Fill(RESULT_INFO, 0x24 + 4 * 0x2AC + 4);
  m.Write8(RESULT_INFO + 0x01, 1);
  m.Write16(RESULT_INFO + 0x0C, 2);
  m.Write16(RESULT_INFO + 0x0E, 1);
  for (u32 port = 0; port < 4; ++port)
  {
    const u32 rec = RESULT_INFO + 0x24 + port * 0x2AC;
    m.Write8(rec + 0x00, port == 0 ? 0x00 : port == 1 ? 0x03 : 0x3E);
    m.Write8(rec + 0x01, port < 2 ? 0 : 3);
    m.Write8(rec + 0x0A, port == 0 ? 3 : 0);
    m.Write8(rec + 0x0E, port == 0 ? 0 : 1);
  }
  m.writes = 0;
  return m;
}

void SetPort(FakeMemory& m, u32 port, u8 type, u8 stocks, u8 place)
{
  const u32 rec = RESULT_INFO + 0x24 + port * 0x2AC;
  m.Write8(rec + 0x01, type);
  m.Write8(rec + 0x0A, stocks);
  m.Write8(rec + 0x0E, place);
}

Reading At(Scene scene, int winner_port = 0)
{
  Reading r;
  r.scene = scene;
  if (scene == Scene::Results)
  {
    r.block.mode = 1;
    r.block.stage = 2;
    r.block.end = 1;
    for (int p = 0; p < 2; ++p)
    {
      r.block.ports[p] = {true, true, p == 0 ? 0 : 3, p == winner_port ? 2 : 0,
                          p == winner_port ? 0 : 1};
    }
  }
  return r;
}

struct Timeline
{
  ResultsTracker tracker;
  int frame = 0;
  int plug = -1;
  std::vector<GameResult> out;
  std::vector<int> starts;
  void Run(Scene scene, int frames, int winner_port = 0)
  {
    for (int i = 0; i < frames; ++i, ++frame)
    {
      tracker.Store(frame, At(scene, winner_port), 0);
      for (GameResult& g : tracker.Confirm(frame, plug, &starts))
        out.push_back(std::move(g));
    }
  }
};
}

TEST(OrcaResults, ReadsTheResultInfoOnTheResultsScreenOnly)
{
  {
    FakeMemory m = Game("scVsResult");
    const Reading r = ReadResults(m);
    EXPECT_EQ(r.scene, Scene::Results);
    EXPECT_EQ(r.block.mode, 1);
    EXPECT_EQ(r.block.stage, 2);
    EXPECT_EQ(r.block.end, 1);
    EXPECT_TRUE(r.block.ports[0].present && r.block.ports[0].human);
    EXPECT_EQ(r.block.ports[0].character, 0);
    EXPECT_EQ(r.block.ports[1].character, 3);
    EXPECT_EQ(r.block.ports[0].stocks, 3);
    EXPECT_EQ(r.block.ports[1].place, 1);
    EXPECT_FALSE(r.block.ports[2].present);
    EXPECT_EQ(m.writes, 0);
  }
  {
    FakeMemory m = Game("scVsResult");
    SetPort(m, 0, 0, 0xFF, 0);
    EXPECT_EQ(ReadResults(m).block.ports[0].stocks, -1);
  }
  {
    const FakeMemory m = Game("scMelee");
    const Reading r = ReadResults(m);
    EXPECT_EQ(r.scene, Scene::Fight);
    EXPECT_EQ(r.block, ResultBlock{});
  }
  EXPECT_EQ(ReadResults(Game("scMemoryChange")).scene, Scene::Between);
  EXPECT_EQ(ReadResults(Game("scSelctCharacter")).scene, Scene::Other);
  EXPECT_EQ(ReadResults(FakeMemory{}).scene, Scene::Other);
}

TEST(OrcaResults, JudgesAOneVersusOne)
{
  FakeMemory m = Game("scVsResult");
  {
    const GameResult g = Judge(ReadResults(m).block, 5037);
    EXPECT_EQ(g.kind, Kind::Win);
    EXPECT_EQ(g.winner_port, 0);
    EXPECT_EQ(g.DetailJson(), R"({"f":5037,"st":2,"c":[0,3],"s":[3,0],"to":0})");
  }
  {
    SetPort(m, 0, 0, 0, 1);
    SetPort(m, 1, 0, 2, 0);
    const GameResult g = Judge(ReadResults(m).block, 7);
    EXPECT_EQ(g.kind, Kind::Win);
    EXPECT_EQ(g.winner_port, 1);
    EXPECT_FALSE(g.timeout);
  }
  {
    SetPort(m, 0, 0, 1, 1);
    SetPort(m, 1, 0, 2, 0);
    EXPECT_TRUE(Judge(ReadResults(m).block, 7).timeout);
    FakeMemory t = Game("scVsResult");
    t.Write8(RESULT_INFO + 0x01, 0);
    SetPort(t, 0, 0, 0xFF, 0);
    SetPort(t, 1, 0, 0xFF, 1);
    const GameResult g = Judge(ReadResults(t).block, 9);
    EXPECT_TRUE(g.timeout);
    EXPECT_EQ(g.DetailJson(), R"({"f":9,"st":2,"c":[0,3],"s":[-1,-1],"to":1})");
  }
  {
    FakeMemory d = Game("scVsResult");
    SetPort(d, 1, 0, 3, 0);
    EXPECT_EQ(Judge(ReadResults(d).block, 1).kind, Kind::Draw);
  }
  {
    FakeMemory q = Game("scVsResult");
    q.Write16(RESULT_INFO + 0x0E, 2);
    const GameResult g = Judge(ReadResults(q).block, 1);
    EXPECT_EQ(g.kind, Kind::Void);
    EXPECT_EQ(g.why, "nocontest");
  }
  {
    FakeMemory c = Game("scVsResult");
    SetPort(c, 2, 1, 3, 2);
    EXPECT_EQ(Judge(ReadResults(c).block, 1).why, "ports");
    FakeMemory d = Game("scVsResult");
    SetPort(d, 1, 1, 0, 1);
    EXPECT_EQ(Judge(ReadResults(d).block, 1).why, "ports");
    FakeMemory e = Game("scVsResult");
    SetPort(e, 1, 3, 0, 1);
    EXPECT_EQ(Judge(ReadResults(e).block, 1).why, "ports");
  }
}

TEST(OrcaResults, AGameIsAFightThatReachesItsResults)
{
  Timeline t;
  t.Run(Scene::Other, 10);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Fight, 100);
  EXPECT_TRUE(t.out.empty());
  ASSERT_EQ(t.starts, std::vector<int>{15});
  t.Run(Scene::Between, 5);
  t.Run(Scene::Results, 30, 1);
  ASSERT_EQ(t.out.size(), 1u);
  EXPECT_EQ(t.out[0].kind, Kind::Win);
  EXPECT_EQ(t.out[0].winner_port, 1);
  EXPECT_EQ(t.out[0].frame, 115);  // the frame the fight was left, not the results scene's first
  EXPECT_EQ(t.out[0].start, t.starts[0]);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Other, 50);
  EXPECT_EQ(t.out.size(), 1u);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Fight, 100);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Results, 3, 0);
  ASSERT_EQ(t.out.size(), 2u);
  EXPECT_EQ(t.out[1].winner_port, 0);
  ASSERT_EQ(t.starts.size(), 2u);
  EXPECT_EQ(t.out[1].start, t.starts[1]);
}

TEST(OrcaResults, SceneResultsKeepTheirStartWithoutSetBlockProvenance)
{
  for (const Scene end : {Scene::Results, Scene::Other})
  {
    ResultsTracker tracker;
    tracker.Store(119, At(Scene::Other), 0);
    tracker.Store(120, At(Scene::Fight), 0);
    tracker.Store(121, At(end), 0);
    std::vector<int> starts;
    const auto results = tracker.Confirm(121, -1, &starts);
    ASSERT_EQ(starts, std::vector<int>{120});
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].start, 120);
    EXPECT_FALSE(results[0].from_set_block);
    EXPECT_EQ(results[0].set_done, 0);
    EXPECT_EQ(results[0].kind, end == Scene::Results ? Kind::Win : Kind::Void);
  }
}

TEST(OrcaResults, SceneGameStartsOnlyWhenItsFirstFightFrameIsFinal)
{
  ResultsTracker tracker;
  std::vector<int> starts;
  tracker.Store(10, At(Scene::Other), 0);
  tracker.Store(11, At(Scene::Fight), 0);
  EXPECT_TRUE(tracker.Confirm(10, -1, &starts).empty());
  EXPECT_TRUE(starts.empty());
  tracker.Store(11, At(Scene::Other), 0);
  EXPECT_TRUE(tracker.Confirm(11, -1, &starts).empty());
  EXPECT_TRUE(starts.empty());
  tracker.Store(12, At(Scene::Fight), 0);
  EXPECT_TRUE(tracker.Confirm(12, -1, &starts).empty());
  EXPECT_EQ(starts, std::vector<int>{12});
  tracker.Store(12, At(Scene::Fight), 0);
  EXPECT_TRUE(tracker.Confirm(12, -1, &starts).empty());
  EXPECT_EQ(starts, std::vector<int>{12});
}

TEST(OrcaResults, SceneGameStartRequiresItsPreviousFrameToBeAfterPlug)
{
  for (const int plug : {9, 10, 11})
  {
    Timeline t;
    t.Run(Scene::Other, 10);
    t.plug = plug;
    t.Run(Scene::Fight, 5);
    t.Run(Scene::Between, 2);
    t.Run(Scene::Fight, 5);
    t.Run(Scene::Results, 1);
    EXPECT_TRUE(t.starts.empty()) << plug;
    EXPECT_TRUE(t.out.empty()) << plug;
  }
  Timeline counted;
  counted.Run(Scene::Other, 10);
  counted.plug = 8;
  counted.Run(Scene::Fight, 5);
  EXPECT_EQ(counted.starts, std::vector<int>{10});
  Timeline no_previous;
  no_previous.Run(Scene::Fight, 5);
  EXPECT_TRUE(no_previous.starts.empty());
}

TEST(OrcaResults, AFightRunningWhenTheOpponentPluggedInNeverCounts)
{
  Timeline t;
  t.Run(Scene::Fight, 50);
  t.plug = 60;
  t.Run(Scene::Fight, 50);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Results, 10);
  EXPECT_TRUE(t.out.empty());
  Timeline u;
  u.Run(Scene::Other, 10);
  u.plug = 10;
  u.Run(Scene::Fight, 20);
  u.Run(Scene::Results, 5);
  EXPECT_TRUE(u.out.empty());
  t.Run(Scene::Other, 20);
  t.Run(Scene::Fight, 20);
  t.Run(Scene::Between, 2);
  t.Run(Scene::Results, 2);
  EXPECT_EQ(t.out.size(), 1u);
}

TEST(OrcaResults, ReconstructedHistoryNeverReportsOldResults)
{
  ResultsTracker tracker;
  tracker.Store(1, At(Scene::Fight), 0);
  tracker.Store(2, At(Scene::Results, 0), 0);
  tracker.Rebase(100, At(Scene::Fight), 1);
  EXPECT_TRUE(tracker.Confirm(100, 90).empty());
  tracker.Store(101, At(Scene::Results, 0), 1);
  EXPECT_TRUE(tracker.Confirm(101, 90).empty());
  tracker.Store(102, At(Scene::Other), 1);
  tracker.Store(103, At(Scene::Fight), 1);
  tracker.Store(104, At(Scene::Results, 0), 1);
  const auto results = tracker.Confirm(104, 90);
  ASSERT_EQ(results.size(), 1u);
  EXPECT_EQ(results[0].frame, 104);
}

TEST(OrcaResults, AFightThatEndsWithoutItsResultsIsNoContest)
{
  Timeline t;
  t.Run(Scene::Other, 5);
  t.Run(Scene::Fight, 50);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Other, 5);
  ASSERT_EQ(t.out.size(), 1u);
  EXPECT_EQ(t.out[0].kind, Kind::Void);
  EXPECT_EQ(t.out[0].why, "nocontest");
  EXPECT_EQ(t.out[0].frame, 60);
  ASSERT_EQ(t.starts, std::vector<int>{5});
  EXPECT_EQ(t.out[0].start, t.starts[0]);
}

TEST(OrcaResults, SuddenDeathIsTheSameGame)
{
  Timeline t;
  t.Run(Scene::Other, 5);
  t.Run(Scene::Fight, 50);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Fight, 50);
  t.Run(Scene::Between, 5);
  t.Run(Scene::Results, 5, 1);
  ASSERT_EQ(t.out.size(), 1u);
  EXPECT_EQ(t.out[0].winner_port, 1);
  ASSERT_EQ(t.starts, std::vector<int>{5});
  EXPECT_EQ(t.out[0].start, t.starts[0]);
}

TEST(OrcaResults, RebasedSceneFightNeverBeginsAgainIncludingSuddenDeath)
{
  for (const bool counted_before : {false, true})
  {
    ResultsTracker tracker;
    std::vector<int> starts;
    if (counted_before)
    {
      tracker.Store(10, At(Scene::Other), 0);
      tracker.Store(11, At(Scene::Fight), 0);
      EXPECT_TRUE(tracker.Confirm(11, -1, &starts).empty());
      EXPECT_EQ(starts, std::vector<int>{11});
    }
    for (int frame = 100; frame < 110; ++frame)
      tracker.Rebase(frame, At(Scene::Fight), 1);
    tracker.Store(110, At(Scene::Fight), 1);
    tracker.Store(111, At(Scene::Between), 1);
    tracker.Store(112, At(Scene::Fight), 1);
    tracker.Store(113, At(Scene::Results), 1);
    EXPECT_TRUE(tracker.Confirm(113, -1, &starts).empty());
    EXPECT_EQ(starts, counted_before ? std::vector<int>{11} : std::vector<int>{});
    tracker.Store(114, At(Scene::Other), 1);
    tracker.Store(115, At(Scene::Fight), 1);
    tracker.Store(116, At(Scene::Results), 1);
    const auto results = tracker.Confirm(116, -1, &starts);
    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(starts.size(), counted_before ? 2u : 1u);
    EXPECT_EQ(starts.back(), 115);
    EXPECT_EQ(results[0].start, starts.back());
  }
}

TEST(OrcaResults, RebasedSceneBetweenFightAndSuddenDeathKeepsTheSameGame)
{
  ResultsTracker tracker;
  std::vector<int> starts;
  tracker.Rebase(100, At(Scene::Fight), 1);
  tracker.Rebase(101, At(Scene::Between), 1);
  tracker.Rebase(102, At(Scene::Between), 1);
  tracker.Store(103, At(Scene::Fight), 1);
  tracker.Store(104, At(Scene::Results), 1);
  EXPECT_TRUE(tracker.Confirm(104, -1, &starts).empty());
  EXPECT_TRUE(starts.empty());
}

TEST(OrcaResults, OnlyFinalFramesCountAndARerunReplacesTheGuess)
{
  ResultsTracker tracker;
  int f = 0;
  for (; f < 10; ++f)
    tracker.Store(f, At(Scene::Other), 0);
  for (; f < 60; ++f)
    tracker.Store(f, At(Scene::Fight), 0);
  for (int g = 60; g < 70; ++g)
    tracker.Store(g, At(Scene::Results, 0), 0);
  EXPECT_TRUE(tracker.Confirm(59, -1).empty());
  for (int g = 60; g < 70; ++g)
    tracker.Store(g, At(Scene::Results, 1), 0);
  const auto out = tracker.Confirm(69, -1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].winner_port, 1);
  tracker.Store(65, At(Scene::Results, 0), 0);
  EXPECT_TRUE(tracker.Confirm(70, -1).empty());
}

TEST(OrcaResults, ConfirmingInStepsOrAtOnceIsTheSame)
{
  std::vector<Reading> line;
  for (int i = 0; i < 10; ++i)
    line.push_back(At(Scene::Other));
  for (int i = 0; i < 40; ++i)
    line.push_back(At(Scene::Fight));
  for (int i = 0; i < 3; ++i)
    line.push_back(At(Scene::Between));
  for (int i = 0; i < 10; ++i)
    line.push_back(At(Scene::Results, 1));
  ResultsTracker a, b;
  std::vector<GameResult> in_steps;
  std::vector<int> in_steps_starts, at_once_starts;
  for (int f = 0; f < static_cast<int>(line.size()); ++f)
  {
    a.Store(f, line[f], 0);
    b.Store(f, line[f], 0);
    if (f % 7 == 0)
    {
      for (auto& g : a.Confirm(f - 3, -1, &in_steps_starts))
        in_steps.push_back(g);
    }
  }
  for (auto& g : a.Confirm(1000, -1, &in_steps_starts))
    in_steps.push_back(g);
  EXPECT_EQ(in_steps, b.Confirm(1000, -1, &at_once_starts));
  EXPECT_EQ(in_steps.size(), 1u);
  EXPECT_EQ(in_steps_starts, std::vector<int>{10});
  EXPECT_EQ(in_steps_starts, at_once_starts);
}

TEST(OrcaResults, AResyncForgetsWhatWasRead)
{
  ResultsTracker t;
  for (int f = 0; f < 50; ++f)
    t.Store(f, At(f < 10 ? Scene::Other : Scene::Fight), 0);
  EXPECT_TRUE(t.Confirm(49, -1).empty());
  for (int f = 50; f < 60; ++f)
    t.Store(f, At(Scene::Results, 0), 1);
  EXPECT_TRUE(t.Confirm(59, -1).empty());
}

namespace
{
void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

// Whether a Z press now is told to a launcher: only while the game just played is known.
bool ZSaves()
{
  std::FILE* const out = std::tmpfile();
  if (!out)
  {
    ADD_FAILURE() << "no temporary file";
    return false;
  }
  Orca::Status::SetOutput(out);
  ResultsSave::Frame(1, 1);
  ResultsSave::NotePress(0, 0);
  ResultsSave::Settle(2);
  Orca::Status::SetOutput(nullptr);
  const bool printed = std::ftell(out) > 0;
  std::fclose(out);
  return printed;
}

Reading SetFight(int start)
{
  Reading r = At(Scene::Fight);
  r.set.emplace();
  r.set->fight = true;
  r.set->fight_flags = SetBlock::FIGHT_SEEN;
  r.set->fight_start = static_cast<u32>(start);
  return r;
}
}

TEST(OrcaResults, OnlyANewFightInSequenceForgetsTheGameZSaves)
{
  const std::string session = Orca::GetEnv("ORCA_SESSION");
  const std::string key = Orca::GetEnv("ORCA_UI_KEY");
  const std::string source = Orca::GetEnv("ORCA_REPLAY_SOURCE");
  const Common::ScopeGuard restore([&] {
    ResultsSave::ResetForTest();
    SetEnv("ORCA_SESSION", session);
    SetEnv("ORCA_UI_KEY", key);
    SetEnv("ORCA_REPLAY_SOURCE", source);
  });
  SetEnv("ORCA_SESSION", "1");
  SetEnv("ORCA_UI_KEY", "0123456789abcdef0123456789ABCDEF");
  SetEnv("ORCA_REPLAY_SOURCE", "");
  ResultsSave::ResetForTest();
  // Games read from the scenes alone.
  {
    Timeline t;
    t.Run(Scene::Other, 10);
    t.Run(Scene::Fight, 5);
    ResultsSave::GameBegan("ROOM", "g10");
    t.Run(Scene::Between, 2);
    t.Run(Scene::Fight, 5);  // the sudden death
    EXPECT_TRUE(ZSaves());
    ResultsSave::GameBegan("ROOM", "g10");
    t.frame += 20;
    t.Run(Scene::Fight, 5);  // the frames jumped in the middle of the fight
    EXPECT_TRUE(ZSaves());
    ResultsSave::GameBegan("ROOM", "g10");
    t.Run(Scene::Between, 2);
    t.Run(Scene::Results, 5);
    t.Run(Scene::Other, 5);
    EXPECT_TRUE(ZSaves());
    ResultsSave::GameBegan("ROOM", "g10");
    t.Run(Scene::Fight, 5);
    EXPECT_FALSE(ZSaves());
  }
  // A ranked set's fights.
  {
    ResultsTracker tracker;
    Reading before = At(Scene::Other);
    before.set.emplace();
    ResultsSave::GameBegan("ROOM", "g10");
    tracker.Store(20, before, 0);
    tracker.Store(21, SetFight(21), 0);
    tracker.Confirm(21, -1);
    EXPECT_FALSE(ZSaves());
    ResultsSave::GameBegan("ROOM", "g21");
    tracker.Store(22, SetFight(21), 1);  // started over: the same fight
    tracker.Confirm(22, -1);
    EXPECT_TRUE(ZSaves());
    ResultsSave::GameBegan("ROOM", "g21");
    tracker.Store(23, SetFight(23), 1);
    tracker.Confirm(23, -1);
    EXPECT_FALSE(ZSaves());
  }
}

TEST(OrcaResults, TheQueueRulesPresetBrawlsRules)
{
  FakeMemory m = Game("scSelctCharacter");
  EXPECT_EQ(WriteQueueRules(m), 3);
  EXPECT_EQ(m.Read8(SET_RULE + 0x02), 1);
  EXPECT_EQ(m.Read8(SET_RULE + 0x04), 3);
  EXPECT_EQ(m.Read8(SET_RULE + 0x08), 8);
  EXPECT_EQ(m.Read8(SET_RULE + 0x0C), 0);
  EXPECT_EQ(WriteQueueRules(m), 0);
  FakeMemory empty;
  EXPECT_EQ(WriteQueueRules(empty), 0);
  EXPECT_EQ(empty.writes, 0);
}

TEST(OrcaRankedSet, FirstToTwoWins)
{
  Orca::Net::SetTally t;
  EXPECT_FALSE(t.Game("ada"));
  EXPECT_FALSE(t.Game("bo"));
  EXPECT_FALSE(t.Game(""));
  const auto end = t.Game("bo");
  ASSERT_TRUE(end);
  EXPECT_EQ(end->winner, "bo");
  EXPECT_EQ(t.Wins("bo"), 2);
  EXPECT_EQ(t.Wins("ada"), 1);
  EXPECT_FALSE(t.Game("ada"));
  EXPECT_FALSE(t.Game("ada"));
}

TEST(OrcaRankedSet, SevenGamesWithoutAWinnerAreVoid)
{
  Orca::Net::SetTally t;
  for (int i = 0; i < 6; ++i)
    EXPECT_FALSE(t.Game(i == 0 ? "ada" : i == 1 ? "bo" : ""));
  const auto end = t.Game("");
  ASSERT_TRUE(end);
  EXPECT_EQ(end->winner, "");
  EXPECT_EQ(end->why, "limit");
  t.Reset();
  EXPECT_FALSE(t.Game("ada"));
  EXPECT_TRUE(t.Game("ada"));
}

TEST(OrcaMatchmakingMenu, CasualAndRankedSayLocalOnlyWithoutHost)
{
  EXPECT_EQ(MenuEventText(OnlinePick::Casual, true), "online casual");
  EXPECT_EQ(MenuEventText(OnlinePick::Ranked, true), "online ranked");
  EXPECT_EQ(MenuEventText(OnlinePick::Friends, true), "online friends");
  EXPECT_EQ(MenuEventText(OnlinePick::Casual, false), "online casual local");
  EXPECT_EQ(MenuEventText(OnlinePick::Ranked, false), "online ranked local");
}

TEST(OrcaMatchmakingMenu, TheSearchLinesFollowTheQueue)
{
  Search::End();
  EXPECT_TRUE(Search::Lines().first.empty());
  Search::Begin(true);
  EXPECT_EQ(Search::Lines().first, "Searching for an opponent… (B: back)");
  EXPECT_EQ(Search::Lines().second, "RANKED BETA");
  Search::Matched(true);
  EXPECT_EQ(Search::Current(), Search::State::Found);
  EXPECT_NE(Search::Lines().first.find("Opponent found"), std::string::npos);
  Search::End();
  Search::Begin(false);
  EXPECT_TRUE(Search::Lines().second.empty());
  Search::Matched(false);
  EXPECT_EQ(Search::Current(), Search::State::None);
  Search::Matched(true);
  EXPECT_EQ(Search::Current(), Search::State::None);
}

TEST(OrcaMatchmakingMenu, AMatchedJoinerSaysTheOpponentWasFound)
{
  Search::End();
  Search::Begin(false);
  Search::Matched(false);
  EXPECT_EQ(Search::Current(), Search::State::None);
  EXPECT_TRUE(Search::Joining());
  EXPECT_EQ(Search::Lines().first, "Opponent found · joining their game…");
  EXPECT_EQ(Search::JoiningLines("Cy", false),
            (std::pair<std::string, std::string>{"Opponent found · joining Cy…", ""}));
  EXPECT_EQ(Search::JoiningLines("Cy", true).second, "RANKED BETA");
  Search::JoinOver();
  EXPECT_FALSE(Search::Joining());
  EXPECT_TRUE(Search::Lines().first.empty());
  Search::Matched(false);
  EXPECT_FALSE(Search::Joining());
  Search::JoinStarted();
  EXPECT_TRUE(Search::Joining());
  Search::End();
  EXPECT_FALSE(Search::Joining());
  Search::JoinStarted();
  Search::Begin(true);
  EXPECT_FALSE(Search::Joining());
  Search::Matched(true);
  EXPECT_FALSE(Search::Joining());
  Search::End();
}

TEST(OrcaMatchmakingMenu, HostIsACapResultsOnlyWithAVerifiedReader)
{
  EXPECT_EQ(Orca::Status::OfferedCaps(),
            "join leave stats pause delay perf direct host chat orb gfx talk rumble record hostui");
  Orca::Status::SetAppCaps("join host results");
  EXPECT_TRUE(Orca::Status::Cap("host"));
  EXPECT_FALSE(Orca::Status::Cap("results"));
  Orca::Status::SetAppCaps("");
}

namespace
{
constexpr u32 ITEM_FREQUENCY = 0x9017BE50;

FakeMemory RankedResult()
{
  FakeMemory m = Game("scVsResult");
  m.Write8(SET_RULE + 0x02, 0x81);
  m.Write8(SET_RULE + 0x03, 2);
  m.Write8(SET_RULE + 0x04, 3);
  m.Write8(SET_RULE + 0x05, 0);
  m.Write8(SET_RULE + 0x06, 10);
  m.Write8(SET_RULE + 0x08, 8);
  m.Write8(ITEM_FREQUENCY, 0);
  m.writes = 0;
  return m;
}

const Orca::Mod::RankedRules RULES{3, 8};
}

TEST(OrcaResults, RankedRulesReadTheRulesTheFightStartedWith)
{
  FakeMemory m = RankedResult();
  m.Write8(SET_RULE + 0x0C, 3);
  m.Write32(RESULT_INFO + 0x04, 2);
  m.Write32(RESULT_INFO + 0x08, 1);
  m.writes = 0;
  const Reading checked = ReadResults(m, RULES);
  EXPECT_TRUE(checked.block.differing_rule.empty());
  EXPECT_EQ(Judge(checked.block, 500).kind, Kind::Win);
  EXPECT_EQ(Judge(checked.block, 500).winner_port, 0);
  EXPECT_EQ(m.writes, 0);
  EXPECT_EQ(ReadResults(Game("scVsResult"), RULES).block.differing_rule, "stocks");
  FakeMemory fight = RankedResult();
  fight.Text(0x80920000, "scMelee");
  fight.Write8(SET_RULE + 0x04, 4);
  EXPECT_TRUE(ReadResults(fight, RULES).block.differing_rule.empty());
  const auto check = [](FakeMemory image, u32 address, u8 value, std::string_view rule) {
    SCOPED_TRACE(fmt::format("{:08x} = {}", address, value));
    image.Write8(address, value);
    image.writes = 0;
    const Reading reading = ReadResults(image, RULES);
    EXPECT_EQ(reading.block.differing_rule, rule);
    const GameResult result = Judge(reading.block, 500);
    EXPECT_EQ(result.kind, Kind::Void);
    EXPECT_EQ(result.winner_port, -1);
    EXPECT_EQ(result.why, fmt::format("rules-{}", rule));
    EXPECT_EQ(image.writes, 0);
    EXPECT_TRUE(ReadResults(image).block.differing_rule.empty());
    EXPECT_EQ(Judge(ReadResults(image).block, 500).kind, Kind::Win);
  };
  check(m, SET_RULE + 0x04, 4, "stocks");
  check(m, SET_RULE + 0x04, 2, "stocks");
  check(m, SET_RULE + 0x02, 0x80, "stocks");
  check(m, SET_RULE + 0x02, 0x02, "stocks");
  check(m, SET_RULE + 0x08, 7, "timeMinutes");
  check(m, SET_RULE + 0x08, 0, "timeMinutes");
  for (const int frequency : {1, 2, 3, 4})
    check(m, ITEM_FREQUENCY, static_cast<u8>(frequency), "items");
  for (const int handicap : {1, 2})
    check(m, SET_RULE + 0x05, static_cast<u8>(handicap), "handicap");
  for (const int ratio : {0, 5, 9, 11, 20})
    check(m, SET_RULE + 0x06, static_cast<u8>(ratio), "damageRatio");
  FakeMemory all = RankedResult();
  all.Write8(SET_RULE + 0x08, 6);
  all.Write8(ITEM_FREQUENCY, 2);
  EXPECT_EQ(ReadResults(all, RULES).block.differing_rule, "timeMinutes");
  EXPECT_EQ(ReadResults(all, Orca::Mod::RankedRules{3, 6}).block.differing_rule, "items");
  all.Write8(SET_RULE + 0x05, 1);
  all.Write8(SET_RULE + 0x06, 20);
  all.Write8(ITEM_FREQUENCY, 0);
  EXPECT_EQ(ReadResults(all, Orca::Mod::RankedRules{3, 6}).block.differing_rule, "handicap");
  all.Write8(SET_RULE + 0x05, 0);
  EXPECT_EQ(ReadResults(all, Orca::Mod::RankedRules{3, 6}).block.differing_rule, "damageRatio");
}

TEST(OrcaResults, RankedRulesThatCantBeReadAreNotRated)
{
  for (const auto& [address, rule] :
       std::map<u32, std::string>{{SET_RULE + 0x02, "stocks"},
                                  {SET_RULE + 0x04, "stocks"},
                                  {SET_RULE + 0x05, "handicap"},
                                  {SET_RULE + 0x06, "damageRatio"},
                                  {SET_RULE + 0x08, "timeMinutes"},
                                  {ITEM_FREQUENCY, "items"}})
  {
    SCOPED_TRACE(fmt::format("{:08x}", address));
    FakeMemory m = RankedResult();
    m.bytes.erase(address);
    const Reading reading = ReadResults(m, RULES);
    EXPECT_EQ(reading.block.differing_rule, rule);
    EXPECT_EQ(Judge(reading.block, 500).kind, Kind::Void);
    EXPECT_EQ(Judge(ReadResults(m).block, 500).kind, Kind::Win);
  }
  FakeMemory m = RankedResult();
  m.Write32(0x9018131C, 0);
  EXPECT_EQ(ReadResults(m, RULES).block.differing_rule, "stocks");
  EXPECT_EQ(Judge(ReadResults(m).block, 500).kind, Kind::Win);
}

TEST(OrcaResults, RankedRulesVerdictUsesFinalFramesAndReportsOnce)
{
  FakeMemory m = RankedResult();
  m.Write8(ITEM_FREQUENCY, 2);
  const Reading bad = ReadResults(m, RULES);
  ResultsTracker tracker;
  tracker.Store(0, At(Scene::Other), 0);
  tracker.Store(1, At(Scene::Fight), 0);
  tracker.Store(2, bad, 0);
  EXPECT_TRUE(tracker.Confirm(1, -1).empty());
  m.Write8(ITEM_FREQUENCY, 0);
  tracker.Store(2, ReadResults(m, RULES), 0);
  auto out = tracker.Confirm(2, -1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].kind, Kind::Win);
  tracker.Store(3, At(Scene::Fight), 0);
  tracker.Store(4, bad, 0);
  tracker.Store(5, bad, 0);
  out = tracker.Confirm(5, -1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].kind, Kind::Void);
  EXPECT_EQ(out[0].why, "rules-items");
  EXPECT_TRUE(tracker.Confirm(5, -1).empty());
}

TEST(OrcaResults, FourSeatJointWinnersKeepSeatOrderedDetail)
{
  FakeMemory m = Game("scVsResult");
  m.Write8(RESULT_INFO + 0x1378, 2);
  m.Write16(RESULT_INFO + 0x0E, 1);
  for (u32 port = 0; port < 4; ++port)
    m.Write8(RESULT_INFO + 0x24 + port * 0x2AC + 0x06, port % 2);
  SetPort(m, 0, 0, 0, 3);
  SetPort(m, 1, 0, 0, 2);
  SetPort(m, 2, 0, 1, 0);
  SetPort(m, 3, 0, 0, 3);
  m.writes = 0;
  const auto reading = ReadResults(m);
  const auto g = Judge(reading.block, 9000);
  EXPECT_EQ(g.kind, Kind::Win);
  EXPECT_EQ(g.winner_port, 2);
  EXPECT_EQ(g.winning_ports, 5u);
  EXPECT_EQ(g.DetailJson(), R"({"f":9000,"st":2,"c":[0,3,62,62],"s":[0,0,1,0],"to":0})");
  EXPECT_EQ(m.writes, 0);
  m.Write8(RESULT_INFO + 0x24 + 2 * 0x2AC + 0x06, 1);
  EXPECT_EQ(Judge(ReadResults(m).block, 9000).why, "teams");
  m.Write8(RESULT_INFO + 0x24 + 2 * 0x2AC + 0x06, 0);
  SetPort(m, 2, 1, 1, 0);
  EXPECT_EQ(Judge(ReadResults(m).block, 9000).why, "ports");
}

TEST(OrcaResults, FourSeatResultsWaitForConfirmationAndRollbackReplacesTheWinner)
{
  auto m = Game("scVsResult");
  m.Write8(RESULT_INFO + 0x1378, 2);
  SetPort(m, 0, 0, 1, 0);
  SetPort(m, 1, 0, 0, 2);
  SetPort(m, 2, 0, 1, 0);
  SetPort(m, 3, 0, 0, 3);
  for (u32 port = 0; port < 4; ++port)
    m.Write8(RESULT_INFO + 0x24 + port * 0x2AC + 0x06, port % 2);
  ResultsTracker tracker;
  tracker.Store(0, At(Scene::Other), 0);
  tracker.Store(1, At(Scene::Fight), 0);
  tracker.Confirm(1, -1);
  tracker.Store(2, ReadResults(m), 0);
  EXPECT_TRUE(tracker.Confirm(1, -1).empty());
  SetPort(m, 0, 0, 0, 2);
  SetPort(m, 1, 0, 1, 0);
  SetPort(m, 2, 0, 0, 3);
  SetPort(m, 3, 0, 1, 0);
  tracker.Store(2, ReadResults(m), 0);
  const auto out = tracker.Confirm(2, -1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].kind, Kind::Win);
  EXPECT_EQ(out[0].winner_port, 1);
  EXPECT_EQ(out[0].start, 1);
  EXPECT_TRUE(tracker.Confirm(2, -1).empty());
}

TEST(OrcaResults, NativeTeamByteMatchesTheRetainedFourMachineResultRecords)
{
  constexpr std::array<std::array<u8, 16>, 4> records{{
      {0, 0, 0, 0, 1, 0, 0, 80, 0, 0, 1, 0, 0, 0, 0, 0},
      {3, 0, 3, 1, 2, 1, 1, 80, 0, 0, 0, 0, 0, 0, 2, 2},
      {7, 0, 1, 2, 3, 2, 0, 80, 0, 0, 1, 0, 0, 0, 0, 1},
      {20, 0, 3, 3, 4, 3, 1, 80, 0, 0, 0, 0, 0, 0, 3, 3},
  }};
  auto m = Game("scVsResult");
  m.Write8(RESULT_INFO + 0x1378, 2);
  m.Write16(RESULT_INFO + 0x0E, 2);
  for (u32 port = 0; port < 4; ++port)
    for (u32 byte = 0; byte < 16; ++byte)
      m.Write8(RESULT_INFO + 0x24 + port * 0x2AC + byte, records[port][byte]);
  const auto reading = ReadResults(m);
  for (int port = 0; port < 4; ++port)
    EXPECT_EQ(reading.block.ports[port].team, port % 2);
  const auto g = Judge(reading.block, 9000);
  EXPECT_EQ(g.kind, Kind::Win);
  EXPECT_EQ(g.winning_ports, 5u);
  EXPECT_EQ(g.DetailJson(), R"({"f":9000,"st":2,"c":[0,3,7,20],"s":[1,0,1,0],"to":0})");
  for (int first = 0; first < 3; ++first)
    for (int second = 0; second < 3; ++second)
      if (first != second)
      {
        for (u32 port = 0; port < 4; ++port)
          m.Write8(RESULT_INFO + 0x24 + port * 0x2AC + 0x06, port % 2 ? second : first);
        EXPECT_EQ(Judge(ReadResults(m).block, 9000).winning_ports, 5u);
      }
}

namespace
{
ResultBlock Block(int place0, int place1, int stocks0, int stocks1, int decision = 2)
{
  ResultBlock b;
  b.mode = 1;
  b.stage = 2;
  b.end = 1;
  b.decision = decision;
  b.ports[0] = {true, true, 0, stocks0, place0, 0};
  b.ports[1] = {true, true, 3, stocks1, place1, 1};
  b.firsts = (place0 == 0) + (place1 == 0);
  b.first_teams = 1;
  return b;
}

// Two pairs, ports 1 and 3 against 2 and 4, with every player's own rank and each team's.
ResultBlock Teams(std::array<int, 4> places, std::array<int, 4> stocks, int rank0, int rank1)
{
  ResultBlock b = Block(0, 1, 0, 0, 3);
  b.firsts = 0;
  for (int port = 0; port < 4; ++port)
  {
    b.ports[port] = {true, true, port, stocks[port], places[port], port % 2};
    b.firsts += places[port] == 0;
  }
  b.teams = true;
  b.team = {TeamResult{true, rank0}, TeamResult{true, rank1}, TeamResult{}};
  b.first_teams = (rank0 == 0) + (rank1 == 0);
  return b;
}

EndRead GameSet(const ResultBlock& block, std::optional<ResultBlock> sudden = std::nullopt)
{
  EndRead end;
  end.state = 0x90;
  end.game_set = true;
  end.decision = block.decision;
  end.block = block;
  end.sudden = std::move(sudden);
  return end;
}

EndVerdict Decide(const EndRead& end)
{
  return DecideAtGameSet(end, std::nullopt, std::nullopt, 500);
}

using Outcome = EndVerdict::Kind;
using Later = ResultsTracker::DecidedLater::Kind;

EarlyGate Open(int final_frame)
{
  EarlyGate gate;
  gate.session = true;
  gate.seats_plugged = true;
  gate.final_frame = final_frame;
  return gate;
}

struct Fight
{
  ResultsTracker tracker;
  int frame = 0;
  bool session = true;
  std::vector<GameResult> out;
  std::vector<ResultsTracker::DecidedLater> later;

  void Step(const Reading& r, int frames = 1)
  {
    for (int i = 0; i < frames; ++i, ++frame)
    {
      tracker.Store(frame, r, 0);
      if (session)
        tracker.SetEarlyGate(Open(frame));
      for (GameResult& g : tracker.Confirm(frame, -1))
        out.push_back(std::move(g));
      for (auto& l : tracker.TakeDecidedLater())
        later.push_back(std::move(l));
    }
  }
  void Play(int frames)
  {
    Reading r = At(Scene::Fight);
    r.end = EndRead{};
    Step(r, frames);
  }
  void Set(const EndRead& end, int frames)
  {
    Reading r = At(Scene::Fight);
    r.end = end;
    Step(r, frames);
  }
  void Results(const ResultBlock& block)
  {
    Reading r = At(Scene::Results);
    r.block = block;
    Step(r, 5);
  }
};
}

TEST(OrcaGameSet, DecidesWhatTheResultsScreenWould)
{
  EndVerdict v = Decide(GameSet(Block(1, 0, 0, 2)));
  ASSERT_EQ(v.kind, Outcome::Decided);
  EXPECT_EQ(v.result.kind, Kind::Win);
  EXPECT_EQ(v.result.winner_port, 1);
  EXPECT_TRUE(v.result.early);
  EXPECT_EQ(v.result.decided_frame, 500);
  EXPECT_EQ(v.result.DetailJson(), Judge(Block(1, 0, 0, 2), 500).DetailJson());

  v = Decide(GameSet(Block(0, 1, 2, 1, 1)));
  ASSERT_EQ(v.kind, Outcome::Decided);
  EXPECT_EQ(v.result.winner_port, 0);
  EXPECT_TRUE(v.result.timeout);

  EXPECT_EQ(Decide(GameSet(Block(0, 0, 2, 2, 1))).kind, Outcome::Pending);
  EXPECT_EQ(Decide(GameSet(Block(0, 0, 0, 0, 2))).kind, Outcome::Pending);

  v = Decide(GameSet(Teams({1, 0, 2, 3}, {0, 1, 0, 0}, 1, 0)));
  ASSERT_EQ(v.kind, Outcome::Decided);
  EXPECT_EQ(v.result.winning_ports, 10u);

  ResultBlock cpu = Block(0, 1, 1, 0);
  cpu.ports[1].human = false;
  v = Decide(GameSet(cpu));
  ASSERT_EQ(v.kind, Outcome::Decided);
  EXPECT_EQ(v.result.kind, Kind::Void);
  EXPECT_EQ(v.result.why, "ports");
}

TEST(OrcaGameSet, NeverGuesses)
{
  for (const int decision : {0, 4, 5, 6, 7, 8, 9, 10, 255})
    EXPECT_EQ(Decide(GameSet(Block(0, 1, 1, 0, decision))).kind, Outcome::Undecided) << decision;
  EndRead unread = GameSet(Block(0, 1, 1, 0));
  unread.block.reset();
  EXPECT_EQ(Decide(unread).kind, Outcome::Undecided);
  EXPECT_EQ(Decide(GameSet(Block(1, 2, 1, 0))).kind, Outcome::Undecided);
  ResultBlock teams = Teams({1, 0, 2, 3}, {0, 1, 0, 0}, 1, 0);
  teams.team[0].rank = -1;
  EXPECT_EQ(Decide(GameSet(teams)).kind, Outcome::Undecided);
  EXPECT_EQ(DecideAtGameSet(GameSet(Block(0, 1, 1, 0)), SetBlock::SetState{}, std::nullopt, 500).kind,
            Outcome::Undecided);
}

TEST(OrcaGameSet, TheSuddenDeathDecidesOnlyWithOneWinner)
{
  const ResultBlock tie = Block(0, 0, 2, 2, 1);
  const auto decide = [&](const EndRead& end) {
    return DecideAtSuddenDeath(tie, end, std::nullopt, std::nullopt, 900);
  };
  const EndVerdict v = decide(GameSet(tie, Block(1, 0, 0, 1)));
  ASSERT_EQ(v.kind, Outcome::Decided);
  EXPECT_EQ(v.result.kind, Kind::Win);
  EXPECT_EQ(v.result.winner_port, 1);
  EXPECT_EQ(v.result.stocks[0], 2);
  EXPECT_EQ(v.result.decided_frame, 900);
  EXPECT_EQ(decide(GameSet(tie, Block(0, 0, 0, 0))).kind, Outcome::Undecided);
  EXPECT_EQ(decide(GameSet(tie)).kind, Outcome::Undecided);
  EXPECT_EQ(decide(GameSet(tie, Block(1, 0, 0, 1, 9))).kind, Outcome::Undecided);
  ResultBlock no_contest = tie;
  no_contest.decision = 9;
  EXPECT_EQ(decide(GameSet(no_contest, Block(1, 0, 0, 1))).kind, Outcome::Undecided);
  // The winner there was not tied for first before it.
  EXPECT_EQ(DecideAtSuddenDeath(Block(0, 2, 2, 2, 1), GameSet(tie, Block(1, 0, 0, 1)), std::nullopt,
                                std::nullopt, 900)
                .kind,
            Outcome::Undecided);
}

TEST(OrcaGameSet, TeamGamesFollowTheTeamsRank)
{
  // 3 and 0 stocks against 2 and 2: the best player is on the losing team.
  const ResultBlock block = Teams({0, 1, 3, 1}, {3, 2, 0, 2}, 1, 0);
  const GameResult g = Judge(block, 700);
  EXPECT_EQ(g.kind, Kind::Win);
  EXPECT_EQ(g.winning_ports, 10u);
  EXPECT_EQ(g.winner_port, 1);
  EXPECT_EQ(Decide(GameSet(block)).result.winning_ports, 10u);

  // The players' ranks stay tied after a team sudden death; only the teams' are merged.
  EXPECT_EQ(Judge(Teams({0, 0, 0, 0}, {1, 1, 1, 1}, 1, 0), 700).winning_ports, 10u);
  const ResultBlock tie = Teams({0, 0, 0, 0}, {1, 1, 1, 1}, 0, 0);
  EXPECT_EQ(Judge(tie, 700).kind, Kind::Draw);
  EXPECT_EQ(Decide(GameSet(tie)).kind, Outcome::Pending);
  const EndVerdict v = DecideAtSuddenDeath(
      tie, GameSet(tie, Teams({0, 1, 2, 3}, {1, 0, 0, 0}, 0, 1)), std::nullopt, std::nullopt, 900);
  ASSERT_EQ(v.kind, Outcome::Decided);
  EXPECT_EQ(v.result.winning_ports, 5u);

  ResultBlock unread = block;
  unread.team[1].rank = -1;
  EXPECT_EQ(Judge(unread, 700).why, "teams");
}

TEST(OrcaGameSet, ReadsTheTeamsAndBothResultInfos)
{
  FakeMemory m = Game("scMelee");
  constexpr u32 SCENE = 0x80910000, INFO = 0x80930000, RULE = 0x80940000, SUDDEN = 0x80950000;
  m.Fill(SCENE + 4, 0x100);
  m.Fill(INFO, 0x120);
  m.Fill(RULE, 0xD0);
  m.Fill(RESULT_INFO, 0x137C);
  m.Fill(SUDDEN, 0x137C);
  m.Write32(SCENE + 0x58, RULE);
  m.Write32(SCENE + 0x68, INFO);
  m.Write32(RULE + 0xCC, SUDDEN);
  EXPECT_FALSE(ReadEnd(m)->game_set);
  m.Write8(SCENE + 0xD8, 0x90);
  // The bit alone is the fight before's (no rule operator at +0x54 yet): not a game set.
  EXPECT_FALSE(ReadEnd(m)->game_set);
  m.Write32(SCENE + 0x54, RULE);
  m.Write8(INFO + 0x11B, 0x10);
  m.Write8(RESULT_INFO + 0x02, 1);
  m.Write8(RESULT_INFO + 0x0F, 2);
  m.Write8(RESULT_INFO + 0x10, 1);
  m.Write8(RESULT_INFO + 0x12D8 + 0x30 + 0x2C, 1);
  m.Write8(RESULT_INFO + 0x12D8 + 0x30 + 0x2E, 1);
  m.Write8(RESULT_INFO + 0x1378, 3);
  m.Write8(SUDDEN + 0x1378, 2);
  m.writes = 0;
  const auto end = ReadEnd(m);
  ASSERT_TRUE(end && end->game_set && end->block && end->sudden);
  EXPECT_TRUE(end->quit);
  EXPECT_EQ(end->decision, 3);
  EXPECT_TRUE(end->block->teams);
  EXPECT_EQ(end->block->firsts, 2);
  EXPECT_EQ(end->block->first_teams, 1);
  EXPECT_EQ(end->block->team[1], (TeamResult{true, 1}));
  EXPECT_EQ(end->sudden->decision, 2);
  EXPECT_EQ(m.writes, 0);
  EXPECT_FALSE(ReadEnd(Game("scVsResult")));
}

TEST(OrcaGameSet, AGameIsReportedOnceAndFollowedToItsResultsScreen)
{
  const ResultBlock won = Block(0, 1, 2, 0);
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  ASSERT_TRUE(f.tracker.OpenGameStart());
  f.Set(GameSet(won), 1);
  ASSERT_EQ(f.out.size(), 1u);
  EXPECT_TRUE(f.out[0].early);
  EXPECT_EQ(f.out[0].decided_frame, 55);
  EXPECT_EQ(f.out[0].start, 5);
  EXPECT_FALSE(f.tracker.OpenGameStart());
  EXPECT_TRUE(f.tracker.DecidedGame());
  // The other player leaves; the game goes on alone.
  f.session = false;
  f.Set(GameSet(won), 100);
  f.tracker.Shift(1000);
  f.frame += 1000;
  EXPECT_TRUE(f.later.empty());
  f.Step(At(Scene::Between), 5);
  f.Results(won);
  EXPECT_EQ(f.out.size(), 1u);
  ASSERT_EQ(f.later.size(), 2u);
  EXPECT_EQ(f.later[0].kind, Later::FightLeft);
  EXPECT_EQ(f.later[0].game.end_frame, 1156);
  EXPECT_EQ(f.later[0].game.decided_frame, 1055);
  EXPECT_EQ(f.later[1].kind, Later::Over);
  EXPECT_TRUE(f.later[1].agrees);
  EXPECT_FALSE(f.tracker.DecidedGame());
  // The next game is a new one.
  f.session = true;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  f.Set(GameSet(Block(1, 0, 0, 1)), 10);
  ASSERT_EQ(f.out.size(), 2u);
  EXPECT_EQ(f.out[1].winner_port, 1);
}

TEST(OrcaGameSet, ALaterReadingNeverReplacesTheResult)
{
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  f.Set(GameSet(Block(0, 1, 2, 0)), 10);
  EndRead quit = GameSet(Block(0, 1, 2, 0, 9));
  quit.quit = true;
  f.Set(quit, 10);
  f.Results(Block(0, 1, 2, 0, 9));
  ASSERT_EQ(f.out.size(), 1u);
  ASSERT_EQ(f.later.size(), 2u);
  EXPECT_FALSE(f.later[1].agrees);
  EXPECT_EQ(f.later[1].game.winner_port, 0);

  Fight skipped;
  skipped.Step(At(Scene::Other), 5);
  skipped.Play(50);
  skipped.Set(GameSet(Block(0, 1, 2, 0)), 10);
  skipped.Step(At(Scene::Other), 5);
  EXPECT_EQ(skipped.out.size(), 1u);
  EXPECT_EQ(skipped.later.size(), 2u);
}

TEST(OrcaGameSet, ATieWaitsForItsSuddenDeath)
{
  const ResultBlock tie = Block(0, 0, 2, 2, 1);
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  f.Set(GameSet(tie), 20);
  EXPECT_TRUE(f.out.empty());
  EXPECT_TRUE(f.tracker.OpenGameStart());
  f.Play(30);
  EXPECT_TRUE(f.out.empty());
  f.Set(GameSet(tie, Block(1, 0, 0, 1)), 20);
  ASSERT_EQ(f.out.size(), 1u);
  EXPECT_EQ(f.out[0].winner_port, 1);
  EXPECT_EQ(f.out[0].decided_frame, 105);
  f.Results(Block(1, 0, 2, 2, 1));
  ASSERT_EQ(f.later.size(), 2u);
  EXPECT_TRUE(f.later[1].agrees);

  // Drawn there as well: the results screen's own order decides, as before.
  Fight drawn;
  drawn.Step(At(Scene::Other), 5);
  drawn.Play(50);
  drawn.Set(GameSet(tie), 20);
  drawn.Play(30);
  drawn.Set(GameSet(tie, tie), 20);
  EXPECT_TRUE(drawn.out.empty());
  drawn.Results(Block(1, 0, 2, 2, 1));
  ASSERT_EQ(drawn.out.size(), 1u);
  EXPECT_FALSE(drawn.out[0].early);
  EXPECT_TRUE(drawn.later.empty());
}

TEST(OrcaGameSet, OnlyFramesEveryPlayerPlayedDecide)
{
  const ResultBlock won = Block(0, 1, 2, 0);
  const auto finish = [&](Fight& f) {
    EXPECT_TRUE(f.out.empty());
    EXPECT_TRUE(f.tracker.OpenGameStart());
    f.Results(won);
    ASSERT_EQ(f.out.size(), 1u);
    EXPECT_FALSE(f.out[0].early);
    EXPECT_TRUE(f.later.empty());
  };
  {
    Fight f;
    f.Step(At(Scene::Other), 5);
    f.Play(50);
    f.session = false;
    f.Set(GameSet(won), 1);
    // A session that comes back doesn't make up for it.
    f.session = true;
    f.Set(GameSet(won), 10);
    finish(f);
  }
  {
    // Alone before game set, then a session again.
    Fight f;
    f.Step(At(Scene::Other), 5);
    f.Play(50);
    f.session = false;
    f.Play(5);
    f.session = true;
    f.Set(GameSet(won), 10);
    finish(f);
  }
  {
    Fight f;
    f.Step(At(Scene::Other), 5);
    f.Play(50);
    f.tracker.CloseEarly("test");
    f.Set(GameSet(won), 10);
    finish(f);
  }
  for (const bool plugged : {false, true})
  {
    Fight f;
    f.Step(At(Scene::Other), 5);
    f.Play(50);
    Reading r = At(Scene::Fight);
    r.end = GameSet(won);
    f.tracker.Store(f.frame, r, 0);
    EarlyGate gate = Open(f.frame);
    gate.seats_plugged = plugged;
    gate.stop_frame = f.frame;
    f.tracker.SetEarlyGate(gate);
    EXPECT_TRUE(f.tracker.Confirm(f.frame, -1).empty());
    ++f.frame;
    finish(f);
  }
}

TEST(OrcaGameSet, AFrameARollbackCanStillChangeIsNotConsumed)
{
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  // The pad used at frame 55 was wrong: 56 and later were made from it.
  Reading set = At(Scene::Fight);
  set.end = GameSet(Block(0, 1, 2, 0));
  Reading play = At(Scene::Fight);
  play.end = EndRead{};
  f.tracker.Store(55, play, 0);
  f.tracker.Store(56, set, 0);
  f.tracker.Store(57, set, 0);
  f.tracker.SetEarlyGate(Open(55));
  EXPECT_TRUE(f.tracker.Confirm(57, -1).empty());
  EXPECT_FALSE(f.tracker.DecidedGame());
  // The re-run has no game set until 58, and the other player wins it.
  f.tracker.Store(56, play, 0);
  f.tracker.Store(57, play, 0);
  set.end = GameSet(Block(1, 0, 0, 1));
  f.tracker.Store(58, set, 0);
  f.tracker.SetEarlyGate(Open(58));
  const auto out = f.tracker.Confirm(58, -1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].winner_port, 1);
  EXPECT_EQ(out[0].decided_frame, 58);
}

namespace
{
using Orca::Engine::PlayerStats;

EndRead WithStats(EndRead end, const PlayerStats& stats)
{
  end.stats = stats;
  return end;
}
}

TEST(OrcaGameSet, TheNumbersAreThoseOfTheGameSetFrame)
{
  const ResultBlock won = Block(0, 1, 2, 0);
  const PlayerStats stats{{85, 120, -1, -1}, {3, 1, -1, -1}};
  const PlayerStats other{{0, 0, -1, -1}, {9, 9, -1, -1}};
  for (const bool session : {true, false})
  {
    Fight f;
    f.Step(At(Scene::Other), 5);
    f.Play(50);
    f.session = session;
    f.Set(WithStats(GameSet(won), stats), 1);
    f.Set(WithStats(GameSet(won), other), 20);
    f.Results(won);
    ASSERT_EQ(f.out.size(), 1u);
    EXPECT_EQ(f.out[0].early, session);
    EXPECT_EQ(f.out[0].stats, stats);
  }
}

TEST(OrcaGameSet, TheNumbersNeverDecideWhetherTwoResultsAgree)
{
  const ResultBlock won = Block(0, 1, 2, 0);
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  f.Set(WithStats(GameSet(won), {{85, 120, -1, -1}, {3, 1, -1, -1}}), 10);
  // A game set read anew after the decision changes nothing.
  f.Set(WithStats(GameSet(won), {{1, 2, -1, -1}, {3, 4, -1, -1}}), 10);
  f.Results(won);
  ASSERT_EQ(f.later.size(), 2u);
  EXPECT_TRUE(f.later[1].agrees);
  // And they are not in the report.
  ASSERT_NE(f.out[0].stats, PlayerStats{});
  GameResult without = f.out[0];
  without.stats = {};
  EXPECT_EQ(f.out[0].DetailJson(), without.DetailJson());
}

TEST(OrcaGameSet, AReRunReplacesTheNumbers)
{
  const ResultBlock won = Block(0, 1, 2, 0);
  const PlayerStats stats{{85, 120, -1, -1}, {3, 1, -1, -1}};
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  Reading set = At(Scene::Fight);
  set.end = WithStats(GameSet(won), {{80, 120, -1, -1}, {2, 1, -1, -1}});
  f.tracker.Store(55, set, 0);
  f.tracker.SetEarlyGate(Open(54));
  EXPECT_TRUE(f.tracker.Confirm(55, -1).empty());
  set.end = WithStats(GameSet(won), stats);
  f.tracker.Store(55, set, 0);
  f.tracker.SetEarlyGate(Open(55));
  const auto out = f.tracker.Confirm(55, -1);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].stats, stats);
}

TEST(OrcaGameSet, ASuddenDeathGivesThePercentAndTheGameBeforeItTheGrabs)
{
  const ResultBlock tie = Block(0, 0, 2, 2, 1);
  for (const bool drawn : {false, true})
  {
    Fight f;
    f.Step(At(Scene::Other), 5);
    f.Play(50);
    f.Set(WithStats(GameSet(tie), {{40, 88, -1, -1}, {5, 6, -1, -1}}), 20);
    f.Play(30);
    const EndRead sudden = GameSet(tie, drawn ? tie : Block(1, 0, 0, 1));
    f.Set(WithStats(sudden, {{0, 312, -1, -1}, {0, 1, -1, -1}}), 20);
    f.Results(Block(1, 0, 2, 2, 1));
    ASSERT_EQ(f.out.size(), 1u);
    EXPECT_EQ(f.out[0].early, !drawn);
    EXPECT_EQ(f.out[0].stats, (PlayerStats{{0, 312, -1, -1}, {5, 6, -1, -1}}));
  }
}

TEST(OrcaGameSet, ANoContestHasNoNumbers)
{
  const ResultBlock none = Block(0, 1, 2, 0, 9);
  Fight f;
  f.Step(At(Scene::Other), 5);
  f.Play(50);
  f.Set(WithStats(GameSet(none), {{85, 120, -1, -1}, {3, 1, -1, -1}}), 10);
  f.Results(none);
  ASSERT_EQ(f.out.size(), 1u);
  EXPECT_EQ(f.out[0].kind, Kind::Void);
  EXPECT_EQ(f.out[0].stats, PlayerStats{});
}
