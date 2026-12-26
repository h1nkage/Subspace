// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Orca/Local/LocalProto.h"
#include "Core/Orca/Local/RoomServer.h"

// The seats of a With Friends room: who is launched when, and that a player who left the lobby
// leaves the seat free. No network, no match server and no game program.
namespace
{
using Orca::Local::LaunchInfo;
using Orca::Local::RoomServer;
using Orca::Local::TicketFor;

struct NotedSink final : RoomServer::Sink
{
  void OpenResult(u8, u32, u16, const std::string&) override {}
  void Text(u8, u32, const std::string&) override {}
  void Closed(u8, u32) override {}
  void KfResult(u8, u32, u16, std::vector<u8>) override {}
  void Launch(u8 pid, const LaunchInfo& launch) override
  {
    launched.push_back(pid);
    joining.push_back(launch.joining);
  }

  std::vector<u8> launched;
  std::vector<bool> joining;
};

const RoomServer::Player HOST{1, "Ava", 0};
const RoomServer::Player SECOND{2, "Ben", 1};
const RoomServer::Player THIRD{3, "Cleo", 2};

bool Seated(const RoomServer& room, u8 pid)
{
  const std::vector<u8> pids = room.LaunchedPids();
  return std::find(pids.begin(), pids.end(), pid) != pids.end();
}
}  // namespace

// The owner, 2026-12-26: a friend left a room of three, was invited again, and Start said "All
// ports already assigned."
TEST(OrcaRoomServer, APlayerWhoLeftAndCameBackIsLetInAgain)
{
  NotedSink sink;
  RoomServer room(sink);
  ASSERT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 3);
  room.Open(1, 11, room.Code(), TicketFor(1));
  room.Open(2, 12, room.Code(), TicketFor(2));
  room.Open(3, 13, room.Code(), TicketFor(3));
  // Nobody new.
  EXPECT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 0);

  room.PlayerLeftLobby(3);
  EXPECT_TRUE(room.Running());
  EXPECT_FALSE(Seated(room, 3));
  EXPECT_EQ(room.Start({HOST, SECOND}, 0), 0);

  // The lobby gives the same number again.
  sink.launched.clear();
  sink.joining.clear();
  EXPECT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 1);
  EXPECT_TRUE(Seated(room, 3));
  EXPECT_EQ(sink.launched, std::vector<u8>{3});
  EXPECT_EQ(sink.joining, std::vector<bool>{true});
}

TEST(OrcaRoomServer, APlayerWhoLeftBeforeTheHostsGameWasUpIsLetInAgain)
{
  NotedSink sink;
  RoomServer room(sink);
  ASSERT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 3);
  // Only the host is launched; the others wait for it.
  EXPECT_EQ(sink.launched, std::vector<u8>{1});
  room.PlayerLeftLobby(3);
  EXPECT_FALSE(Seated(room, 3));
  EXPECT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 1);
  EXPECT_TRUE(Seated(room, 3));
}

TEST(OrcaRoomServer, ARoomOfTwoTakesNobodyElse)
{
  NotedSink sink;
  RoomServer room(sink);
  ASSERT_EQ(room.Start({HOST, SECOND}, 0), 2);
  EXPECT_EQ(room.Start({HOST, SECOND, THIRD}, 0), RoomServer::TWO_SEAT_ROOM);
  // The one who left may come back.
  room.PlayerLeftLobby(2);
  EXPECT_EQ(room.Start({HOST, SECOND}, 0), 1);
}

TEST(OrcaRoomServer, TheHostLeavingEndsTheRoom)
{
  NotedSink sink;
  RoomServer room(sink);
  ASSERT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 3);
  room.PlayerLeftLobby(1);
  EXPECT_FALSE(room.Running());
}

// The owner's log, 2026-12-25 23:31: the host's window was closed while the game still loaded. That
// game never joined, so the room can't tell it is gone; the launcher stops the room.
TEST(OrcaRoomServer, AHostsGameClosedWhileLoadingNeedsTheRoomStopped)
{
  NotedSink sink;
  RoomServer room(sink);
  ASSERT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 3);
  EXPECT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 0);
  room.Stop();
  EXPECT_FALSE(room.Running());
  sink.launched.clear();
  EXPECT_EQ(room.Start({HOST, SECOND, THIRD}, 0), 3);
  EXPECT_EQ(sink.launched, std::vector<u8>{1});
}
