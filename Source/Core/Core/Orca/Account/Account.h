// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"

// Accounts on the match server ("like Pokemon Showdown"): everyone plays under a name, a password
// is optional and secures the name. This is the launcher's side without a window: the name rules,
// the requests (/v1/account, /v1/social) and the Refresh button's wait. The windows are in
// DolphinQt/Account, the unit tests in UnitTests/Core/Orca/AccountTest.cpp.
//
// Rules kept here: a password is never stored, never logged and never put in an address; the
// session token goes only in the "Authorization" header, only to the server that gave it, and only
// over https (or to 127.0.0.1 for the tests).
namespace Orca::Account
{
// ---- Names (the server's rules; the server is the judge, these save a request) ----

// Lower case, ASCII letters and digits only: two names with the same key are the same account.
std::string IdKey(std::string_view name);
// Look-alike names ("B0b" beside "Bob") have keys of their own: the owner allows them.
// A name that can be registered: 2-20 of A-Z a-z 0-9 space _ - . ; the first and the last a letter
// or a digit; a key of 2 or more; not a reserved word.
bool ValidName(std::string_view name);
// A name somebody plays under without a password and that EXISTS already (a kept name of an app of
// before, a friend's, the server's spelling): 1-24 characters of whole UTF-8, no control
// characters. Names of 21 to 24 were allowed until 2026-12-25 and keep working; they are shown cut.
bool ValidGuestName(std::string_view name);
// A name without a password that is CHOSEN now: as above, but 1-20 characters (owner, 2026-12-25:
// "make the limit 20 characters for guests and registered names").
bool ValidNewGuestName(std::string_view name);
// 5-128 characters of whole UTF-8. The length is the only rule.
bool ValidPassword(std::string_view password);
// A session token as the server makes them: 20-128 of [A-Za-z0-9_-].
bool ValidToken(std::string_view token);
// Whether account requests may go to `site` ("scheme://host[:port]", as MatchServerSite makes it):
// "https://" anything, or "http://127.0.0.1[:port]".
bool SafeSite(std::string_view site);
// What a stored token is bound to: the site in lower case without its default port.
std::string Origin(std::string_view site);

// ---- Avatars (the owner, 2026-12-25) ----

// An avatar is the number of one picture of Brawl's own friend list (MenWifiListIcn.NNN on the
// player's disc): 0 to 78, and 999. Only the number goes to the server; the picture is read from
// each player's own disc. The server has the same rule and is the judge.
constexpr int AVATAR_DEFAULT = 0;
constexpr int AVATAR_LAST = 78;
constexpr int AVATAR_EXTRA = 999;
// The picker shows them all: .000 to .078 in order, then .999 last ("an even 80").
constexpr int AVATAR_COUNT = 80;
constexpr bool ValidAvatar(int number)
{
  return (number >= 0 && number <= AVATAR_LAST) || number == AVATAR_EXTRA;
}
// What is shown for a number: itself, or .000 for one that is no avatar.
constexpr int AvatarOrDefault(int number)
{
  return ValidAvatar(number) ? number : AVATAR_DEFAULT;
}
// The picture at place `index` of the picker (0 to AVATAR_COUNT - 1), and the place of a picture.
constexpr int AvatarAt(int index)
{
  return index == AVATAR_COUNT - 1 ? AVATAR_EXTRA : AvatarOrDefault(index <= AVATAR_LAST ? index : -1);
}
constexpr int AvatarPlace(int number)
{
  return number == AVATAR_EXTRA ? AVATAR_COUNT - 1 : AvatarOrDefault(number);
}
// The "avatar" of a reply (the registered sign-in's, the friends list's own): the number, or -1
// when the reply has none (a server of before avatars) or one that is no avatar.
int ParseAvatar(const std::string& body);

// ---- The Refresh button of Online Now ----

// OWNER'S RULE (2026-12-24): one refresh every 10 s, with a countdown; the 5th refresh inside
// 60 s makes the wait 60 s.
constexpr s64 REFRESH_WAIT_MS = 10'000;
constexpr s64 REFRESH_LONG_WAIT_MS = 60'000;
constexpr s64 REFRESH_BURST_WINDOW_MS = 60'000;
constexpr size_t REFRESH_BURST = 5;

// `now_ms` is any clock that only goes forward (the tests pass made-up times).
struct RefreshGate
{
  // 0: the button may be pressed. Otherwise the seconds to show, rounded up.
  int WaitSeconds(s64 now_ms) const;
  // The button was pressed and the list was asked for.
  void Used(s64 now_ms);

private:
  std::deque<s64> m_times;
  s64 m_ready_ms = 0;
  s64 m_wait_ms = 0;
  bool m_used = false;
};

// ---- Requests ----

struct Result
{
  bool ok = false;
  // The HTTP status; 0 when no request was made or no answer came.
  int status = 0;
  // The server's word ("bad-name", "password", "taken", "exact", "signin", "no-account", "full"),
  // or one made here: "unsafe-site", "unsupported", "no-answer", "bad-answer", "bad-name",
  // "bad-password", "signin", "short".
  std::string code;
  // English, for the player. Never empty when `ok` is false.
  std::string error;
};

struct Friend
{
  std::string name;
  // "idle", "room", "match", or "offline".
  std::string state;
  // Only when that friend's game is on the Spectate list; letters and digits.
  std::string watch_id;
  // The friend's avatar; AVATAR_DEFAULT when the server says none (a server of before avatars).
  int avatar = AVATAR_DEFAULT;
};

// What the friends list's answer holds besides the three lists. A server of before avatars sends
// none of it: -1, and AVATAR_DEFAULT for every request.
struct FriendsExtra
{
  // This account's own avatar; -1 when the answer has none.
  int own_avatar = -1;
  // One for each name of `in` and of `out`, in their order.
  std::vector<int> in_avatars;
  std::vector<int> out_avatars;
};

// One request as it leaves, and its answer. The unit tests put their own answers here.
struct Request
{
  // "GET" or "POST".
  std::string method;
  std::string url;
  // The session token for "Authorization: Bearer". Empty: no such header.
  std::string bearer;
  // JSON. Empty for a GET.
  std::string body;
};
struct Reply
{
  // 0: no answer.
  int status = 0;
  std::string body;
};
using Transport = std::function<Reply(const Request&)>;

// One player's account on one match server. Every call waits for the server (up to about 10 s):
// call it from a worker thread. Calls may come from several threads.
class Client
{
public:
  // Reads the session kept for this server, if any (SessionStore).
  explicit Client(std::string site);
  // For the unit tests: `transport` answers in place of the network, and nothing is read from or
  // written to the disk.
  Client(std::string site, Transport transport);
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // ok: this server has accounts (GET /v1/status says "accounts":1). Always asks the server.
  Result Supported();
  // The name to play under. Without a password: a guest (no token). With one: signed in.
  Result Enter(const std::string& name, const std::string& password);
  // Secures the name with the password and signs in.
  Result Register(const std::string& name, const std::string& password);
  // Forgets the token here and on the server. ok even when the server could not be told.
  Result SignOut();
  // Any of the three may be null. `in`: who asked to be this account's friend; `out`: who this
  // account asked.
  Result Friends(std::vector<Friend>* friends, std::vector<std::string>* in,
                 std::vector<std::string>* out, FriendsExtra* extra = nullptr);
  // Keeps this number with the account, for the friends to see. A server of before avatars
  // answers 404 (status 404, no code): the caller keeps the choice on this PC then.
  Result SetAvatar(int number);
  // The account's avatar as the server last said it (the sign-in's reply, the friends list, a
  // SetAvatar it took); -1 when it never said one, and when not signed in.
  int Avatar() const;
  Result Add(const std::string& name);
  Result Accept(const std::string& name);
  Result Decline(const std::string& name);
  // Removes the friendship for both, or takes back a request.
  Result Remove(const std::string& name);
  // Registered names that contain `q` (2-20 characters). `more`: the server had more than it sent.
  Result Search(const std::string& q, std::vector<std::string>* names, bool* more);

  const std::string& Site() const { return m_site; }
  // The name of the last Enter or Register, or of the kept session. Empty: none.
  std::string Name() const;
  // A token is held: the name is registered and this launcher is signed in.
  bool SignedIn() const;
  // For the queue message and for Live. Empty when not signed in. Never log it.
  std::string Token() const;

private:
  Result Call(const char* method, const char* path, std::string body, bool with_token,
              std::string* answer);
  Result Named(const char* path, const std::string& name);
  Result SignIn(const char* path, const std::string& name, const std::string& password,
                bool registering);
  bool AskSupported(Result* why);
  void Keep(const std::string& name, const std::string& token);
  void Forget(bool keep_name);

  const std::string m_site;
  const Transport m_transport;
  // The session is kept on disk (false for the unit tests' constructor).
  const bool m_stored;
  mutable std::mutex m_mutex;
  std::string m_name;
  std::string m_token;
  int m_avatar = -1;
  // 1: this server has accounts. 0: not asked. -1: it had none when last asked.
  int m_supported = 0;
  s64 m_asked_ms = 0;
};

// Shared by the files of this folder; not for the windows.
namespace Detail
{
char LowerAscii(char c);
// A JSON number as an avatar: the number, or -1 when it is none (a fraction, out of range).
int AvatarNumber(double value);
// The number of characters of whole UTF-8; nothing for bytes that are not UTF-8, and (unless
// allowed) for a control character.
std::optional<size_t> Characters(std::string_view text, bool control_allowed);
// Without control bytes and no longer than `most` bytes; a UTF-8 character is not cut in two.
std::string CleanText(std::string_view text, size_t most);
// `text` as a JSON string, added to `out`.
void AppendQuoted(std::string* out, std::string_view text);
// ASCII upper and lower case are the same.
bool ContainsNoCase(std::string_view text, std::string_view part);
}  // namespace Detail
}  // namespace Orca::Account
