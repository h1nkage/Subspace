// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include <picojson.h>

#include "Common/CommonTypes.h"

// A With Friends room's connection to the public match server, run by the lobby host's launcher
// (RoomServer owns one per room). It registers the room there, passes the seats' live feed up so
// that others can watch, and brings down each game's replay id and the seats' upload tickets. A
// private room is registered for its uploads only: no feed, not listed.
//
// It has its own thread. Every call here only takes a short lock, so the lobby and the game never
// wait for the server; when the server is slow or away, messages are dropped and the feed is
// started again from what the server asks for.
namespace Orca::Local
{
class FeedBridge
{
public:
  // What the server says. Called on the bridge's thread, with none of its locks held; may still be
  // called for a moment after Close().
  struct Listener
  {
    virtual ~Listener() = default;
    // The replay id and link (may be empty) of the room's next game.
    virtual void Replay(const std::string& id, const std::string& link) = 0;
    // The "feed" object for the games, as JSON.
    virtual void Feed(const std::string& feed) = 0;
    // Upload tickets by seat: only the ones in this message.
    virtual void Tickets(const std::map<int, std::string>& tickets) = 0;
    // A message for one seat's game, as JSON.
    virtual void To(int seat, const std::string& text) = 0;
    // The connection is gone (it is made again by itself).
    virtual void Down() = 0;
  };

  struct Options
  {
    // "http(s)://host[:port]".
    std::string site;
    bool is_private = false;
    int tournament = 0;
    // The lobby room's code, for the log only.
    std::string lobby_room;
    // The GameCube port (0-3) the host plays on, fixed while the room is open. The server tells
    // watchers each name's port with it (the host is seat 0; seat 0 and this port are swapped).
    int host_port = 0;
  };
  struct Player
  {
    int seat = 0;
    std::string name;
  };

  FeedBridge(Options options, std::vector<Player> players, std::shared_ptr<Listener> listener);
  ~FeedBridge();
  FeedBridge(const FeedBridge&) = delete;
  FeedBridge& operator=(const FeedBridge&) = delete;

  // Everybody launched into the room now.
  void Seats(std::vector<Player> players);
  // A seat's game sent this "fd" or "fs" message. It comes parsed and is written anew for the
  // server: a guest's own text could carry more than one object into the host's connection.
  void From(int seat, const picojson::object& message);
  // A seat's game lost its socket; the seat is held.
  void Gone(int seat);
  // The room is over. Returns at once; the thread says goodbye to the server and ends.
  void Close();

private:
  struct State;
  const std::shared_ptr<State> m_state;
};
}  // namespace Orca::Local
