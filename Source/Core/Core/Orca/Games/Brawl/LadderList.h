// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <vector>

// The match server's ladder (GET /v1/ladder), read without a window: the Ladder window shows it,
// the unit tests check it.
namespace Orca::UX::LadderList
{
// So many fighters fit in the window's "Most Used" column.
constexpr std::size_t MOST_USED = 3;

struct Fighter
{
  // A replay header's character number (what ReplayInfo::IconNumber takes); always one with a name.
  int character = 0;
  int colour = 0;
  int games = 0;
};

struct Player
{
  int rank = 0;
  std::string name;
  int elo = 0;
  double gxe = 0.0;
  int glicko_r = 0;
  int glicko_rd = 0;
  // As the server sent it, 0 when it sent none (Account::AvatarOrDefault knows which exist).
  int avatar = 0;
  // Most used first. Empty: no counted game yet, or a server that does not say.
  std::vector<Fighter> most_used;
};

struct List
{
  std::string season;
  std::vector<Player> players;
};

// False (and `out` untouched) when the body is not a JSON object. A player without a name is left
// out; any other key that is missing or wrong only leaves that row with less to show.
bool Parse(const std::string& body, List* out);

// The "Most Used" cell, in the window's own pixels (at 100 % display scale): the disc's small faces
// at their own size, side by side.
constexpr int STOCK_SIDE = 32;
constexpr int STOCK_GAP = 4;
constexpr int STOCK_PAD = 8;

// From the cell's left edge to the face at this place, 0 for the most used.
constexpr int StockLeft(int place)
{
  return STOCK_PAD + place * (STOCK_SIDE + STOCK_GAP);
}

constexpr int MOST_USED_WIDTH =
    StockLeft(static_cast<int>(MOST_USED) - 1) + STOCK_SIDE + STOCK_PAD;

// Where the names stand that are written when there are no pictures: one below the other, together in
// the cell's middle.
struct NameLines
{
  int top = 0;     // of the first, from the cell's top edge
  int height = 0;  // of each: the letters' own, or less when so many do not fit
};
constexpr NameLines PlaceNames(int cell_height, int letters_height, int count)
{
  if (cell_height <= 0 || letters_height <= 0 || count <= 0)
    return {};
  const int room = cell_height / count;
  const int height = letters_height < room ? letters_height : room;
  return {(cell_height - height * count) / 2, height};
}
}
