// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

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
s64 SecondsSince2000(u64 os_time);
int IconNumber(int character);
std::string CharacterName(int character);
int BodyCharacter(const std::vector<u8>& body, int port);
int StageFrame(int stage);
}
