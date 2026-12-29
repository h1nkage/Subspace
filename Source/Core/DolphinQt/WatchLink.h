// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

// Links of the app's own type: subspace://watch/<public id>. The match server's page of a game
// (GET /live/<id>) has one as its "Open in Subspace" button. Windows starts the launcher with
// the clicked link as its argument (ReplayLaunch::LinkWatchLinks sets that up). A launcher that
// runs already is given the id; otherwise the started one opens its Spectate window with it. The
// game is then watched as if it had been picked from the list.
//
// A link names a game of the server that is set in this app, never a server: the id is looked up
// in that server's public list.
namespace WatchLink
{
// The server's ids are at most this long (WATCH_ROOM_PATTERN in subspace-server.py).
constexpr size_t ID_LENGTH_MOST = 32;

// True for an argument that begins with the link type, well made or not. Such a command line came
// from a web page: nothing else on it is read.
bool IsLink(std::string_view argument);
// The id of a well-made link: 1 to 32 of A-Z, a-z, 0-9, _ and -. A slash may follow it.
std::optional<std::string> Parse(std::string_view link);
bool IsId(std::string_view id);

// Gives the id to a running launcher of this same exe. True when one took it; it then shows its
// Spectate window. Windows and Linux. False on Mac, where the system hands the link to the running
// app itself (WatchLinkReceiver.h).
bool GiveToRunningLauncher(const std::string& id);
// For the main window's nativeEvent: the id, when the message is GiveToRunningLauncher's.
// *answer is then what the sender waits for.
std::optional<std::string> FromNativeMessage(void* message, long long* answer);
}  // namespace WatchLink
