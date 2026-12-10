// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/Rulesets.h"

#include <string>
#include <string_view>

#include "Common/Logging/Log.h"
#include "Core/Orca/Engine/Ruleset.h"

namespace Orca::UX::Rulesets
{
namespace
{
constexpr char BRAWL_2025[] = {
#include "brawl-supernova-2025.json.inc"
};
constexpr char BRAWL_2026[] = {
#include "brawl-supernova-2026.json.inc"
};
constexpr char BRAWL_2026_BEST_OF_5[] = {
#include "brawl-supernova-2026-bo5.json.inc"
};

Ranked::Ruleset Load(std::string_view name, std::string_view json)
{
  std::string error;
  auto ruleset = Orca::Engine::ReadRuleset(json, &error);
  if (!ruleset)
  {
    ERROR_LOG_FMT(ROLLBACK, "Builtin ruleset {} refused: {}", name, error);
    return {};
  }
  return std::move(*ruleset);
}
}

const Ranked::Ruleset& Brawl2025()
{
  static const Ranked::Ruleset r =
      Load("brawl-supernova-2025", std::string_view(BRAWL_2025, sizeof(BRAWL_2025)));
  return r;
}

const Ranked::Ruleset& Brawl2026()
{
  static const Ranked::Ruleset r =
      Load("brawl-supernova-2026", std::string_view(BRAWL_2026, sizeof(BRAWL_2026)));
  return r;
}

const Ranked::Ruleset& Brawl2026BestOf5()
{
  static const Ranked::Ruleset r =
      Load("brawl-supernova-2026-bo5",
           std::string_view(BRAWL_2026_BEST_OF_5, sizeof(BRAWL_2026_BEST_OF_5)));
  return r;
}

const Ranked::Ruleset& RulesFor(bool casual)
{
  return casual ? Brawl2025() : Brawl2026();
}

bool Loaded()
{
  static const bool loaded =
      Brawl2025().id != 0 && Brawl2026().id != 0 && Brawl2026BestOf5().id != 0;
  return loaded;
}

const Ranked::Ruleset* ByBlock(u8 block, bool best_of_5)
{
  const Ranked::Ruleset& r = best_of_5 ? Brawl2026BestOf5() : Brawl2026();
  return r.id != 0 && r.id == block ? &r : nullptr;
}
}
