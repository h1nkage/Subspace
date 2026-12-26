// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Orca::Account
{
// The owner, 2026-12-25: "if someone gets to =>1100 on ladder, have text appear alongside the new
// elo showing, in both the with anyone window and game overlay, on its own line".
constexpr int REGISTER_HINT_RATING = 1100;
inline constexpr char REGISTER_HINT_TEXT[] = "Register your account to protect your ladder rating!";

// Whether the line is shown beside a ladder rating. `rating`: the rating that is shown.
// `registered`: the player's name has a password and the player is signed in to it.
// `known`: the rating is the match server's own word for this player, AND it is known whether the
// player is registered. Anything not known shows no line: a registered player must never see it.
constexpr bool ShowRegisterHint(int rating, bool registered, bool known)
{
  return known && !registered && rating >= REGISTER_HINT_RATING;
}
}  // namespace Orca::Account
