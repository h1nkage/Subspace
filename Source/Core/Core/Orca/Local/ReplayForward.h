// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

// With Friends replays: a player's own Gateway passes its game's upload on to the public match
// server, with the seat's upload ticket the lobby's host got there (FeedBridge.h). It sends only to
// this player's own match server, on its own thread; the Gateway never waits for it.
namespace Orca::Local
{
class ReplayForward
{
public:
  static constexpr size_t MAX_BODY = 262144;
  // The answer for the game that sent the upload. Called on the upload thread.
  using Answer = std::function<void(u32 conn, u16 status, const std::string& body)>;

  ReplayForward(std::string own_site, Answer answer);
  ~ReplayForward();
  ReplayForward(const ReplayForward&) = delete;
  ReplayForward& operator=(const ReplayForward&) = delete;

  // Op::Public: what the lobby's host says. Another match server than this player's: not used.
  void SetTicket(const std::string& site, const std::string& ticket);
  // The match server uploads go to; empty while there is no ticket for it.
  std::string Site() const;
  // 0: taken, and `answer` is called later. Else the HTTP status to refuse it with.
  u16 Put(u32 conn, const std::string& match, const std::string& game, std::vector<u8> body);
  // Never waits for the server: uploads already taken are still sent, their answers are dropped.
  void Stop();

private:
  struct State;
  const std::shared_ptr<State> m_state;
};

// ---- Shared by everything here that talks to the public match server ----

struct PublicReply
{
  // 0: no answer.
  long status = 0;
  std::string body;
};
// One request with a body. No redirects; an answer over 64 KB counts as none.
PublicReply PublicRequest(const char* method, const std::string& url, const char* content_type,
                          const std::string& body, int total_ms,
                          const std::function<bool()>& cancelled);
// Whether `site` ("http(s)://host[:port]") may be talked to. ORCA_TEST_PUBLIC_LOCAL=1 allows only
// http://127.0.0.1:<port>.
bool PublicSiteOk(const std::string& site);
// A ticket or token as the server makes them: 1-128 of [A-Za-z0-9_-].
bool ValidPublicToken(const std::string& text);
// 8 characters of the replay id alphabet, or 32 hex digits.
bool ValidPublicReplayId(const std::string& id);
// An ORCA_TEST_* switch in seconds; 0 when not set, and always in a release build.
double PublicTestSeconds(const char* name);

// Runs `run` on a thread nobody waits for until FinishPublicThreads. False: no thread.
bool StartPublicThread(std::function<void()> run);
// The program is ending: joins what still runs (uploads get 5 more seconds).
void FinishPublicThreads();
}  // namespace Orca::Local
