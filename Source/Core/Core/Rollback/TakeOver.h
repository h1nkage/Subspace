// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"
#include "Core/Orca/Session/Session.h"

// A player who leaves after game set: their port is played on for them, so the others reach the
// results screen and can leave it. Pure rules on the pads of one frame: every PC that serves the
// same pads to the same game state gets the same answer, on a re-run frame too.
namespace Rollback::TakeOver
{
enum class Scene
{
  Fight,    // scMelee
  Between,  // scMemoryChange
  Results,  // scVsResult
  Other,
};

enum class Phase
{
  None,
  GameSet,      // the fight scene, from game set on
  SuddenDeath,  // the same fight, game set taken back
  Between,
  Results,
};

struct State
{
  Phase phase = Phase::None;
  // One bit a seat: plugged at some frame from game set on. Someone who left earlier is not in it.
  u32 seats = 0;
  bool operator==(const State&) const = default;
};

// The high button byte's bits that are copied on the results screen.
constexpr u8 PAD_A = 0x01;
constexpr u8 PAD_START = 0x10;

inline u32 Plugged(const Orca::Net::Pads& pads)
{
  u32 seats = 0;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (!Orca::Net::IsUnplugged(pads[seat]))
      seats |= 1u << seat;
  }
  return seats;
}

// The state of a frame, from the frame before it, the game as the frame begins and the pads the
// players gave for it.
inline State Next(const State& before, Scene scene, bool game_set, const Orca::Net::Pads& raw)
{
  const bool fresh = before.phase == Phase::None;
  switch (scene)
  {
  case Scene::Fight:
    if (game_set)
    {
      const u32 kept = fresh || before.phase == Phase::Results ? 0 : before.seats;
      return {Phase::GameSet, kept | Plugged(raw)};
    }
    if (fresh || before.phase == Phase::Results)
      return {};
    return {Phase::SuddenDeath, before.seats};
  case Scene::Between:
    // After the results screen this is the way to the next scene.
    if (fresh || before.phase == Phase::Results)
      return {};
    return {before.phase == Phase::SuddenDeath ? Phase::SuddenDeath : Phase::Between,
            before.seats | Plugged(raw)};
  case Scene::Results:
    return {Phase::Results, (fresh ? 0 : before.seats) | Plugged(raw)};
  case Scene::Other:
    break;
  }
  return {};
}

// The seats played on for someone in this frame. None when nobody is left to play them.
inline u32 Taken(const State& state, const Orca::Net::Pads& raw)
{
  const u32 plugged = Plugged(raw);
  return state.phase == Phase::None || plugged == 0 ? 0 : state.seats & ~plugged;
}

// The seat the results screen's presses are copied from: the lowest one still there, -1 for none.
inline int Source(const Orca::Net::Pads& raw)
{
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (!Orca::Net::IsUnplugged(raw[seat]))
      return seat;
  }
  return -1;
}

// The pads the game gets. A taken port is at rest until the results screen; there it has the
// source's A, Start and main stick and nothing else.
inline Orca::Net::Pads Apply(const State& state, const Orca::Net::Pads& raw)
{
  const u32 taken = Taken(state, raw);
  if (taken == 0)
    return raw;
  Orca::Net::Pad pad{};
  if (state.phase == Phase::Results)
  {
    const Orca::Net::Pad& from = raw[Source(raw)];
    pad[0] = static_cast<u8>(from[0] & (PAD_A | PAD_START));
    pad[2] = from[2];
    pad[3] = from[3];
  }
  Orca::Net::Pads pads = raw;
  for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
  {
    if (taken & (1u << seat))
      pads[seat] = pad;
  }
  return pads;
}
}  // namespace Rollback::TakeOver
