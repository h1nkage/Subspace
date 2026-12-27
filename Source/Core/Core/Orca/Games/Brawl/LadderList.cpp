// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/LadderList.h"

#include <cmath>
#include <limits>
#include <optional>
#include <utility>

#include <picojson.h>

#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::UX::LadderList
{
namespace
{
constexpr int MOST = std::numeric_limits<int>::max();
constexpr int MAX_COLOUR = 0xFF;

const picojson::value* Find(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() ? &it->second : nullptr;
}

double Number(const picojson::object& object, const char* key)
{
  const picojson::value* const value = Find(object, key);
  return value && value->is<double>() ? value->get<double>() : 0.0;
}

// The part before the point; 0 for a number no int can hold.
int Int(const picojson::object& object, const char* key)
{
  const double number = Number(object, key);
  return number > -2147483648.0 && number < 2147483648.0 ? static_cast<int>(number) : 0;
}

// A whole number from `low` to `high`, or nothing.
std::optional<int> Whole(const picojson::object& object, const char* key, int low, int high)
{
  const picojson::value* const value = Find(object, key);
  if (!value || !value->is<double>())
    return std::nullopt;
  const double number = value->get<double>();
  if (!(number >= low && number <= high) || number != std::floor(number))
    return std::nullopt;
  return static_cast<int>(number);
}

std::vector<Fighter> ReadMostUsed(const picojson::object& player)
{
  std::vector<Fighter> fighters;
  const picojson::value* const list = Find(player, "most_used");
  if (!list || !list->is<picojson::array>())
    return fighters;
  for (const picojson::value& entry : list->get<picojson::array>())
  {
    if (fighters.size() >= MOST_USED)
      break;
    if (!entry.is<picojson::object>())
      continue;
    const picojson::object& one = entry.get<picojson::object>();
    const std::optional<int> character = Whole(one, "c", 0, MOST);
    const std::optional<int> games = Whole(one, "games", 1, MOST);
    if (!character || !games || ReplayInfo::FighterName(*character).empty())
      continue;
    // A colour that is not known is the plain one.
    fighters.push_back({*character, Whole(one, "colour", 0, MAX_COLOUR).value_or(0), *games});
  }
  return fighters;
}
}

bool Parse(const std::string& body, List* out)
{
  picojson::value value;
  if (!Json::ParseJson(body, &value) || !value.is<picojson::object>())
    return false;
  const picojson::object& root = value.get<picojson::object>();
  List list;
  if (const picojson::value* const season = Find(root, "season");
      season && season->is<std::string>())
  {
    list.season = season->get<std::string>();
  }
  const picojson::value* const players = Find(root, "players");
  if (players && players->is<picojson::array>())
  {
    for (const picojson::value& entry : players->get<picojson::array>())
    {
      if (!entry.is<picojson::object>())
        continue;
      const picojson::object& row = entry.get<picojson::object>();
      const picojson::value* const name = Find(row, "name");
      if (!name || !name->is<std::string>())
        continue;
      Player player;
      player.rank = Int(row, "rank");
      player.name = name->get<std::string>();
      player.elo = Int(row, "elo");
      player.gxe = Number(row, "gxe");
      if (const picojson::value* const glicko = Find(row, "glicko");
          glicko && glicko->is<picojson::object>())
      {
        player.glicko_r = Int(glicko->get<picojson::object>(), "r");
        player.glicko_rd = Int(glicko->get<picojson::object>(), "rd");
      }
      player.avatar = Int(row, "avatar");
      player.most_used = ReadMostUsed(row);
      list.players.push_back(std::move(player));
    }
  }
  *out = std::move(list);
  return true;
}
}
