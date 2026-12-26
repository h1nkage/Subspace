// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"

using namespace Orca::UX;

namespace
{
void Append(std::vector<u8>* file, std::string_view text)
{
  file->insert(file->end(), text.begin(), text.end());
}

// What ReplayInfo reads of a file with these result bytes and `tail` after them.
std::optional<ReplayInfo::Result> ResultOf(const std::array<u8, 8>& result,
                                           const std::vector<u8>& tail = {})
{
  std::vector<u8> body(0x400, 0);
  body[0] = 0x50;
  body[1] = 0x52;
  body[2] = 0x30;
  body[3] = 0x35;
  std::vector<u8> file = ReplayCapture::BuildFile(body, 0);
  Append(&file, ReplayPlayback::NAMES_MAGIC);
  file.push_back(ReplayPlayback::NAMES_VERSION);
  for (int i = 0; i < 4; ++i)
  {
    file.push_back(1);
    file.push_back(static_cast<u8>('A' + i));
  }
  Append(&file, ReplayPlayback::RESULT_MAGIC);
  file.push_back(ReplayPlayback::RESULT_VERSION);
  file.insert(file.end(), result.begin(), result.end());
  file.insert(file.end(), tail.begin(), tail.end());

  const std::string dir = File::CreateTempDir();
  const std::string path = dir + "/test.sse";
  {
    File::IOFile out(path, "wb");
    EXPECT_TRUE(out.WriteBytes(file.data(), file.size()));
  }
  const ReplayInfo::Info info = ReplayInfo::Read(path);
  File::DeleteDirRecursively(dir);
  EXPECT_TRUE(info.readable);
  return info.result;
}

using Orca::Engine::PlayerStats;

constexpr std::array<u8, 8> WON{0, 0x81, 60, 2, 1, 0, 0xFF, 0xFF};
const PlayerStats STATS{{85, 312, -1, -1}, {3, 258, -1, -1}};

std::vector<u8> Tail(bool checks, bool seeds, u8 stats_version = ReplayPlayback::STATS_VERSION)
{
  std::vector<u8> tail;
  if (checks)
  {
    Append(&tail, ReplayPlayback::CHECKS_MAGIC);
    tail.push_back(ReplayPlayback::CHECKS_VERSION);
    tail.push_back(0);
    tail.push_back(2);
    tail.insert(tail.end(), 2 * ReplayPlayback::CHECK_BYTES, 0x11);
  }
  if (seeds)
  {
    Append(&tail, ReplayPlayback::SEEDS_MAGIC);
    tail.push_back(ReplayPlayback::SEEDS_VERSION);
    tail.insert(tail.end(), ReplayPlayback::SEEDS_BYTES, 0x22);
  }
  Append(&tail, ReplayPlayback::STATS_MAGIC);
  tail.push_back(stats_version);
  tail.insert(tail.end(), {0x00, 0x55, 0x00, 0x03, 0x01, 0x38, 0x01, 0x02});
  tail.insert(tail.end(), {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});
  return tail;
}

constexpr u8 HAS_TIME = 0x80;
constexpr u8 STOPS = ReplayCapture::RESULT_STOPS_AT_GAME_SET;
}  // namespace

TEST(ReplayInfo, WinThatStopsAtGameSetIsStillAWin)
{
  // Port 2 won after 0x12C seconds (the high bits stand beside the mark), ranked.
  const auto r = ResultOf({0, 2 | HAS_TIME | (1 << 4) | STOPS, 0x2C, 3, 0, 2, 0xFF, 0xFF});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->kind, ReplayInfo::Result::Kind::Win);
  EXPECT_EQ(r->winners, 2u);
  EXPECT_EQ(r->game_seconds, 0x12C);
  EXPECT_FALSE(r->timeout);
  EXPECT_EQ(r->mode, 3);
  EXPECT_EQ(r->stocks, (std::array<int, 4>{0, 2, -1, -1}));
  EXPECT_TRUE(r->stops_at_game_set);
}

TEST(ReplayInfo, DrawThatStopsAtGameSet)
{
  const auto r = ResultOf({1, HAS_TIME | STOPS, 60, 2, 0, 0, 0xFF, 0xFF});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->kind, ReplayInfo::Result::Kind::Draw);
  EXPECT_TRUE(r->stops_at_game_set);
}

TEST(ReplayInfo, FullFileHasNoMark)
{
  const auto r = ResultOf({0, 1 | HAS_TIME, 60, 2, 1, 0, 0xFF, 0xFF});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->kind, ReplayInfo::Result::Kind::Win);
  EXPECT_FALSE(r->stops_at_game_set);
}

TEST(ReplayInfo, CutShortIsNotAFinishedGame)
{
  const auto r = ResultOf(
      {2, HAS_TIME | ReplayCapture::RESULT_UNFINISHED, 60, 2, 0xFF, 0xFF, 0xFF, 0xFF});
  ASSERT_TRUE(r);
  EXPECT_EQ(r->kind, ReplayInfo::Result::Kind::Void);
  EXPECT_FALSE(r->stops_at_game_set);
}

TEST(ReplayInfo, ReadsTheNumbersAfterTheChecksAndTheSeeds)
{
  for (const bool checks : {false, true})
  {
    for (const bool seeds : {false, true})
    {
      const auto r = ResultOf(WON, Tail(checks, seeds));
      ASSERT_TRUE(r);
      EXPECT_EQ(r->kind, ReplayInfo::Result::Kind::Win);
      EXPECT_EQ(r->stats, STATS) << checks << seeds;
    }
  }
}

TEST(ReplayInfo, NumbersThatAreNotThereAreNotKnown)
{
  std::vector<u8> cut = Tail(true, true);
  cut.pop_back();
  std::vector<u8> older = Tail(true, true);
  older.resize(older.size() - ReplayPlayback::STATS_MAGIC.size() - 1 - ReplayPlayback::STATS_BYTES);
  // The checks' count says more than the file has.
  const std::vector<u8> short_checks{'S', 'S', 'E', 'C', 1, 0xFF, 0xFF, 0, 0};
  for (const std::vector<u8>& tail :
       {std::vector<u8>{}, older, cut, Tail(true, true, 2), short_checks})
  {
    const auto r = ResultOf(WON, tail);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->kind, ReplayInfo::Result::Kind::Win);
    EXPECT_EQ(r->stats, PlayerStats{});
  }
}

TEST(ReplayInfo, AVideosInfoKeepsTheNumbers)
{
  ReplayVideoInfo::VideoInfo video;
  video.match.result = ReplayInfo::Result{};
  video.match.result->kind = ReplayInfo::Result::Kind::Win;
  const std::string without = ReplayVideoInfo::Build(video);
  EXPECT_EQ(without.find("stats"), std::string::npos);
  auto read = ReplayVideoInfo::Parse(without);
  ASSERT_TRUE(read && read->match.result);
  EXPECT_EQ(read->match.result->stats, PlayerStats{});

  video.match.result->stats = STATS;
  const std::string with = ReplayVideoInfo::Build(video);
  EXPECT_NE(with.find(";stats=85,312,-1,-1,3,258,-1,-1"), std::string::npos);
  read = ReplayVideoInfo::Parse(with);
  ASSERT_TRUE(read && read->match.result);
  EXPECT_EQ(read->match.result->stats, STATS);
  // Odd numbers are left out; the rest still reads.
  read = ReplayVideoInfo::Parse(without + ";stats=1,2,x");
  ASSERT_TRUE(read && read->match.result);
  EXPECT_EQ(read->match.result->stats, PlayerStats{});
}

// The number of a stage's picture in the disc's replay list (MenCollReplaySt.NN).
TEST(ReplayInfo, StageFrameOfACustomStageIsTheReplayListsOwnPicture)
{
  // A stage made in the Stage Builder (owner, 2026-12-25: MenCollReplaySt.60).
  EXPECT_EQ(ReplayInfo::CUSTOM_STAGE, 0x35);
  EXPECT_EQ(ReplayInfo::StageFrame(ReplayInfo::CUSTOM_STAGE), 60);
  EXPECT_EQ(ReplayInfo::StageFrame(0x35), ReplayInfo::CUSTOM_STAGE_FRAME);
  // The stages of before keep their numbers.
  EXPECT_EQ(ReplayInfo::StageFrame(0x01), 1);
  EXPECT_EQ(ReplayInfo::StageFrame(0x00), 1);
  EXPECT_EQ(ReplayInfo::StageFrame(0x21), 27);
  EXPECT_EQ(ReplayInfo::StageFrame(0x33), 10);
  EXPECT_EQ(ReplayInfo::StageFrame(0x2E), 59);
  EXPECT_EQ(ReplayInfo::StageFrame(0x0F), 14);
  EXPECT_EQ(ReplayInfo::StageFrame(0x1B), 21);
  // No picture: the menus' and results' ids, the single-player modes (Home-Run Contest 0x34,
  // the rest area 0x36, the waiting room 0x37, Target Test 0x38), and an id nobody knows. The
  // replay list's pictures 61 to 67 are given to no stage id.
  for (const int stage : {0x12, 0x26, 0x27, 0x28, 0x34, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x7F, -1})
    EXPECT_EQ(ReplayInfo::StageFrame(stage), 0) << stage;
  for (int stage = -1; stage < 0x100; ++stage)
  {
    const int frame = ReplayInfo::StageFrame(stage);
    EXPECT_TRUE(frame < 61 || frame > 67) << stage;
  }
}
