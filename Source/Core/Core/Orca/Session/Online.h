// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <optional>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Session/Session.h"
#include "Core/Orca/Session/RelayRoom.h"

namespace Orca::Online
{
bool Enabled();
bool LocalRoom();

void Start();
void StartRoom(const std::string& code, bool joining, bool friends_room = true,
               bool join_if_taken = false);
std::string Code();
std::string SeatName(int seat);
std::vector<u8> HelloControls();
std::vector<u8> HelloQueue();

void RequestJoin(const std::string& code);
std::optional<std::string> TakeJoinRequest();
void RequestLeave();
bool TakeLeaveRequest();
void RequestHost(const std::string& code);
std::optional<std::string> TakeHostRequest();

std::string RoomQueue();
// True once the room's welcome gave its queue (RoomQueue() answers "private" until then).
bool RoomQueueKnown();
bool RoomDoubles();
std::map<int, int> RoomTeams();
bool MatchLive();
bool SetOver();
void SetOpponentPlugged(bool plugged);
void ReportGame(const Net::GameReport& report);
void ReportGameStart(int start);
// A game whose report was `early` reached its results screen (or skipped it). `start`: the report's.
// `set_done` / `set_winner_seat`: as GameReport's, 0 / -1 when the set goes on. The set's end is acted
// on here and not at "GAME!". Nothing happens with no room.
void ReportSetEnd(int start, int set_done, int set_winner_seat);
int KnownSetGames();
void ReportDesync();
void ReportPeerFault();
void KeepAlive();
void SendReplayStream(const std::vector<u8>& bytes);
// One live-feed block to the room server ({"t":"fd"}). False with no room or when the room
// doesn't queue it. The caller checks the seat (Seat() == 0) and InRoom().
bool SendFeedBlock(const std::vector<u8>& block);
// Live feed v2 (spectator slice, build A). FeedAccept: the room's welcome advertised
// "feed":{"v":2,"accept":true}. FeedV2: that, and ORCA_REPLAY_FEED_ROOM is not "1" (the switch
// forces today's legacy sender). Both false with no room.
bool FeedAccept();
bool FeedV2();
// The game thread hands a v2 feed's HEAD block to the room thread, which sends it, the notes,
// the RECS (built from ReplayCapture's shadow) and the end. FeedClosed: the feed (u, n) ended in
// the game (its ENDF is in the shadow).
void FeedOpen(const std::string& u, int n, const std::string& key, const std::vector<u8>& head);
void FeedClosed(const std::string& u, int n);
void SendReplayPacked(const std::vector<std::vector<u8>>& pieces, int frames, u64 generation);
u64 RoomGeneration();
void ReportStall();
void SetChosenDelay(std::optional<int> frames, bool automatic = false);
std::optional<int> ChosenDelay();
bool ChosenDelayIsAutomatic();
struct DelayRequest
{
  int frames = 0;
  int at = -1;
};
std::optional<DelayRequest> TakeDelayRequest();
// Starts the thread that reads the launcher's lines on stdin (once; nothing without
// ORCA_SUBSPACE_COMMANDS=1). The Take... functions start it too; this is for a program whose
// launcher must be heard before the first of them is called.
void StartLauncherReader();
// One line as the launcher sends it on stdin (for tests).
void TestLauncherLine(const std::string& line);
// A chat box of the launcher has the keyboard, or lost it at most `within` ago ("chat-typing"). Only
// for the game window's Esc guard: it never changes what the game reads.
bool LauncherTyping(std::chrono::milliseconds within);
// ORCA_TEST_CHAT_AT=<frame>:<count>[:<every>] (not in release builds): from that match frame on, one
// made-up chat line every <every> frames (2 when not given) until <count> are sent, past the
// sender's own limits. Called at each new frame of a match.
void TestChatFrame(int frame);
std::optional<int> TakeVolumeRequest();
std::optional<int> TakeRollbackRequest();
bool RollbackRequestChosen();
struct AutoDelayRequest
{
  int floor = 1;
  int reduction = 2;
};
std::optional<AutoDelayRequest> TakeAutoDelayRequest();
std::optional<int> TakeStartPing();
int TournamentBestOf();
bool Watching();
bool ShowPing();
bool HidePing();
int HudNames();
bool ToggleHudNames();
void SetHudNamesShown(bool shown);
bool ShowCornerSprite();
bool ShowCornerFps();
bool ShowFrameMs();
bool ShowHitboxes();
bool ShowHurtboxes();
bool ShowEcb();
bool ShowHitboxAngles();
int HitboxOpacity();
int HurtboxOpacity();
int EcbOpacity();
std::optional<bool> ToggleTrainingShape(std::string_view name);
void SetTrainingShape(std::string_view name, bool on);
bool SaveTrainingLine(std::string_view line);
bool ShowCornerPing();
bool StallRaise();
void SetDirectWanted(bool on);
bool DirectWanted();
enum class RecordChoice
{
  Auto,
  On,
  Off,
};
void SetRecordChoice(RecordChoice choice);
bool RecordWanted();
std::optional<bool> Joining();
Net::Transport* Transport();
int Seat();
int HostPort();
int SeatPort(int seat);
int PortSeat(int port);
std::vector<int> CoSeats();
std::optional<std::vector<int>> CoSeatsForSolo();
void SetSessionActive(bool active);
bool TryStartSession(const std::vector<int>& co_seats);
int LocalIndex(int seat);
std::vector<int> GroupOf(int seat);
std::vector<Net::PeerEvent> TakePeerEvents();
bool HostLeftPending();
std::vector<int> LeftSeatsPending();
std::optional<std::chrono::steady_clock::time_point> HostAwayDeadline();
void RetryPeer(int seat);
bool HoldInputSilence(std::chrono::steady_clock::time_point since,
                       std::chrono::steady_clock::time_point now,
                       std::optional<std::vector<int>> missing = std::nullopt);
bool RoomRecovery();
bool RoomRecovering(std::chrono::steady_clock::time_point now);
bool RoomEnded();
bool InRoom();
bool FreshTicket(bool fresh, std::string* ticket, std::string* store_url, std::string* error);
// Partial replays (2026-12-22): what a replay upload needs of a room, kept after the room is left
// or closed (the server takes a room's replay uploads for 10 minutes after that). `live`: read
// from the room this game is in now; otherwise the values that room had when they were last
// read here or when it was left. `code` "" asks for the current room. Never asks the server for
// a ticket; the ticket is never logged.
struct HeldRoom
{
  std::string code, site, match, ticket;
  bool live = false;
};
HeldRoom ReplayRoomHeld(const std::string& code = "");
// Read-only, for the replay upload: the room's match id (the last one once the match is over) and
// the service origin. Both "" when there is no room.
std::string RoomMatchId();
std::string RoomSite();
// The replay id and link the room announced for its next game. Both "" when there is no room or
// the room named none.
std::string RoomReplayId();
std::string RoomReplayLink();
// The id RoomReplayId() replaced, the last time it replaced one ("" when it never did or there is
// no room). Once a game's replay is stored, this is the id that was announced for that game.
std::string RoomReplayIdBefore();
void DropPeer(int seat, const std::string& reason);
void HoldJoins(bool holding, bool fight = false);
bool SendSync(const Net::SyncMessage& message);
std::vector<Net::SyncMessage> TakeSyncMessages();
bool IsDesync(const std::string& session_error);
bool IsRollbackFailure(const std::string& session_error);
void BroadcastNames(const std::vector<Net::KeyframeInfo::Name>& names, int version);
void ShutdownInBackground();
bool RoomsLeaving();
void OfferKeyframe(int seat, const Net::KeyframeInfo& info);

void PrepareJoin();
bool TakePrepareJoin();
void LetIn();
bool TakeLetIn();

bool DropInPending();
bool ArrivalPending();

int RoundTripMs(u32* sequence = nullptr);
std::vector<int> RecentRoundTrips(u32* sequence);
Net::DirectSummary Direct();
std::string RoomErrorCode();
bool RoomTaken();
std::string StatusLine();

bool ReportSessionEnd(const std::string& session_error, bool from_peer = false);

void SetLeaveReason(const std::string& reason);

void ReportPeerStalled(std::string_view sentence);

void TestDropRoom();
void TestDirect(const std::string& command);

void Shutdown();

std::string CompatibilityKey();
std::string CompatibilityKeyParts();
std::string UxKeyPart(int engine, int game);
}
