// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <filesystem>
#include <string>

#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Core/Orca/Engine/Ruleset.h"
#include "Core/Orca/Games/Brawl/BrawlStages.h"
#include "Core/Orca/Games/Brawl/Rulesets.h"

namespace
{
namespace Ranked = Orca::UX::Ranked;

std::string RepoPath(const std::string& relative)
{
  return (std::filesystem::path(__FILE__).parent_path() / "../../../../../../" / relative).string();
}

void ExpectStages(const Ranked::Ruleset& r, const std::vector<std::string>& names,
                  const std::vector<u8>& kinds)
{
  ASSERT_EQ(r.stage_count, static_cast<int>(names.size()));
  for (size_t i = 0; i < names.size(); ++i)
  {
    EXPECT_EQ(r.stage_names[i], names[i]) << i;
    EXPECT_EQ(r.stage_kinds[i], kinds[i]) << i;
  }
  for (size_t i = names.size(); i < Ranked::MAX_STAGES; ++i)
  {
    EXPECT_EQ(r.stage_names[i], "") << i;
    EXPECT_EQ(r.stage_kinds[i], 0) << i;
  }
}
}

TEST(OrcaRulesets, RankedBrawlUsesSupernova2026StagesAndTwoOptionalBans)
{
  const Ranked::Ruleset* r = Orca::UX::Rulesets::ByBlock(1);
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->slug, "brawl-supernova-2026");
  ASSERT_EQ(r->stage_count, 8);
  const std::array<u8, 8> kinds{0x01, 0x2E, 0x13, 0x21, 0x0D, 0x02, 0x03, 0x0C};
  for (int i = 0; i < r->stage_count; ++i)
  {
    const u8 kind = r->stage_kinds[i];
    EXPECT_EQ(kind, kinds[i]);
    const bool starter = kind == 1 || kind == 2 || kind == 19 || kind == 33 || kind == 13;
    EXPECT_EQ((r->starters & (1 << i)) != 0, starter) << i;
  }
  EXPECT_EQ(r->All(), 0xFF);
  EXPECT_EQ(r->later_count, 2);
  EXPECT_TRUE(r->later_optional);
  EXPECT_EQ(r->ic_banned_stage, -1);
  EXPECT_EQ(r->meta_knight, 24);
  Ranked::SetView set;
  set.game = 2;
  set.last_winner = 0;
  const Ranked::Plan plan = Ranked::PlanGame(*r, set);
  Ranked::Progress progress = Ranked::Begin(*r, plan);
  ASSERT_EQ(plan.steps.size(), 2u);
  EXPECT_EQ(plan.steps[0], (Ranked::Step{Ranked::StepKind::Ban, 0, 2, true, 30}));
  EXPECT_TRUE(Ranked::Strike(*r, plan, &progress, 6));
  EXPECT_EQ(progress.step, 0);
  EXPECT_TRUE(Ranked::Strike(*r, plan, &progress, 7));
  EXPECT_EQ(progress.step, 1);
  for (const bool skip : {false, true})
  {
    auto partial = Ranked::Begin(*r, plan);
    ASSERT_TRUE(Ranked::Strike(*r, plan, &partial, 7));
    if (skip)
      EXPECT_TRUE(Ranked::Skip(*r, plan, &partial));
    else
      for (u32 frame = 0; frame < Ranked::StepFrames(*r, plan.steps[0]); ++frame)
        Ranked::Tick(*r, plan, &partial);
    EXPECT_EQ(partial.struck, 1 << 7);
    EXPECT_EQ(partial.step, 1);
  }
}

TEST(OrcaRulesets, RankedBrawlUsesSupernova2026LedgeLimits)
{
  const Ranked::Ruleset* r = Orca::UX::Rulesets::ByBlock(1);
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->ledge.For(false, 0), 30);
  EXPECT_EQ(r->ledge.For(true, 0), 10);
  EXPECT_EQ(r->ledge.For(false, 24), 20);
  EXPECT_EQ(r->ledge.For(true, 24), 6);
}

TEST(OrcaRulesets, RankedMetaKnightClauseIncludesFinalDestinationAgainstIceClimbers)
{
  const Ranked::Ruleset* r = Orca::UX::Rulesets::ByBlock(1);
  ASSERT_NE(r, nullptr);
  Ranked::SetView set;
  set.characters = {24, 16};
  auto plan = Ranked::PlanGame(*r, set);
  EXPECT_TRUE(plan.mk_clause);
  EXPECT_EQ(plan.available, 0xFF);
  ASSERT_EQ(plan.steps.size(), 1u);
  EXPECT_EQ(plan.steps[0].port, 1);
  set.characters = {24, 24};
  plan = Ranked::PlanGame(*r, set);
  EXPECT_FALSE(plan.mk_clause);
  EXPECT_EQ(plan.available, 0x3D);
  EXPECT_EQ(plan.steps.size(), 3u);
}

TEST(OrcaRulesets, CompiledInRanked2026IsTheFile)
{
  std::string text, error;
  ASSERT_TRUE(File::ReadFileToString(
      RepoPath("Source/Core/Core/Orca/Games/Brawl/Rulesets/brawl-supernova-2026.json"), text));
  const auto r = Orca::Engine::ReadRuleset(text, &error);
  ASSERT_TRUE(r) << error;
  const auto& builtin = Orca::UX::Rulesets::Brawl2026();
  EXPECT_EQ(r->slug, builtin.slug);
  EXPECT_EQ(r->stage_names, builtin.stage_names);
  EXPECT_EQ(r->stage_kinds, builtin.stage_kinds);
  EXPECT_EQ(r->starters, builtin.starters);
  EXPECT_EQ(r->counterpicks, builtin.counterpicks);
  EXPECT_EQ(r->later_count, builtin.later_count);
  EXPECT_EQ(r->ledge, builtin.ledge);
  EXPECT_EQ(r->casual_seconds, 15);
  EXPECT_EQ(r->casual_grace_frames, 30);
  EXPECT_EQ(r->grace_frames, 180);
  EXPECT_EQ(r->queue_ready_seconds, 30);
  EXPECT_EQ(r->queue_skip_frames, 90);
  EXPECT_EQ(r->casual_seconds, builtin.casual_seconds);
  EXPECT_EQ(r->casual_grace_frames, builtin.casual_grace_frames);
  EXPECT_EQ(r->grace_frames, builtin.grace_frames);
  EXPECT_EQ(r->queue_ready_seconds, builtin.queue_ready_seconds);
  EXPECT_EQ(r->queue_skip_frames, builtin.queue_skip_frames);
}

TEST(OrcaRulesets, CasualBrawlSelectsOnly2025Rules)
{
  const auto& casual = Orca::UX::Rulesets::RulesFor(true);
  const auto& ranked = Orca::UX::Rulesets::RulesFor(false);
  EXPECT_EQ(&casual, &Orca::UX::Rulesets::Brawl2025());
  EXPECT_EQ(&ranked, Orca::UX::Rulesets::ByBlock(1));
  EXPECT_EQ(casual.casual_seconds, ranked.casual_seconds);
  EXPECT_EQ(casual.casual_grace_frames, ranked.casual_grace_frames);
  EXPECT_EQ(casual.grace_frames, ranked.grace_frames);
  EXPECT_EQ(casual.queue_ready_seconds, ranked.queue_ready_seconds);
  EXPECT_EQ(casual.queue_skip_frames, ranked.queue_skip_frames);
  EXPECT_EQ(Orca::UX::BrawlStages::StageForStageId(0x0C, true), -1);
  EXPECT_EQ(Orca::UX::BrawlStages::StageForStageId(0x0C),
            Orca::UX::BrawlStages::FrigateOrpheon);
}
