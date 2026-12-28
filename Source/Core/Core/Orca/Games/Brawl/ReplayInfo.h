// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/MatchTypes.h"

namespace Orca::UX::ReplayInfo
{
struct Player
{
  bool present = false;
  bool cpu = false;
  int character = -1;
  int colour = 0;
  int team = 0;
  std::string name;
};

struct Result
{
  enum class Kind
  {
    Win,
    Draw,
    Void,
  };
  Kind kind = Kind::Void;
  unsigned winners = 0;
  bool timeout = false;
  int game_seconds = -1;
  std::array<int, 4> stocks{-1, -1, -1, -1};
  int mode = 0;
  // A win or a draw whose recording stops at game set (the full file never replaced this one).
  bool stops_at_game_set = false;
  Orca::Engine::PlayerStats stats;  // all -1 in files from before 2026-12-26
};

struct Info
{
  bool readable = false;
  u64 os_time = 0;
  int frames = 0;
  int stage = -1;
  bool teams = false;
  std::array<Player, 4> players;
  std::optional<Result> result;
};

Info Read(const std::string& path);
// The part a game's own data gives (stage, teams, each port's character and colour), from a replay's
// body or a live feed's header. No names, date or result; `readable` false when it is too short.
Info FromBody(const std::vector<u8>& body);
s64 SecondsSince2000(u64 os_time);
int IconNumber(int character);
std::string CharacterName(int character);
// The name to show to people ("Mr. Game & Watch"), as on the match server's pages; empty for a
// number that is no fighter. The trainer's three Pokemon are all "Pokemon Trainer".
std::string FighterName(int character);
// How many costumes the fighter with this icon number has: a colour is from 0 to one less.
int CostumeCount(int icon);
int BodyCharacter(const std::vector<u8>& body, int port);
// A stage made in the Stage Builder: Brawl has one stage id for all of them (STGEDIT), and its
// replay list one picture, MenCollReplaySt.60 (owner, 2026-12-25).
constexpr int CUSTOM_STAGE = 0x35;
constexpr int CUSTOM_STAGE_FRAME = 60;
// The number of the stage's picture in the replay list (MenCollReplaySt.NN); 0: it has none.
// The list's pictures 61 to 67 (Target Test 1 to 5, Multi-Man Brawl, Home-Run Contest) are given
// to no stage id: those modes cannot be an online game or a saved replay here.
int StageFrame(int stage);
}
