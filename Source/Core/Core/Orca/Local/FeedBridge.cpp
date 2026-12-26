// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Local/FeedBridge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/CommonTypes.h"
#include "Common/HttpRequest.h"  // ACCOUNTS-HOOK FIX (review SEC-2)
#include "Common/Logging/Log.h"
#include "Common/Network.h"      // ACCOUNTS-HOOK FIX (review SEC-2)
#include "Common/WebSocket.h"
#include "Core/Orca/Account/Account.h"  // ACCOUNTS-HOOK FIX (review SEC-2)
#include "Core/Orca/Local/LocalProto.h"
#include "Core/Orca/Local/ReplayForward.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::Local
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// The engine's own cap for one feed message is 60000 characters (RelayRoom.cpp QueueFeed2).
constexpr size_t MAX_FEED_TEXT = 60000;
// The same message written anew: picojson writes each "/" of the base64 as "\/".
constexpr size_t MAX_FEED_JSON = 2 * MAX_FEED_TEXT;
// Each seat's own share of the queue. Its hello and HEAD always fit. A text counts some bytes more
// than it has, so that many tiny ones are bounded too.
constexpr size_t MAX_SEAT_BYTES = 256 * 1024;
constexpr size_t TEXT_COST = 100;
// A seat that filled its share this often is not fed any more.
constexpr int MOST_OVERFLOWS = 3;
// The server hangs up beyond 300 a second.
constexpr int MOST_PER_STEP = 25;
constexpr auto STEP = 100ms;
constexpr auto PING_EVERY = 15s;
// Nothing heard for this long (three pings): the connection is dead.
constexpr auto SILENT_LIMIT = 50s;
constexpr std::array REGISTER_WAITS{5s, 15s, 30s, 60s};
constexpr std::array CONNECT_WAITS{1s, 2s, 4s, 8s, 15s};
// ACCOUNTS-HOOK W2 begin (accounts and friends, 2026-12-24)
// OWNER'S RULE: "Disallow Spectators" only hides the room from the Spectate list; somebody with
// the room's link or code can still watch. A room with the box ticked asks the match server for
// that ("unlisted"). A server that does not know it gives no "unlisted" in its answer, and the
// room is then private as before: nothing of it is fed. false here: never asked, always as before.
constexpr bool ASK_UNLISTED = true;
// ACCOUNTS-HOOK W2 end

// ACCOUNTS-HOOK FIX begin (review SEC-2, 2026-12-24)
// The room is registered with the host's sign-in when there is one, so the match server shows the
// host's registered name (and the host's friends' names) as typed. Without it the server marks
// every registered name in the room with a leading "~": the host's launcher types all the names.
// The token goes in the Authorization header only, to the server it was made for only (the kept
// session is bound to its origin), and only after that server said it has accounts. Never logged.
// nullopt: there is no sign-in to send; the caller registers the room as before.
std::optional<PublicReply> RegisterSignedIn(const std::string& site, const std::string& body,
                                            const std::function<bool()>& cancelled)
{
  if (Common::OfflineReplay() || !Account::SafeSite(site))
    return std::nullopt;
  Account::Client account(site);
  if (!account.SignedIn() || !account.Supported().ok)
    return std::nullopt;
  PublicReply reply;
  bool too_long = false;
  Common::HttpRequest http(15s, [&too_long, &cancelled](s64, s64 received, s64, s64) {
    too_long = received > 64 * 1024;
    return !too_long && !cancelled();
  });
  if (!http.IsValid())
    return reply;
  Common::HttpRequest::Headers headers;
  headers["Expect"] = std::nullopt;
  headers["Content-Type"] = std::string("application/json");
  headers["Authorization"] = "Bearer " + account.Token();
  const Common::HttpRequest::Response response =
      http.Post(site + "/v1/friends/open", std::string_view(body), headers,
                Common::HttpRequest::AllowedReturnCodes::All);
  std::string& sent = *headers["Authorization"];
  std::fill(sent.begin(), sent.end(), '\0');
  if (!response || too_long)
    return reply;
  reply.status = http.GetLastResponseCode();
  reply.body.assign(response->begin(), response->end());
  return reply;
}
// ACCOUNTS-HOOK FIX end

// A lobby name as the server takes it: whole UTF-8 characters, no control characters, at most 24.
std::string CleanName(const std::string& name)
{
  std::string out;
  int letters = 0;
  for (size_t i = 0; i < name.size() && letters < 24;)
  {
    const u8 c = static_cast<u8>(name[i]);
    const size_t size = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : (c & 0xF0) == 0xE0 ? 3 :
                                                   c >= 0xF0 && c < 0xF5             ? 4 :
                                                                                       0;
    bool whole = size != 0 && i + size <= name.size();
    for (size_t k = 1; whole && k < size; ++k)
      whole = (static_cast<u8>(name[i + k]) & 0xC0) == 0x80;
    // Too long a form of a smaller number, or half of a surrogate pair.
    if (whole && size >= 3)
    {
      const u8 next = static_cast<u8>(name[i + 1]);
      whole = !(c == 0xE0 && next < 0xA0) && !(c == 0xED && next >= 0xA0) &&
              !(c == 0xF0 && next < 0x90) && !(c == 0xF4 && next >= 0x90);
    }
    if (whole && (size > 1 || (c >= 0x20 && c != 0x7F)))
    {
      out.append(name, i, size);
      ++letters;
    }
    else if (!whole)
    {
      out += '?';
      ++letters;
    }
    i += whole ? size : 1;
  }
  return out;
}

picojson::value PlayersJson(const std::vector<FeedBridge::Player>& players)
{
  picojson::array list;
  for (const FeedBridge::Player& player : players)
  {
    list.emplace_back(
        picojson::object{{"seat", picojson::value(static_cast<double>(player.seat))},
                         {"name", picojson::value(CleanName(player.name))}});
  }
  return picojson::value(list);
}

std::string FromText(int seat, const std::string& message)
{
  return fmt::format(R"({{"t":"from","seat":{},"m":{}}})", seat, message);
}

std::string GoneText(int seat)
{
  return fmt::format(R"({{"t":"gone","seat":{},"left":false}})", seat);
}

std::string TextOf(const picojson::object& object, const char* name)
{
  const auto it = object.find(name);
  return it != object.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                               std::string();
}

template <size_t N>
std::chrono::seconds WaitFor(const std::array<std::chrono::seconds, N>& waits, size_t tries)
{
  return waits[std::min(tries, N - 1)];
}
}  // namespace

struct FeedBridge::State
{
  Options options;
  std::shared_ptr<Listener> listener;
  std::atomic<bool> closing{false};
  // ACCOUNTS-HOOK W2 begin
  // A room with "Disallow Spectators" ticked (options.is_private): whether the match server only
  // hides it from the list. -1: asked, no answer yet. 0: no (nothing of it is fed, as before).
  // 1: yes (fed like any room). Changed only with the mutex held.
  std::atomic<int> unlisted{0};
  // The games' feed goes to the server, and the server's feed offer goes to the games.
  bool Fed() const { return !options.is_private || unlisted == 1; }
  // A seat's hello and HEAD are kept for the connection to come. They are thrown away, unsent,
  // when the server's answer is no.
  bool Kept() const { return !options.is_private || unlisted != 0; }
  // ACCOUNTS-HOOK W2 end

  struct Seat
  {
    // Its game's socket is closed.
    bool gone = false;
    // Its last hello, and its last HEAD while no ENDF followed: said again on a new connection.
    std::string hello, head;
    // The game that said hello (its "u").
    std::string game;
    bool fed = false;
    int hellos = 0;
    int overflows = 0;
  };
  struct Queued
  {
    // -1: the launcher's own words ("seats", "gone"), which no limit drops.
    int seat;
    std::string text;
  };

  std::mutex mutex;
  std::condition_variable wake;
  std::vector<Player> players;
  std::array<Seat, MAX_ROOM_SEATS> seats;
  // Waiting to be sent, only while connected.
  std::deque<Queued> queue;
  std::array<size_t, MAX_ROOM_SEATS> queued_bytes{};
  bool connected = false;
  u64 dropped = 0;
  Clock::time_point created = Clock::now();

  // The bridge's thread only.
  std::string room, token;
  u64 sent = 0, sent_bytes = 0;
  int connects = 0, ids = 0, registered = 0;
  std::string last_id;
  bool was_cut = false;

  void Push(int seat, std::string text)
  {
    if (!connected)
      return;
    if (seat >= 0)
      queued_bytes[seat] += text.size() + TEXT_COST;
    queue.push_back({seat, std::move(text)});
  }

  void ClearQueue()
  {
    queue.clear();
    queued_bytes.fill(0);
  }

  // One seat's game sent more than goes out. Only its own messages are dropped; then the server
  // hears its start again, as on a new connection, and asks for what it lacks.
  void Overflow(int number)
  {
    Seat& seat = seats[number];
    dropped += 1 + std::erase_if(queue, [number](const Queued& q) { return q.seat == number; });
    queued_bytes[number] = 0;
    const bool over = ++seat.overflows >= MOST_OVERFLOWS;
    NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: seat {}'s queue is full ({} of {} times): "
                            "its messages are dropped{}",
                   options.lobby_room, number, seat.overflows, MOST_OVERFLOWS,
                   over ? " and it is not fed any more" : ", its feed starts again");
    Push(-1, GoneText(number));
    if (over)
    {
      seat.hello.clear();
      seat.head.clear();
      return;
    }
    for (const std::string& kept : {seat.hello, seat.head})
    {
      if (!kept.empty())
        Push(number, FromText(number, kept));
    }
  }

  std::string SeatsText() const
  {
    return picojson::value(picojson::object{{"t", picojson::value("seats")},
                                            {"players", PlayersJson(players)}})
        .serialize();
  }

  // Sleeps; false when the room closes.
  bool Wait(std::chrono::seconds time)
  {
    std::unique_lock lock(mutex);
    return !wake.wait_for(lock, time, [this] { return closing.load(); });
  }

  bool Send(Common::WebSocket& socket, const std::string& text)
  {
    if (!socket.SendText(text, 2s))
      return false;
    ++sent;
    sent_bytes += text.size();
    return true;
  }

  void Run();
  // True when registered. *off: this server has no such thing, never ask again.
  bool Register(bool* off, long* status);
  void Serve(Common::WebSocket& socket);
  bool SayWhoIsThere(Common::WebSocket& socket);
  void Hear(const std::string& text);
};

bool FeedBridge::State::Register(bool* off, long* status)
{
  picojson::object body{{"private", picojson::value(options.is_private)},
                        {"tournament", picojson::value(static_cast<double>(options.tournament))},
                        {"host_port", picojson::value(static_cast<double>(options.host_port))},
                        {"pc", picojson::value(1.0)}};
  // ACCOUNTS-HOOK W2 begin
  // Beside "private", never in its place: a server that does not know "unlisted" keeps the room
  // private (stricter, never looser).
  const bool asks_unlisted = options.is_private && ASK_UNLISTED;
  if (asks_unlisted)
    body["unlisted"] = picojson::value(true);
  // ACCOUNTS-HOOK W2 end
  {
    std::lock_guard lock(mutex);
    body["players"] = PlayersJson(players);
  }
  // ACCOUNTS-HOOK FIX (review SEC-2): with the host's sign-in when there is one, else as before.
  const std::string open_body = picojson::value(body).serialize();
  const std::function<bool()> open_cancelled = [this] { return closing.load(); };
  const std::optional<PublicReply> signed_in =
      RegisterSignedIn(options.site, open_body, open_cancelled);
  const PublicReply reply =
      signed_in ? *signed_in :
                  PublicRequest("POST", options.site + "/v1/friends/open", "application/json",
                                open_body, 15000, open_cancelled);
  *status = reply.status;
  picojson::value parsed;
  if (reply.status == 200 && Json::ParseJson(reply.body, &parsed) && parsed.is<picojson::object>())
  {
    room = TextOf(parsed.get<picojson::object>(), "room");
    token = TextOf(parsed.get<picojson::object>(), "token");
    if (ValidPublicToken(room) && ValidPublicToken(token))
    {
      // ACCOUNTS-HOOK W2 begin
      const picojson::object& answer = parsed.get<picojson::object>();
      const auto said = answer.find("unlisted");
      const bool hidden_only =
          asks_unlisted && said != answer.end() &&
          ((said->second.is<bool>() && said->second.get<bool>()) ||
           (said->second.is<double>() && said->second.get<double>() == 1.0));
      {
        std::lock_guard lock(mutex);
        unlisted = hidden_only ? 1 : 0;
        if (options.is_private && !hidden_only)
        {
          // What the seats said while the answer was awaited is not for this server.
          for (Seat& seat : seats)
          {
            seat.hello.clear();
            seat.head.clear();
          }
        }
      }
      if (options.is_private)
      {
        NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: Disallow Spectators is on: {}",
                       options.lobby_room,
                       hidden_only ? "the match server hides the room from the Spectate list and "
                                     "still feeds it (unlisted)" :
                                     "this match server knows no unlisted rooms: nothing of the "
                                     "room is fed (private, as before)");
      }
      // ACCOUNTS-HOOK W2 end
      return true;
    }
    room.clear();
  }
  *off = reply.status != 0 && reply.status != 429 && reply.status < 500;
  return false;
}

void FeedBridge::State::Run()
{
  size_t register_tries = 0, connect_tries = 0;
  bool failure_said = false, lost_said = false;
  while (!closing)
  {
    if (room.empty())
    {
      const auto began = Clock::now();
      bool off = false;
      long status = 0;
      if (!Register(&off, &status))
      {
        if (closing)
          break;
        if (off)
        {
          NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: not available: the match server "
                                  "answered {}; off for this room, the game is not affected",
                         options.lobby_room, status);
          return;
        }
        const std::chrono::seconds wait = WaitFor(REGISTER_WAITS, register_tries++);
        if (!std::exchange(failure_said, true))
        {
          NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: the match server {} ({}); tried "
                                  "again in {} s and later; the game is not affected",
                         options.lobby_room, status == 0 ? "gave no answer" : "can't take it now",
                         status, wait.count());
        }
        if (!Wait(wait))
          break;
        continue;
      }
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: {} after {} ms ({} failed tries)",
                     options.lobby_room, registered++ == 0 ? "registered" : "registered anew",
                     std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count(),
                     register_tries);
      register_tries = 0;
      failure_said = false;
    }

    Common::WebSocket socket;
    std::string error;
    const std::string url =
        "ws" + options.site.substr(4) + "/friends/" + room + "?token=" + token;
    const auto began = Clock::now();
    if (socket.Connect(url, 10s, &error, [this] { return closing.load(); }))
    {
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: connection {} open", options.lobby_room,
                     ++connects);
      lost_said = false;
      Serve(socket);
      if (closing)
        break;
      listener->Down();
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: the connection was lost after {} s; "
                              "made again",
                     options.lobby_room,
                     std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - began).count());
      if (Clock::now() - began > 10s)
        connect_tries = 0;
    }
    else if (!closing && error.find("(HTTP 403)") != std::string::npos)
    {
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: the match server no longer has this "
                              "room; it is registered again",
                     options.lobby_room);
      room.clear();
    }
    else if (!closing && !std::exchange(lost_said, true))
    {
      // Only the number: the rest of the text is not ours to log.
      const size_t at = error.rfind("(HTTP ");
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: the connection could not be opened "
                              "(HTTP {}; 0 is no answer); tried again while the room is open; the "
                              "game is not affected",
                     options.lobby_room,
                     at == std::string::npos ? 0 : std::atoi(error.c_str() + at + 6));
    }
    if (!Wait(WaitFor(CONNECT_WAITS, connect_tries++)))
      break;
  }
  std::lock_guard lock(mutex);
  NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {} closed: {} messages, {} bytes sent, {} "
                          "dropped, {} connections, {} replay ids",
                 options.lobby_room, sent, sent_bytes, dropped, connects, ids);
}

// The start of every connection: who is seated, then what an open feed needs to go on.
bool FeedBridge::State::SayWhoIsThere(Common::WebSocket& socket)
{
  std::vector<std::string> texts;
  {
    std::lock_guard lock(mutex);
    ClearQueue();
    connected = true;
    texts.push_back(SeatsText());
    for (const Player& player : players)
    {
      if (seats[player.seat].gone)
        texts.push_back(GoneText(player.seat));
    }
    for (const bool head : {false, true})
    {
      for (const Player& player : players)
      {
        const Seat& seat = seats[player.seat];
        const std::string& kept = head ? seat.head : seat.hello;
        if (!seat.gone && !kept.empty())
          texts.push_back(FromText(player.seat, kept));
      }
    }
  }
  return std::ranges::all_of(texts, [&](const std::string& text) { return Send(socket, text); });
}

void FeedBridge::State::Serve(Common::WebSocket& socket)
{
  const auto opened = Clock::now();
  const double cut = was_cut ? 0 : PublicTestSeconds("ORCA_TEST_BRIDGE_CUT");
  const double stall = connects == 1 ? PublicTestSeconds("ORCA_TEST_BRIDGE_STALL") : 0;
  auto heard = opened, pinged = opened, step = opened;
  int this_step = 0;
  bool ok = SayWhoIsThere(socket);
  while (ok && socket.IsOpen())
  {
    const auto now = Clock::now();
    const double age = std::chrono::duration<double>(now - opened).count();
    const bool last = closing;
    if (cut > 0 && age >= cut)
    {
      was_cut = true;
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: TEST: the connection is cut");
      break;
    }
    if (now - step >= STEP)
    {
      step = now;
      this_step = 0;
    }
    // What waits goes out, also the last words of a room that closes.
    while (ok && age >= stall && this_step < MOST_PER_STEP)
    {
      std::string text;
      {
        std::lock_guard lock(mutex);
        if (queue.empty())
          break;
        const int seat = queue.front().seat;
        text = std::move(queue.front().text);
        queue.pop_front();
        if (seat >= 0)
          queued_bytes[seat] -= text.size() + TEXT_COST;
      }
      ++this_step;
      ok = Send(socket, text);
    }
    if (!ok)
      break;
    if (last)
    {
      if (socket.SendText(R"({"t":"close"})", 1s))
        socket.Close(1000, 300ms);
      break;
    }
    if (now - pinged >= PING_EVERY)
    {
      pinged = now;
      ok = Send(socket, R"({"t":"ping"})");
    }
    if (now - heard >= SILENT_LIMIT)
      break;
    // Also the pause between two looks at the queue.
    if (const std::optional<std::string> text = socket.ReceiveText(50ms))
    {
      heard = Clock::now();
      Hear(*text);
    }
  }
  std::lock_guard lock(mutex);
  connected = false;
  dropped += queue.size();
  ClearQueue();
}

void FeedBridge::State::Hear(const std::string& text)
{
  picojson::value parsed;
  if (!Json::ParseJson(text, &parsed) || !parsed.is<picojson::object>())
    return;
  const picojson::object& message = parsed.get<picojson::object>();
  const std::string t = TextOf(message, "t");
  if (t == "feed")
  {
    const auto feed = message.find("feed");
    // A private room's games are not told: nothing of them is fed.
    // ACCOUNTS-HOOK W2: was `options.is_private`; an unlisted room is fed.
    if (!Fed() || feed == message.end() || !feed->second.is<picojson::object>())
      return;
    if (const std::string out = feed->second.serialize(); out.size() <= 4096)
      listener->Feed(out);
  }
  else if (t == "replay")
  {
    const std::string id = TextOf(message, "id");
    std::string link = TextOf(message, "link");
    if (!ValidPublicReplayId(id))
      return;
    if (link.size() > 512 || !(link.starts_with("http://") || link.starts_with("https://")) ||
        !std::ranges::all_of(link, [](unsigned char c) { return c > 0x20 && c < 0x7F; }))
    {
      link.clear();
    }
    if (std::exchange(last_id, id) != id)
    {
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: the next game's replay id is known "
                              "({} so far)",
                     options.lobby_room, ++ids);
    }
    listener->Replay(id, link);
  }
  else if (t == "tickets")
  {
    const auto it = message.find("tickets");
    if (it == message.end() || !it->second.is<picojson::object>())
      return;
    std::map<int, std::string> tickets;
    for (const auto& [seat, ticket] : it->second.get<picojson::object>())
    {
      if (seat.size() == 1 && seat[0] >= '0' && seat[0] < '0' + MAX_ROOM_SEATS &&
          ticket.is<std::string>() && ValidPublicToken(ticket.get<std::string>()))
      {
        tickets[seat[0] - '0'] = ticket.get<std::string>();
      }
    }
    NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: upload tickets for {} seats",
                   options.lobby_room, tickets.size());
    listener->Tickets(tickets);
  }
  else if (t == "to")
  {
    const auto seat = message.find("seat"), inner = message.find("m");
    if (seat == message.end() || !seat->second.is<double>() || inner == message.end() ||
        !inner->second.is<picojson::object>())
      return;
    const std::string kind = TextOf(inner->second.get<picojson::object>(), "t");
    const double number = seat->second.get<double>();
    if ((kind == "fd-role" || kind == "fd-note") && number >= 0 && number < MAX_ROOM_SEATS)
      listener->To(static_cast<int>(number), inner->second.serialize());
  }
}

// ---------------------------------------------------------------------------------------------

FeedBridge::FeedBridge(Options options, std::vector<Player> players,
                       std::shared_ptr<Listener> listener)
    : m_state(std::make_shared<State>())
{
  State& s = *m_state;
  s.options = std::move(options);
  s.listener = std::move(listener);
  std::erase_if(players, [](const Player& p) { return p.seat < 0 || p.seat >= MAX_ROOM_SEATS; });
  s.players = std::move(players);
  // ACCOUNTS-HOOK W2: not answered yet when the room asks to be unlisted; else as before.
  s.unlisted = s.options.is_private && ASK_UNLISTED ? -1 : 0;
  if (!PublicSiteOk(s.options.site) || PublicTestSeconds("ORCA_TEST_BRIDGE_OFF") > 0)
  {
    NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: not started (no usable match server, or "
                            "switched off for a test)",
                   s.options.lobby_room);
    return;
  }
  NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {} starts: {} seats, private {}, tournament {}",
                 s.options.lobby_room, s.players.size(), s.options.is_private ? 1 : 0,
                 s.options.tournament);
  StartPublicThread([state = m_state] { state->Run(); });
}

FeedBridge::~FeedBridge()
{
  Close();
}

void FeedBridge::Seats(std::vector<Player> players)
{
  State& s = *m_state;
  std::erase_if(players, [](const Player& p) { return p.seat < 0 || p.seat >= MAX_ROOM_SEATS; });
  std::lock_guard lock(s.mutex);
  // A freed seat's feed is not its next player's.
  for (int seat = 0; seat < MAX_ROOM_SEATS; ++seat)
  {
    if (std::ranges::none_of(players, [seat](const Player& p) { return p.seat == seat; }))
      s.seats[seat] = {};
  }
  s.players = std::move(players);
  s.Push(-1, s.SeatsText());
}

void FeedBridge::From(int seat, const picojson::object& message)
{
  State& s = *m_state;
  // ACCOUNTS-HOOK W2: was `s.options.is_private`; an unlisted room is fed, and while the server's
  // answer is awaited the hello and HEAD are kept (checked again below, with the lock held).
  if (!s.Kept() || s.closing || seat < 0 || seat >= MAX_ROOM_SEATS)
    return;
  const bool is_block = TextOf(message, "t") == "fd";
  const bool hello = !is_block && message.contains("hello");
  const std::string block = is_block ? TextOf(message, "b") : "";
  if (is_block && block.empty())
    return;
  // Never the game's own text: this is one object and nothing after it, each name in it once.
  const std::string text = picojson::value(message).serialize();
  // The feed is plain ASCII; anything else could cost the whole room its connection.
  if (block.size() > MAX_FEED_TEXT || text.size() > MAX_FEED_JSON ||
      std::ranges::any_of(text, [](unsigned char c) { return c < 0x20 || c >= 0x7F; }))
  {
    std::lock_guard lock(s.mutex);
    ++s.dropped;
    return;
  }
  std::lock_guard lock(s.mutex);
  // ACCOUNTS-HOOK W2 begin: the server's answer may have come meanwhile, and said no.
  if (!s.Kept())
    return;
  // ACCOUNTS-HOOK W2 end
  State::Seat& kept = s.seats[seat];
  kept.gone = false;
  if (kept.overflows >= MOST_OVERFLOWS)
  {
    ++s.dropped;
    return;
  }
  if (hello)
  {
    // Another game than before (that one crashed, say): its HEAD is not this one's.
    const std::string game = TextOf(message, "u");
    if (std::exchange(kept.game, game) != game)
      kept.head.clear();
    kept.hello = text;
    if (++kept.hellos <= 5)
    {
      NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: seat {}'s game said hello to the feed",
                     s.options.lobby_room, seat);
    }
  }
  // A block starts with its four letters; in base64 "HEAD" and "ENDF" read like this.
  if (block.starts_with("SEVBRA"))
    kept.head = text;
  else if (block.starts_with("RU5ERg"))
    kept.head.clear();
  if (!block.empty() && !std::exchange(kept.fed, true))
  {
    NOTICE_LOG_FMT(NETPLAY, "With Friends bridge: room {}: seat {}'s first feed block",
                   s.options.lobby_room, seat);
  }
  std::string out = FromText(seat, text);
  if (!s.connected)
    ++s.dropped;
  else if (s.queued_bytes[seat] + out.size() + TEXT_COST > MAX_SEAT_BYTES)
    s.Overflow(seat);
  else
    s.Push(seat, std::move(out));
}

void FeedBridge::Gone(int seat)
{
  State& s = *m_state;
  if (seat < 0 || seat >= MAX_ROOM_SEATS)
    return;
  std::lock_guard lock(s.mutex);
  s.seats[seat].gone = true;
  s.Push(-1, GoneText(seat));
}

void FeedBridge::Close()
{
  State& s = *m_state;
  std::lock_guard lock(s.mutex);
  s.closing = true;
  s.wake.notify_all();
}
}  // namespace Orca::Local
