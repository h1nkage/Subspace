// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/Config/Config.h"
#include "Core/Orca/Account/Account.h"
#include "Core/Orca/Account/Social.h"
#include "DolphinQt/NetPlay/WatchSettings.h"

// The launcher's settings and fixed numbers for accounts, friends and invitations. Saved in
// Dolphin.ini like the other [NetPlay] keys. Nothing here is read by the game itself.
namespace AccountSettings
{
// "Disallow Spectators": the one box of With Anyone and With Friends. On: the room is not shown in
// the Spectate list (a watcher who has the room's link is still let in).
inline const Config::Info<bool> DISALLOW_SPECTATORS{
    {Config::System::Main, "NetPlay", "SubspaceDisallowSpectators"}, false};

// The avatar chosen on this PC: the number of a picture of the game's own friend list (the owner,
// 2026-12-25). A guest's choice lives here only; a registered player's is kept by the server with
// the account (or, while that server keeps no avatars, below).
inline const Config::Info<int> AVATAR{{Config::System::Main, "NetPlay", "SubspaceAvatar"},
                                      Orca::Account::AVATAR_DEFAULT};
// The account whose avatar choice waits on this PC because the server kept no avatars, and that
// choice: it is sent up at that account's next sign-in to a server that does. Kept apart from
// AVATAR, which a guest may change in between. Empty, or -1: none waits. (A name without a number
// is of a build that did not keep them apart: whose choice it was cannot be told, none is sent.)
inline const Config::Info<std::string> AVATAR_WAITS_FOR{
    {Config::System::Main, "NetPlay", "SubspaceAvatarWaitsFor"}, ""};
// The match server that account is on: the same name on another server is another account.
inline const Config::Info<std::string> AVATAR_WAITS_ON{
    {Config::System::Main, "NetPlay", "SubspaceAvatarWaitsOn"}, ""};
inline const Config::Info<int> AVATAR_WAITING{
    {Config::System::Main, "NetPlay", "SubspaceAvatarWaiting"}, -1};

// ---- The owner's calls (accounts contract, part 9). Each one is built to its recommendation.
// ---- Calls 1 and 2 and the owner's own numbers are kept once, in Core/Orca/Account/Social.h
// ---- (the server has its own copies); the windows read them through the names below. Calls
// ---- 3, 11 and 12 are the windows' alone: change them here.
// 1. How long an invitation waits for an answer: the server says it with each invitation
//    (Orca::Account::Down::seconds).
// 2. The most names a search on the server returns (the server cuts the list).
constexpr int SEARCH_MOST_NAMES = static_cast<int>(Orca::Account::SEARCH_MOST_NAMES);
// 3. The Spectate window's "Friends" button for a guest: shown greyed with a tool tip (true), or
//    not shown (false). Read by the Spectate patch (hooks.md).
constexpr bool FRIENDS_FILTER_GREYED_FOR_GUEST = true;
// 6. The shortest and the longest password that can be registered (the owner, 2026-12-24: "5 or
//    more characters only"). The rule itself is Orca::Account::ValidPassword (and the server's);
//    these are for the fields and the words.
constexpr int PASSWORD_LEAST = 5;
constexpr int PASSWORD_MOST = 128;
// 11. The Requests tab has a Decline button beside Accept.
constexpr bool REQUESTS_HAVE_DECLINE = true;
// 12. The room window has an "Invite friends..." button.
constexpr bool ROOM_HAS_INVITE_BUTTON = true;

// ---- Said by the owner: not choices.
// The shortest text of a search for account names on the server.
constexpr int SEARCH_LEAST_LETTERS = static_cast<int>(Orca::Account::SEARCH_MIN);
// The most friends one press of "Host" invites.
constexpr int INVITE_MOST = static_cast<int>(Orca::Account::MOST_INVITED);
// The most friends that can be selected and invited at once: the first INVITE_MOST to play, the
// others to watch.
constexpr int INVITE_AT_ONCE_MOST = static_cast<int>(Orca::Account::MOST_INVITED_AT_ONCE);
// A room with this many players is full: a friend added to it comes as a spectator.
constexpr int ROOM_PLAYERS = Orca::Account::ROOM_PLAYERS;
// The Refresh button of Online Now: the wait after a press, the wait after too many presses, and
// what "too many" is. The counting itself is Orca::Account::RefreshGate; these are for the words.
constexpr int REFRESH_WAIT_SECONDS = static_cast<int>(Orca::Account::REFRESH_WAIT_MS / 1000);
constexpr int REFRESH_LONG_WAIT_SECONDS =
    static_cast<int>(Orca::Account::REFRESH_LONG_WAIT_MS / 1000);

// ---- The launcher's own.
// The longest name that can be registered (the server's rule; Orca::Account::ValidName).
constexpr int NAME_MOST = static_cast<int>(Orca::Account::SEARCH_MAX);
// After a friend accepted: how long the launcher waits for its own room's code from the traversal
// server before it gives up. The server waits 20 s for the code.
constexpr int HOST_CODE_WAIT_SECONDS = 18;
// After accepting: how long the invited player waits for the room's code.
constexpr int JOIN_WAIT_SECONDS = 25;

// Whether "Disallow Spectators" is on. The first time it is asked, the value comes from the two
// boxes it replaces: With Anyone's "Let others spectate my casual games" off, or With Friends'
// "Private room" on.
inline bool DisallowSpectators()
{
  const auto base = Config::GetLayer(Config::LayerType::Base);
  if (base && !base->Exists(DISALLOW_SPECTATORS.GetLocation()))
  {
    const bool first =
        !Config::Get(WatchSettings::ALLOW) || Config::Get(WatchSettings::FRIENDS_PRIVATE);
    Config::SetBase(DISALLOW_SPECTATORS, first);
    Config::Save();
  }
  return Config::Get(DISALLOW_SPECTATORS);
}

// Also writes the two old keys, so a build from before the one box reads the same choice.
inline void SetDisallowSpectators(bool on)
{
  Config::SetBaseOrCurrent(DISALLOW_SPECTATORS, on);
  Config::SetBaseOrCurrent(WatchSettings::ALLOW, !on);
  Config::SetBaseOrCurrent(WatchSettings::FRIENDS_PRIVATE, on);
  Config::Save();
}
}  // namespace AccountSettings
