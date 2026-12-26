// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Account/Account.h"

// The friends list and invitations, without a window: reading the server's lists, what Online Now
// and the Friends List window show, and the live connection (WS /v1/social/live) that carries
// invitations and, once one is accepted, the host code from the inviter to the invited; also the
// chat lines from friend to friend, which the server passes on and does not keep. The match
// itself is hosted and joined as before, by host code through the Dolphin traversal server.
namespace Orca::Account
{
// OWNER'S RULE (2026-12-24): the server's name search needs at least 2 letters.
constexpr size_t SEARCH_MIN = 2;
constexpr size_t SEARCH_MAX = 20;
// OWNER'S CALL 2 (not answered; the recommendation): the most names one search returns. The
// server cuts the list; this only bounds what is read.
constexpr size_t SEARCH_MOST_NAMES = 20;
// OWNER'S RULE: the Host button invites 1 to 3 selected friends to one room. It is also the most
// names one invitation message carries (the server's SOCIAL_INVITE_MOST).
constexpr size_t MOST_INVITED = 3;
// OWNER'S RULE (2026-12-25: "Inviting more than 3 friends will add the others as spectators"):
// more than MOST_INVITED friends may be selected; the first MOST_INVITED are asked to play, the
// others to watch. This many at once at most: the others go out in further messages of
// MOST_INVITED names each, and the server takes 6 invitation messages a minute from one account.
constexpr size_t MOST_INVITED_AT_ONCE = 12;
// How long an invitation waits for an answer (the owner, 2026-12-26: "increase room invite expiry
// from 30s to 60s"). The server keeps the time and says it; the popup counts down from that.
constexpr int INVITE_SECONDS = 60;
// The time of a server that does not say it.
constexpr int INVITE_SECONDS_BEFORE = 30;
// OWNER'S RULE: a room that already has this many players takes a friend as a spectator.
constexpr int ROOM_PLAYERS = 4;

// ---- The lists ----

// "idle", "room" or "match".
bool Online(const Friend& one);
// The friends that are online, by name (ASCII upper and lower case sort together).
std::vector<Friend> OnlineNow(const std::vector<Friend>& friends);
// The Friends List window's search bar: the friends whose name contains `search`. Empty: all.
std::vector<Friend> FilterFriends(const std::vector<Friend>& friends, std::string_view search);
// The Spectate window's Friends filter: the ids of the friends' games on the list, each once.
std::vector<std::string> WatchIds(const std::vector<Friend>& friends);
// Whether an invitation from a room with this many players is "to watch".
bool WatchInvite(int players_in_room);
// How many players a room has. `slots`: the player number on each controller port, 0 for none;
// `players`: the number and name of everyone in the lobby. Each player counts once however many
// ports they have, and a port whose player is not in the lobby not at all. Nor does a player with
// one of the `invited` names (ASCII upper and lower case are the same): who is being invited is
// not here, only the place of a lost connection is.
int CountPlayers(std::span<const u8> slots,
                 const std::vector<std::pair<u8, std::string>>& players,
                 const std::vector<std::string>& invited);
// How many of `chosen` selected friends, the first ones in the list's order, are asked to play;
// the others are asked to watch. Not in a room: the first MOST_INVITED (with the host a room's
// ROOM_PLAYERS). In a room: none when WatchInvite says the room is full, otherwise as before the
// first MOST_INVITED.
size_t PlayInvites(size_t chosen, bool in_room, int players_in_room);

// GET /v1/social/friends. False (and nothing changed) when the body is not that answer. A row
// without a usable name is left out.
// `extra`: the avatars the answer has besides each friend's own ("avatar" at the top: this
// account's; "request_avatars": an object of name and number for those who asked or were asked).
// An answer without them (a server of before avatars) is read as before.
bool ParseFriends(const std::string& body, std::vector<Friend>* friends,
                  std::vector<std::string>* in, std::vector<std::string>* out,
                  FriendsExtra* extra = nullptr);
// POST /v1/social/search.
bool ParseSearch(const std::string& body, std::vector<std::string>* names, bool* more);

// What the inviter is told for a "result" word, in English. "" for the words that need no
// message ("sent", "accepted") and for a word not known here.
// OWNER'S WORDS for "in-match": "<player> is already in a match."
std::string ResultMessage(std::string_view to, std::string_view r);

// ---- Chat with a friend (the owner, 2026-12-25) ----

// One chat line at most, in characters (code points) and in bytes of UTF-8.
constexpr size_t CHAT_CHARACTERS = 200;
constexpr size_t CHAT_BYTES = 800;
// How many lines one player sends, to all friends together: this many in this time. The server
// takes 12 in 10 s from one account; this stays under it.
constexpr size_t CHAT_LINES = 5;
constexpr s64 CHAT_LINES_MS = 5000;
// A line that is not answered in this time was not sent. One that still waits in this PC's own
// queue is thrown away earlier (CHAT_QUEUE_MS), so it cannot go out after the player was told.
constexpr s64 CHAT_ANSWER_MS = 15000;
constexpr s64 CHAT_QUEUE_MS = 10000;

// Counts the lines sent to all friends together.
class ChatGate
{
public:
  // Counts one line at this time (any clock's milliseconds). False, nothing counted: too fast.
  bool Take(s64 now_ms);

private:
  std::vector<s64> m_times;
};

// The line the sender is shown for the server's (or this PC's) word about a sent line, in
// English, or "" for "sent". OWNER'S WORDS for "offline" and "in-game".
std::string ChatSentence(std::string_view name, std::string_view word);

// ---- The live connection's messages ----

// A host code as the traversal server gives them: 4-16 letters and digits.
bool ValidHostCode(std::string_view code);

// One message from the server.
struct Down
{
  enum class Kind
  {
    // Not a message known here, or one with a part that cannot be used.
    Unknown,
    // The token was taken.
    Ok,
    // `name` invites this player; `watch`: to watch, not to play.
    Invited,
    // What became of this player's invitation to `name`: `word`.
    Outcome,
    // The room is hosted: join by `code`; `watch`: with the Spectate box on.
    Join,
    // `name` asked to be this player's friend.
    Request,
    // A friend list or a friend's state changed.
    Changed,
    Pong,
    // The server refused something: `word` ("signin": the sign-in has ended; "rate", "bad-request",
    // "bad-code"), and `text`, its sentence for the player.
    Refused,
    // A chat line from the friend `name`: `text`, as it came (whoever shows it cleans it).
    Chat,
    // What became of this player's chat line `number`: `word`.
    ChatOutcome,
  };
  Kind kind = Kind::Unknown;
  // The invitation's id: 1-64 of [A-Za-z0-9_-]. A whole number is kept as its digits.
  std::string id;
  bool id_is_number = false;
  std::string name;
  std::string word;
  std::string code;
  std::string text;
  bool watch = false;
  // Invited: how long the server waits for the answer.
  int seconds = INVITE_SECONDS_BEFORE;
  // Ok: the server passes chat lines on.
  bool chat = false;
  u32 number = 0;
};
Down ParseDown(const std::string& text);

// Each is "" when a part cannot be sent.
// The first message also says that this app takes chat lines (a server of before chat does not
// read that).
std::string AuthText(std::string_view token);
// `state`: "idle", "room" or "match". `room`: 1-32 of [A-Za-z0-9_-]; left out when empty.
// `game`: a game program runs on this PC, of any kind: also a replay or a watched game, which are
// no "match". It is told so that a friend who writes learns that his line waits.
// `full`: so many chat lines wait here for the game's end that no more can be held: the server
// passes none on until it is told otherwise, and says so to who writes (a server of before this
// does not read it).
std::string StateText(std::string_view state, std::string_view room, bool game = false,
                      bool full = false);
std::string InviteText(const std::vector<std::string>& names, bool watch);
std::string AnswerText(std::string_view id, bool id_is_number, bool accept);
std::string HostCodeText(std::string_view id, bool id_is_number, std::string_view code);
// `number` tells this player's lines apart; the server's answer names it.
std::string ChatText(std::string_view to, u32 number, std::string_view text);

// ---- The live connection ----

// Called on the connection's own thread, never after ~Live has returned. They must not wait for
// the thread that destroys the Live.
struct Callbacks
{
  // A friend invites this player. Answer with Live::Answer, within `seconds`.
  std::function<void(const std::string& id, const std::string& from, bool watch, int seconds)>
      OnInvited;
  // `r`: "sent", "in-match", "offline", "busy", "accepted", "declined", "timeout". After the
  // first "accepted" the inviter hosts and calls Live::HostCode.
  std::function<void(const std::string& id, const std::string& to, const std::string& r)> OnResult;
  // The inviter's room is up: join it by this host code.
  std::function<void(const std::string& id, const std::string& code, bool watch)> OnJoin;
  // Ask for the lists again (Client::Friends).
  std::function<void()> OnChanged;
  // The two below are not in the contract and may stay empty.
  // The connection is up (signed in) or lost.
  std::function<void(bool up)> OnLink;
  // The server refused something this player did: `code` is its word ("rate": too many
  // invitations; "bad-request"; "bad-code": the invitation is over; "signin": the sign-in has
  // ended), `error` its sentence in English. After "signin" the connection is not made again:
  // sign in anew and make a new Live.
  std::function<void(const std::string& code, const std::string& error)> OnRefused;
  // A friend's chat line.
  std::function<void(const std::string& from, const std::string& text)> OnChat;
  // What became of the chat line `number`: "sent", "in-game" (the friend's app has it and shows it
  // when his game ends), "offline", "old-app", "limit", "busy", "bad".
  std::function<void(u32 number, const std::string& word)> OnChatResult;
};

// Keeps one connection to the server while it lives and makes it again when it is lost, until
// the server says that the sign-in has ended. The token goes in the connection's first message,
// never in the address. Nothing here logs a token, a host code or a name.
class Live
{
public:
  // Not started (every call answers false) when the site is not safe or the token not usable.
  Live(std::string site, std::string token, Callbacks callbacks);
  // Waits for the connection's thread: up to about 2 s.
  ~Live();
  Live(const Live&) = delete;
  Live& operator=(const Live&) = delete;

  // 1 to 3 names. `watch`: the room is full, they come as spectators. False: not sent (not
  // connected, or the names cannot be sent). The outcomes come by OnResult.
  bool Invite(const std::vector<std::string>& names, bool watch);
  bool Answer(const std::string& id, bool accept);
  // The inviter's host code for the invitation `id`. Only the inviter's connection may send it.
  bool HostCode(const std::string& id, const std::string& code);
  // What this player does now: "idle", "room" or "match" (a game is running). Kept and said again
  // on every new connection. `room`: the match server's code of the room this player is in
  // (1-32 of [A-Za-z0-9_-]), when there is one: the server finds the game on the Spectate list by
  // it. Not the host code.
  // `game`: a game program of any kind runs here; `full`: no more chat lines can be held here
  // (StateText).
  void SetState(const std::string& state, const std::string& room = {}, bool game = false,
                bool full = false);
  // One chat line to a friend. False: not taken (not connected, a server without chat, or not a
  // line that can be sent). Invitations and their answers go out before chat lines that wait.
  bool Chat(const std::string& to, u32 number, const std::string& text);
  // The server of the connection that is open now passes chat lines on.
  bool HasChat() const;
  // The server took the token on the connection that is open now.
  bool Connected() const;

private:
  struct State;
  const std::unique_ptr<State> m_state;
  std::thread m_thread;
};
}  // namespace Orca::Account
