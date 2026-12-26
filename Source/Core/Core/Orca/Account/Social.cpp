// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Account/Social.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

#include <picojson.h>

#include "Common/Logging/Log.h"
#include "Common/WebSocket.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::Account
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// What is read of one answer. The server's own limits are 200 friends and 20 open requests.
constexpr size_t MAX_FRIEND_ROWS = 400;
constexpr size_t MAX_REQUEST_ROWS = 100;
constexpr size_t MAX_NAME_BYTES = 96;
constexpr size_t MAX_ID = 64;
constexpr size_t MAX_WATCH_ID = 32;
// A room code as the server takes it in a "state" message.
constexpr size_t MAX_ROOM = 32;
// The server's cap for one message of the live connection is 2 KiB each way.
constexpr size_t MAX_LIVE_TEXT = 2048;
// The server hangs up beyond 20 messages in 10 s; this side stays under it.
constexpr size_t MOST_SENT = 15;
constexpr auto SENT_WINDOW = 10s;
constexpr size_t MAX_QUEUE = 32;
// Chat lines leave the last ones of MOST_SENT to invitations, their answers and the state.
constexpr size_t MOST_SENT_CHAT = 12;
constexpr size_t MAX_NUMBER_IDS = 64;
constexpr auto CONNECT_TIME = 10s;
// The server wants the token within 5 s; its "ok" is waited for this long.
constexpr auto OK_WAIT = 8s;
constexpr auto PING_EVERY = 20s;
// Nothing heard for this long (two pings): the connection is dead.
constexpr auto SILENT_LIMIT = 50s;
constexpr std::array CONNECT_WAITS{1s, 2s, 4s, 8s, 15s};
// After the token was not taken three times in a row.
constexpr int MOST_QUICK_TRIES = 3;
constexpr auto SLOW_WAIT = 60s;

bool IdChar(char c)
{
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool ValidInviteId(std::string_view id)
{
  return !id.empty() && id.size() <= MAX_ID &&
         std::all_of(id.begin(), id.end(), [](char c) { return IdChar(c) || c == '-' || c == '_'; });
}

bool ValidWatchId(std::string_view id)
{
  return !id.empty() && id.size() <= MAX_WATCH_ID && std::all_of(id.begin(), id.end(), IdChar);
}

bool StateWord(std::string_view state)
{
  return state == "idle" || state == "room" || state == "match";
}

// A word of the server: lower-case letters, digits and "-", at most 32.
bool PlainWord(std::string_view word)
{
  return !word.empty() && word.size() <= 32 && std::all_of(word.begin(), word.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
  });
}

const picojson::value* FieldFind(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() ? &it->second : nullptr;
}

std::string FieldText(const picojson::object& object, const char* key)
{
  const picojson::value* const value = FieldFind(object, key);
  return value && value->is<std::string>() ? value->get<std::string>() : std::string();
}

bool FieldFlag(const picojson::object& object, const char* key)
{
  const picojson::value* const value = FieldFind(object, key);
  if (!value)
    return false;
  if (value->is<bool>())
    return value->get<bool>();
  return value->is<double>() && value->get<double>() == 1.0;
}

// A name as it may be shown and sent back: "" when it is not one.
std::string NameOf(const picojson::value& value)
{
  std::string name;
  if (value.is<std::string>())
    name = value.get<std::string>();
  else if (value.is<picojson::object>())
    name = FieldText(value.get<picojson::object>(), "name");
  if (name.size() > MAX_NAME_BYTES || !ValidGuestName(name))
    return {};
  return name;
}

// A list of names: plain texts, or objects with a "name". A missing key is an empty list.
bool ReadNames(const picojson::object& root, const char* key, size_t most,
               std::vector<std::string>* out)
{
  const picojson::value* const value = FieldFind(root, key);
  if (!value)
    return true;
  if (!value->is<picojson::array>())
    return false;
  for (const picojson::value& entry : value->get<picojson::array>())
  {
    if (out->size() >= most)
      break;
    if (std::string name = NameOf(entry); !name.empty())
      out->push_back(std::move(name));
  }
  return true;
}

bool NameBefore(const std::string& a, const std::string& b)
{
  return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
    return static_cast<u8>(Detail::LowerAscii(x)) < static_cast<u8>(Detail::LowerAscii(y));
  });
}

// The id of an invitation: text, or a whole number from 0 up.
bool ReadId(const picojson::object& message, Down* down)
{
  const picojson::value* const value = FieldFind(message, "id");
  if (!value)
    return false;
  if (value->is<std::string>())
  {
    down->id = value->get<std::string>();
    return ValidInviteId(down->id);
  }
  if (!value->is<double>())
    return false;
  const double number = value->get<double>();
  if (!(number >= 0.0 && number <= 9007199254740992.0) || number != std::floor(number))
    return false;
  down->id = std::to_string(static_cast<u64>(number));
  down->id_is_number = true;
  return true;
}

void AppendId(std::string* out, std::string_view id, bool id_is_number)
{
  if (id_is_number)
    out->append(id);
  else
    Detail::AppendQuoted(out, id);
}

bool SendableId(std::string_view id, bool id_is_number)
{
  if (!id_is_number)
    return ValidInviteId(id);
  return !id.empty() && id.size() <= 16 &&
         std::all_of(id.begin(), id.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::chrono::seconds WaitFor(size_t tries)
{
  return CONNECT_WAITS[std::min(tries, CONNECT_WAITS.size() - 1)];
}
}  // namespace

// ---------------------------------------------------------------------------------------------

bool Online(const Friend& one)
{
  return StateWord(one.state);
}

std::vector<Friend> OnlineNow(const std::vector<Friend>& friends)
{
  std::vector<Friend> out;
  std::copy_if(friends.begin(), friends.end(), std::back_inserter(out), Online);
  std::stable_sort(out.begin(), out.end(), [](const Friend& a, const Friend& b) {
    return NameBefore(a.name, b.name);
  });
  return out;
}

std::vector<Friend> FilterFriends(const std::vector<Friend>& friends, std::string_view search)
{
  while (!search.empty() && search.front() == ' ')
    search.remove_prefix(1);
  while (!search.empty() && search.back() == ' ')
    search.remove_suffix(1);
  std::vector<Friend> out;
  for (const Friend& one : friends)
  {
    if (search.empty() || Detail::ContainsNoCase(one.name, search))
      out.push_back(one);
  }
  return out;
}

std::vector<std::string> WatchIds(const std::vector<Friend>& friends)
{
  std::set<std::string> ids;
  for (const Friend& one : friends)
  {
    if (ValidWatchId(one.watch_id))
      ids.insert(one.watch_id);
  }
  return std::vector<std::string>(ids.begin(), ids.end());
}

bool WatchInvite(int players_in_room)
{
  return players_in_room >= ROOM_PLAYERS;
}

int CountPlayers(std::span<const u8> slots,
                 const std::vector<std::pair<u8, std::string>>& players,
                 const std::vector<std::string>& invited)
{
  std::set<u8> counted;
  for (const u8 slot : slots)
  {
    const auto player = std::find_if(players.begin(), players.end(),
                                     [slot](const auto& one) { return one.first == slot; });
    if (slot == 0 || player == players.end())
      continue;
    const std::string& name = player->second;
    const bool is_invited =
        std::any_of(invited.begin(), invited.end(), [&name](const std::string& other) {
          return std::equal(name.begin(), name.end(), other.begin(), other.end(),
                            [](char a, char b) {
                              return Detail::LowerAscii(a) == Detail::LowerAscii(b);
                            });
        });
    if (!is_invited)
      counted.insert(slot);
  }
  return static_cast<int>(counted.size());
}

size_t PlayInvites(size_t chosen, bool in_room, int players_in_room)
{
  if (in_room && WatchInvite(players_in_room))
    return 0;
  return std::min(chosen, MOST_INVITED);
}

namespace
{
// An "avatar" field: the number, or AVATAR_DEFAULT when there is none or it is no avatar.
int AvatarField(const picojson::object& object, const char* key)
{
  const picojson::value* const value = FieldFind(object, key);
  const int number = value && value->is<double>() ? Detail::AvatarNumber(value->get<double>()) : -1;
  return AvatarOrDefault(number);
}
}  // namespace

bool ParseFriends(const std::string& body, std::vector<Friend>* friends,
                  std::vector<std::string>* in, std::vector<std::string>* out,
                  FriendsExtra* extra)
{
  picojson::value parsed;
  if (!Json::ParseJson(body, &parsed) || !parsed.is<picojson::object>())
    return false;
  const picojson::object& root = parsed.get<picojson::object>();
  const picojson::value* const rows = FieldFind(root, "friends");
  if (!rows || !rows->is<picojson::array>())
    return false;

  std::vector<Friend> read;
  for (const picojson::value& entry : rows->get<picojson::array>())
  {
    if (read.size() >= MAX_FRIEND_ROWS)
      break;
    Friend one;
    one.name = NameOf(entry);
    if (one.name.empty())
      continue;
    one.state = "offline";
    if (entry.is<picojson::object>())
    {
      const picojson::object& row = entry.get<picojson::object>();
      if (const std::string state = FieldText(row, "state"); StateWord(state))
        one.state = state;
      // Only somebody who is playing has a game to watch.
      if (const std::string id = FieldText(row, "watch_id"); Online(one) && ValidWatchId(id))
        one.watch_id = id;
      one.avatar = AvatarField(row, "avatar");
    }
    read.push_back(std::move(one));
  }
  std::vector<std::string> read_in, read_out;
  if (!ReadNames(root, "requests_in", MAX_REQUEST_ROWS, &read_in) ||
      !ReadNames(root, "requests_out", MAX_REQUEST_ROWS, &read_out))
  {
    return false;
  }
  if (extra)
  {
    FriendsExtra read_extra;
    if (const picojson::value* const own = FieldFind(root, "avatar"); own && own->is<double>())
      read_extra.own_avatar = Detail::AvatarNumber(own->get<double>());
    // The requests' avatars by name; a name the object does not have gets the default.
    const picojson::value* const by_name = FieldFind(root, "request_avatars");
    const picojson::object none;
    const picojson::object& avatars =
        by_name && by_name->is<picojson::object>() ? by_name->get<picojson::object>() : none;
    for (const std::string& name : read_in)
      read_extra.in_avatars.push_back(AvatarField(avatars, name.c_str()));
    for (const std::string& name : read_out)
      read_extra.out_avatars.push_back(AvatarField(avatars, name.c_str()));
    *extra = std::move(read_extra);
  }
  if (friends)
    *friends = std::move(read);
  if (in)
    *in = std::move(read_in);
  if (out)
    *out = std::move(read_out);
  return true;
}

bool ParseSearch(const std::string& body, std::vector<std::string>* names, bool* more)
{
  picojson::value parsed;
  if (!Json::ParseJson(body, &parsed) || !parsed.is<picojson::object>())
    return false;
  const picojson::object& root = parsed.get<picojson::object>();
  const picojson::value* const rows = FieldFind(root, "names");
  if (!rows || !rows->is<picojson::array>())
    return false;
  std::vector<std::string> read;
  const bool all_read = rows->get<picojson::array>().size() <= SEARCH_MOST_NAMES;
  if (!ReadNames(root, "names", SEARCH_MOST_NAMES, &read))
    return false;
  if (names)
    *names = std::move(read);
  if (more)
    *more = FieldFlag(root, "more") || !all_read;
  return true;
}

std::string ResultMessage(std::string_view to, std::string_view r)
{
  const std::string name(to);
  if (r == "in-match")
    return name + " is already in a match.";
  if (r == "offline")
    return name + " is not online.";
  if (r == "busy")
    return name + " is answering another invitation.";
  if (r == "declined")
    return name + " declined.";
  if (r == "timeout")
    return name + " did not answer.";
  return {};
}

// ---------------------------------------------------------------------------------------------

bool ChatGate::Take(s64 now_ms)
{
  // A clock that jumped back must not keep the player waiting.
  std::erase_if(m_times, [now_ms](s64 at) { return now_ms - at >= CHAT_LINES_MS || at > now_ms; });
  if (m_times.size() >= CHAT_LINES)
    return false;
  m_times.push_back(now_ms);
  return true;
}

std::string ChatSentence(std::string_view name, std::string_view word)
{
  const std::string who(name);
  if (word == "sent")
    return {};
  if (word == "offline")
    return "(" + who + " is offline and cannot receive messages.)";
  if (word == "in-game")
    return "(" + who + " is currently in a game.)";
  if (word == "old-app")
    return "(" + who + " must update Subspace to get messages.)";
  if (word == "limit")
    return "(You are sending too fast. Your message was not sent.)";
  if (word == "busy")
    return "(" + who + " is getting too many messages right now. Your message was not sent.)";
  // "full" (this friend's app holds all the lines it can until the game ends), "bad", "no-answer",
  // and every word of a later server.
  return "(Your message was not sent.)";
}

// ---------------------------------------------------------------------------------------------

bool ValidHostCode(std::string_view code)
{
  return code.size() >= 4 && code.size() <= 16 && std::all_of(code.begin(), code.end(), IdChar);
}

Down ParseDown(const std::string& text)
{
  Down down;
  picojson::value parsed;
  if (text.size() > MAX_LIVE_TEXT || !Json::ParseJson(text, &parsed) ||
      !parsed.is<picojson::object>())
  {
    return down;
  }
  const picojson::object& message = parsed.get<picojson::object>();
  const std::string t = FieldText(message, "t");
  if (t == "ok")
  {
    down.kind = Down::Kind::Ok;
    down.chat = FieldFlag(message, "chat");
  }
  else if (t == "chat")
  {
    if (const picojson::value* const from = FieldFind(message, "from"))
      down.name = NameOf(*from);
    down.text = FieldText(message, "text");
    if (!down.name.empty() && !down.text.empty() && down.text.size() <= CHAT_BYTES)
      down.kind = Down::Kind::Chat;
  }
  else if (t == "chat-result")
  {
    const picojson::value* const number = FieldFind(message, "n");
    down.word = FieldText(message, "r");
    if (number && number->is<double>() && PlainWord(down.word))
    {
      const double value = number->get<double>();
      if (value >= 0.0 && value <= 4294967295.0 && value == std::floor(value))
      {
        down.number = static_cast<u32>(value);
        down.kind = Down::Kind::ChatOutcome;
      }
    }
  }
  else if (t == "pong")
  {
    down.kind = Down::Kind::Pong;
  }
  else if (t == "changed")
  {
    down.kind = Down::Kind::Changed;
  }
  else if (t == "request")
  {
    // Without a usable name it still says that the lists changed.
    if (const picojson::value* const from = FieldFind(message, "from"))
      down.name = NameOf(*from);
    down.kind = down.name.empty() ? Down::Kind::Changed : Down::Kind::Request;
  }
  else if (t == "invited")
  {
    if (const picojson::value* const from = FieldFind(message, "from"))
      down.name = NameOf(*from);
    down.watch = FieldFlag(message, "watch");
    const picojson::value* const seconds = FieldFind(message, "seconds");
    if (seconds && seconds->is<double>() && seconds->get<double>() >= 1.0 &&
        seconds->get<double>() <= INVITE_SECONDS)
    {
      down.seconds = static_cast<int>(seconds->get<double>());
    }
    if (ReadId(message, &down) && !down.name.empty())
      down.kind = Down::Kind::Invited;
  }
  else if (t == "result")
  {
    if (const picojson::value* const to = FieldFind(message, "to"))
      down.name = NameOf(*to);
    down.word = FieldText(message, "r");
    if (ReadId(message, &down) && !down.name.empty() && PlainWord(down.word))
      down.kind = Down::Kind::Outcome;
  }
  else if (t == "join")
  {
    down.code = FieldText(message, "code");
    down.watch = FieldFlag(message, "watch");
    if (ReadId(message, &down) && ValidHostCode(down.code))
      down.kind = Down::Kind::Join;
  }
  else if (t == "error")
  {
    down.word = FieldText(message, "code");
    if (!PlainWord(down.word))
      down.word = "error";
    down.text = Detail::CleanText(FieldText(message, "error"), 200);
    down.kind = Down::Kind::Refused;
  }
  if (down.kind == Down::Kind::Unknown)
    down = {};
  return down;
}

std::string AuthText(std::string_view token)
{
  if (!ValidToken(token))
    return {};
  std::string out = "{\"t\":\"auth\",\"token\":";
  Detail::AppendQuoted(&out, token);
  out += ",\"chat\":1}";
  return out;
}

std::string StateText(std::string_view state, std::string_view room, bool game, bool full)
{
  if (!StateWord(state) || room.size() > MAX_ROOM || (!room.empty() && !ValidInviteId(room)))
    return {};
  std::string out = "{\"t\":\"state\",\"s\":";
  Detail::AppendQuoted(&out, state);
  if (!room.empty())
  {
    out += ",\"room\":";
    Detail::AppendQuoted(&out, room);
  }
  // "match" says it already.
  if (game && state != "match")
    out += ",\"game\":true";
  if (full)
    out += ",\"full\":true";
  out += '}';
  return out;
}

std::string InviteText(const std::vector<std::string>& names, bool watch)
{
  if (names.empty() || names.size() > MOST_INVITED)
    return {};
  std::string out = "{\"t\":\"invite\",\"to\":[";
  for (size_t i = 0; i < names.size(); ++i)
  {
    if (names[i].size() > MAX_NAME_BYTES || !ValidGuestName(names[i]))
      return {};
    // The same friend twice is one invitation too many.
    for (size_t k = 0; k < i; ++k)
    {
      if (names[k] == names[i])
        return {};
    }
    if (i != 0)
      out += ',';
    Detail::AppendQuoted(&out, names[i]);
  }
  out += watch ? "],\"watch\":true}" : "],\"watch\":false}";
  return out.size() <= MAX_LIVE_TEXT ? out : std::string();
}

std::string AnswerText(std::string_view id, bool id_is_number, bool accept)
{
  if (!SendableId(id, id_is_number))
    return {};
  std::string out = "{\"t\":\"answer\",\"id\":";
  AppendId(&out, id, id_is_number);
  out += accept ? ",\"accept\":true}" : ",\"accept\":false}";
  return out;
}

std::string HostCodeText(std::string_view id, bool id_is_number, std::string_view code)
{
  if (!SendableId(id, id_is_number) || !ValidHostCode(code))
    return {};
  std::string out = "{\"t\":\"host-code\",\"id\":";
  AppendId(&out, id, id_is_number);
  out += ",\"code\":";
  Detail::AppendQuoted(&out, code);
  out += '}';
  return out;
}

std::string ChatText(std::string_view to, u32 number, std::string_view text)
{
  if (to.size() > MAX_NAME_BYTES || !ValidGuestName(to) || text.empty() || text.size() > CHAT_BYTES)
    return {};
  std::string out = "{\"t\":\"chat\",\"n\":" + std::to_string(number) + ",\"to\":";
  Detail::AppendQuoted(&out, to);
  out += ",\"text\":";
  Detail::AppendQuoted(&out, text);
  out += '}';
  return out.size() <= MAX_LIVE_TEXT ? out : std::string();
}

// ---------------------------------------------------------------------------------------------

struct Live::State
{
  std::string url;
  std::string token;
  Callbacks callbacks;
  std::atomic<bool> closing{false};
  std::atomic<bool> connected{false};
  // The server of this connection passes chat lines on.
  std::atomic<bool> chat{false};
  // The connection's thread only: the server said that the sign-in has ended. Nothing is tried
  // again with this token.
  bool signed_out = false;

  std::mutex mutex;
  std::condition_variable wake;
  // Under the mutex. The last state said, as its message; sent first on every connection.
  std::string state_text;
  bool state_waits = false;
  // Waiting to be sent, only while connected.
  std::deque<std::string> queue;
  // Chat lines and when each was put here; they wait behind all of `queue`.
  std::deque<std::pair<std::string, Clock::time_point>> chat_queue;
  // The ids the server sent as numbers: they go back as numbers.
  std::deque<std::string> number_ids;

  // The connection's thread only.
  std::deque<Clock::time_point> sent_at;
  int connects = 0;
  u64 sent = 0, heard = 0, invited = 0, joins = 0;

  bool IsNumberId(const std::string& id)
  {
    std::lock_guard lock(mutex);
    return std::find(number_ids.begin(), number_ids.end(), id) != number_ids.end();
  }

  void NoteId(const Down& down)
  {
    if (!down.id_is_number)
      return;
    std::lock_guard lock(mutex);
    if (std::find(number_ids.begin(), number_ids.end(), down.id) != number_ids.end())
      return;
    number_ids.push_back(down.id);
    while (number_ids.size() > MAX_NUMBER_IDS)
      number_ids.pop_front();
  }

  bool Push(std::string text)
  {
    if (text.empty() || !connected)
      return false;
    std::lock_guard lock(mutex);
    if (queue.size() >= MAX_QUEUE)
      return false;
    queue.push_back(std::move(text));
    return true;
  }

  bool PushChat(std::string text)
  {
    if (text.empty() || !connected || !chat)
      return false;
    std::lock_guard lock(mutex);
    if (chat_queue.size() >= MAX_QUEUE)
      return false;
    chat_queue.emplace_back(std::move(text), Clock::now());
    return true;
  }

  // Under the mutex: the chat line that goes out now, "" for none. One that waited too long is
  // thrown away: the player is told that it was not sent.
  std::string NextChat(Clock::time_point now)
  {
    while (!chat_queue.empty() &&
           now - chat_queue.front().second >= std::chrono::milliseconds(CHAT_QUEUE_MS))
    {
      chat_queue.pop_front();
    }
    if (chat_queue.empty() || sent_at.size() >= MOST_SENT_CHAT)
      return {};
    std::string text = std::move(chat_queue.front().first);
    chat_queue.pop_front();
    return text;
  }

  bool MaySend(Clock::time_point now)
  {
    while (!sent_at.empty() && now - sent_at.front() >= SENT_WINDOW)
      sent_at.pop_front();
    return sent_at.size() < MOST_SENT;
  }

  bool Send(Common::WebSocket& socket, const std::string& text, Clock::time_point now)
  {
    sent_at.push_back(now);
    if (!socket.SendText(text, 2s))
      return false;
    ++sent;
    return true;
  }

  // Sleeps; false when the Live is being destroyed.
  bool Wait(std::chrono::seconds time)
  {
    std::unique_lock lock(mutex);
    return !wake.wait_for(lock, time, [this] { return closing.load(); });
  }

  // The server refused something. "signin": the token is dead.
  void Refused(const Down& down)
  {
    if (down.word == "signin")
      signed_out = true;
    NOTICE_LOG_FMT(NETPLAY, "Friends link: the server refused: {}{}", down.word,
                   signed_out ? "; the sign-in has ended, the connection is not made again" : "");
    if (callbacks.OnRefused)
      callbacks.OnRefused(down.word, down.text);
  }

  void Run();
  // True when the server took the token on this connection.
  bool Serve(Common::WebSocket& socket);
  void Hear(const std::string& text);
};

void Live::State::Run()
{
  size_t tries = 0;
  int not_taken = 0;
  bool failure_said = false;
  while (!closing)
  {
    Common::WebSocket socket;
    std::string error;
    const auto began = Clock::now();
    if (socket.Connect(url, CONNECT_TIME, &error, [this] { return closing.load(); }))
    {
      ++connects;
      const bool was_up = Serve(socket);
      if (closing)
        break;
      if (was_up)
      {
        not_taken = 0;
        failure_said = false;
        NOTICE_LOG_FMT(NETPLAY, "Friends link: the connection ended after {} s; {}",
                       std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - began)
                           .count(),
                       signed_out ? "not made again" : "made again");
        if (callbacks.OnLink)
          callbacks.OnLink(false);
        if (Clock::now() - began > 10s)
          tries = 0;
      }
      else if (++not_taken == MOST_QUICK_TRIES)
      {
        NOTICE_LOG_FMT(NETPLAY, "Friends link: the server did not take the sign-in {} times; "
                                "tried again every {} s",
                       not_taken, std::chrono::seconds(SLOW_WAIT).count());
      }
    }
    else if (!closing && !std::exchange(failure_said, true))
    {
      // Only the number: the rest of the text is not ours to log.
      const size_t at = error.rfind("(HTTP ");
      NOTICE_LOG_FMT(NETPLAY, "Friends link: the connection could not be opened (HTTP {}; 0 is no "
                              "answer); tried again while signed in",
                     at == std::string::npos ? 0 : std::atoi(error.c_str() + at + 6));
    }
    if (closing || signed_out)
      break;
    if (!Wait(not_taken >= MOST_QUICK_TRIES ? std::chrono::seconds(SLOW_WAIT) : WaitFor(tries++)))
      break;
  }
  NOTICE_LOG_FMT(NETPLAY, "Friends link: closed: {} connections, {} messages sent, {} heard, {} "
                          "invitations received, {} rooms to join",
                 connects, sent, heard, invited, joins);
}

bool Live::State::Serve(Common::WebSocket& socket)
{
  const auto opened = Clock::now();
  if (!Send(socket, AuthText(token), opened))
    return false;
  bool taken = false;
  while (!taken && !closing && socket.IsOpen() && Clock::now() - opened < OK_WAIT)
  {
    const std::optional<std::string> text = socket.ReceiveText(50ms);
    if (!text)
      continue;
    const Down down = ParseDown(*text);
    if (down.kind == Down::Kind::Ok)
    {
      taken = true;
      chat = down.chat;
    }
    else if (down.kind == Down::Kind::Refused)
    {
      Refused(down);
      break;
    }
  }
  if (!taken)
  {
    socket.Close(1000, 300ms);
    return false;
  }

  {
    std::lock_guard lock(mutex);
    queue.clear();
    chat_queue.clear();
    state_waits = !state_text.empty();
  }
  connected = true;
  NOTICE_LOG_FMT(NETPLAY, "Friends link: connection {} open, signed in", connects);
  if (callbacks.OnLink)
    callbacks.OnLink(true);

  auto last_heard = Clock::now(), pinged = last_heard;
  bool ok = true;
  while (ok && !signed_out && socket.IsOpen())
  {
    const auto now = Clock::now();
    if (closing)
    {
      socket.Close(1000, 300ms);
      break;
    }
    // What waits goes out: the state first.
    while (ok && MaySend(now))
    {
      std::string text;
      {
        std::lock_guard lock(mutex);
        if (std::exchange(state_waits, false))
        {
          text = state_text;
        }
        else if (!queue.empty())
        {
          text = std::move(queue.front());
          queue.pop_front();
        }
        else if (text = NextChat(now); text.empty())
        {
          break;
        }
      }
      ok = Send(socket, text, now);
    }
    if (!ok)
      break;
    if (now - pinged >= PING_EVERY && MaySend(now))
    {
      pinged = now;
      ok = Send(socket, R"({"t":"ping"})", now);
    }
    if (now - last_heard >= SILENT_LIMIT)
      break;
    // Also the pause between two looks at the queue.
    if (const std::optional<std::string> text = socket.ReceiveText(50ms))
    {
      last_heard = Clock::now();
      ++heard;
      Hear(*text);
    }
  }
  connected = false;
  std::lock_guard lock(mutex);
  // An invitation, an answer or a chat line that did not go out is not sent later: it would be
  // stale (and the player is told that the line was not sent).
  queue.clear();
  chat_queue.clear();
  return true;
}

void Live::State::Hear(const std::string& text)
{
  const Down down = ParseDown(text);
  switch (down.kind)
  {
  case Down::Kind::Invited:
    NoteId(down);
    ++invited;
    NOTICE_LOG_FMT(NETPLAY, "Friends link: an invitation came ({}; {} so far)",
                   down.watch ? "to watch" : "to play", invited);
    if (callbacks.OnInvited)
      callbacks.OnInvited(down.id, down.name, down.watch, down.seconds);
    break;
  case Down::Kind::Outcome:
    NoteId(down);
    NOTICE_LOG_FMT(NETPLAY, "Friends link: an invitation's outcome: {}", down.word);
    if (callbacks.OnResult)
      callbacks.OnResult(down.id, down.name, down.word);
    break;
  case Down::Kind::Join:
    NoteId(down);
    ++joins;
    NOTICE_LOG_FMT(NETPLAY, "Friends link: the inviter's room is up: joining {} ({} so far)",
                   down.watch ? "as a spectator" : "as a player", joins);
    if (callbacks.OnJoin)
      callbacks.OnJoin(down.id, down.code, down.watch);
    break;
  case Down::Kind::Request:
  case Down::Kind::Changed:
    if (callbacks.OnChanged)
      callbacks.OnChanged();
    break;
  case Down::Kind::Refused:
    Refused(down);
    break;
  case Down::Kind::Chat:
    if (callbacks.OnChat)
      callbacks.OnChat(down.name, down.text);
    break;
  case Down::Kind::ChatOutcome:
    if (callbacks.OnChatResult)
      callbacks.OnChatResult(down.number, down.word);
    break;
  case Down::Kind::Ok:
  case Down::Kind::Pong:
  case Down::Kind::Unknown:
    break;
  }
}

// ---------------------------------------------------------------------------------------------

Live::Live(std::string site, std::string token, Callbacks callbacks)
    : m_state(std::make_unique<State>())
{
  State& s = *m_state;
  s.callbacks = std::move(callbacks);
  if (!SafeSite(site) || !ValidToken(token))
  {
    NOTICE_LOG_FMT(NETPLAY, "Friends link: not started (no secure match server, or not signed in)");
    return;
  }
  // "https://host" becomes "wss://host". The token is not part of the address.
  s.url = "ws" + site.substr(4) + "/v1/social/live";
  s.token = std::move(token);
  try
  {
    m_thread = std::thread([state = m_state.get()] { state->Run(); });
  }
  catch (const std::system_error&)
  {
    NOTICE_LOG_FMT(NETPLAY, "Friends link: not started (no thread)");
  }
}

Live::~Live()
{
  {
    std::lock_guard lock(m_state->mutex);
    m_state->closing = true;
  }
  m_state->wake.notify_all();
  if (m_thread.joinable())
    m_thread.join();
}

bool Live::Invite(const std::vector<std::string>& names, bool watch)
{
  return m_state->Push(InviteText(names, watch));
}

bool Live::Answer(const std::string& id, bool accept)
{
  return m_state->Push(AnswerText(id, m_state->IsNumberId(id), accept));
}

bool Live::HostCode(const std::string& id, const std::string& code)
{
  return m_state->Push(HostCodeText(id, m_state->IsNumberId(id), code));
}

bool Live::Chat(const std::string& to, u32 number, const std::string& text)
{
  return m_state->PushChat(ChatText(to, number, text));
}

bool Live::HasChat() const
{
  return m_state->connected && m_state->chat;
}

void Live::SetState(const std::string& state, const std::string& room, bool game, bool full)
{
  std::string text = StateText(state, room, game, full);
  if (text.empty())
    return;
  std::lock_guard lock(m_state->mutex);
  if (m_state->state_text == text)
    return;
  m_state->state_text = std::move(text);
  m_state->state_waits = true;
}

bool Live::Connected() const
{
  return m_state->connected;
}
}  // namespace Orca::Account
