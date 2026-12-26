// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"

namespace RS = Orca::UX::ResultsSave;

namespace
{
constexpr char UI_KEY[] = "0123456789abcdef0123456789ABCDEF";
constexpr u8 PORT_1 = 1;
constexpr u8 PORT_2 = 2;

using Lines = std::vector<std::string>;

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

// A launcher that listens (StatusTest.cpp).
class Listener
{
public:
  Listener()
      : m_session(Orca::GetEnv("ORCA_SESSION")), m_key(Orca::GetEnv("ORCA_UI_KEY")),
        m_out(std::tmpfile())
  {
    SetEnv("ORCA_SESSION", "1");
    SetEnv("ORCA_UI_KEY", UI_KEY);
    Orca::Status::SetOutput(m_out);
  }
  ~Listener()
  {
    Orca::Status::SetOutput(nullptr);
    if (m_out)
      std::fclose(m_out);
    SetEnv("ORCA_SESSION", m_session);
    SetEnv("ORCA_UI_KEY", m_key);
  }
  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;
  bool Works() const { return m_out != nullptr; }
  // The "orca-ui" lines since the last call, without "orca-ui <key> ".
  Lines Take()
  {
    std::fflush(m_out);
    std::fseek(m_out, m_at, SEEK_SET);
    Lines lines;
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

class OrcaResultsSave : public ::testing::Test
{
protected:
  void SetUp() override
  {
    ASSERT_TRUE(m_listener.Works());
    SetEnv("ORCA_RESULTS_SAVE", "");
    SetEnv("ORCA_REPLAY_SOURCE", "");
    RS::ResetForTest();
  }
  void TearDown() override
  {
    RS::ResetForTest();
    SetEnv("ORCA_RESULTS_SAVE", m_switch);
    SetEnv("ORCA_REPLAY_SOURCE", m_source);
  }
  // A press in `frame`, all of it final.
  Lines PressAndSettle(int frame, u8 local_ports, int slot, int port)
  {
    RS::Frame(frame, local_ports);
    RS::NotePress(slot, port);
    RS::Settle(frame + 1);
    return m_listener.Take();
  }

  Listener m_listener;

private:
  std::string m_switch = Orca::GetEnv("ORCA_RESULTS_SAVE");
  std::string m_source = Orca::GetEnv("ORCA_REPLAY_SOURCE");
};

std::string Line(const std::string& g, const std::string& room, int port)
{
  return "save-key {\"g\":\"" + g + "\",\"port\":" + std::to_string(port) + ",\"room\":\"" + room +
         "\"}";
}

bool DecideRight()
{
  return RS::Decide(RS::PROMPT_WORD, RS::PRESS_WORD);
}
}  // namespace

TEST_F(OrcaResultsSave, OnOnlyInASessionWithBrawlsOwnCode)
{
  EXPECT_FALSE(RS::On());
  EXPECT_TRUE(DecideRight());
  EXPECT_TRUE(RS::On());
  EXPECT_TRUE(DecideRight());
  EXPECT_TRUE(RS::KeyOn());

  RS::ResetForTest();
  EXPECT_FALSE(RS::Decide(RS::PROMPT_WORD + 1, RS::PRESS_WORD));
  EXPECT_FALSE(RS::On());
  EXPECT_FALSE(DecideRight());  // once off, off

  RS::ResetForTest();
  EXPECT_FALSE(RS::Decide(RS::PROMPT_WORD, 0));
  EXPECT_FALSE(RS::On());

  RS::ResetForTest();
  SetEnv("ORCA_RESULTS_SAVE", "0");
  EXPECT_FALSE(DecideRight());
  SetEnv("ORCA_RESULTS_SAVE", "");

  RS::ResetForTest();
  SetEnv("ORCA_SESSION", "");
  EXPECT_FALSE(DecideRight());
  SetEnv("ORCA_SESSION", "1");
  EXPECT_FALSE(RS::KeyOn());
}

// ReplayPlayback::Requested keeps its first answer, so this needs a process of its own.
TEST(OrcaResultsSaveDeathTest, OffWhileAReplayPlays)
{
  const std::string style = GTEST_FLAG_GET(death_test_style);
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  const Common::ScopeGuard restore([&] { GTEST_FLAG_SET(death_test_style, style); });
  ASSERT_EXIT(
      {
        SetEnv("ORCA_SESSION", "1");
        SetEnv("ORCA_RESULTS_SAVE", "");
        SetEnv("ORCA_REPLAY_PLAY", "fixture.sse");
        const bool on = DecideRight();
        std::_Exit(on || RS::On() || RS::KeyOn() ? 1 : 0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(OrcaResultsSave, TheRoomKeyAndTheHooksNeverDisagree)
{
  EXPECT_FALSE(RS::KeyOn());
  EXPECT_FALSE(DecideRight());
  EXPECT_FALSE(RS::On());
  EXPECT_EQ(Orca::Online::CompatibilityKeyParts().find("resultsz"), std::string::npos);

  RS::ResetForTest();
  EXPECT_TRUE(DecideRight());
  EXPECT_NE(Orca::Online::CompatibilityKeyParts().find("|resultsz=1"), std::string::npos);
}

TEST_F(OrcaResultsSave, APressCountsOnceItsFrameIsFinal)
{
  RS::GameBegan("ROOM", "g120");
  RS::Frame(500, PORT_1);
  RS::NotePress(0, 0);
  RS::Settle(500);
  EXPECT_TRUE(m_listener.Take().empty());
  RS::Settle(501);
  EXPECT_EQ(m_listener.Take(), (Lines{Line("g120", "ROOM", 0)}));
  RS::Settle(502);
  EXPECT_TRUE(m_listener.Take().empty());
}

TEST_F(OrcaResultsSave, AFrameRunAgainDropsItsOldPress)
{
  RS::GameBegan("ROOM", "g120");
  RS::Frame(500, PORT_1);
  RS::NotePress(0, 0);
  RS::Frame(501, PORT_1);
  RS::Frame(500, PORT_1);
  RS::Frame(501, PORT_1);
  RS::Settle(502);
  EXPECT_TRUE(m_listener.Take().empty());

  RS::Frame(502, PORT_1);
  RS::NotePress(0, 0);
  RS::Frame(502, PORT_1);
  RS::NotePress(0, 0);
  RS::Settle(503);
  EXPECT_EQ(m_listener.Take(), (Lines{Line("g120", "ROOM", 0)}));
}

TEST_F(OrcaResultsSave, OneLineForEachLocalPort)
{
  RS::GameBegan("ROOM", "g120");
  EXPECT_EQ(PressAndSettle(500, PORT_1 | PORT_2, 0, 0), (Lines{Line("g120", "ROOM", 0)}));
  EXPECT_TRUE(PressAndSettle(501, PORT_1 | PORT_2, 0, 0).empty());
  EXPECT_EQ(PressAndSettle(502, PORT_1 | PORT_2, 1, 1), (Lines{Line("g120", "ROOM", 1)}));
  EXPECT_TRUE(PressAndSettle(503, PORT_1 | PORT_2, 1, 1).empty());
}

TEST_F(OrcaResultsSave, OthersAndNobodySaveNothing)
{
  EXPECT_TRUE(PressAndSettle(499, PORT_1, 0, 0).empty());  // no game
  RS::GameBegan("ROOM", "g120");
  EXPECT_TRUE(PressAndSettle(500, PORT_1, 1, 1).empty());  // the other player
  EXPECT_TRUE(PressAndSettle(501, 0xFF, 0, -1).empty());
  EXPECT_TRUE(PressAndSettle(502, 0xFF, 0, 4).empty());
  EXPECT_TRUE(PressAndSettle(503, 0xFF, 4, 0).empty());
  SetEnv("ORCA_REPLAY_SOURCE", "fixture-replay.orca");
  EXPECT_TRUE(PressAndSettle(504, PORT_1, 0, 0).empty());
  SetEnv("ORCA_REPLAY_SOURCE", "");
}

TEST_F(OrcaResultsSave, AMovedSeatIsTheOneOfThePress)
{
  RS::GameBegan("ROOM", "g120");
  RS::Frame(500, PORT_2);
  RS::Settle(501);
  EXPECT_EQ(PressAndSettle(501, PORT_1, 0, 0), (Lines{Line("g120", "ROOM", 0)}));
}

TEST_F(OrcaResultsSave, APressBelongsToTheGameJustPlayed)
{
  RS::GameBegan("ROOM", "g120");
  EXPECT_EQ(PressAndSettle(500, PORT_1, 0, 0), (Lines{Line("g120", "ROOM", 0)}));
  RS::FightBegan();
  EXPECT_TRUE(PressAndSettle(900, PORT_1, 0, 0).empty());
  RS::GameBegan("ROOM", "g901");
  EXPECT_EQ(PressAndSettle(1500, PORT_1, 0, 0), (Lines{Line("g901", "ROOM", 0)}));
}

TEST_F(OrcaResultsSave, TheSessionsEndKeepsAPendingPress)
{
  RS::GameBegan("ROOM", "g120");
  RS::Frame(500, PORT_1);
  RS::NotePress(0, 0);
  RS::Settle(498);  // the session's last word
  EXPECT_TRUE(m_listener.Take().empty());
  RS::Frame(501, PORT_1);
  RS::Settle(502);  // the first boundary without it
  EXPECT_EQ(m_listener.Take(), (Lines{Line("g120", "ROOM", 0)}));

  RS::Frame(600, PORT_1 | PORT_2);
  RS::NotePress(1, 1);
  RS::Forget();
  RS::Settle(601);
  EXPECT_TRUE(m_listener.Take().empty());
}
