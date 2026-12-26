// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/Config/Config.h"

// The launcher's settings for watching games. Saved in Dolphin.ini like the other [NetPlay] keys.
namespace WatchSettings
{
// "Let others watch my casual games" (ORCA_WATCH_ALLOW). Ranked and tournament games ignore it.
inline const Config::Info<bool> ALLOW{{Config::System::Main, "NetPlay", "SubspaceAllowWatch"},
                                      true};
// "Catch up to live when watching" (ORCA_WATCH_CATCHUP).
inline const Config::Info<bool> CATCHUP{{Config::System::Main, "NetPlay", "SubspaceWatchCatchup"},
                                        false};
// "Private room (don't list it)" for With Friends. Read by the code that lists a lobby's room.
inline const Config::Info<bool> FRIENDS_PRIVATE{
    {Config::System::Main, "NetPlay", "SubspaceFriendsPrivate"}, false};
// Whether With Friends rooms are listed at all (the host's launcher registers them at the match
// server: Core/Orca/Local/FeedBridge.h). False hides the host tab's "Private room" box.
inline constexpr bool FRIENDS_LISTED = true;
}
