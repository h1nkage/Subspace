// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Local/ReplayForward.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <exception>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <curl/curl.h>
#include <picojson.h>

#include "Common/CurlTLS.h"
#include "Common/Logging/Log.h"
#include "Common/Network.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/UX/Probe.h"

namespace Orca::Local
{
namespace
{
using Clock = std::chrono::steady_clock;
constexpr size_t MAX_REPLY = 64 * 1024;
constexpr size_t MAX_WAITING = 4;
constexpr int UPLOAD_MS = 20000;
constexpr auto END_WAIT = std::chrono::seconds(5);

s64 NowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
      .count();
}

// When the program began to end (NowMs), or 0.
std::atomic<s64> s_ending{0};

struct Threads
{
  struct One
  {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  std::mutex mutex;
  std::vector<One> all;

  ~Threads() { Finish(); }

  void Finish()
  {
    s_ending = NowMs();
    std::vector<One> left;
    {
      std::lock_guard lock(mutex);
      left.swap(all);
    }
    for (One& one : left)
      one.thread.join();
  }
};

Threads& TheThreads()
{
  static Threads s_threads;
  return s_threads;
}

size_t OnWrite(char* data, size_t size, size_t count, void* user)
{
  auto* body = static_cast<std::string*>(user);
  const size_t n = size * count;
  if (body->size() + n > MAX_REPLY)
    return 0;
  body->append(data, n);
  return n;
}

int OnProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
  const auto& cancelled = *static_cast<const std::function<bool()>*>(user);
  return cancelled && cancelled() ? 1 : 0;
}

std::string Printable(std::string text, size_t most)
{
  text.resize(std::min(text.size(), most));
  std::erase_if(text, [](unsigned char c) { return c < 0x20 || c >= 0x7F; });
  return text;
}

std::string ErrorBody(const std::string& error)
{
  return picojson::value(picojson::object{{"error", picojson::value(error)}}).serialize();
}
}  // namespace

PublicReply PublicRequest(const char* method, const std::string& url, const char* content_type,
                          const std::string& body, int total_ms,
                          const std::function<bool()>& cancelled)
{
  PublicReply reply;
  if (Common::OfflineReplay())
    return reply;
  CURL* curl = curl_easy_init();
  if (!curl)
    return reply;
  curl_slist* list = nullptr;
  list = curl_slist_append(list, (std::string("Content-Type: ") + content_type).c_str());
  list = curl_slist_append(list, "Expect:");
  Common::ConfigureCurlTLS(curl);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min(total_ms, 10000)));
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(total_ms));
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &OnWrite);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply.body);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &OnProgress);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancelled);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  const CURLcode code = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &reply.status);
  curl_slist_free_all(list);
  curl_easy_cleanup(curl);
  if (code != CURLE_OK)
    reply = {};
  return reply;
}

bool PublicSiteOk(const std::string& site)
{
  const char* const local = std::getenv("ORCA_TEST_PUBLIC_LOCAL");
  if (local && std::string_view(local) == "1")
  {
    constexpr std::string_view START = "http://127.0.0.1:";
    return site.starts_with(START) && site.size() > START.size() &&
           site.size() <= START.size() + 5 &&
           std::all_of(site.begin() + START.size(), site.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
  }
  const size_t host = site.starts_with("https://") ? 8 : site.starts_with("http://") ? 7 : 0;
  return host != 0 && site.size() > host && site.size() <= 256 &&
         std::all_of(site.begin() + host, site.end(), [](unsigned char c) {
           return c > 0x20 && c < 0x7F && c != '/' && c != '?' && c != '#' && c != '@' && c != '\\';
         });
}

bool ValidPublicToken(const std::string& text)
{
  return !text.empty() && text.size() <= 128 && std::ranges::all_of(text, [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' ||
           c == '_';
  });
}

bool ValidPublicReplayId(const std::string& id)
{
  const auto all_of = [&id](std::string_view letters) {
    return id.find_first_not_of(letters) == std::string::npos;
  };
  return (id.size() == 8 && all_of("23456789abcdefghjkmnpqrstuvwxyz")) ||
         (id.size() == 32 && all_of("0123456789abcdef"));
}

double PublicTestSeconds(const char* name)
{
  const char* const text = UX::ReleaseBuild() ? nullptr : std::getenv(name);
  return text ? std::max(0.0, std::atof(text)) : 0.0;
}

bool StartPublicThread(std::function<void()> run)
{
  Threads& threads = TheThreads();
  std::lock_guard lock(threads.mutex);
  if (s_ending != 0)
    return false;
  // The ones that have ended meanwhile.
  std::erase_if(threads.all, [](Threads::One& one) {
    if (!*one.done)
      return false;
    one.thread.join();
    return true;
  });
  auto done = std::make_shared<std::atomic<bool>>(false);
  try
  {
    std::thread thread([run = std::move(run), done] {
      try
      {
        run();
      }
      catch (const std::exception&)
      {
        NOTICE_LOG_FMT(NETPLAY, "With Friends: a thread to the match server ended by an error");
      }
      *done = true;
    });
    threads.all.push_back({std::move(thread), std::move(done)});
  }
  catch (const std::system_error&)
  {
    NOTICE_LOG_FMT(NETPLAY, "With Friends: no thread for the match server could be started");
    return false;
  }
  return true;
}

void FinishPublicThreads()
{
  TheThreads().Finish();
}

// ---------------------------------------------------------------------------------------------

struct ReplayForward::State
{
  struct Upload
  {
    u32 conn = 0;
    std::string url;
    std::string body;
  };

  std::string own_site;

  std::mutex mutex;
  std::string ticket;
  std::deque<Upload> waiting;
  // A thread is sending; it ends when nothing waits.
  bool working = false;
  bool other_site_said = false;

  // Held while `answer` runs, so that none runs after Stop.
  std::mutex answer_mutex;
  Answer answer;

  void Work()
  {
    while (true)
    {
      Upload upload;
      {
        std::lock_guard lock(mutex);
        if (waiting.empty())
        {
          working = false;
          return;
        }
        upload = std::move(waiting.front());
        waiting.pop_front();
      }
      const auto began = Clock::now();
      const PublicReply reply = PublicRequest(
          "PUT", upload.url, "application/x-subspace-replay", upload.body, UPLOAD_MS, [] {
            const s64 ending = s_ending;
            return ending != 0 &&
                   NowMs() - ending >
                       std::chrono::duration_cast<std::chrono::milliseconds>(END_WAIT).count();
          });
      std::string body;
      const u16 status = Rebuild(reply, &body);
      NOTICE_LOG_FMT(NETPLAY, "Replay forward: the match server answered {} in {} ms; the game gets {}",
                     reply.status,
                     std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count(),
                     status);
      std::lock_guard lock(answer_mutex);
      if (answer)
        answer(upload.conn, status, body);
    }
  }

  // The server's answer from its known fields only; the link is made here.
  u16 Rebuild(const PublicReply& reply, std::string* body) const
  {
    if (reply.status < 200 || reply.status > 599)
    {
      *body = ErrorBody("no answer from the match server");
      return 502;
    }
    picojson::value parsed;
    picojson::object from, to;
    if (Json::ParseJson(reply.body, &parsed) && parsed.is<picojson::object>())
      from = parsed.get<picojson::object>();
    // "replaced" too: the engine writes it beside the replay when it is there.
    for (const char* name :
         {"id", "have", "expires", "saved", "uploaded", "unfinished", "replaced", "error"})
    {
      const auto it = from.find(name);
      if (it == from.end())
        continue;
      if (it->second.is<std::string>())
        to[name] = picojson::value(Printable(it->second.get<std::string>(), 200));
      else if (it->second.is<double>() || it->second.is<bool>())
        to[name] = it->second;
    }
    if (reply.status == 200 || reply.status == 201)
    {
      const std::string id = to["id"].is<std::string>() ? to["id"].get<std::string>() : "";
      if (!ValidPublicReplayId(id))
      {
        *body = ErrorBody("the match server gave no usable replay id");
        return 502;
      }
      to["link"] = picojson::value(own_site + "/replay/" + id);
    }
    else if (reply.status < 400)
    {
      *body = ErrorBody("an unexpected answer from the match server");
      return 502;
    }
    *body = picojson::value(to).serialize();
    return static_cast<u16>(reply.status);
  }
};

ReplayForward::ReplayForward(std::string own_site, Answer answer)
    : m_state(std::make_shared<State>())
{
  m_state->own_site = PublicSiteOk(own_site) ? std::move(own_site) : std::string();
  m_state->answer = std::move(answer);
}

ReplayForward::~ReplayForward()
{
  Stop();
}

void ReplayForward::SetTicket(const std::string& site, const std::string& ticket)
{
  std::lock_guard lock(m_state->mutex);
  if (m_state->own_site.empty() || site != m_state->own_site || !ValidPublicToken(ticket))
  {
    if (!std::exchange(m_state->other_site_said, true))
    {
      NOTICE_LOG_FMT(NETPLAY, "Replay forward: not used: {}",
                     m_state->own_site.empty() ? "this player has no usable match server" :
                     site != m_state->own_site ? "the host uses another match server" :
                                                 "the ticket is not valid");
    }
    return;
  }
  const bool first = m_state->ticket.empty();
  m_state->ticket = ticket;
  NOTICE_LOG_FMT(NETPLAY, "Replay forward: {}: this player's games go to the match server",
                 first ? "ready" : "a new ticket");
}

std::string ReplayForward::Site() const
{
  std::lock_guard lock(m_state->mutex);
  return m_state->ticket.empty() ? std::string() : m_state->own_site;
}

u16 ReplayForward::Put(u32 conn, const std::string& match, const std::string& game,
                       std::vector<u8> body)
{
  const auto refuse = [](u16 status, const char* why) {
    NOTICE_LOG_FMT(NETPLAY, "Replay forward: an upload refused here ({}): {}", status, why);
    return status;
  };
  const bool match_ok =
      !match.empty() && match.size() <= 80 && match.find_first_not_of('.') != std::string::npos &&
      std::ranges::all_of(match, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               c == '.' || c == '_' || c == '-';
      });
  const bool game_ok = game.size() >= 2 && game.size() <= 11 && game[0] == 'g' &&
                       std::all_of(game.begin() + 1, game.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
  if (!match_ok || !game_ok || body.empty())
    return refuse(400, "a bad path or no body");
  if (body.size() > MAX_BODY)
    return refuse(413, "too large");
  const size_t bytes = body.size();
  std::lock_guard lock(m_state->mutex);
  if (m_state->ticket.empty())
    return refuse(404, "no upload ticket for this room");
  if (m_state->waiting.size() >= MAX_WAITING)
    return refuse(503, "too many uploads are waiting");
  m_state->waiting.push_back({conn,
                              m_state->own_site + "/api/replays/" + match + "/" + game +
                                  "?ticket=" + m_state->ticket,
                              std::string(body.begin(), body.end())});
  if (!m_state->working)
  {
    m_state->working = StartPublicThread([state = m_state] { state->Work(); });
    if (!m_state->working)
    {
      m_state->waiting.clear();
      return 503;
    }
  }
  NOTICE_LOG_FMT(NETPLAY, "Replay forward: an upload of {} bytes taken ({} waiting)", bytes,
                 m_state->waiting.size());
  return 0;
}

void ReplayForward::Stop()
{
  {
    std::lock_guard lock(m_state->answer_mutex);
    if (!m_state->answer)
      return;
    m_state->answer = {};
  }
  std::lock_guard lock(m_state->mutex);
  if (m_state->working)
  {
    NOTICE_LOG_FMT(NETPLAY, "Replay forward: stopped with uploads still going out ({} waiting); "
                            "they are finished in the background",
                   m_state->waiting.size());
  }
}
}  // namespace Orca::Local
