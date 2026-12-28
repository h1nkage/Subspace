// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <map>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/Games/Brawl/LadderList.h"
#include "Core/Orca/Games/Brawl/ReplayArt.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"

// The Ladder window's list (GET /v1/ladder of the match server) as LadderList reads it: an older
// server's answer, a newer one's, and answers that are wrong; and which of the disc's small faces
// belongs to a fighter's colour.
namespace
{
using namespace Orca::UX;

std::string Answer(const std::string& more, const std::string& name = R"("Ava")")
{
  return R"({"season":"winter-2026","players":[{"rank":1,"name":)" + name +
         R"(,"elo":1234,"gxe":71.5,"glicko":{"r":1650,"rd":80})" + more + "}]}";
}

std::vector<LadderList::Fighter> MostUsedOf(const std::string& json)
{
  LadderList::List list;
  EXPECT_TRUE(LadderList::Parse(Answer(",\"most_used\":" + json), &list)) << json;
  EXPECT_EQ(list.players.size(), 1u) << json;
  return list.players.empty() ? std::vector<LadderList::Fighter>{} : list.players[0].most_used;
}
}  // namespace

TEST(LadderList, AnOlderServersAnswer)
{
  LadderList::List list;
  ASSERT_TRUE(LadderList::Parse(Answer(R"(,"formerly":["Old","Older"])"), &list));
  EXPECT_EQ(list.season, "winter-2026");
  ASSERT_EQ(list.players.size(), 1u);
  const LadderList::Player& player = list.players[0];
  EXPECT_EQ(player.rank, 1);
  EXPECT_EQ(player.name, "Ava");
  EXPECT_EQ(player.elo, 1234);
  EXPECT_DOUBLE_EQ(player.gxe, 71.5);
  EXPECT_EQ(player.glicko_r, 1650);
  EXPECT_EQ(player.glicko_rd, 80);
  EXPECT_EQ(player.avatar, 0);
  EXPECT_TRUE(player.most_used.empty());
}

TEST(LadderList, TheMostUsedFightersInTheServersOrder)
{
  LadderList::List list;
  ASSERT_TRUE(LadderList::Parse(Answer(R"(,"avatar":22,"most_used":[{"c":7,"colour":3,"games":12},)"
                                       R"({"c":23,"colour":11,"games":4},)"
                                       R"({"c":0,"colour":0,"games":1}])"),
                                &list));
  ASSERT_EQ(list.players.size(), 1u);
  EXPECT_EQ(list.players[0].avatar, 22);
  const auto& used = list.players[0].most_used;
  ASSERT_EQ(used.size(), 3u);
  EXPECT_EQ(used[0].character, 7);
  EXPECT_EQ(used[0].colour, 3);
  EXPECT_EQ(used[0].games, 12);
  EXPECT_EQ(used[1].character, 23);
  EXPECT_EQ(used[1].colour, 11);
  EXPECT_EQ(used[1].games, 4);
  EXPECT_EQ(used[2].character, 0);
  EXPECT_EQ(used[2].games, 1);
}

TEST(LadderList, NoMostUsedIsNoError)
{
  for (const char* json : {"[]", "null", "{}", "3", "\"x\"", "[1,null,\"a\",[]]", "[{}]"})
    EXPECT_TRUE(MostUsedOf(json).empty()) << json;
}

TEST(LadderList, AFighterThatCannotBeShownIsLeftOut)
{
  // No fighter (0x3E, below zero, a part of one, too large), and no games.
  for (const char* json :
       {R"([{"c":62,"colour":0,"games":3}])", R"([{"c":-1,"colour":0,"games":3}])",
        R"([{"c":1.5,"colour":0,"games":3}])", R"([{"c":1e30,"colour":0,"games":3}])",
        R"([{"c":"1","colour":0,"games":3}])", R"([{"colour":0,"games":3}])",
        R"([{"c":1,"colour":0,"games":0}])", R"([{"c":1,"colour":0}])"})
  {
    EXPECT_TRUE(MostUsedOf(json).empty()) << json;
  }
  // The others of the row stay.
  const auto used = MostUsedOf(R"([{"c":62,"colour":0,"games":3},{"c":1,"colour":2,"games":2}])");
  ASSERT_EQ(used.size(), 1u);
  EXPECT_EQ(used[0].character, 1);
}

TEST(LadderList, AColourThatIsNotKnownIsThePlainOne)
{
  for (const char* colour : {"null", "-1", "1.5", "256", "\"2\"", "1e30"})
  {
    const auto used =
        MostUsedOf(std::string(R"([{"c":1,"games":2,"colour":)") + colour + "}]");
    ASSERT_EQ(used.size(), 1u) << colour;
    EXPECT_EQ(used[0].colour, 0) << colour;
  }
  const auto used = MostUsedOf(R"([{"c":1,"games":2}])");
  ASSERT_EQ(used.size(), 1u);
  EXPECT_EQ(used[0].colour, 0);
}

TEST(LadderList, MoreThanThreeAreCut)
{
  const auto used = MostUsedOf(R"([{"c":0,"games":9},{"c":1,"games":8},{"c":2,"games":7},)"
                               R"({"c":3,"games":6}])");
  ASSERT_EQ(used.size(), LadderList::MOST_USED);
  EXPECT_EQ(used[2].character, 2);
}

TEST(LadderList, WhatIsNoList)
{
  LadderList::List list;
  list.season = "kept";
  for (const char* body : {"", "no", "[]", "3", "{"})
    EXPECT_FALSE(LadderList::Parse(body, &list)) << body;
  EXPECT_EQ(list.season, "kept");
  // An answer without players is an empty ladder.
  ASSERT_TRUE(LadderList::Parse("{}", &list));
  EXPECT_TRUE(list.season.empty());
  EXPECT_TRUE(list.players.empty());
  // A row without a name is left out.
  ASSERT_TRUE(LadderList::Parse(Answer("", "7"), &list));
  EXPECT_TRUE(list.players.empty());
}

TEST(LadderList, ColoursStayWithTheirFighter)
{
  // The icon numbers with another count than six.
  const std::map<int, int> other{{7, 4},  {27, 5}, {28, 5}, {29, 5}, {30, 5},
                                 {32, 5}, {36, 5}, {37, 12}, {46, 5}};
  int fighters = 0;
  for (int character = 0; character < 0x40; ++character)
  {
    if (ReplayInfo::CharacterName(character).empty())
      continue;
    ++fighters;
    const int icon = ReplayInfo::IconNumber(character);
    const auto it = other.find(icon);
    const int costumes = it != other.end() ? it->second : 6;
    EXPECT_EQ(ReplayInfo::CostumeCount(icon), costumes) << character;
    const int first = icon * 10 + 1;
    for (int colour = -2; colour < 20; ++colour)
    {
      const bool has = colour >= 0 && colour < costumes;
      EXPECT_EQ(ReplayArt::StockPictureNumber(icon, colour), has ? first + colour : first)
          << character << " in colour " << colour;
    }
  }
  EXPECT_GE(fighters, 39);
  // Wario's twelve go past the next ten: 371 to 382, and no further.
  EXPECT_EQ(ReplayArt::StockPictureNumber(37, 11), 382);
  EXPECT_EQ(ReplayArt::StockPictureNumber(37, 12), 371);
}

TEST(LadderList, ThreeFacesFillTheColumn)
{
  EXPECT_EQ(LadderList::MOST_USED_WIDTH, 120);
  EXPECT_EQ(LadderList::StockLeft(0), 8);
  EXPECT_EQ(LadderList::StockLeft(1), 44);
  EXPECT_EQ(LadderList::StockLeft(2), 80);
  // The table's line at the cell's right edge takes one of the 120: the last face stays clear of it.
  EXPECT_LE(LadderList::StockLeft(2) + LadderList::STOCK_SIDE, 119);
}

TEST(LadderList, NamesWithoutPicturesStayInTheirRow)
{
  // The Ladder window's row: 57, one of it the table's line. Letters of 16 are Windows' usual ones.
  const LadderList::NameLines three = LadderList::PlaceNames(56, 16, 3);
  EXPECT_EQ(three.top, 4);
  EXPECT_EQ(three.height, 16);
  const LadderList::NameLines one = LadderList::PlaceNames(56, 16, 1);
  EXPECT_EQ(one.top, 20);
  EXPECT_EQ(one.height, 16);
  // Larger letters than three lines have room for.
  EXPECT_EQ(LadderList::PlaceNames(56, 24, 3).height, 18);
  for (int cell = 1; cell <= 80; ++cell)
  {
    for (int letters = 1; letters <= 60; ++letters)
    {
      for (int count = 1; count <= 3; ++count)
      {
        const LadderList::NameLines lines = LadderList::PlaceNames(cell, letters, count);
        EXPECT_GE(lines.top, 0);
        EXPECT_LE(lines.height, letters);
        EXPECT_LE(lines.top + count * lines.height, cell);
      }
    }
  }
  EXPECT_EQ(LadderList::PlaceNames(56, 16, 0).height, 0);
  EXPECT_EQ(LadderList::PlaceNames(0, 16, 3).height, 0);
}

TEST(LadderList, FightersHaveNamesToShow)
{
  EXPECT_EQ(ReplayInfo::FighterName(0x00), "Mario");
  EXPECT_EQ(ReplayInfo::FighterName(0x01), "Donkey Kong");
  EXPECT_EQ(ReplayInfo::FighterName(0x04), "Zero Suit Samus");
  EXPECT_EQ(ReplayInfo::FighterName(0x14), "Mr. Game & Watch");
  EXPECT_EQ(ReplayInfo::FighterName(0x26), "R.O.B.");
  for (const int pokemon : {0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22})
    EXPECT_EQ(ReplayInfo::FighterName(pokemon), "Pokemon Trainer") << pokemon;
  for (int character = -1; character < 0x50; ++character)
  {
    EXPECT_EQ(ReplayInfo::FighterName(character).empty(),
              ReplayInfo::CharacterName(character).empty())
        << character;
  }
}
