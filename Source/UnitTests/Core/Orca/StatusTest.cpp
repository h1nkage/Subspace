// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/RelayRoom.h"
#include "Core/Orca/Status.h"
#include "Core/Rollback/OnlineMatch.h"

namespace
{
void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}
}

TEST(OrcaStatus, ShortcutsRequiresFrontendHandlersAndKeepsChatMeaning)
{
  Orca::Status::SetShortcutsAvailable(false);
  const std::string before = Orca::Status::OfferedCaps();
  EXPECT_EQ(before.find("shortcuts"), std::string::npos);
  Orca::Status::SetShortcutsAvailable(true);
  Common::ScopeGuard reset([] { Orca::Status::SetShortcutsAvailable(false); });
  EXPECT_EQ(Orca::Status::OfferedCaps(), before + " shortcuts");
  Orca::Status::SetAppCaps("chat");
  EXPECT_TRUE(Orca::Status::Cap("chat"));
  EXPECT_FALSE(Orca::Status::Cap("shortcuts"));
  Orca::Status::SetAppCaps("shortcuts");
  EXPECT_TRUE(Orca::Status::Cap("shortcuts"));
  EXPECT_FALSE(Orca::Status::Cap("chat"));
  Orca::Status::SetAppCaps("");
}

TEST(OrcaStatus, ReportsRemainSurvivableAfterOnlineWithdrawal)
{
  const auto old_session = Orca::GetEnv("ORCA_SESSION");
  SetEnv("ORCA_SESSION", "1");
  auto* out = std::tmpfile();
  ASSERT_NE(out, nullptr);
  Orca::Status::SetOutput(out);
  Orca::Status::ResetOnline();
  Orca::Status::SetAppCaps(Orca::Status::CAPS);
  EXPECT_TRUE(Orca::Status::Cap("join"));
  Orca::Status::Report("no_origin", "No start point");
  Orca::Status::WithdrawOnline();
  EXPECT_FALSE(Orca::Status::Cap("join"));
  EXPECT_FALSE(Orca::Status::Cap("host"));
  EXPECT_FALSE(Orca::Status::Cap("direct"));
  for (const char* code : {"network", "peer_left", "room_mismatch"})
    Orca::Status::Report(code, "Still playing solo");
  EXPECT_EQ(Orca::Status::ExitCode(), 0);
  std::rewind(out);
  char buffer[512];
  std::string lines;
  while (std::fgets(buffer, sizeof(buffer), out))
    lines += buffer;
  EXPECT_EQ(lines, "orca error no_origin No start point\n"
                   "orca error network Still playing solo\n"
                   "orca error peer_left Still playing solo\n"
                   "orca error room_mismatch Still playing solo\n");
  std::istringstream base{Orca::Status::CAPS};
  std::string expected;
  for (std::string cap; base >> cap;)
  {
    if (cap != "join" && cap != "host" && cap != "direct")
      expected += (expected.empty() ? "" : " ") + cap;
  }
  EXPECT_TRUE(Orca::Status::OfferedCaps().starts_with(expected + " "));
  Orca::Status::SetOutput(nullptr);
  std::fclose(out);
  Orca::Status::SetAppCaps("");
  Orca::Status::ResetOnline();
  SetEnv("ORCA_SESSION", old_session);
}

TEST(OrcaStatus, LegacyMenuOriginFailureKeepsItsExistingLogOnly)
{
  EXPECT_TRUE(Rollback::OnlineMatch::OriginFailureReport(nullptr).empty());
  Orca::Mod::Manifest pack;
  EXPECT_EQ(Rollback::OnlineMatch::OriginFailureReport(&pack),
            "This pack's game didn't reach the start point its pack names, so friends can't join.");
}

TEST(OrcaStatus, LegacyRebootReagreesOnlyTheAppsListedCapabilities)
{
  const auto old_session = Orca::GetEnv("ORCA_SESSION");
  SetEnv("ORCA_SESSION", "1");
  Orca::SetActiveProfile(std::nullopt);
  Orca::Status::SetAppCaps("join host stats unknown");
  Orca::Status::WithdrawOnline();
  EXPECT_FALSE(Orca::Status::Cap("join"));
  EXPECT_FALSE(Orca::Status::Cap("host"));
  EXPECT_TRUE(Orca::Status::Cap("stats"));
  Orca::SetActiveProfile(Orca::Profile{});
  EXPECT_TRUE(Orca::Status::Cap("join"));
  EXPECT_TRUE(Orca::Status::Cap("host"));
  EXPECT_TRUE(Orca::Status::Cap("stats"));
  EXPECT_FALSE(Orca::Status::Cap("direct"));
  EXPECT_FALSE(Orca::Status::Cap("unknown"));
  Orca::Status::WithdrawOnline();
  Orca::SetActiveProfile(Orca::Profile{});
  EXPECT_TRUE(Orca::Status::Cap("join"));
  Orca::Status::SetAppCaps("");
  Orca::SetActiveProfile(std::nullopt);
  EXPECT_FALSE(Orca::Status::Cap("join"));
  SetEnv("ORCA_SESSION", old_session);
}

TEST(OrcaStatus, AppSetResultsMarkHarnessInputAndPreserveNormalBytes)
{
  const std::string old_session = Orca::GetEnv("ORCA_SESSION");
  const std::string old_input = Orca::GetEnv("ORCA_INPUT");
  const std::string old_commands = Orca::GetEnv("ORCA_TEST_COMMANDS");
  const auto old_profile = Orca::ActiveProfile() ? std::optional{*Orca::ActiveProfile()} : std::nullopt;
  Common::ScopeGuard restore([&] {
    Orca::Status::SetOutput(nullptr);
    Orca::Status::SetAppCaps("");
    Orca::SetActiveProfile(old_profile);
    SetEnv("ORCA_SESSION", old_session);
    SetEnv("ORCA_INPUT", old_input);
    SetEnv("ORCA_TEST_COMMANDS", old_commands);
  });
  SetEnv("ORCA_SESSION", "1");
  Orca::Profile profile;
  profile.game_id = "RSBE01";
  profile.revision = 2;
  Orca::SetActiveProfile(profile);
  Orca::Status::SetAppCaps("results");
  ASSERT_TRUE(Orca::Status::Cap("results"));
  for (int mode = 0; mode < 3; ++mode)
  {
    SetEnv("ORCA_INPUT", mode == 1 ? "fixture-pads.txt" : "");
    SetEnv("ORCA_TEST_COMMANDS", mode == 2 ? "1" : "");
    std::FILE* output = std::tmpfile();
    ASSERT_NE(output, nullptr);
    Orca::Status::SetOutput(output);
    Orca::Status::Result(R"({"q":"ranked","k":"set","out":"win"})");
    std::rewind(output);
    char buffer[512]{};
    ASSERT_NE(std::fgets(buffer, sizeof(buffer), output), nullptr);
    EXPECT_EQ(std::string(buffer), mode == 0 ?
        "orca result {\"q\":\"ranked\",\"k\":\"set\",\"out\":\"win\"}\n" :
        "orca result {\"q\":\"ranked\",\"k\":\"set\",\"out\":\"win\",\"harness\":true}\n");
    Orca::Status::SetOutput(nullptr);
    std::fclose(output);
  }
}

TEST(OrcaStatus, ReportsBrandOnlyTheSentence)
{
  const auto old_session = Orca::GetEnv("ORCA_SESSION");
  Common::ScopeGuard restore([&] {
    Orca::Status::SetOutput(nullptr);
    Orca::Status::SetAppCaps("");
    SetEnv("ORCA_SESSION", old_session);
  });
  SetEnv("ORCA_SESSION", "1");
  Orca::Status::SetAppCaps("join");
  std::FILE* out = std::tmpfile();
  ASSERT_NE(out, nullptr);
  Common::ScopeGuard close([&] { std::fclose(out); });
  Orca::Status::SetOutput(out);
  Orca::Status::Report("orca_code", "Restart Orca from /Applications/Orca.app.\nUpdate Subspace.");
  std::rewind(out);
  char buffer[256]{};
  ASSERT_NE(std::fgets(buffer, sizeof(buffer), out), nullptr);
  EXPECT_EQ(std::string(buffer), "orca error orca_code Restart Subspace from "
                                "/Applications/Orca.app. Update Subspace.\n");
}

TEST(OrcaStatus, CoSeatsCapsAreAppendOnlyAndFitLegacyReaders)
{
  const auto old_session = Orca::GetEnv("ORCA_SESSION");
  const auto old_source = Orca::GetEnv("ORCA_REPLAY_SOURCE");
  const auto old_switch = Orca::GetEnv("ORCA_COSEATS");
  const auto old_profile = Orca::ActiveProfile() ? std::optional{*Orca::ActiveProfile()} : std::nullopt;
  Common::ScopeGuard restore([&] {
    SetEnv("ORCA_SESSION", old_session);
    SetEnv("ORCA_REPLAY_SOURCE", old_source);
    SetEnv("ORCA_COSEATS", old_switch);
    Orca::SetActiveProfile(old_profile);
    Orca::Status::SetAppCaps("");
  });
  SetEnv("ORCA_SESSION", "1");
  const auto sys = (std::filesystem::path(__FILE__).parent_path() / "../../../../Data/Sys/").string();
  for (const char* game : {"RSBE01"})
  {
    std::string error;
    const auto profile = Orca::LoadProfileFrom(sys, game, std::nullopt, &error);
    ASSERT_TRUE(profile) << error;
    Orca::SetActiveProfile(profile);
    for (const bool product : {false, true})
    {
      SCOPED_TRACE(std::string(game) + (product ? " product" : " session"));
      SetEnv("ORCA_REPLAY_SOURCE", product ? "fixture-replay.orca" : "");
      std::string before = product ?
          "leave stats pause delay perf chat orb gfx" :
          "join leave stats pause delay perf direct host chat orb gfx";
      before += " music results locks queue2 pick-casual pick-ranked talk rumble";
      if (product)
      {
        before += " replay broadcast";
      }
      before += " record hostui";
      SetEnv("ORCA_COSEATS", "0");
      EXPECT_EQ(Orca::Status::OfferedCaps(), before + " qdoubles rdoubles");
      SetEnv("ORCA_COSEATS", "1");
      const auto after = Orca::Status::OfferedCaps();
      EXPECT_EQ(after, before + " coseats qdoubles rdoubles");
      EXPECT_EQ(after.find("pick-doubles"), std::string::npos);
      std::FILE* output = std::tmpfile();
      ASSERT_NE(output, nullptr);
      Orca::Status::SetOutput(output);
      Orca::Status::PrintCaps();
      std::rewind(output);
      char buffer[1024]{};
      ASSERT_NE(std::fgets(buffer, sizeof(buffer), output), nullptr);
      EXPECT_EQ(std::string(buffer), "orca caps " + before + " coseats qdoubles rdoubles\n");
      Orca::Status::SetOutput(nullptr);
      std::fclose(output);
      std::istringstream words(after);
      unsigned count = 0;
      for (std::string word; words >> word;)
        ++count;
      const unsigned expected = product ? 23 : 24;
      EXPECT_EQ(count, expected);
      EXPECT_LE(count, 24u);
      Orca::Status::SetAppCaps("join");
      EXPECT_FALSE(Orca::Status::Cap("coseats"));
      EXPECT_FALSE(Orca::Status::Cap("qdoubles"));
      EXPECT_FALSE(Orca::Status::Cap("rdoubles"));
      Orca::Status::SetAppCaps("join coseats qdoubles rdoubles pick-doubles");
      EXPECT_TRUE(Orca::Status::Cap("coseats"));
      EXPECT_TRUE(Orca::Status::Cap("qdoubles"));
      EXPECT_TRUE(Orca::Status::Cap("rdoubles"));
      EXPECT_FALSE(Orca::Status::Cap("pick-doubles"));
      SetEnv("ORCA_COSEATS", "0");
      Orca::Status::SetAppCaps("join coseats qdoubles rdoubles pick-doubles");
      EXPECT_FALSE(Orca::Status::Cap("coseats"));
      EXPECT_TRUE(Orca::Status::Cap("qdoubles"));
      EXPECT_TRUE(Orca::Status::Cap("rdoubles"));
      EXPECT_FALSE(Orca::Status::Cap("pick-doubles"));
    }
  }
}

TEST(OrcaStatusDeathTest, ErrorsAndLegacyReportsBrandTheOutputAndListener)
{
  for (bool report : {false, true})
  {
    ASSERT_EXIT(
        {
          SetEnv("ORCA_SESSION", "1");
          Orca::Status::SetAppCaps("");
          std::FILE* out = std::tmpfile();
          if (!out)
            std::_Exit(2);
          Orca::Status::SetOutput(out);
          Orca::Status::SetErrorListener([](std::string_view code, std::string_view sentence) {
            if (code != "orca_code" || sentence != "Subspace needs /Applications/Orca.app")
              std::_Exit(3);
          });
          if (report)
            Orca::Status::Report("orca_code", "Orca needs /Applications/Orca.app");
          else
            Orca::Status::Error("orca_code", "Orca needs /Applications/Orca.app");
          std::rewind(out);
          char buffer[256]{};
          const bool ok = std::fgets(buffer, sizeof(buffer), out) &&
              std::string(buffer) == "orca error orca_code Subspace needs /Applications/Orca.app\n" &&
              Orca::Status::ExitCode() == 1;
          std::fclose(out);
          std::_Exit(ok ? 0 : 4);
        },
        ::testing::ExitedWithCode(0), "");
  }
}

#if defined(__APPLE__) || defined(__linux__)
TEST(OrcaStatus, CapabilityReadsContinueWhileStatusOutputIsBlocked)
{
  struct Output
  {
    std::mutex mutex;
    std::condition_variable wake;
    bool entered = false;
    bool released = false;
    void Write()
    {
      std::unique_lock lock(mutex);
      entered = true;
      wake.notify_all();
      wake.wait(lock, [&] { return released; });
    }
  } output;
#ifdef __APPLE__
  auto* stream = funopen(&output, nullptr,
      +[](void* cookie, const char*, int size) {
        static_cast<Output*>(cookie)->Write();
        return size;
      }, nullptr, nullptr);
#else
  cookie_io_functions_t io{};
  io.write = +[](void* cookie, const char*, size_t size) -> ssize_t {
    static_cast<Output*>(cookie)->Write();
    return static_cast<ssize_t>(size);
  };
  auto* stream = fopencookie(&output, "w", io);
#endif
  ASSERT_NE(stream, nullptr);
  std::setvbuf(stream, nullptr, _IONBF, 0);
  const auto session = Orca::GetEnv("ORCA_SESSION");
  SetEnv("ORCA_SESSION", "1");
  Orca::Status::ResetOnline();
  Orca::Status::SetAppCaps("direct");
  Orca::Status::SetOutput(stream);
  std::thread writer([] { Orca::Status::Shaders(1, 2); });
  const Common::ScopeGuard restore([&] {
    {
      std::lock_guard lock(output.mutex);
      output.released = true;
    }
    output.wake.notify_all();
    writer.join();
    Orca::Status::SetOutput(nullptr);
    std::fclose(stream);
    Orca::Status::SetAppCaps("");
    SetEnv("ORCA_SESSION", session);
  });
  {
    std::unique_lock lock(output.mutex);
    ASSERT_TRUE(output.wake.wait_for(lock, std::chrono::seconds(5), [&] { return output.entered; }));
  }
  auto capability = std::async(std::launch::async, [] { return Orca::Status::Cap("direct"); });
  const auto ready = capability.wait_for(std::chrono::milliseconds(200));
  {
    std::lock_guard lock(output.mutex);
    output.released = true;
  }
  output.wake.notify_all();
  EXPECT_EQ(ready, std::future_status::ready);
  EXPECT_TRUE(capability.get());
}
#endif

namespace
{
constexpr char UI_KEY[] = "0123456789abcdef0123456789ABCDEF";

// A launcher that listens: what the program prints is read back line by line.
class Listener
{
public:
  explicit Listener(const std::string& key = UI_KEY)
      : m_session(Orca::GetEnv("ORCA_SESSION")), m_key(Orca::GetEnv("ORCA_UI_KEY")),
        m_out(std::tmpfile())
  {
    SetEnv("ORCA_SESSION", "1");
    SetEnv("ORCA_UI_KEY", key);
    Orca::Status::SetOutput(m_out);
  }
  ~Listener()
  {
    Orca::Status::SetOutput(nullptr);
    std::fclose(m_out);
    SetEnv("ORCA_SESSION", m_session);
    SetEnv("ORCA_UI_KEY", m_key);
  }
  // The "orca-ui" lines since the last call, without "orca-ui <key> ".
  std::vector<std::string> Take()
  {
    std::fflush(m_out);
    std::fseek(m_out, m_at, SEEK_SET);
    std::vector<std::string> lines;
    char buffer[8192];
    const std::string start = std::string("orca-ui ") + UI_KEY + " ";
    while (std::fgets(buffer, sizeof(buffer), m_out))
    {
      std::string line = buffer;
      if (!line.empty() && line.back() == '\n')
        line.pop_back();
      if (line.starts_with(start))
        lines.push_back(line.substr(start.size()));
    }
    std::fseek(m_out, 0, SEEK_END);
    m_at = std::ftell(m_out);
    return lines;
  }

private:
  std::string m_session, m_key;
  std::FILE* m_out;
  long m_at = 0;
};

using Lines = std::vector<std::string>;

std::string ChatFromPeer(int n, const std::string& text)
{
  return fmt::format(
      R"({{"t":"msg","from":"peer","d":{{"k":"chat","v":1,"n":{},"m":"{}"}}}})", n, text);
}

constexpr char WELCOME[] = R"({"t":"welcome","me":"me","host":"peer","lifecycle":"game",
    "players":[{"id":"me","name":"Me"},{"id":"peer","name":"Friend"}],
    "participants":[{"connectionId":"me","slot":1,"name":"Me"},
                    {"connectionId":"peer","slot":0,"name":"Friend"}]})";
constexpr char HELLO[] = R"({"t":"msg","from":"peer","d":{"k":"hello","c":"test","r":true,"h":true}})";

Orca::Net::RoomOptions ChatRoomOptions()
{
  Orca::Net::RoomOptions options;
  options.room_code = "chattest";
  options.compatibility = "test";
  options.joining = true;
  return options;
}

Lines SentChat(const Orca::Net::RoomTestSnapshot& step)
{
  Lines out;
  for (const std::string& text : step.sent)
  {
    if (text.find(R"("k":"chat")") != std::string::npos)
      out.push_back(text);
  }
  return out;
}
}

TEST(OrcaLauncherMessages, OnlyAListeningLauncherGetsAWellFormedLine)
{
  {
    Listener on;
    EXPECT_TRUE(Orca::Status::UiListening());
    EXPECT_TRUE(Orca::Status::Ui("chat-state", R"({"open":true})"));
    EXPECT_EQ(on.Take(), (Lines{R"(chat-state {"open":true})"}));
    EXPECT_FALSE(Orca::Status::Ui("Chat x", "{}"));
    EXPECT_FALSE(Orca::Status::Ui("chat", "[]"));
    const std::string fits = "{\"m\":\"" + std::string(2999 - 8, 'a') + "\"}";
    ASSERT_EQ(fits.size(), 2999u);
    EXPECT_TRUE(Orca::Status::Ui("chat", fits));
    EXPECT_FALSE(Orca::Status::Ui("chat", "{\"m\":\"" + std::string(2992, 'a') + "\"}"));
    EXPECT_EQ(on.Take(), (Lines{"chat " + fits}));
    SetEnv("ORCA_SESSION", "");
    EXPECT_FALSE(Orca::Status::UiListening());
    EXPECT_FALSE(Orca::Status::Ui("chat", "{}"));
  }
  for (const char* key : {"", "short", "0123456789abcdef0123456789abcdeg"})
  {
    Listener off(key);
    EXPECT_FALSE(Orca::Status::UiListening()) << key;
    EXPECT_FALSE(Orca::Status::Ui("chat", "{}")) << key;
    EXPECT_TRUE(off.Take().empty()) << key;
  }
}

TEST(OrcaChat, TextIsCleanedAndCounted)
{
  using Orca::Net::CleanChatText;
  EXPECT_EQ(CleanChatText("  good game  ").text, "good game");
  EXPECT_EQ(CleanChatText("a\r\nb\tc\x7f" "d").text, "a  b c d");
  // U+0085, U+2028, U+2029 are spaces; direction marks and zero-width characters go.
  EXPECT_EQ(CleanChatText("a\xC2\x85" "b\xE2\x80\xA8" "c\xE2\x80\xA9" "d").text, "a b c d");
  EXPECT_EQ(CleanChatText("a\xE2\x80\xAE" "b\xE2\x81\xA6" "c\xE2\x80\x8B" "d\xEF\xBB\xBF" "e").text,
            "abcde");
  const auto mixed = CleanChatText("\xC3\xA9\xE3\x81\x82\xF0\x9F\x98\x80");
  EXPECT_TRUE(mixed.valid);
  EXPECT_EQ(mixed.chars, 3);
  EXPECT_EQ(mixed.text, "\xC3\xA9\xE3\x81\x82\xF0\x9F\x98\x80");
  EXPECT_TRUE(CleanChatText(" \n ").valid);
  EXPECT_TRUE(CleanChatText(" \n ").text.empty());
  for (const char* bad : {"\xFF", "\xC0\x80", "\xE0\x80\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80",
                          "a\xE2\x80", "\x80"})
  {
    EXPECT_FALSE(CleanChatText(bad).valid);
  }
}

TEST(OrcaChat, FiveLinesInFiveSeconds)
{
  Orca::Net::ChatRate rate;
  const std::chrono::steady_clock::time_point start{};
  using std::chrono::milliseconds;
  for (int i = 0; i < 5; ++i)
    EXPECT_TRUE(rate.Allow(start + milliseconds(i * 100)));
  EXPECT_FALSE(rate.Allow(start + milliseconds(4999)));
  EXPECT_TRUE(rate.Allow(start + milliseconds(5000)));
  EXPECT_FALSE(rate.Allow(start + milliseconds(5050)));
  EXPECT_TRUE(rate.Allow(start + milliseconds(5100)));
}

TEST(OrcaChat, ALineIsSentOnceAPlayerHearsUs)
{
  using RK = Orca::Net::RoomTestStep::Kind;
  Listener launcher;
  std::vector<Lines> said;
  const auto trace = Orca::Net::TraceRoomForTest(ChatRoomOptions(), {
      {RK::Chat, 0, "too early", 1},
      {RK::Message, 0, WELCOME},
      {RK::Tick, 10},
      {RK::Chat, 20, "  good\ngame ", 2},
      {RK::Tick, 30},
      {RK::Message, 40, HELLO},
      {RK::Tick, 50},
      {RK::Tick, 60},
      {RK::Chat, 70, "\xFF", 3},
      {RK::Chat, 70, std::string(201, 'a'), 4},
      {RK::Chat, 70, std::string(200, 'a'), 5},
      {RK::Tick, 80},
  }, [&](Orca::Net::RelayRoom&) { said.push_back(launcher.Take()); });
  ASSERT_EQ(said.size(), 12u);
  EXPECT_EQ(said[0], (Lines{R"(chat-sent {"c":1,"ok":false,"why":"no-room"})"}));
  EXPECT_EQ(said[2], (Lines{R"(chat-state {"open":true,"why":"open"})"}));
  EXPECT_TRUE(said[3].empty());
  EXPECT_TRUE(SentChat(trace[4]).empty());  // nobody has heard us yet
  EXPECT_EQ(SentChat(trace[6]),
            (Lines{R"({"d":{"k":"chat","m":"good game","n":1,"v":1},"t":"msg"})"}));
  EXPECT_EQ(said[6], (Lines{R"(chat-sent {"c":2,"ok":true,"why":""})"}));
  EXPECT_TRUE(SentChat(trace[7]).empty());
  EXPECT_EQ(said[8], (Lines{R"(chat-sent {"c":3,"ok":false,"why":"not-text"})"}));
  EXPECT_EQ(said[9], (Lines{R"(chat-sent {"c":4,"ok":false,"why":"too-long"})"}));
  EXPECT_EQ(said[11], (Lines{R"(chat-sent {"c":5,"ok":true,"why":""})"}));
}

TEST(OrcaChat, TooFastAndStaleLinesAreAnswered)
{
  using RK = Orca::Net::RoomTestStep::Kind;
  Listener launcher;
  std::vector<Lines> said;
  std::vector<Orca::Net::RoomTestStep> steps{{RK::Message, 0, WELCOME}, {RK::Tick, 10}};
  for (unsigned i = 1; i <= 6; ++i)
    steps.push_back({RK::Chat, 20, "line", i});
  steps.push_back({RK::Tick, 10019});
  steps.push_back({RK::Tick, 10020});
  const auto trace = Orca::Net::TraceRoomForTest(
      ChatRoomOptions(), steps,
      [&](Orca::Net::RelayRoom&) { said.push_back(launcher.Take()); });
  ASSERT_EQ(said.size(), 10u);
  EXPECT_TRUE(said[6].empty());
  EXPECT_EQ(said[7], (Lines{R"(chat-sent {"c":6,"ok":false,"why":"too-fast"})"}));
  EXPECT_TRUE(said[8].empty());
  // The other player never came, so the room itself ended in the tick before.
  EXPECT_EQ(said[9], (Lines{R"(chat-state {"open":false,"why":"closed"})",
                            R"(chat-sent {"c":1,"ok":false,"why":"stale"})",
                            R"(chat-sent {"c":2,"ok":false,"why":"stale"})",
                            R"(chat-sent {"c":3,"ok":false,"why":"stale"})",
                            R"(chat-sent {"c":4,"ok":false,"why":"stale"})",
                            R"(chat-sent {"c":5,"ok":false,"why":"stale"})"}));
  for (const auto& step : trace)
    EXPECT_TRUE(SentChat(step).empty());
}

TEST(OrcaChat, AnotherPlayersLineIsCheckedAndPrinted)
{
  using RK = Orca::Net::RoomTestStep::Kind;
  Listener launcher;
  std::vector<Lines> said;
  const auto trace = Orca::Net::TraceRoomForTest(ChatRoomOptions(), {
      {RK::Message, 0, WELCOME},
      {RK::Message, 10, ChatFromPeer(1, "before the hello")},
      {RK::Message, 20, HELLO},
      {RK::Message, 30, ChatFromPeer(2, R"(hi\nthere)")},
      {RK::Message, 40, ChatFromPeer(2, "again")},
      {RK::Message, 50, ChatFromPeer(3, std::string(201, 'a'))},
      {RK::Message, 60, R"({"t":"msg","from":"peer","d":{"k":"chat","n":4,"m":5}})"},
      {RK::Message, 70, ChatFromPeer(5, "b")},
      {RK::Message, 80, ChatFromPeer(6, "c")},
      {RK::Message, 90, ChatFromPeer(7, "d")},
      {RK::Message, 100, ChatFromPeer(8, "e")},
      {RK::Message, 110, ChatFromPeer(9, "f")},
      {RK::Message, 5030, ChatFromPeer(10, "g")},
  }, [&](Orca::Net::RelayRoom&) { said.push_back(launcher.Take()); });
  ASSERT_EQ(said.size(), 13u);
  EXPECT_TRUE(said[1].empty());
  EXPECT_EQ(said[3], (Lines{R"(chat {"m":"hi there","n":2,"name":"Friend","slot":0})"}));
  for (const int step : {4, 5, 6})
    EXPECT_TRUE(said[step].empty()) << step;
  for (const int step : {7, 8, 9, 10})
    EXPECT_EQ(said[step].size(), 1u) << step;
  EXPECT_TRUE(said[11].empty());  // the sixth in five seconds
  EXPECT_EQ(said[12], (Lines{R"(chat {"m":"g","n":10,"name":"Friend","slot":0})"}));
  // A chat line is no input packet.
  for (const auto& step : trace)
    EXPECT_TRUE(step.packets.empty());
}

TEST(OrcaChat, LinesOfTheLauncherWithoutARoomAreRefused)
{
  Listener launcher;
  Orca::Online::TestLauncherLine("chat 11 aGVsbG8=");
  Orca::Online::TestLauncherLine("chat 12 not*base64!!");
  Orca::Online::TestLauncherLine("chat 13");
  Orca::Online::TestLauncherLine("chat");
  EXPECT_EQ(launcher.Take(), (Lines{R"(chat-sent {"c":11,"ok":false,"why":"no-room"})",
                                    R"(chat-sent {"c":12,"ok":false,"why":"not-text"})",
                                    R"(chat-sent {"c":13,"ok":false,"why":"not-text"})"}));
}

TEST(OrcaChat, TypingIsRememberedForAMoment)
{
  using std::chrono::milliseconds;
  EXPECT_FALSE(Orca::Online::LauncherTyping(milliseconds(1000)));
  Orca::Online::TestLauncherLine("chat-typing 1");
  EXPECT_TRUE(Orca::Online::LauncherTyping(milliseconds(0)));
  Orca::Online::TestLauncherLine("chat-typing 0");
  EXPECT_TRUE(Orca::Online::LauncherTyping(milliseconds(1000)));
  std::this_thread::sleep_for(milliseconds(30));
  EXPECT_FALSE(Orca::Online::LauncherTyping(milliseconds(10)));
}
