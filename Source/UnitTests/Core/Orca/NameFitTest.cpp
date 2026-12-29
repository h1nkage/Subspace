// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/NameFit.h"

// The players of a Spectate row or a Replays cell stand in ONE line at any width (owner,
// 2026-12-25): names are cut with dots, the longest first; nobody goes under one letter and the
// dots, and nobody under the portrait.

namespace
{
using Orca::NameFit::LettersKept;
using Orca::NameFit::Share;

// Letters 10 wide, the three dots 12, a portrait 64: the numbers of a made-up font.
constexpr int LETTER = 10;
constexpr int DOTS = 12;
constexpr int FACE = 64;

int Whole(int letters)
{
  return std::max(FACE, letters * LETTER);
}

// One letter and the dots, or the whole name where that is narrower; never under the portrait.
int Least(int letters)
{
  return std::max(FACE, std::min(letters * LETTER, LETTER + DOTS));
}

struct Line
{
  std::vector<int> wanted;
  std::vector<int> least;
};

Line Players(const std::vector<int>& letters)
{
  Line line;
  for (const int count : letters)
  {
    line.wanted.push_back(Whole(count));
    line.least.push_back(Least(count));
  }
  return line;
}

int Sum(const std::vector<int>& widths)
{
  return std::accumulate(widths.begin(), widths.end(), 0);
}

// What is written of a name of `letters` letters in `room`.
std::string Written(int letters, int room)
{
  const std::string name(static_cast<size_t>(letters), 'n');
  if (letters * LETTER <= room)
    return name;
  const int kept =
      LettersKept(letters, room, [](int count) { return count * LETTER + DOTS; });
  return name.substr(0, static_cast<size_t>(kept)) + "...";
}
}  // namespace

TEST(OrcaNameFit, EverythingFitsNothingIsCut)
{
  const Line two = Players({20, 20});
  EXPECT_EQ(Share(two.wanted, two.least, 400), two.wanted);
  EXPECT_EQ(Share(two.wanted, two.least, 4000), two.wanted);
  const Line four = Players({20, 20, 20, 20});
  EXPECT_EQ(Share(four.wanted, four.least, 800), four.wanted);
  EXPECT_TRUE(Share({}, {}, 100).empty());
}

TEST(OrcaNameFit, TwoPlayersTheLongerNameIsCutFirst)
{
  // 20 letters and 5 letters in 220: the short name (and its portrait's 64) stays whole.
  const Line line = Players({20, 5});
  const std::vector<int> widths = Share(line.wanted, line.least, 220);
  EXPECT_EQ(widths[1], 64);
  EXPECT_EQ(widths[0], 156);
  EXPECT_EQ(Sum(widths), 220);
  // Narrower still: both are cut to one width before either goes under it.
  const Line both = Players({20, 12});
  const std::vector<int> narrow = Share(both.wanted, both.least, 180);
  EXPECT_EQ(narrow, (std::vector<int>{90, 90}));
}

TEST(OrcaNameFit, ThreePlayersShortNamesStayWhole)
{
  // 20, 8 and 3 letters. The line is exactly as wide as its room.
  const Line line = Players({20, 8, 3});
  for (const int room : {343, 300, 250, 230, 209, 200, 193})
  {
    const std::vector<int> widths = Share(line.wanted, line.least, room);
    EXPECT_EQ(Sum(widths), room) << room;
    // The name of 3 letters is under its portrait: never narrower than that.
    EXPECT_EQ(widths[2], 64) << room;
    // The 8 letters stay whole while the 20 are still wider than they are.
    if (widths[0] > 80)
    {
      EXPECT_EQ(widths[1], 80) << room;
    }
    EXPECT_GE(widths[0], widths[1]) << room;
    for (size_t i = 0; i < widths.size(); ++i)
    {
      EXPECT_GE(widths[i], line.least[i]) << room;
      EXPECT_LE(widths[i], line.wanted[i]) << room;
    }
  }
}

TEST(OrcaNameFit, FourPlayersWithTheLongestNamesAtAnyWidth)
{
  // Four names of 20 letters: whole at 800; cut alike below it; at the portraits' width and
  // under it every one keeps the portrait (the line is then wider than its room, nothing is
  // dropped).
  const Line line = Players({20, 20, 20, 20});
  for (int room = 900; room >= 0; room -= 7)
  {
    const std::vector<int> widths = Share(line.wanted, line.least, room);
    ASSERT_EQ(widths.size(), 4u);
    int widest = 0, narrowest = 1000;
    for (size_t i = 0; i < widths.size(); ++i)
    {
      EXPECT_GE(widths[i], FACE) << room;
      EXPECT_LE(widths[i], 200) << room;
      widest = std::max(widest, widths[i]);
      narrowest = std::min(narrowest, widths[i]);
    }
    // Alike, to the pixel that cannot be shared.
    EXPECT_LE(widest - narrowest, 1) << room;
    const int expected = room >= 800 ? 800 : room >= 4 * FACE ? room : 4 * FACE;
    EXPECT_EQ(Sum(widths), expected) << room;
  }
}

TEST(OrcaNameFit, FourPlayersOfMixedLengths)
{
  // 20, 20, 6 and 2 letters in 330: the two long ones give way, the others keep theirs.
  const Line line = Players({20, 20, 6, 2});
  const std::vector<int> widths = Share(line.wanted, line.least, 330);
  EXPECT_EQ(widths, (std::vector<int>{101, 101, 64, 64}));
  // A width that cannot be shared evenly: the pixel left goes to the first cut one.
  const std::vector<int> odd = Share(line.wanted, line.least, 331);
  EXPECT_EQ(odd, (std::vector<int>{102, 101, 64, 64}));
}

TEST(OrcaNameFit, WithoutPortraitsANameKeepsOneLetterAndTheDots)
{
  // No portraits: the least is one letter and the dots (22), or the whole name where that is
  // narrower (a name of 2 letters: 20).
  const std::vector<int> wanted{200, 200, 20};
  const std::vector<int> least{22, 22, 20};
  EXPECT_EQ(Share(wanted, least, 100), (std::vector<int>{40, 40, 20}));
  EXPECT_EQ(Share(wanted, least, 64), (std::vector<int>{22, 22, 20}));
  // Even narrower: the leasts, and the line is wider than its room.
  EXPECT_EQ(Share(wanted, least, 10), (std::vector<int>{22, 22, 20}));
  EXPECT_EQ(Share(wanted, least, -50), (std::vector<int>{22, 22, 20}));
  // A least over what is wanted counts as what is wanted.
  EXPECT_EQ(Share({30, 30}, {99, 99}, 10), (std::vector<int>{30, 30}));
}

// The space between players follows the row's width (owner, 2026-12-25): it grows with the room
// that is left once every name is whole, up to GAP_MOST a gap, and is the smallest gap again when
// names have to be cut. 32: "vs." and the room around it in the made-up font; 10: team mates.
TEST(OrcaNameFit, GapsHaveTheirLeastWhenNothingIsSpare)
{
  using Orca::NameFit::Gaps;
  EXPECT_EQ(Orca::NameFit::GAP_MOST, 128);
  EXPECT_EQ(Gaps({32, 32, 32}, 0), (std::vector<int>{32, 32, 32}));
  EXPECT_EQ(Gaps({32, 32, 32}, -40), (std::vector<int>{32, 32, 32}));
  EXPECT_EQ(Gaps({32, 10, 32}, 0), (std::vector<int>{32, 10, 32}));
  EXPECT_TRUE(Gaps({}, 500).empty());
  // A negative least counts as none.
  EXPECT_EQ(Gaps({-5}, 0), (std::vector<int>{0}));
}

TEST(OrcaNameFit, GapsGrowAlikeWithTheSpareRoomUpToTheirMost)
{
  using Orca::NameFit::Gaps;
  // One gap (two players): pixel for pixel, then no further than 128.
  EXPECT_EQ(Gaps({32}, 1), (std::vector<int>{33}));
  EXPECT_EQ(Gaps({32}, 20), (std::vector<int>{52}));
  EXPECT_EQ(Gaps({32}, 96), (std::vector<int>{128}));
  EXPECT_EQ(Gaps({32}, 5000), (std::vector<int>{128}));
  // Three gaps (four players): the same growth each; pixels that cannot be shared go to the
  // first gaps.
  EXPECT_EQ(Gaps({32, 32, 32}, 30), (std::vector<int>{42, 42, 42}));
  EXPECT_EQ(Gaps({32, 32, 32}, 31), (std::vector<int>{43, 42, 42}));
  EXPECT_EQ(Gaps({32, 32, 32}, 32), (std::vector<int>{43, 43, 42}));
  EXPECT_EQ(Gaps({32, 32, 32}, 288), (std::vector<int>{128, 128, 128}));
  EXPECT_EQ(Gaps({32, 32, 32}, 289), (std::vector<int>{128, 128, 128}));
  // Another limit than the usual one.
  EXPECT_EQ(Gaps({32, 32}, 1000, 40), (std::vector<int>{40, 40}));
  // A gap that is at its most already stays; one over it is not made smaller.
  EXPECT_EQ(Gaps({128, 32}, 10), (std::vector<int>{128, 42}));
  EXPECT_EQ(Gaps({140, 32}, 200), (std::vector<int>{140, 128}));
}

TEST(OrcaNameFit, TeamMatesGapGrowsBesideTheVersusGap)
{
  using Orca::NameFit::Gaps;
  // Two against two: a team gap (10), "vs." (32), a team gap. They grow by the same amount until
  // "vs." is at 128; the team gaps then go on to 128 too.
  EXPECT_EQ(Gaps({10, 32, 10}, 30), (std::vector<int>{20, 42, 20}));
  EXPECT_EQ(Gaps({10, 32, 10}, 288), (std::vector<int>{106, 128, 106}));
  EXPECT_EQ(Gaps({10, 32, 10}, 292), (std::vector<int>{108, 128, 108}));
  EXPECT_EQ(Gaps({10, 32, 10}, 293), (std::vector<int>{109, 128, 108}));
  EXPECT_EQ(Gaps({10, 32, 10}, 332), (std::vector<int>{128, 128, 128}));
  EXPECT_EQ(Gaps({10, 32, 10}, 9999), (std::vector<int>{128, 128, 128}));
}

TEST(OrcaNameFit, ALineAtEveryWidthNamesFirstThenGapsNeverWiderThanItsRoom)
{
  using Orca::NameFit::Gaps;
  // Four names of 12 letters (120 each) with "vs." between them, from far too narrow to very
  // wide: names are cut while the gaps have their least; once the names are whole the gaps grow;
  // at 128 each they stop. The line is never wider than its room unless even the portraits do not
  // fit.
  const Line line = Players({12, 12, 12, 12});
  const std::vector<int> least_gaps{32, 32, 32};
  const int all_least = 96;
  int gap_before = 32;
  for (int room = 200; room <= 1400; room += 3)
  {
    const std::vector<int> widths = Share(line.wanted, line.least, room - all_least);
    const std::vector<int> gaps = Gaps(least_gaps, room - all_least - Sum(widths));
    const int names = Sum(widths);
    const int between = Sum(gaps);
    if (room >= 4 * FACE + all_least)
    {
      EXPECT_LE(names + between, room) << room;
    }
    if (names < 480)
    {
      // A name is cut: no gap is wider than its least.
      EXPECT_EQ(gaps, least_gaps) << room;
    }
    for (const int gap : gaps)
    {
      EXPECT_GE(gap, 32) << room;
      EXPECT_LE(gap, 128) << room;
    }
    // Wider room never makes a gap narrower.
    EXPECT_GE(gaps[0], gap_before) << room;
    gap_before = gaps[0];
    if (room >= 480 + 3 * 128)
    {
      EXPECT_EQ(gaps, (std::vector<int>{128, 128, 128})) << room;
    }
    else if (room >= 480 + all_least)
    {
      // Between the two: the line is exactly as wide as its room.
      EXPECT_EQ(names + between, room) << room;
    }
  }
}

// The Replays list (owner, 2026-12-28: "always leave room for the stock icons ... so that way all
// columns always stay aligned"): one set of columns for all rows.
TEST(OrcaNameFit, TheRowsOfAListShareTheirColumns)
{
  using Orca::NameFit::Columns;
  using Orca::NameFit::Together;
  constexpr int GAP = 30;
  // A 2v2 row, the same with other names, and a 1v1 row.
  const std::vector<std::vector<int>> wanted{{70, 90, 130, 80}, {64, 64, 64, 100}, {64, 84}};
  const std::vector<std::vector<int>> least{{64, 64, 64, 64}, {64, 64, 64, 64}, {64, 64}};
  // Whole and short notes: a winner's with a percent and stocks, or a loser's.
  const std::vector<std::vector<std::vector<int>>> forms{
      {{90, 90, 170, 160}, {180, 150, 80, 80}, {0, 40}},
      {{20, 20, 100, 90}, {110, 80, 10, 10}, {0, 40}}};
  const std::vector<int> reserved{180, 110};

  // Room for everything: every column has the reserve, and the gaps are at their most.
  Columns columns = Together(wanted, least, forms, reserved, GAP, 2000);
  EXPECT_EQ(columns.form, 0);
  EXPECT_EQ(columns.widths, (std::vector<int>{180, 180, 180, 180}));
  EXPECT_EQ(columns.gaps, (std::vector<int>{128, 128, 128}));

  // Who has stocks, a percent or none of them moves nothing.
  const std::vector<std::vector<std::vector<int>>> none{{{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0}},
                                                        {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0}}};
  for (int room = 100; room <= 1200; ++room)
  {
    const Columns with = Together(wanted, least, forms, reserved, GAP, room);
    const Columns without = Together(wanted, least, none, reserved, GAP, room);
    ASSERT_EQ(with.widths, without.widths) << room;
    ASSERT_EQ(with.gaps, without.gaps) << room;
    ASSERT_EQ(with.form, without.form) << room;
    const int used = std::accumulate(with.widths.begin(), with.widths.end(), 0) +
                     std::accumulate(with.gaps.begin(), with.gaps.end(), 0);
    if (room >= 4 * 64 + 3 * GAP)
      ASSERT_LE(used, room) << room;
    // Whole, then short, then none; a text is shown only where no name is cut.
    ASSERT_EQ(with.form, room >= 4 * 180 + 3 * GAP      ? 0 :
                         room >= 110 + 110 + 130 + 110 + 3 * GAP ? 1 :
                                                                    -1)
        << room;
    if (with.form >= 0)
    {
      for (const std::vector<int>& row : wanted)
      {
        for (std::size_t i = 0; i < row.size(); ++i)
          ASSERT_GE(with.widths[i], row[i]) << room;
      }
    }
  }

  // A name wider than the reserve widens its column, for every row.
  columns = Together({{64, 250}, {64, 64}}, {{64, 64}, {64, 64}}, {}, {}, GAP, 2000);
  EXPECT_EQ(columns.widths, (std::vector<int>{64, 250}));
  EXPECT_EQ(columns.form, -1);
  columns = Together({{64, 250}, {64, 64}}, {{64, 64}, {64, 64}}, {{{0, 0}, {0, 0}}}, {180}, GAP,
                     2000);
  EXPECT_EQ(columns.widths, (std::vector<int>{180, 250}));

  // No rows, or rows without players: no columns.
  EXPECT_TRUE(Together({}, {}, {}, {}, GAP, 500).widths.empty());
  EXPECT_TRUE(Together({{}}, {{}}, {{{}}}, {180}, GAP, 500).widths.empty());
}

TEST(OrcaNameFit, ACutNameKeepsItsFirstLettersAndNeverFewerThanOne)
{
  // The owner's example: "verylongname01234567" (20 letters) becomes "verylong..." where 8
  // letters and the dots fit.
  EXPECT_EQ(Written(20, 200), std::string(20, 'n'));
  EXPECT_EQ(Written(20, 199), std::string(18, 'n') + "...");
  EXPECT_EQ(Written(20, 92), std::string(8, 'n') + "...");
  EXPECT_EQ(Written(20, 91), std::string(7, 'n') + "...");
  EXPECT_EQ(Written(20, 22), "n...");
  // No room at all: one letter and the dots, never the dots alone.
  EXPECT_EQ(Written(20, 5), "n...");
  EXPECT_EQ(Written(20, 0), "n...");
  // A cut name never keeps all its letters before the dots.
  EXPECT_EQ(Written(3, 29), "n...");
  EXPECT_EQ(LettersKept(2, 1000, [](int count) { return count * LETTER + DOTS; }), 1);
  EXPECT_EQ(LettersKept(1, 0, [](int count) { return count * LETTER + DOTS; }), 1);
}
