// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

// The match server's list of games that can be watched (GET /v1/watch), read without a window:
// the Spectate window shows it, the unit tests check it.
namespace Orca::WatchList
{
enum class Kind
{
  Casual,
  Ranked,
  Friends,
  Tournament,
};

enum class Playable
{
  Yes,
  NeedsUpdate,
  TooOld,
};

enum class Sort
{
  // As the server sent them.
  Server,
  Mode,
  Spectators,
  Time,
};

struct Game
{
  // Letters and digits only, at most 32.
  std::string id;
  // The server's words, at most 32 bytes, no control bytes.
  std::string mode;
  std::string state;
  Kind kind = Kind::Casual;
  // At most 4, each at most 96 bytes of UTF-8, no control bytes. A name may be empty.
  std::vector<std::string> players;
  // Empty when the server did not say; otherwise one per player, in the same order: a replay
  // header's character number (what ReplayInfo::IconNumber takes), or -1 for one not known.
  std::vector<int> fighters;
  // A replay header's stage number, or -1.
  int stage = -1;
  // The set's wins in the players' order; both -1 when the server keeps no score for this game.
  int score[2] = {-1, -1};
  // 0 when not known. Only ever set together with the score.
  int best_of = 0;
  int game = 0;
  // The running game's length when the list was made.
  int seconds = 0;
  int watchers = 0;
  int compat = 0;
  bool live = false;
  bool disputed = false;
  Playable playable = Playable::Yes;
};

struct List
{
  // The server has no room for another spectator.
  bool full = false;
  std::vector<Game> games;
};

struct Filter
{
  // No value: every kind.
  std::optional<Kind> kind;
  // Part of a player's name. Empty: everyone.
  std::string search;
};

// False (and `out` untouched) when the body is not a list at all. A row without a usable id is
// left out; any other key that is missing, of the wrong type or out of range only leaves that
// row with less to show. `compat_now` and `compat_min`: the records this build plays
// (ReplayCapture::PLAYBACK_COMPAT and PLAYBACK_COMPAT_MIN).
bool Parse(const std::string& body, int compat_now, int compat_min, List* out);

// The running game's length `elapsed_ms` after the list arrived, from 0 to 359999 (99:59:59).
// It only runs for a live game.
int ClockSeconds(const Game& game, s64 elapsed_ms);

// The search is found in a player's name, with ASCII upper and lower case taken as the same.
bool Matches(const Game& game, const Filter& filter);

// The rows to show, as indexes into `list.games`. Games that compare equal keep the server's
// order. Mode: Tournament, Ranked, Casual, With Friends. Spectators: most first. Time: running
// games first, the longest first.
std::vector<size_t> Order(const List& list, const Filter& filter, Sort sort, s64 elapsed_ms);

// How many games one launcher watches at once (the owner, 2026-12-25).
constexpr size_t WATCHED_AT_ONCE_MOST = 6;

// What becomes of the games that are to be watched: those that are watched already are not started
// again, and of the others only as many as there is room for, the first ones first.
struct StartPlan
{
  // Indexes into `wanted`, in its order.
  std::vector<size_t> start;
  size_t already = 0;
  size_t too_many = 0;
};
StartPlan PlanStart(const std::vector<std::string>& wanted, const std::vector<std::string>& watched,
                    size_t most = WATCHED_AT_ONCE_MOST);

// English, "" for a stage without a name here.
std::string StageName(int stage);

// The replay browser's folder for a clip saved while watching a game of this kind.
const char* Folder(Kind kind);
}
