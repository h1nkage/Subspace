// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Local/LocalProto.h"

// The room a NetPlay lobby's host runs for its players' Subspace engines (LocalProto.h). It
// speaks the protocol of the service's friends rooms, as the existing room fixture
// (Tools/orca/doubles-rooms.py) does: rosters ("welcome", "join", "back", "away", "leave"),
// "msg" relayed to one player or all, "ping"/"pong", and the keyframe store. No matchmaking,
// ratings or accounts: who plays is who the lobby launched.
//
// Seats come from the lobby: the host is seat 0 (the engine's game host, port 1), then the other
// players with a GameCube port assigned, in port order, up to four. The host's engine is launched
// first and the others once it is in the room, as the fixture does, so the host always holds the
// game when friends arrive.
//
// With a public match server (SetPublic), a FeedBridge registers every room there: its games are
// uploaded, and listed for watching unless the room is private.
//
// Thread-safe. Sink calls are made with the room's lock held and must not call back in.
namespace Orca::Local
{
class FeedBridge;

class RoomServer
{
public:
  struct Sink
  {
    virtual ~Sink() = default;
    virtual void OpenResult(u8 pid, u32 conn, u16 status, const std::string& body) = 0;
    virtual void Text(u8 pid, u32 conn, const std::string& text) = 0;
    virtual void Closed(u8 pid, u32 conn) = 0;
  // The room is over for good: no use in connecting again.
  virtual void RoomOver(u8 pid, u32 conn) { Closed(pid, conn); }
    virtual void KfResult(u8 pid, u32 req, u16 status, std::vector<u8> body) = 0;
    virtual void Launch(u8 pid, const LaunchInfo& launch) = 0;
    virtual void StreamStarted(const LaunchInfo& watch) {}
    // The player's upload ticket at the public match server `site`. Never logged.
    virtual void Public(u8 pid, const std::string& room, const std::string& site,
                        const std::string& ticket)
    {
    }
  };

  struct Player
  {
    u8 pid = 0;
    std::string name;
    // The seat its GameCube port gives it (0: the host, which runs the match).
    int seat = 0;
  };

  explicit RoomServer(Sink& sink);
  ~RoomServer();

  // The public match server for the rooms opened from now on; an empty site: none.
  void SetPublic(const std::string& site, bool is_private, int tournament);

  // Opens a room for `players` (the lobby host first, at most four, each with the seat its port
  // gives it) and launches the host's engine; the host plays on `host_port`. While a room is open,
  // launches only players not in it yet, into their seats (drop-in), and returns how many were
  // added; PORTS_CHANGED (nothing launched) if the host's port changed or a seated player's seat
  // changed or went: ports only change while the host's game is closed. -1: no room was opened.
  static constexpr int PORTS_CHANGED = -2;
  static constexpr int TWO_SEAT_ROOM = -3;
  int Start(const std::vector<Player>& players, int host_port);
  bool Running() const;
  std::string Code() const;
  // Lobby players with a seat in the room.
  std::vector<u8> LaunchedPids() const;
  std::optional<LaunchInfo> WatchInfo(u8 pid) const;
  bool StreamStarted() const;
  // Closes the room for everyone.
  void Stop();

  // From the tunnel (the player's NetPlay connection names the player).
  void Open(u8 pid, u32 conn, const std::string& room, const std::string& ticket);
  void Text(u8 pid, u32 conn, const std::string& text);
  void Close(u8 pid, u32 conn);
  void KfPut(u8 pid, u32 req, const std::string& room, const std::string& id,
             std::vector<u8> data);
  void KfGet(u8 pid, u32 req, const std::string& room, const std::string& id);
  void KfDelete(u8 pid, u32 req, const std::string& room, const std::string& id);
  // The player left the lobby: it leaves the room too. The host leaving ends the room.
  void PlayerLeftLobby(u8 pid);

private:
  struct Seat
  {
    std::string name;
    int seat = -1;
  };

  std::string IdLocked(u8 pid) const { return TicketFor(pid); }
  std::string RosterLocked(u8 local, const std::string& kind, u8 changed, bool away_flag) const;
  void LaunchLocked(u8 pid, bool joining);
  void SendOthersLocked(u8 except, const std::string& text);
  void RosterToOthersLocked(u8 changed, const std::string& kind, bool away_flag);
  void RemoveMemberLocked(u8 pid);
  // Drops a joiner from this game entirely (seat, launch, socket), as if never launched.
  void ForgetLocked(u8 pid);
  void StopLocked();
  void OpenWatcherLocked(u8 pid, u32 conn);
  void StreamFromHostLocked(const std::string& text, const std::string& encoded);
  void ClearStreamLocked();
  void OpenBridgeLocked();
  void ClearPublicLocked();
  void BridgeSeatsLocked();
  void SendPublicLocked(u8 pid);
  // From the bridge's thread.
  struct Door;
  class BridgeEvents;
  void OnPublicReplayLocked(const std::string& id, const std::string& link);
  void OnPublicFeedLocked(const std::string& feed);
  void OnPublicTicketsLocked(const std::map<int, std::string>& tickets);
  void OnPublicToLocked(int seat, const std::string& text);
  bool StoreRoomOk(const std::string& room) const { return m_running && room == m_code; }

  Sink& m_sink;
  // The room's lock, shared with the bridge's thread, which may outlive this object.
  const std::shared_ptr<Door> m_door;
  std::mutex& m_mutex;
  bool m_running = false;
  std::string m_code;
  bool m_doubles = false;
  // The GameCube port the host plays on (LaunchInfo::host_port), fixed while the room is open.
  int m_host_port = 0;
  // Everyone the lobby launched, by NetPlay id.
  std::map<u8, Seat> m_launched;
  // Launched but waiting for the host's engine to be in the room.
  std::vector<u8> m_pending;
  // Players holding a seat in the room (from their first open until they leave).
  std::set<u8> m_members;
  // Each member's open WebSocket, by its gateway connection id.
  std::map<u8, u32> m_sockets;
  std::set<u8> m_joined;
  std::set<u8> m_away;
  std::map<std::string, std::vector<u8>> m_keyframes;
  u64 m_keyframe_bytes = 0;
  std::map<u8, u32> m_watchers;
  std::map<u8, std::chrono::steady_clock::time_point> m_watch_opened;
  std::vector<std::string> m_stream;
  size_t m_stream_bytes = 0;
  bool m_stream_over = false;
  bool m_stream_announced = false;

  std::string m_public_site;
  bool m_public_private = false;
  int m_public_tournament = 0;
  std::unique_ptr<FeedBridge> m_bridge;
  // Counts the bridges, so that a closed one's last words are not taken for the next one's.
  u32 m_bridge_run = 0;
  // What the bridge brought, as JSON; m_public_feed is empty while the bridge is down.
  std::string m_public_replay, m_public_feed;
  // Upload tickets by seat.
  std::map<int, std::string> m_public_tickets;
};
}  // namespace Orca::Local
