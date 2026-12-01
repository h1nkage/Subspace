// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Core/Orca/Games/Brawl/MatchBlock.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/Rulesets.h"
#include "Core/Orca/UX/RankedSteps.h"
#include "Core/Orca/Games/Brawl/StageCursors.h"
#include "InputCommon/GCPadStatus.h"

using namespace Orca::UX;
using Ranked::StageMask;
using Ranked::StepKind;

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
    if (track_writes)
      recorded.push_back(a);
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
  void Fill(u32 a, u32 n, u8 v = 0)
  {
    for (u32 i = 0; i < n; ++i)
      bytes[a + i] = v;
  }
  void Text(u32 a, std::string_view s)
  {
    for (size_t i = 0; i < s.size(); ++i)
      bytes[a + static_cast<u32>(i)] = static_cast<u8>(s[i]);
    bytes[a + static_cast<u32>(s.size())] = 0;
  }
  bool track_writes = false;
  std::vector<u32> recorded;
  std::map<u32, u8> bytes;
};

constexpr u32 SCENE = 0x80910000;
constexpr u32 SCENE_NAME = 0x80920000;
constexpr u32 TASK = 0x80930000;
constexpr u32 RESULT_INFO = 0x9017F420;
constexpr u32 MODE_MELEE = 0x90180F20;

constexpr int POS_LEGAL[9] = {5, 6, 7, 8, 4, 2, 0, 1, 3};
int PosOf(int legal)
{
  for (int p = 0; p < 9; ++p)
  {
    if (POS_LEGAL[p] == legal)
      return p;
  }
  return -1;
}

void SetScene(FakeMemory& m, std::string_view scene)
{
  m.Fill(SCENE_NAME, 0x20);
  m.Text(SCENE_NAME, scene);
}

void SetResult(FakeMemory& m, int winner)
{
  m.Write8(RESULT_INFO + 0x01, 1);
  m.Write16(RESULT_INFO + 0x0E, 1);
  for (u32 port = 0; port < 2; ++port)
  {
    const u32 rec = RESULT_INFO + 0x24 + port * 0x2AC;
    m.Write8(rec + 0x00, port == 0 ? 0x00 : 0x03);
    m.Write8(rec + 0x01, 0);
    m.Write8(rec + 0x0A, static_cast<int>(port) == winner ? 1 : 0);
    m.Write8(rec + 0x0E, static_cast<int>(port) == winner ? 0 : 1);
  }
}

u32 BitsOf(StageMask legal)
{
  u32 bits = 0;
  for (int i = 0; i < 9; ++i)
  {
    if (legal & (1u << i))
      bits |= 1u << PosOf(i);
  }
  return bits;
}

MatchBlock::State Block(const FakeMemory& m)
{
  const auto s = MatchBlock::Read(m);
  EXPECT_TRUE(s.has_value());
  return s.value_or(MatchBlock::State{});
}

void Hold(FakeMemory& m, int port, u8 buttons)
{
  auto c = StageCursors::Read(m);
  ASSERT_TRUE(c);
  if (c->cursors[port].now == StageCursors::HELD_ALL)
    c->cursors[port].seen = 0;
  c->cursors[port].now = buttons;
  StageCursors::Write(m, *c);
}

constexpr u8 BTN_A = StageCursors::BTN_A;
constexpr u8 BTN_B = StageCursors::BTN_B;
constexpr u8 BTN_X = StageCursors::BTN_X;
}

TEST(OrcaRankedSteps, BrawlBanIsOptionalMetaKnightAndIceClimbersClauses)
{
  const Ranked::Ruleset& r = Rulesets::Brawl2025();
  Ranked::SetView v;
  v.game = 2;
  v.last_winner = 0;
  Ranked::Plan plan = Ranked::PlanGame(r, v);
  ASSERT_EQ(plan.steps.size(), 2u);
  EXPECT_EQ(plan.steps[0], (Ranked::Step{StepKind::Ban, 0, 1, true, 30}));
  EXPECT_EQ(Ranked::DefaultStrikes(plan, 0, 0, 0), 0);
  v.characters = {0x10, 0x00};
  plan = Ranked::PlanGame(r, v);
  EXPECT_EQ(plan.available & (1 << 5), 0);
  v = {};
  v.characters = {0x18, 0x00};
  plan = Ranked::PlanGame(r, v);
  ASSERT_EQ(plan.steps.size(), 1u);
  EXPECT_EQ(plan.steps[0].kind, StepKind::Pick);
  EXPECT_EQ(plan.steps[0].port, 1);
  EXPECT_EQ(plan.available, r.All());
  v.characters = {0x18, 0x18};
  EXPECT_EQ(Ranked::PlanGame(r, v).steps.size(), 3u);
}

TEST(OrcaRankedSteps, CoinIsFairAndTheSameEverywhere)
{
  int ones = 0;
  for (int i = 0; i < 2000; ++i)
    ones += MatchBlock::CoinFromCode("ROOM" + std::to_string(i * 7919));
  EXPECT_GT(ones, 900);
  EXPECT_LT(ones, 1100);
  EXPECT_EQ(MatchBlock::CoinFromCode("K7Q2"), MatchBlock::CoinFromCode("K7Q2"));
}

FakeMemory Game(std::string_view scene)
{
  FakeMemory m;
  m.Fill(0x805A0060, 4);
  m.Fill(0x80900000, 0x10);
  m.Fill(SCENE, 0x400);
  m.Write32(0x805A0060, 0x80900000);
  m.Write32(0x80900004, SCENE);
  m.Write32(SCENE, SCENE_NAME);
  m.Fill(SCENE_NAME, 0x20);
  m.Text(SCENE_NAME, scene);
  m.Write32(SCENE + 0x3AC, TASK);
  m.Fill(TASK, 0x300);
  m.Fill(0x805A00E0, 4);
  m.Fill(0x90181300, 0x40);
  m.Write32(0x805A00E0, 0x90181300);
  m.Write32(0x90181308, MODE_MELEE);
  m.Write32(0x90181318, RESULT_INFO);
  m.Fill(MODE_MELEE, 0x100);
  m.Fill(RESULT_INFO, 0x24 + 4 * 0x2AC + 4);
  for (u32 port = 0; port < 4; ++port)
    m.Write8(RESULT_INFO + 0x24 + port * 0x2AC + 0x01, 3);
  m.Fill(MatchBlock::BASE, 0x200, 0x3A);
  m.Write32(MatchBlock::BASE, FreeSpace::kMatchBlockOriginalWord);
  return m;
}

TEST(OrcaMatchBlock, RoundTripsAndWritesOnlyWhatChanged)
{
  FakeMemory m = Game("scSelctCharacter");
  EXPECT_FALSE(MatchBlock::Read(m).has_value());
  MatchBlock::State s = MatchBlock::State::Fresh(MatchBlock::MODE_RANKED, 1, 1);
  s.score = {1, 0};
  s.won_on = {0x0100, 0};
  s.deadline = 123456;
  EXPECT_GT(MatchBlock::Write(m, s), 0);
  EXPECT_EQ(MatchBlock::Read(m), s);
  EXPECT_EQ(MatchBlock::Write(m, s), 0);
  EXPECT_EQ(MatchBlock::Clear(m), 4);
  EXPECT_FALSE(MatchBlock::Read(m).has_value());
  EXPECT_EQ(MatchBlock::Clear(m), 0);
  EXPECT_EQ(m.Read32(MatchBlock::BASE), FreeSpace::kMatchBlockOriginalWord);
  EXPECT_GT(MatchBlock::Write(m, s), 0);
  MatchBlock::Clear(m);
  m.Write32(MatchBlock::BASE, 0x12345678);
  EXPECT_EQ(MatchBlock::Write(m, s), 0);
  EXPECT_FALSE(MatchBlock::Read(m).has_value());
}

namespace
{
}

TEST(OrcaRankedSteps, AgreementIsLegalInPlayAndNotStruck)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  Ranked::SetView set;
  Ranked::Plan plan = Ranked::PlanGame(rules, set);
  EXPECT_EQ(plan.agreeable, rules.starters);
  Ranked::Progress p = Ranked::Begin(rules, plan);
  EXPECT_FALSE(Ranked::Propose(plan, &p, 0, 5));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, 3));
  EXPECT_FALSE(Ranked::Propose(plan, &p, 0, 3));
  EXPECT_EQ(p.picked, -1);
  ASSERT_TRUE(Ranked::Strike(rules, plan, &p, 3));
  EXPECT_EQ(p.prefs[0], -1);
  EXPECT_FALSE(Ranked::Propose(plan, &p, 1, 3));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 1, 4));
  EXPECT_TRUE(Ranked::Withdraw(&p, 1));
  EXPECT_FALSE(Ranked::Withdraw(&p, 1));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 1, 4));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, 4));
  EXPECT_EQ(p.picked, 4);
  EXPECT_EQ(Ranked::Current(plan, p), nullptr);
  EXPECT_FALSE(Ranked::Propose(plan, &p, 0, 2));
  set.game = 2;
  set.last_winner = 1;
  set.won_on = {1 << 3, 0};
  set.characters = {rules.ice_climbers, 0};
  plan = Ranked::PlanGame(rules, set);
  EXPECT_EQ(plan.agreeable, static_cast<StageMask>(0x7F & ~(1 << 5)));
  EXPECT_FALSE(plan.available & (1 << 3));
  Ranked::Progress q = Ranked::Begin(rules, plan);
  EXPECT_TRUE(Ranked::Propose(plan, &q, 0, 3));
  EXPECT_FALSE(Ranked::Propose(plan, &q, 1, 5));
  EXPECT_TRUE(Ranked::Propose(plan, &q, 1, 3));
  EXPECT_EQ(q.picked, 3);
}

TEST(OrcaRankedSteps, CasualCoinIsTheSameEverywhereAndFair)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  EXPECT_EQ(Ranked::CasualSeed(77, 1, 2), Ranked::CasualSeed(77, 1, 2));
  EXPECT_NE(Ranked::CasualSeed(77, 1, 2), Ranked::CasualSeed(77, 1, 3));
  std::array<int, 2> chosen{};
  std::array<int, 7> defaults{};
  for (u32 room = 0; room < 500; ++room)
  {
    for (int game = 1; game <= 4; ++game)
    {
      const Ranked::Plan plan =
          Ranked::PlanCasual(rules, {}, Ranked::CasualSeed(room * 2654435761u, room & 1, game));
      ++chosen[Ranked::CasualChoice(plan)];
      const int d = Ranked::CasualDefault(plan, game & 1);
      ASSERT_GE(d, 0);
      ASSERT_LT(d, 7);
      ++defaults[d];
    }
  }
  EXPECT_GT(chosen[0], 900);
  EXPECT_GT(chosen[1], 900);
  for (const int n : defaults)
    EXPECT_GT(n, 180);
  Ranked::SetView ic;
  ic.characters = {rules.ice_climbers, 0};
  for (u32 seed = 0; seed < 200; ++seed)
  {
    const Ranked::Plan plan = Ranked::PlanCasual(rules, ic, seed);
    EXPECT_NE(Ranked::CasualDefault(plan, 0), 5);
    EXPECT_NE(Ranked::CasualDefault(plan, 1), 5);
  }
}

TEST(OrcaRankedSteps, ProgressCasualBothNameThenTheSameOrTheCoin)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  Ranked::SetView set;
  const Ranked::Plan plan = Ranked::PlanCasual(rules, set, 99);
  Ranked::Progress p = Ranked::Begin(rules, plan);
  EXPECT_EQ(p.frames, 15 * 60 + 30);
  EXPECT_EQ(Ranked::SecondsShown(rules, *Ranked::Current(plan, p), p.frames), 15);
  EXPECT_EQ(Ranked::SecondsShown(rules, *Ranked::Current(plan, p), 30), 0);
  EXPECT_FALSE(Ranked::Strike(rules, plan, &p, 0));
  EXPECT_FALSE(Ranked::Skip(rules, plan, &p));
  EXPECT_FALSE(Ranked::Pick(plan, &p, 0));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 1, 2));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 1, 3));
  EXPECT_EQ(p.picked, -1);
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, 3));
  EXPECT_EQ(p.picked, 3);
  EXPECT_EQ(Ranked::Current(plan, p), nullptr);
  EXPECT_FALSE(Ranked::Propose(plan, &p, 0, 4));
  Ranked::Progress d = Ranked::Begin(rules, plan);
  Ranked::Propose(plan, &d, 0, 1);
  Ranked::Propose(plan, &d, 1, 6);
  EXPECT_EQ(d.picked, Ranked::CasualChoice(plan) == 0 ? 1 : 6);
  EXPECT_EQ(Ranked::CasualResult(plan, {1, 6}), d.picked);
  EXPECT_EQ(Ranked::CasualResult(plan, {2, 2}), 2);
  Ranked::Progress q = Ranked::Begin(rules, plan);
  Ranked::Propose(plan, &q, 1, 6);
  for (int i = 0; i < 10000 && q.picked < 0; ++i)
    Ranked::Tick(rules, plan, &q);
  EXPECT_EQ(q.picked, Ranked::CasualResult(plan, {-1, 6}));
  set.characters = {rules.ice_climbers, 0};
  const Ranked::Plan ic = Ranked::PlanCasual(rules, set, 99);
  Ranked::Progress r = Ranked::Begin(rules, ic);
  EXPECT_FALSE(Ranked::Propose(ic, &r, 0, 5));
  EXPECT_EQ(r.prefs[0], -1);
}

TEST(OrcaRankedSteps, CasualRandomIsThePortsSeededDrawAndStaysAMarker)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  const s8 R = Ranked::PREF_RANDOM, N = Ranked::PREF_NONE;
  EXPECT_TRUE(Ranked::Named(R));
  EXPECT_TRUE(Ranked::Named(0));
  EXPECT_FALSE(Ranked::Named(N));
  EXPECT_FALSE(Ranked::Named(-100));
  for (u32 room = 0; room < 64; ++room)
  {
    for (int game = 1; game <= 3; ++game)
    {
      const Ranked::Plan plan =
          Ranked::PlanCasual(rules, {}, Ranked::CasualSeed(room * 2654435761u, room & 1, game));
      const int d0 = Ranked::CasualDefault(plan, 0), d1 = Ranked::CasualDefault(plan, 1);
      const int coin = Ranked::CasualChoice(plan);
      EXPECT_EQ(Ranked::CasualResult(plan, {R, 3}), Ranked::CasualResult(plan, {N, 3}));
      EXPECT_EQ(Ranked::CasualResult(plan, {R, R}), Ranked::CasualResult(plan, {N, N}));
      Ranked::Progress both = Ranked::Begin(rules, plan);
      EXPECT_TRUE(Ranked::Propose(plan, &both, 0, R));
      EXPECT_EQ(both.picked, -1);
      EXPECT_EQ(both.prefs[0], R);
      EXPECT_TRUE(Ranked::Propose(plan, &both, 1, R));
      EXPECT_EQ(both.picked, d0 == d1 ? d0 : (coin == 0 ? d0 : d1));
      EXPECT_EQ(both.prefs, (std::array<s8, 2>{R, R}));
      for (int stage = 0; stage < rules.stage_count; ++stage)
      {
        Ranked::Progress one = Ranked::Begin(rules, plan);
        EXPECT_TRUE(Ranked::Propose(plan, &one, 1, stage));
        EXPECT_TRUE(Ranked::Propose(plan, &one, 0, R));
        EXPECT_EQ(one.picked, d0 == stage ? stage : (coin == 0 ? d0 : stage));
        EXPECT_EQ(one.prefs[0], R);
      }
      Ranked::Progress two = Ranked::Begin(rules, plan);
      Ranked::Propose(plan, &two, 0, 1);
      Ranked::Propose(plan, &two, 1, 6);
      EXPECT_EQ(two.picked, coin == 0 ? 1 : 6);
    }
  }
  const Ranked::Plan plan = Ranked::PlanCasual(rules, {}, 99);
  Ranked::Progress p = Ranked::Begin(rules, plan);
  EXPECT_FALSE(Ranked::Withdraw(&p, 0));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, R));
  EXPECT_FALSE(Ranked::Propose(plan, &p, 0, R));
  EXPECT_TRUE(Ranked::Withdraw(&p, 0));
  EXPECT_EQ(p.prefs[0], N);
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, R));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, 4));
  EXPECT_TRUE(Ranked::Propose(plan, &p, 0, R));
  EXPECT_EQ(p.picked, -1);
  for (int i = 0; i < 10000 && p.picked < 0; ++i)
    Ranked::Tick(rules, plan, &p);
  EXPECT_EQ(p.picked, Ranked::CasualResult(plan, {R, N}));
  EXPECT_EQ(p.prefs[0], R);
  EXPECT_EQ(p.prefs[1], Ranked::CasualDefault(plan, 1));
  EXPECT_FALSE(Ranked::Propose(plan, &p, 1, R));
  EXPECT_FALSE(Ranked::Withdraw(&p, 0));
  Ranked::SetView ic;
  ic.characters = {rules.ice_climbers, 0};
  for (u32 seed = 0; seed < 300; ++seed)
  {
    const Ranked::Plan icp = Ranked::PlanCasual(rules, ic, seed);
    Ranked::Progress q = Ranked::Begin(rules, icp);
    Ranked::Propose(icp, &q, 0, R);
    Ranked::Propose(icp, &q, 1, R);
    ASSERT_GE(q.picked, 0);
    EXPECT_NE(q.picked, 5);
  }
  Ranked::Plan empty = plan;
  empty.available = 0;
  Ranked::Progress e = Ranked::Begin(rules, empty);
  EXPECT_FALSE(Ranked::Propose(empty, &e, 0, R));
  EXPECT_EQ(e.prefs[0], N);
}

TEST(OrcaRankedSteps, RankedHasNoRandom)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  for (const Ranked::SetView& set : {Ranked::SetView{}, Ranked::SetView{2, 1, 0, {8, 0}, {-1, -1}}})
  {
    const Ranked::Plan plan = Ranked::PlanGame(rules, set);
    Ranked::Progress p = Ranked::Begin(rules, plan);
    const Ranked::Progress before = p;
    EXPECT_FALSE(Ranked::Propose(plan, &p, 0, Ranked::PREF_RANDOM));
    EXPECT_FALSE(Ranked::Propose(plan, &p, 1, Ranked::PREF_RANDOM));
    EXPECT_EQ(p, before);
  }
}

TEST(OrcaRankedSteps, ProgressDrivesGameOneOneTwoOneThenThePick)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  Ranked::SetView set;
  set.coin = 1;
  const Ranked::Plan plan = Ranked::PlanGame(rules, set);
  Ranked::Progress p = Ranked::Begin(rules, plan);
  ASSERT_NE(Ranked::Current(plan, p), nullptr);
  EXPECT_EQ(Ranked::Current(plan, p)->port, 1);
  EXPECT_EQ(p.frames, Ranked::StepFrames(rules, plan.steps[0]));
  EXPECT_FALSE(Ranked::Strike(rules, plan, &p, 5));
  EXPECT_TRUE(Ranked::Strike(rules, plan, &p, 0));
  EXPECT_EQ(Ranked::Current(plan, p)->port, 0);
  EXPECT_TRUE(Ranked::Strike(rules, plan, &p, 1));
  EXPECT_TRUE(Ranked::Strike(rules, plan, &p, 2));
  ASSERT_EQ(Ranked::Current(plan, p)->kind, StepKind::Pick);
  EXPECT_EQ(Ranked::Current(plan, p)->port, 1);
  EXPECT_FALSE(Ranked::Strike(rules, plan, &p, 3));
  EXPECT_EQ(Ranked::Allowed(plan, p), static_cast<StageMask>((1 << 3) | (1 << 4)));
  EXPECT_FALSE(Ranked::Pick(plan, &p, 0));
  EXPECT_TRUE(Ranked::Pick(plan, &p, 4));
  EXPECT_EQ(p.picked, 4);
  EXPECT_EQ(Ranked::Current(plan, p), nullptr);
}

TEST(OrcaRankedSteps, ProgressTimersTakeTheDefaults)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  const Ranked::Plan plan = Ranked::PlanGame(rules, {});
  Ranked::Progress p = Ranked::Begin(rules, plan);
  for (int i = 0; i < 100000 && p.picked < 0; ++i)
    Ranked::Tick(rules, plan, &p);
  EXPECT_EQ(p.struck, static_cast<StageMask>(0x07));
  EXPECT_EQ(p.picked, 3);
  EXPECT_EQ(Ranked::SecondsShown(rules, rules.grace_frames), 0);
  EXPECT_EQ(Ranked::SecondsShown(rules, rules.grace_frames + 1), 1);
  EXPECT_EQ(Ranked::SecondsShown(rules, rules.grace_frames + 60 * 30), 30);
}

TEST(OrcaRankedSteps, ProgressLaterGamesBanIsOptionalAndThePickHasFullDsr)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  Ranked::SetView set;
  set.game = 2;
  set.last_winner = 1;
  set.won_on = {1 << 5, 1 << 3};
  const Ranked::Plan plan = Ranked::PlanGame(rules, set);
  Ranked::Progress p = Ranked::Begin(rules, plan);
  ASSERT_EQ(Ranked::Current(plan, p)->kind, StepKind::Ban);
  EXPECT_EQ(Ranked::Current(plan, p)->port, 1);
  EXPECT_FALSE(Ranked::Allowed(plan, p) & (1 << 5));
  EXPECT_TRUE(Ranked::Skip(rules, plan, &p));
  ASSERT_EQ(Ranked::Current(plan, p)->kind, StepKind::Pick);
  EXPECT_EQ(Ranked::Current(plan, p)->port, 0);
  EXPECT_FALSE(Ranked::Pick(plan, &p, 5));
  EXPECT_TRUE(Ranked::Pick(plan, &p, 6));
  Ranked::Progress q = Ranked::Begin(rules, plan);
  for (u32 i = 0; i < Ranked::StepFrames(rules, plan.steps[0]); ++i)
    Ranked::Tick(rules, plan, &q);
  EXPECT_EQ(q.struck, 0);
  EXPECT_EQ(Ranked::Current(plan, q)->kind, StepKind::Pick);
}

TEST(OrcaRankedSteps, ProgressMetaKnightClauseIsOnePickOfAnyLegalStage)
{
  const Ranked::Ruleset& rules = Rulesets::Brawl2025();
  Ranked::SetView set;
  set.characters = {rules.meta_knight, 0x10};
  const Ranked::Plan plan = Ranked::PlanGame(rules, set);
  EXPECT_TRUE(plan.mk_clause);
  Ranked::Progress p = Ranked::Begin(rules, plan);
  ASSERT_EQ(Ranked::Current(plan, p)->kind, StepKind::Pick);
  EXPECT_EQ(Ranked::Current(plan, p)->port, 1);
  EXPECT_EQ(Ranked::Allowed(plan, p), static_cast<StageMask>(0x7F & ~(1 << 5)));
}
