// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/WatchList.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <picojson.h>

#include "Core/Orca/SafeJson.h"

namespace Orca::WatchList
{
namespace
{
constexpr size_t MAX_ROWS = 200;
constexpr size_t MAX_PLAYERS = 4;
constexpr size_t MAX_NAME_BYTES = 96;
constexpr size_t MAX_WORD_BYTES = 32;
constexpr int MAX_CHARACTER = 0x3D;
constexpr int MAX_STAGE = 65535;
constexpr int MAX_WINS = 9;
constexpr int MAX_BEST_OF = 99;
constexpr s64 MAX_CLOCK = 359999;

struct StageEntry
{
  int stage;
  const char* name;
};

// The match server's REPLAY_STAGE_NAMES (Tools/subspace-server/subspace-server.py).
constexpr StageEntry STAGES[] = {
    {0x01, "Battlefield"},
    {0x02, "Final Destination"},
    {0x03, "Delfino Plaza"},
    {0x04, "Luigi's Mansion"},
    {0x05, "Mushroomy Kingdom"},
    {0x06, "Mario Circuit"},
    {0x07, "75m"},
    {0x08, "Rumble Falls"},
    {0x09, "Pirate Ship"},
    {0x0B, "Norfair"},
    {0x0C, "Frigate Orpheon"},
    {0x0D, "Yoshi's Island"},
    {0x0E, "Halberd"},
    {0x13, "Lylat Cruise"},
    {0x14, "Pokemon Stadium 2"},
    {0x15, "Spear Pillar"},
    {0x16, "Port Town Aero Dive"},
    {0x17, "Summit"},
    {0x18, "Flat Zone 2"},
    {0x19, "Castle Siege"},
    {0x1C, "WarioWare, Inc."},
    {0x1D, "Distant Planet"},
    {0x1E, "Skyworld"},
    {0x1F, "Mario Bros."},
    {0x20, "New Pork City"},
    {0x21, "Smashville"},
    {0x22, "Shadow Moses Island"},
    {0x23, "Green Hill Zone"},
    {0x24, "PictoChat"},
    {0x25, "Hanenbow"},
    {0x29, "Temple"},
    {0x2A, "Yoshi's Island (Melee)"},
    {0x2B, "Jungle Japes"},
    {0x2C, "Onett"},
    {0x2D, "Green Greens"},
    {0x2E, "Pokemon Stadium"},
    {0x2F, "Rainbow Cruise"},
    {0x30, "Corneria"},
    {0x31, "Big Blue"},
    {0x32, "Brinstar"},
    {0x33, "Bridge of Eldin"},
};

const picojson::value* Find(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() ? &it->second : nullptr;
}

// Without control bytes, and no longer than `most` bytes; a UTF-8 character is not cut in two.
std::string Bounded(const std::string& text, size_t most)
{
  std::string out;
  out.reserve(std::min(text.size(), most));
  for (const char c : text)
  {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte >= 0x20 && byte != 0x7F)
      out.push_back(c);
  }
  if (out.size() > most)
  {
    size_t cut = most;
    while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
      --cut;
    out.resize(cut);
  }
  return out;
}

std::string Text(const picojson::object& object, const char* key)
{
  const picojson::value* const value = Find(object, key);
  return value && value->is<std::string>() ? value->get<std::string>() : std::string();
}

// The keys the list always had: 0 for anything that is not a number from 0 up.
int Number(const picojson::object& object, const char* key)
{
  const picojson::value* const value = Find(object, key);
  if (!value || !value->is<double>())
    return 0;
  const double number = value->get<double>();
  return number >= 0.0 && number <= 2147483647.0 ? static_cast<int>(number) : 0;
}

bool Flag(const picojson::object& object, const char* key)
{
  const picojson::value* const value = Find(object, key);
  return value && value->is<bool>() && value->get<bool>();
}

// The newer keys: a whole number from `low` to `high`, or nothing.
std::optional<int> Whole(const picojson::value& value, int low, int high)
{
  if (!value.is<double>())
    return std::nullopt;
  const double number = value.get<double>();
  if (!(number >= low && number <= high) || number != std::floor(number))
    return std::nullopt;
  return static_cast<int>(number);
}

// Every entry a whole number from `low` to `high`, and exactly `count` of them; or nothing.
std::optional<std::vector<int>> Wholes(const picojson::object& object, const char* key,
                                       size_t count, int low, int high)
{
  const picojson::value* const value = Find(object, key);
  if (!value || !value->is<picojson::array>())
    return std::nullopt;
  const picojson::array& entries = value->get<picojson::array>();
  if (entries.size() != count)
    return std::nullopt;
  std::vector<int> out;
  out.reserve(count);
  for (const picojson::value& entry : entries)
  {
    const std::optional<int> number = Whole(entry, low, high);
    if (!number)
      return std::nullopt;
    out.push_back(*number);
  }
  return out;
}

// The id goes into the engine's environment and into a request: letters and digits only.
bool ValidId(const std::string& id)
{
  return !id.empty() && id.size() <= 32 && std::all_of(id.begin(), id.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  });
}

char Lower(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool Contains(const std::string& text, const std::string& part)
{
  return std::search(text.begin(), text.end(), part.begin(), part.end(), [](char a, char b) {
           return Lower(a) == Lower(b);
         }) != text.end();
}

int ModeRank(Kind kind)
{
  switch (kind)
  {
  case Kind::Tournament:
    return 0;
  case Kind::Ranked:
    return 1;
  case Kind::Casual:
    return 2;
  case Kind::Friends:
    return 3;
  }
  return 4;
}

void ReadGame(const picojson::object& row, int compat_now, int compat_min, Game* game)
{
  // A name that is not text makes the newer per-player keys unusable: their order is the
  // players' order.
  bool every_player = true;
  if (const picojson::value* const players = Find(row, "players");
      players && players->is<picojson::array>())
  {
    for (const picojson::value& player : players->get<picojson::array>())
    {
      if (player.is<std::string>() && game->players.size() < MAX_PLAYERS)
        game->players.push_back(Bounded(player.get<std::string>(), MAX_NAME_BYTES));
      else
        every_player = false;
    }
  }

  game->mode = Bounded(Text(row, "mode"), MAX_WORD_BYTES);
  game->kind = Flag(row, "tournament")  ? Kind::Tournament :
               game->mode == "ranked"   ? Kind::Ranked :
               game->mode == "friends"  ? Kind::Friends :
                                          Kind::Casual;
  game->watchers = Number(row, "watchers");
  game->compat = Number(row, "compat");
  // 0: a build too old to say. The watcher plays it and logs what it sees.
  if (game->compat > compat_now)
    game->playable = Playable::NeedsUpdate;
  else if (game->compat != 0 && game->compat < compat_min)
    game->playable = Playable::TooOld;
  game->state = Bounded(Text(row, "state"), MAX_WORD_BYTES);
  game->live = game->state == "live";
  game->game = Number(row, "game");
  game->seconds = Number(row, "seconds");
  game->disputed = Flag(row, "disputed");

  // From here on: keys an older server does not send.
  if (every_player && !game->players.empty())
  {
    if (auto fighters = Wholes(row, "fighters", game->players.size(), -1, MAX_CHARACTER))
      game->fighters = std::move(*fighters);
  }
  if (const picojson::value* const stage = Find(row, "stage"))
    game->stage = Whole(*stage, 0, MAX_STAGE).value_or(-1);
  if (every_player && game->players.size() == 2)
  {
    if (const auto score = Wholes(row, "score", 2, 0, MAX_WINS))
    {
      game->score[0] = (*score)[0];
      game->score[1] = (*score)[1];
      if (const picojson::value* const best_of = Find(row, "best_of"))
        game->best_of = Whole(*best_of, 1, MAX_BEST_OF).value_or(0);
    }
  }
}
}

bool Parse(const std::string& body, int compat_now, int compat_min, List* out)
{
  picojson::value value;
  if (!Json::ParseJson(body, &value) || !value.is<picojson::object>())
    return false;
  const picojson::object& root = value.get<picojson::object>();
  const picojson::value* const games = Find(root, "games");
  if (!games || !games->is<picojson::array>())
    return false;

  List list;
  list.full = Flag(root, "full");
  for (const picojson::value& entry : games->get<picojson::array>())
  {
    if (list.games.size() >= MAX_ROWS)
      break;
    if (!entry.is<picojson::object>())
      continue;
    const picojson::object& row = entry.get<picojson::object>();
    Game game;
    game.id = Text(row, "id");
    if (!ValidId(game.id))
      continue;
    ReadGame(row, compat_now, compat_min, &game);
    list.games.push_back(std::move(game));
  }
  *out = std::move(list);
  return true;
}

int ClockSeconds(const Game& game, s64 elapsed_ms)
{
  s64 seconds = game.seconds;
  if (game.live && elapsed_ms > 0)
    seconds += std::min<s64>(elapsed_ms / 1000, MAX_CLOCK);
  return static_cast<int>(std::clamp<s64>(seconds, 0, MAX_CLOCK));
}

bool Matches(const Game& game, const Filter& filter)
{
  if (filter.kind && game.kind != *filter.kind)
    return false;
  if (filter.search.empty())
    return true;
  return std::any_of(game.players.begin(), game.players.end(), [&filter](const std::string& name) {
    return Contains(name, filter.search);
  });
}

std::vector<size_t> Order(const List& list, const Filter& filter, Sort sort, s64 elapsed_ms)
{
  std::vector<size_t> order;
  order.reserve(list.games.size());
  for (size_t i = 0; i < list.games.size(); ++i)
  {
    if (Matches(list.games[i], filter))
      order.push_back(i);
  }
  const auto before = [&list, sort, elapsed_ms](size_t a, size_t b) {
    const Game& first = list.games[a];
    const Game& second = list.games[b];
    switch (sort)
    {
    case Sort::Mode:
      return ModeRank(first.kind) < ModeRank(second.kind);
    case Sort::Spectators:
      return first.watchers > second.watchers;
    case Sort::Time:
      if (first.live != second.live)
        return first.live;
      return ClockSeconds(first, elapsed_ms) > ClockSeconds(second, elapsed_ms);
    case Sort::Server:
      break;
    }
    return false;
  };
  if (sort != Sort::Server)
    std::stable_sort(order.begin(), order.end(), before);
  return order;
}

StartPlan PlanStart(const std::vector<std::string>& wanted, const std::vector<std::string>& watched,
                    size_t most)
{
  StartPlan plan;
  for (size_t i = 0; i < wanted.size(); ++i)
  {
    // The same game named twice is one game.
    if (std::find(wanted.begin(), wanted.begin() + i, wanted[i]) != wanted.begin() + i)
      continue;
    if (std::find(watched.begin(), watched.end(), wanted[i]) != watched.end())
      ++plan.already;
    else if (watched.size() + plan.start.size() >= most)
      ++plan.too_many;
    else
      plan.start.push_back(i);
  }
  return plan;
}

std::string StageName(int stage)
{
  for (const StageEntry& entry : STAGES)
  {
    if (entry.stage == stage)
      return entry.name;
  }
  return {};
}

const char* Folder(Kind kind)
{
  switch (kind)
  {
  case Kind::Tournament:
    return "Tournament";
  case Kind::Ranked:
    return "Ranked";
  case Kind::Friends:
    return "Friends";
  case Kind::Casual:
    break;
  }
  return "Casual";
}
}
