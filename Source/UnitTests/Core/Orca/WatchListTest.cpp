// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Orca/WatchList.h"

// The Spectate window's list (GET /v1/watch of the match server) as Orca::WatchList reads it:
// an older server's answer, a newer one's, answers that are wrong in every key, and the search,
// the filter, the sorts and the running clock.
namespace
{
using namespace Orca::WatchList;

// The records this build plays, as the window passes them (ReplayCapture::PLAYBACK_COMPAT and
// PLAYBACK_COMPAT_MIN). Made-up values here, so that all three answers of Playable can be met.
constexpr int COMPAT_NOW = 5;
constexpr int COMPAT_MIN = 3;

// One row of the list. `more` is put after the keys every server sends: ",\"key\":value".
struct Row
{
  std::string id = "g1";
  std::string mode = "casual";
  bool tournament = false;
  // JSON, not a name.
  std::string players = R"(["Ava","Ben"])";
  std::string state = "live";
  int game = 1;
  int seconds = 75;
  int watchers = 2;
  int compat = 5;
  bool disputed = false;
  std::string more;
};

std::string RowJson(const Row& row)
{
  return "{\"id\":\"" + row.id + "\",\"mode\":\"" + row.mode +
         "\",\"tournament\":" + (row.tournament ? "true" : "false") + ",\"players\":" +
         row.players + ",\"state\":\"" + row.state + "\",\"game\":" + std::to_string(row.game) +
         ",\"seconds\":" + std::to_string(row.seconds) +
         ",\"watchers\":" + std::to_string(row.watchers) +
         ",\"compat\":" + std::to_string(row.compat) + ",\"disputed\":" +
         (row.disputed ? "true" : "false") + row.more + "}";
}

// The whole answer, with the keys the server puts beside the rows.
std::string Body(const std::vector<std::string>& rows, bool full = false)
{
  std::string body = std::string("{\"v\":1,\"full\":") + (full ? "true" : "false") +
                     ",\"watching\":4,\"limit\":300,\"games\":[";
  for (size_t i = 0; i < rows.size(); ++i)
  {
    if (i != 0)
      body += ',';
    body += rows[i];
  }
  return body + "]}";
}

std::string Body(const Row& row)
{
  return Body(std::vector<std::string>{RowJson(row)});
}

// One row with `more` added to it.
std::string BodyWith(const std::string& more)
{
  Row row;
  row.more = more;
  return Body(row);
}

List Read(const std::string& body)
{
  List list;
  EXPECT_TRUE(Parse(body, COMPAT_NOW, COMPAT_MIN, &list)) << body.substr(0, 300);
  return list;
}

// The only row of an answer; an empty game (and a failed check) when there is not exactly one.
Game OnlyRow(const std::string& body)
{
  const List list = Read(body);
  EXPECT_EQ(list.games.size(), 1u) << body.substr(0, 300);
  return list.games.size() == 1 ? list.games[0] : Game{};
}

// "The server did not say": nothing to draw a portrait from.
bool NoFighters(const Game& game)
{
  return game.fighters.empty() ||
         std::all_of(game.fighters.begin(), game.fighters.end(), [](int f) { return f == -1; });
}

bool NoScore(const Game& game)
{
  return game.score[0] < 0 && game.score[1] < 0 && game.best_of == 0;
}

// The keys every server sends, as Row's defaults have them.
void ExpectOldKeysOfDefaultRow(const Game& game, const std::string& why)
{
  EXPECT_EQ(game.id, "g1") << why;
  EXPECT_EQ(game.mode, "casual") << why;
  EXPECT_EQ(game.kind, Kind::Casual) << why;
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava", "Ben"})) << why;
  EXPECT_EQ(game.state, "live") << why;
  EXPECT_TRUE(game.live) << why;
  EXPECT_EQ(game.game, 1) << why;
  EXPECT_EQ(game.seconds, 75) << why;
  EXPECT_EQ(game.watchers, 2) << why;
  EXPECT_EQ(game.compat, 5) << why;
  EXPECT_FALSE(game.disputed) << why;
  EXPECT_EQ(game.playable, Playable::Yes) << why;
}

std::vector<std::string> IdsOf(const List& list, const std::vector<size_t>& order)
{
  std::vector<std::string> ids;
  for (const size_t at : order)
  {
    EXPECT_LT(at, list.games.size());
    if (at < list.games.size())
      ids.push_back(list.games[at].id);
  }
  return ids;
}

std::vector<std::string> Shown(const List& list, const Filter& filter, Sort sort,
                               s64 elapsed_ms = 0)
{
  return IdsOf(list, Order(list, filter, sort, elapsed_ms));
}

using Ids = std::vector<std::string>;

// Nine games in the order a server sends them: running games first, the newest first, then the
// rooms between two games.
List NineGames()
{
  struct Spec
  {
    const char* id;
    const char* mode;
    bool tournament;
    const char* players;
    const char* state;
    int seconds;
    int watchers;
  };
  const Spec specs[] = {
      {"g01", "casual", false, R"(["Ava","Ben"])", "live", 12, 0},
      {"g02", "ranked", false, R"(["Cleo","Dax"])", "live", 95, 7},
      {"g03", "ranked", true, R"(["Eli","Fay"])", "live", 240, 31},
      {"g04", "casual", false, R"(["Gus","Hana","Ivo","Jun"])", "live", 301, 3},
      {"g05", "friends", false, R"(["Moe","Nia","Oto"])", "live", 620, 1},
      {"g06", "casual", false, R"(["Pia","Quin"])", "live", 700, 0},
      {"g07", "ranked", false, R"(["Kit","Lia"])", "live", 3590, 7},
      {"g08", "ranked", false, R"(["Rex","Sol"])", "between", 8, 2},
      {"g09", "casual", false, R"(["Tess","Umi"])", "between", 8, 0},
  };
  std::vector<std::string> rows;
  for (const Spec& spec : specs)
  {
    Row row;
    row.id = spec.id;
    row.mode = spec.mode;
    row.tournament = spec.tournament;
    row.players = spec.players;
    row.state = spec.state;
    row.seconds = spec.seconds;
    row.watchers = spec.watchers;
    rows.push_back(RowJson(row));
  }
  return Read(Body(rows));
}

// ---------------------------------------------------------------------------------------------
// Reading the answer
// ---------------------------------------------------------------------------------------------

// The live server of today (2026-12-24) sends exactly these keys. The row must be listed whole,
// and everything a newer server adds must read as "not said".
TEST(OrcaWatchList, OldServerAnswerIsListedWithoutTheNewerKeys)
{
  const std::string body =
      R"({"v": 1, "full": false, "watching": 3, "limit": 300, "games": [)"
      R"({"id": "Ab3dEf9hJk", "mode": "ranked", "tournament": false, "players": ["Ava", "Ben"],)"
      R"( "state": "live", "game": 2, "seconds": 125, "watchers": 3, "compat": 5,)"
      R"( "disputed": false},)"
      R"({"id": "Zz9", "mode": "friends", "tournament": false, "players": ["Cleo", "Dax"],)"
      R"( "state": "between", "game": 0, "seconds": 9, "watchers": 0, "compat": 0,)"
      R"( "disputed": false}], "more": true})";
  const List list = Read(body);
  EXPECT_FALSE(list.full);
  ASSERT_EQ(list.games.size(), 2u);

  const Game& first = list.games[0];
  EXPECT_EQ(first.id, "Ab3dEf9hJk");
  EXPECT_EQ(first.mode, "ranked");
  EXPECT_EQ(first.kind, Kind::Ranked);
  EXPECT_EQ(first.players, (std::vector<std::string>{"Ava", "Ben"}));
  EXPECT_EQ(first.state, "live");
  EXPECT_TRUE(first.live);
  EXPECT_EQ(first.game, 2);
  EXPECT_EQ(first.seconds, 125);
  EXPECT_EQ(first.watchers, 3);
  EXPECT_EQ(first.compat, 5);
  EXPECT_FALSE(first.disputed);
  EXPECT_EQ(first.playable, Playable::Yes);
  EXPECT_TRUE(first.fighters.empty());
  EXPECT_EQ(first.stage, -1);
  EXPECT_EQ(first.score[0], -1);
  EXPECT_EQ(first.score[1], -1);
  EXPECT_EQ(first.best_of, 0);

  const Game& second = list.games[1];
  EXPECT_EQ(second.id, "Zz9");
  EXPECT_EQ(second.kind, Kind::Friends);
  EXPECT_EQ(second.state, "between");
  EXPECT_FALSE(second.live);
  EXPECT_EQ(second.game, 0);
  EXPECT_EQ(second.seconds, 9);
  EXPECT_EQ(second.watchers, 0);
  // 0: a build too old to say. It is played.
  EXPECT_EQ(second.compat, 0);
  EXPECT_EQ(second.playable, Playable::Yes);
  EXPECT_TRUE(second.fighters.empty());
  EXPECT_EQ(second.stage, -1);
  EXPECT_TRUE(NoScore(second));
}

TEST(OrcaWatchList, NewServerAnswerGivesFightersStageAndScore)
{
  Row row;
  row.mode = "ranked";
  row.more = R"(,"fighters":[33,13],"stage":25,"score":[1,0],"best_of":3)";
  const Game game = OnlyRow(Body(row));
  EXPECT_EQ(game.kind, Kind::Ranked);
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava", "Ben"}));
  EXPECT_EQ(game.fighters, (std::vector<int>{33, 13}));
  EXPECT_EQ(game.stage, 25);
  EXPECT_EQ(StageName(game.stage), "Castle Siege");
  EXPECT_EQ(game.score[0], 1);
  EXPECT_EQ(game.score[1], 0);
  EXPECT_EQ(game.best_of, 3);
  // The keys it always had are read as before.
  EXPECT_TRUE(game.live);
  EXPECT_EQ(game.seconds, 75);
  EXPECT_EQ(game.watchers, 2);
}

// The server leaves each newer key out when it does not know it: any of them may come alone.
TEST(OrcaWatchList, EachNewerKeyMayComeAlone)
{
  Game game = OnlyRow(BodyWith(R"(,"fighters":[0,61])"));
  EXPECT_EQ(game.fighters, (std::vector<int>{0, 61}));
  EXPECT_EQ(game.stage, -1);
  EXPECT_TRUE(NoScore(game));

  game = OnlyRow(BodyWith(R"(,"stage":0)"));
  EXPECT_EQ(game.stage, 0);
  EXPECT_TRUE(game.fighters.empty());
  EXPECT_TRUE(NoScore(game));

  game = OnlyRow(BodyWith(R"(,"stage":65535)"));
  EXPECT_EQ(game.stage, 65535);

  game = OnlyRow(BodyWith(R"(,"score":[0,9],"best_of":3)"));
  EXPECT_EQ(game.score[0], 0);
  EXPECT_EQ(game.score[1], 9);
  EXPECT_EQ(game.best_of, 3);
  EXPECT_TRUE(game.fighters.empty());
  EXPECT_EQ(game.stage, -1);
}

// -1: the server knows the seat but not its fighter.
TEST(OrcaWatchList, AFighterMayBeUnknown)
{
  const Game game = OnlyRow(BodyWith(R"(,"fighters":[-1,5])"));
  EXPECT_EQ(game.fighters, (std::vector<int>{-1, 5}));
}

TEST(OrcaWatchList, WhatIsNotAListIsRefusedAndLeavesTheOldListAlone)
{
  const char* const bodies[] = {
      "",
      " ",
      "garbage",
      "<html><body>502 Bad Gateway</body></html>",
      "null",
      "true",
      "7",
      "\"games\"",
      "[]",
      R"([{"id":"g1"}])",
      "{}",
      R"({"v":1,"full":false})",
      R"({"games":null})",
      R"({"games":{}})",
      R"({"games":"g1"})",
      R"({"games":3})",
      R"({"games":true})",
      // Cut off in the middle.
      R"({"v":1,"full":false,"games":[{"id":"g1","mode":"casu)",
      R"({"v":1,"games":[)",
  };
  for (const char* const body : bodies)
  {
    List list;
    list.full = true;
    list.games.resize(1);
    list.games[0].id = "kept";
    EXPECT_FALSE(Parse(body, COMPAT_NOW, COMPAT_MIN, &list)) << body;
    EXPECT_TRUE(list.full) << body;
    ASSERT_EQ(list.games.size(), 1u) << body;
    EXPECT_EQ(list.games[0].id, "kept") << body;
  }
  // Bytes that are no text at all.
  std::string bytes;
  for (int i = 0; i < 4096; ++i)
    bytes.push_back(static_cast<char>((i * 37 + 11) & 0xFF));
  List list;
  EXPECT_FALSE(Parse(bytes, COMPAT_NOW, COMPAT_MIN, &list));
  EXPECT_TRUE(list.games.empty());
}

TEST(OrcaWatchList, NoGamesIsAnEmptyList)
{
  List list;
  list.games.resize(3);
  ASSERT_TRUE(Parse(R"({"v":1,"full":false,"watching":0,"limit":300,"games":[]})", COMPAT_NOW,
                    COMPAT_MIN, &list));
  EXPECT_TRUE(list.games.empty());
  EXPECT_FALSE(list.full);
  // The least an answer needs.
  ASSERT_TRUE(Parse(R"({"games":[]})", COMPAT_NOW, COMPAT_MIN, &list));
  EXPECT_TRUE(list.games.empty());
  EXPECT_FALSE(list.full);
  EXPECT_TRUE(Order(list, Filter{}, Sort::Time, 5000).empty());
}

TEST(OrcaWatchList, FullIsReadOnlyFromARealYes)
{
  EXPECT_TRUE(Read(Body(std::vector<std::string>{RowJson(Row{})}, true)).full);
  EXPECT_FALSE(Read(Body(std::vector<std::string>{RowJson(Row{})}, false)).full);
  // With games or without.
  EXPECT_TRUE(Read(R"({"full":true,"games":[]})").full);
  for (const char* const value : {"\"true\"", "1", "null", "[]", "{}", "\"yes\""})
  {
    const std::string body = std::string("{\"full\":") + value + ",\"games\":[]}";
    EXPECT_FALSE(Read(body).full) << body;
  }
}

// The id goes into a request and into the watcher's environment: letters and digits, 32 at most.
TEST(OrcaWatchList, RowsWithoutAUsableIdAreLeftOut)
{
  const std::string good32(32, 'a');
  const std::string long33(33, 'a');
  Row good;
  good.id = "Good1";
  Row longest;
  longest.id = good32;
  const std::vector<std::string> rows = {
      R"({"mode":"casual","players":["No","Id"],"state":"live"})",
      R"({"id":7,"players":["Number","Id"]})",
      R"({"id":null,"players":["Null","Id"]})",
      R"({"id":["g1"],"players":["List","Id"]})",
      R"({"id":"","players":["Empty","Id"]})",
      R"({"id":")" + long33 + R"(","players":["Long","Id"]})",
      R"({"id":"a-b","players":["Dash","Id"]})",
      R"({"id":"a b","players":["Space","Id"]})",
      R"({"id":"a_b","players":["Underscore","Id"]})",
      R"({"id":"../x","players":["Path","Id"]})",
      R"({"id":"a&b=c","players":["Query","Id"]})",
      R"({"id":"a\nb","players":["Line","Id"]})",
      R"({"id":"g%31","players":["Percent","Id"]})",
      R"({"id":"g\u00e9","players":["Accent","Id"]})",
      "7",
      "\"g1\"",
      "null",
      "true",
      "[]",
      R"(["g1"])",
      RowJson(good),
      RowJson(longest),
  };
  const List list = Read(Body(rows));
  ASSERT_EQ(list.games.size(), 2u);
  EXPECT_EQ(list.games[0].id, "Good1");
  EXPECT_EQ(list.games[1].id, good32);
}

// A row with nothing but an id is still a row: it only shows less.
TEST(OrcaWatchList, ARowWithOnlyAnIdIsListed)
{
  const Game game = OnlyRow(R"({"games":[{"id":"x1"}]})");
  EXPECT_EQ(game.id, "x1");
  EXPECT_TRUE(game.players.empty());
  EXPECT_EQ(game.kind, Kind::Casual);
  EXPECT_FALSE(game.live);
  EXPECT_FALSE(game.disputed);
  EXPECT_EQ(game.game, 0);
  EXPECT_EQ(game.seconds, 0);
  EXPECT_EQ(game.watchers, 0);
  EXPECT_EQ(game.compat, 0);
  EXPECT_EQ(game.playable, Playable::Yes);
  EXPECT_TRUE(game.fighters.empty());
  EXPECT_EQ(game.stage, -1);
  EXPECT_TRUE(NoScore(game));
  EXPECT_EQ(ClockSeconds(game, 60000), 0);
  EXPECT_TRUE(Matches(game, Filter{}));
}

TEST(OrcaWatchList, AtMostTwoHundredRowsAreKept)
{
  for (const int sent : {199, 200, 201, 500})
  {
    std::vector<std::string> rows;
    for (int i = 0; i < sent; ++i)
    {
      Row row;
      row.id = "g" + std::to_string(i);
      row.watchers = i;
      rows.push_back(RowJson(row));
    }
    const List list = Read(Body(rows));
    const size_t kept = static_cast<size_t>(std::min(sent, 200));
    ASSERT_EQ(list.games.size(), kept) << sent;
    // The first ones, in the order they were sent.
    EXPECT_EQ(list.games.front().id, "g0") << sent;
    EXPECT_EQ(list.games.back().id, "g" + std::to_string(kept - 1)) << sent;
    EXPECT_EQ(list.games.back().watchers, static_cast<int>(kept) - 1) << sent;
    EXPECT_EQ(Order(list, Filter{}, Sort::Server, 0).size(), kept) << sent;
    EXPECT_EQ(Order(list, Filter{}, Sort::Spectators, 0).size(), kept) << sent;
  }
}

// Rows that are left out do not use up the two hundred.
TEST(OrcaWatchList, BadRowsDoNotCountAgainstTheLimit)
{
  std::vector<std::string> rows;
  for (int i = 0; i < 150; ++i)
    rows.push_back(R"({"id":"not usable!"})");
  for (int i = 0; i < 150; ++i)
  {
    Row row;
    row.id = "ok" + std::to_string(i);
    rows.push_back(RowJson(row));
  }
  const List list = Read(Body(rows));
  ASSERT_EQ(list.games.size(), 150u);
  EXPECT_EQ(list.games.front().id, "ok0");
  EXPECT_EQ(list.games.back().id, "ok149");
}

TEST(OrcaWatchList, TwoThreeAndFourPlayersKeepTheirOrderAndTheirFighters)
{
  Row row;
  row.players = R"(["Ava","Ben"])";
  row.more = R"(,"fighters":[6,21],"stage":33)";
  Game game = OnlyRow(Body(row));
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava", "Ben"}));
  EXPECT_EQ(game.fighters, (std::vector<int>{6, 21}));

  row.players = R"(["Ava","Ben","Cleo"])";
  row.more = R"(,"fighters":[6,21,45],"stage":33)";
  game = OnlyRow(Body(row));
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava", "Ben", "Cleo"}));
  EXPECT_EQ(game.fighters, (std::vector<int>{6, 21, 45}));
  EXPECT_EQ(game.stage, 33);

  // Doubles.
  row.players = R"(["Ava","Ben","Cleo","Dax"])";
  row.more = R"(,"fighters":[6,21,-1,28],"stage":33)";
  game = OnlyRow(Body(row));
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava", "Ben", "Cleo", "Dax"}));
  EXPECT_EQ(game.fighters, (std::vector<int>{6, 21, -1, 28}));
  EXPECT_EQ(game.stage, 33);
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "dax"}));

  // One player (the other has left): still a row.
  row.players = R"(["Ava"])";
  row.more = R"(,"fighters":[6])";
  game = OnlyRow(Body(row));
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava"}));
  EXPECT_EQ(game.fighters, (std::vector<int>{6}));
}

TEST(OrcaWatchList, MoreThanFourPlayersShowTheFirstFour)
{
  Row row;
  row.players = R"(["P1","P2","P3","P4","P5","P6","P7"])";
  const Game game = OnlyRow(Body(row));
  EXPECT_EQ(game.players, (std::vector<std::string>{"P1", "P2", "P3", "P4"}));

  // Many: bounded all the same.
  std::string many = "[";
  for (int i = 0; i < 3000; ++i)
    many += std::string(i ? "," : "") + "\"N" + std::to_string(i) + "\"";
  row.players = many + "]";
  EXPECT_EQ(OnlyRow(Body(row)).players.size(), 4u);
}

TEST(OrcaWatchList, PlayersOfTheWrongKindLeaveARowWithoutNames)
{
  for (const char* const players : {"[]", "null", "\"Ava\"", "7", "true", "{\"0\":\"Ava\"}"})
  {
    Row row;
    row.players = players;
    row.more = R"(,"fighters":[1,2],"score":[1,0],"best_of":3)";
    const Game game = OnlyRow(Body(row));
    EXPECT_EQ(game.id, "g1") << players;
    EXPECT_TRUE(game.players.empty()) << players;
    // Nobody to give a fighter or a score to.
    EXPECT_TRUE(NoFighters(game)) << players;
    EXPECT_TRUE(NoScore(game)) << players;
    EXPECT_TRUE(game.live) << players;
    EXPECT_EQ(game.watchers, 2) << players;
  }
  // No "players" key at all.
  const Game game = OnlyRow(R"({"games":[{"id":"g1","state":"live","fighters":[1,2]}]})");
  EXPECT_TRUE(game.players.empty());
  EXPECT_TRUE(NoFighters(game));
}

// Entries that are not text are never shown, and nothing is read out of them.
TEST(OrcaWatchList, NamesThatAreNotTextAreNeverShown)
{
  Row row;
  row.players = R"(["Ava",7,null,["Ben"],{"name":"Cleo"},true,"Dax"])";
  const Game game = OnlyRow(Body(row));
  ASSERT_LE(game.players.size(), 4u);
  for (const std::string& name : game.players)
    EXPECT_TRUE(name == "Ava" || name == "Dax") << name;
  EXPECT_EQ(game.id, "g1");
  EXPECT_TRUE(game.live);
}

// Names come from other people: bounded, and nothing in them that could move the text around.
TEST(OrcaWatchList, LongNamesAreCutAndControlBytesGo)
{
  Row row;
  row.players = "[\"" + std::string(5000, 'A') + "\",\"" + std::string(97, 'b') + "\",\"" +
                std::string(96, 'c') + "\"]";
  Game game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 3u);
  EXPECT_EQ(game.players[0], std::string(96, 'A'));
  EXPECT_EQ(game.players[1], std::string(96, 'b'));
  EXPECT_EQ(game.players[2], std::string(96, 'c'));

  // A megabyte of one name.
  row.players = "[\"" + std::string(1000000, 'x') + "\",\"Ben\"]";
  game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 2u);
  EXPECT_LE(game.players[0].size(), 96u);
  EXPECT_EQ(game.players[1], "Ben");

  row.players = R"(["A\u0001v\na\r\t\u001b[31m\u007f","\u0000B\u0008en\u001f"])";
  game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 2u);
  for (const std::string& name : game.players)
  {
    for (const char c : name)
    {
      const unsigned char byte = static_cast<unsigned char>(c);
      EXPECT_TRUE(byte >= 0x20 && byte != 0x7F) << static_cast<int>(byte);
    }
  }
  EXPECT_EQ(game.players[0], "Ava[31m");
  EXPECT_EQ(game.players[1], "Ben");

  // Nothing but control bytes: an empty name, the row stays.
  row.players = R"(["\u0001\u0002","Ben"])";
  game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 2u);
  EXPECT_TRUE(game.players[0].empty());
  EXPECT_EQ(game.players[1], "Ben");
}

// Markup is not taken out here: it is only ever shown as plain text. It must arrive unchanged, so
// that nothing later mistakes a changed name for a safe one.
TEST(OrcaWatchList, MarkupInANameStaysAsItWasSent)
{
  Row row;
  row.players = R"(["<b>Ava</b>","<img src=x onerror=y>&amp;%1 %2"])";
  const Game game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 2u);
  EXPECT_EQ(game.players[0], "<b>Ava</b>");
  EXPECT_EQ(game.players[1], "<img src=x onerror=y>&amp;%1 %2");
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "<B>AVA"}));
}

// A name in another script is cut between characters, not inside one.
TEST(OrcaWatchList, ALongNameIsNotCutInsideACharacter)
{
  // "x" and then 40 times U+3042 (three bytes each): 121 bytes.
  std::string name = "x";
  for (int i = 0; i < 40; ++i)
    name += "\xE3\x81\x82";
  Row row;
  row.players = "[\"" + name + "\",\"Ben\"]";
  const Game game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 2u);
  const std::string& cut = game.players[0];
  EXPECT_LE(cut.size(), 96u);
  EXPECT_GE(cut.size(), 90u);
  // Whole characters only: the start of the name, ending where a character ends.
  EXPECT_EQ(cut, name.substr(0, cut.size()));
  EXPECT_EQ(cut.size() % 3, 1u);
  // The same name written with \u escapes.
  std::string escaped = "x";
  for (int i = 0; i < 40; ++i)
    escaped += "\\u3042";
  row.players = "[\"" + escaped + "\",\"Ben\"]";
  const Game again = OnlyRow(Body(row));
  ASSERT_EQ(again.players.size(), 2u);
  EXPECT_EQ(again.players[0], cut);
}

struct WrongKey
{
  // What is added to the row.
  const char* more;
  // Which of the newer keys must read as "not said" ('f' fighters, 't' stage, 's' score).
  const char* gone;
};

// Each newer key, wrong in type, in length and in range: the row is listed as an older server's
// row would be, and the newer keys that are right are still used.
TEST(OrcaWatchList, ANewerKeyThatIsWrongOnlyLeavesTheRowWithLess)
{
  const WrongKey cases[] = {
      // fighters: one per player, whole numbers from -1 to 0x3D.
      {R"(,"fighters":"33,13")", "f"},
      {R"(,"fighters":33)", "f"},
      {R"(,"fighters":null)", "f"},
      {R"(,"fighters":true)", "f"},
      {R"(,"fighters":{"0":33,"1":13})", "f"},
      {R"(,"fighters":[])", "f"},
      {R"(,"fighters":[33])", "f"},
      {R"(,"fighters":[33,13,6])", "f"},
      {R"(,"fighters":[33,13,6,7])", "f"},
      {R"(,"fighters":[33,"13"])", "f"},
      {R"(,"fighters":["Ike","Zelda"])", "f"},
      {R"(,"fighters":[33,null])", "f"},
      {R"(,"fighters":[33,true])", "f"},
      {R"(,"fighters":[33,[13]])", "f"},
      {R"(,"fighters":[33,62])", "f"},
      {R"(,"fighters":[62,13])", "f"},
      {R"(,"fighters":[33,-2])", "f"},
      {R"(,"fighters":[33,255])", "f"},
      {R"(,"fighters":[33,99999999999])", "f"},
      {R"(,"fighters":[33,1.5])", "f"},
      {R"(,"fighters":[33,1e1])", "f"},
      // stage: a whole number from 0 to 65535.
      {R"(,"stage":"25")", "t"},
      {R"(,"stage":"Castle Siege")", "t"},
      {R"(,"stage":null)", "t"},
      {R"(,"stage":true)", "t"},
      {R"(,"stage":[25])", "t"},
      {R"(,"stage":{"id":25})", "t"},
      {R"(,"stage":-1)", "t"},
      {R"(,"stage":65536)", "t"},
      {R"(,"stage":99999999999)", "t"},
      {R"(,"stage":25.5)", "t"},
      // score: two whole numbers from 0 to 9.
      {R"(,"score":"1-0","best_of":3)", "s"},
      {R"(,"score":1,"best_of":3)", "s"},
      {R"(,"score":null,"best_of":3)", "s"},
      {R"(,"score":true,"best_of":3)", "s"},
      {R"(,"score":{"Ava":1,"Ben":0},"best_of":3)", "s"},
      {R"(,"score":[],"best_of":3)", "s"},
      {R"(,"score":[1],"best_of":3)", "s"},
      {R"(,"score":[1,0,0],"best_of":3)", "s"},
      {R"(,"score":[1,"0"],"best_of":3)", "s"},
      {R"(,"score":[1,null],"best_of":3)", "s"},
      {R"(,"score":[10,0],"best_of":3)", "s"},
      {R"(,"score":[0,10],"best_of":3)", "s"},
      {R"(,"score":[-1,0],"best_of":3)", "s"},
      {R"(,"score":[1.5,0],"best_of":3)", "s"},
      {R"(,"score":[99999999999,0],"best_of":3)", "s"},
      // A best_of with no score beside it says nothing.
      {R"(,"best_of":3)", "s"},
      // Everything wrong at once.
      {R"(,"fighters":"x","stage":"y","score":"z","best_of":"w")", "fts"},
      {R"(,"fighters":[33],"stage":-7,"score":[1],"best_of":-3)", "fts"},
  };
  for (const WrongKey& wrong : cases)
  {
    const std::string gone = wrong.gone;
    // Alone.
    Game game = OnlyRow(BodyWith(wrong.more));
    ExpectOldKeysOfDefaultRow(game, wrong.more);
    EXPECT_TRUE(NoFighters(game)) << wrong.more;
    EXPECT_EQ(game.stage, -1) << wrong.more;
    EXPECT_TRUE(NoScore(game)) << wrong.more;

    // Beside the other newer keys, which are right.
    std::string more = wrong.more;
    if (gone.find('f') == std::string::npos)
      more += R"(,"fighters":[33,13])";
    if (gone.find('t') == std::string::npos)
      more += R"(,"stage":25)";
    if (gone.find('s') == std::string::npos)
      more += R"(,"score":[1,0],"best_of":3)";
    game = OnlyRow(BodyWith(more));
    ExpectOldKeysOfDefaultRow(game, more);
    if (gone.find('f') == std::string::npos)
      EXPECT_EQ(game.fighters, (std::vector<int>{33, 13})) << more;
    else
      EXPECT_TRUE(NoFighters(game)) << more;
    if (gone.find('t') == std::string::npos)
      EXPECT_EQ(game.stage, 25) << more;
    else
      EXPECT_EQ(game.stage, -1) << more;
    if (gone.find('s') == std::string::npos)
    {
      EXPECT_EQ(game.score[0], 1) << more;
      EXPECT_EQ(game.score[1], 0) << more;
      EXPECT_EQ(game.best_of, 3) << more;
    }
    else
    {
      EXPECT_TRUE(NoScore(game)) << more;
    }
  }
}

// The score is right, the "best of" beside it is not: the score is shown without it.
TEST(OrcaWatchList, AWrongBestOfLeavesTheScore)
{
  for (const char* const best_of : {"\"3\"", "null", "true", "[3]", "-3", "0", "2.5"})
  {
    const std::string more = std::string(R"(,"score":[1,0],"best_of":)") + best_of;
    const Game game = OnlyRow(BodyWith(more));
    ExpectOldKeysOfDefaultRow(game, more);
    EXPECT_EQ(game.score[0], 1) << more;
    EXPECT_EQ(game.score[1], 0) << more;
    EXPECT_EQ(game.best_of, 0) << more;
  }
  // No "best of" at all.
  const Game game = OnlyRow(BodyWith(R"(,"score":[2,1])"));
  EXPECT_EQ(game.score[0], 2);
  EXPECT_EQ(game.score[1], 1);
  EXPECT_EQ(game.best_of, 0);
}

// The keys every server sends, each of the wrong kind: 0, "no", or the plain mode; never a
// failure, and the row is listed.
TEST(OrcaWatchList, AnOlderKeyOfTheWrongKindReadsAsNothing)
{
  const char* const not_numbers[] = {"\"9\"", "null", "true", "[9]", "{}", "-1", "-0.5",
                                     "2147483648", "99999999999", "123456789012345678901234567890",
                                     "1e3"};
  for (const char* const key : {"game", "seconds", "watchers", "compat"})
  {
    for (const char* const value : not_numbers)
    {
      const std::string body = std::string(R"({"games":[{"id":"g1","players":["Ava","Ben"],)") +
                               "\"state\":\"live\",\"" + key + "\":" + value + "}]}";
      const Game game = OnlyRow(body);
      EXPECT_EQ(game.game, 0) << body;
      EXPECT_EQ(game.seconds, 0) << body;
      EXPECT_EQ(game.watchers, 0) << body;
      EXPECT_EQ(game.compat, 0) << body;
      EXPECT_EQ(game.playable, Playable::Yes) << body;
      EXPECT_TRUE(game.live) << body;
      EXPECT_EQ(game.players.size(), 2u) << body;
    }
  }
  // The largest number that is still taken.
  EXPECT_EQ(OnlyRow(R"({"games":[{"id":"g1","watchers":2147483647}]})").watchers, 2147483647);

  for (const char* const value : {"7", "null", "true", "[\"live\"]", "{}", "\"Live\"", "\"LIVE\"",
                                  "\"live \"", "\"between\"", "\"\"", "\"over\""})
  {
    const std::string body = std::string(R"({"games":[{"id":"g1","seconds":30,"state":)") +
                             value + "}]}";
    const Game game = OnlyRow(body);
    EXPECT_FALSE(game.live) << body;
    EXPECT_EQ(ClockSeconds(game, 10000), 30) << body;
  }

  for (const char* const value : {"\"true\"", "1", "null", "[]", "{}", "\"yes\""})
  {
    const std::string body = std::string(R"({"games":[{"id":"g1","mode":"casual",)") +
                             "\"tournament\":" + value + ",\"disputed\":" + value + "}]}";
    const Game game = OnlyRow(body);
    EXPECT_EQ(game.kind, Kind::Casual) << body;
    EXPECT_FALSE(game.disputed) << body;
  }

  for (const char* const value : {"7", "null", "true", "[\"ranked\"]", "{}"})
  {
    const std::string body = std::string(R"({"games":[{"id":"g1","mode":)") + value + "}]}";
    EXPECT_EQ(OnlyRow(body).kind, Kind::Casual) << body;
  }
}

TEST(OrcaWatchList, ModeAndTournamentGiveTheKindAndTheFolder)
{
  const auto kind_of = [](const char* mode, bool tournament) {
    Row row;
    row.mode = mode;
    row.tournament = tournament;
    return OnlyRow(Body(row)).kind;
  };
  EXPECT_EQ(kind_of("casual", false), Kind::Casual);
  EXPECT_EQ(kind_of("ranked", false), Kind::Ranked);
  EXPECT_EQ(kind_of("friends", false), Kind::Friends);
  // A tournament game is played in the ranked or the casual queue's way: the flag decides.
  EXPECT_EQ(kind_of("ranked", true), Kind::Tournament);
  EXPECT_EQ(kind_of("casual", true), Kind::Tournament);
  EXPECT_EQ(kind_of("friends", true), Kind::Tournament);
  // A mode this build does not know, or one written another way: Casual, as before.
  EXPECT_EQ(kind_of("", false), Kind::Casual);
  EXPECT_EQ(kind_of("doubles", false), Kind::Casual);
  EXPECT_EQ(kind_of("Ranked", false), Kind::Casual);
  EXPECT_EQ(kind_of("RANKED", false), Kind::Casual);
  EXPECT_EQ(kind_of("ranked ", false), Kind::Casual);
  EXPECT_EQ(kind_of("tournament", false), Kind::Casual);

  EXPECT_STREQ(Folder(Kind::Casual), "Casual");
  EXPECT_STREQ(Folder(Kind::Ranked), "Ranked");
  EXPECT_STREQ(Folder(Kind::Friends), "Friends");
  EXPECT_STREQ(Folder(Kind::Tournament), "Tournament");
}

// The mode and the state go into the log when a game is chosen: bounded like the names.
TEST(OrcaWatchList, LongModeAndStateAreBounded)
{
  Row row;
  row.mode = std::string(100000, 'm');
  row.state = std::string(100000, 's');
  Game game = OnlyRow(Body(row));
  EXPECT_LE(game.mode.size(), 96u);
  EXPECT_LE(game.state.size(), 96u);
  EXPECT_EQ(game.kind, Kind::Casual);
  EXPECT_FALSE(game.live);

  row.mode = R"(ran\nked\u0001)";
  row.state = R"(li\u0007ve\r\n)";
  game = OnlyRow(Body(row));
  for (const std::string* const word : {&game.mode, &game.state})
  {
    for (const char c : *word)
    {
      const unsigned char byte = static_cast<unsigned char>(c);
      EXPECT_TRUE(byte >= 0x20 && byte != 0x7F) << static_cast<int>(byte);
    }
  }
}

TEST(OrcaWatchList, CompatSaysWhetherThisBuildCanPlayTheGame)
{
  const auto playable_of = [](int compat, int now, int least) {
    Row row;
    row.compat = compat;
    List list;
    EXPECT_TRUE(Parse(Body(row), now, least, &list));
    EXPECT_EQ(list.games.size(), 1u);
    if (list.games.size() != 1)
      return Playable::Yes;
    EXPECT_EQ(list.games[0].compat, compat);
    return list.games[0].playable;
  };
  // This build plays records 3 to 5.
  EXPECT_EQ(playable_of(0, 5, 3), Playable::Yes);
  EXPECT_EQ(playable_of(1, 5, 3), Playable::TooOld);
  EXPECT_EQ(playable_of(2, 5, 3), Playable::TooOld);
  EXPECT_EQ(playable_of(3, 5, 3), Playable::Yes);
  EXPECT_EQ(playable_of(4, 5, 3), Playable::Yes);
  EXPECT_EQ(playable_of(5, 5, 3), Playable::Yes);
  EXPECT_EQ(playable_of(6, 5, 3), Playable::NeedsUpdate);
  EXPECT_EQ(playable_of(2147483647, 5, 3), Playable::NeedsUpdate);
  // As released: one record only.
  EXPECT_EQ(playable_of(0, 1, 1), Playable::Yes);
  EXPECT_EQ(playable_of(1, 1, 1), Playable::Yes);
  EXPECT_EQ(playable_of(2, 1, 1), Playable::NeedsUpdate);
  // A game that cannot be played is still listed with all it has.
  Row row;
  row.compat = 99;
  row.more = R"(,"fighters":[33,13],"stage":25)";
  const Game game = OnlyRow(Body(row));
  EXPECT_EQ(game.playable, Playable::NeedsUpdate);
  EXPECT_EQ(game.fighters, (std::vector<int>{33, 13}));
  EXPECT_EQ(game.stage, 25);
}

TEST(OrcaWatchList, DisputedAndKeysThisBuildDoesNotKnow)
{
  Row row;
  row.disputed = true;
  // A later server may add more: it is passed over.
  row.more = R"(,"region":"eu","ping":[12,40],"teams":{"red":[0,1]},"fighters":[33,13])";
  const Game game = OnlyRow(Body(row));
  EXPECT_TRUE(game.disputed);
  EXPECT_TRUE(game.live);
  EXPECT_EQ(game.fighters, (std::vector<int>{33, 13}));
  EXPECT_EQ(game.players, (std::vector<std::string>{"Ava", "Ben"}));
}

// ---------------------------------------------------------------------------------------------
// The running clock
// ---------------------------------------------------------------------------------------------

Game Running(int seconds)
{
  Row row;
  row.seconds = seconds;
  return OnlyRow(Body(row));
}

TEST(OrcaWatchList, ClockRunsFromTheAnswerForALiveGame)
{
  const Game game = Running(75);
  EXPECT_EQ(ClockSeconds(game, 0), 75);
  EXPECT_EQ(ClockSeconds(game, 1), 75);
  EXPECT_EQ(ClockSeconds(game, 999), 75);
  EXPECT_EQ(ClockSeconds(game, 1000), 76);
  EXPECT_EQ(ClockSeconds(game, 1999), 76);
  EXPECT_EQ(ClockSeconds(game, 5000), 80);
  // The ten seconds between two answers, and a few missed ones.
  EXPECT_EQ(ClockSeconds(game, 10000), 85);
  EXPECT_EQ(ClockSeconds(game, 30500), 105);
  EXPECT_EQ(ClockSeconds(game, 3600000), 3675);
  // A game that has only just begun.
  EXPECT_EQ(ClockSeconds(Running(0), 0), 0);
  EXPECT_EQ(ClockSeconds(Running(0), 61000), 61);
}

TEST(OrcaWatchList, ClockStandsStillBetweenGames)
{
  Row row;
  row.state = "between";
  row.seconds = 40;
  const Game game = OnlyRow(Body(row));
  ASSERT_FALSE(game.live);
  for (const s64 elapsed : {s64{0}, s64{999}, s64{1000}, s64{10000}, s64{3600000}})
    EXPECT_EQ(ClockSeconds(game, elapsed), 40) << elapsed;
}

TEST(OrcaWatchList, ClockStaysBetweenZeroAnd359999)
{
  constexpr int MOST = 359999;
  EXPECT_EQ(ClockSeconds(Running(MOST), 0), MOST);
  EXPECT_EQ(ClockSeconds(Running(MOST), 1000), MOST);
  EXPECT_EQ(ClockSeconds(Running(MOST - 10), 9000), MOST - 1);
  EXPECT_EQ(ClockSeconds(Running(MOST - 10), 10000), MOST);
  EXPECT_EQ(ClockSeconds(Running(MOST - 10), 60000), MOST);
  // A server that sends more than a hundred hours.
  EXPECT_EQ(ClockSeconds(Running(400000), 0), MOST);
  EXPECT_EQ(ClockSeconds(Running(2147483647), 0), MOST);
  EXPECT_EQ(ClockSeconds(Running(2147483647), 5000), MOST);
  // A window left open for a very long time, and a clock that went wrong.
  EXPECT_EQ(ClockSeconds(Running(75), s64{4000000000000}), MOST);
  EXPECT_EQ(ClockSeconds(Running(75), s64{9223372036854775807}), MOST);
  for (const s64 elapsed : {s64{-1}, s64{-1000}, s64{-5000}, s64{-4000000000000},
                            -s64{9223372036854775807} - 1})
  {
    const int shown = ClockSeconds(Running(75), elapsed);
    EXPECT_GE(shown, 0) << elapsed;
    EXPECT_LE(shown, 75) << elapsed;
  }
  // The same for a game that does not run.
  Row row;
  row.state = "between";
  row.seconds = 400000;
  EXPECT_EQ(ClockSeconds(OnlyRow(Body(row)), 0), MOST);
}

// ---------------------------------------------------------------------------------------------
// Search and filter
// ---------------------------------------------------------------------------------------------

TEST(OrcaWatchList, SearchFindsPartOfAnyPlayersNameWhateverTheCase)
{
  Row row;
  row.players = R"(["Ava","Ben","Cleo","McDax"])";
  const Game game = OnlyRow(Body(row));
  for (const char* const found : {"", "Ava", "ava", "AVA", "aVa", "a", "va", "Ben", "EN", "cleo",
                                  "le", "McDax", "mcdax", "MCDAX", "cd", "x"})
  {
    EXPECT_TRUE(Matches(game, Filter{std::nullopt, found})) << found;
  }
  for (const char* const missing : {"z", "Avaa", "Ava Ben", "AvaBen", "nB", "vs", "vs.", ",",
                                    "casual", "live", "g1", "Cleo ", " Ava"})
  {
    EXPECT_FALSE(Matches(game, Filter{std::nullopt, missing})) << missing;
  }
}

TEST(OrcaWatchList, SearchKeepsOtherLettersAndSignsAsTheyAre)
{
  Row row;
  // "Zoe" with two dots on the e, a name with signs in it, and two Japanese characters.
  row.players = R"(["Zo\u00eb","[TAG] Kim","a.b*c","\u65e5\u672c"])";
  const Game game = OnlyRow(Body(row));
  ASSERT_EQ(game.players.size(), 4u);
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "zo"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "Zo\xC3\xAB"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "ZO\xC3\xAB"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "[tag]"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "] k"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "\xE6\x97\xA5"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "\xE6\x97\xA5\xE6\x9C\xAC"}));
  // No patterns: a dot is a dot and a star is a star.
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, "a.b*c"}));
  EXPECT_TRUE(Matches(game, Filter{std::nullopt, ".B*"}));
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, "a.*c"}));
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, "axb"}));
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, ".*"}));
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, "\xE6\x9C\xAC\xE6\x97\xA5"}));
  // A very long search is only a search that finds nothing.
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, std::string(100000, 'a')}));
}

TEST(OrcaWatchList, ARowWithoutNamesIsOnlyFoundByAnEmptySearch)
{
  Row row;
  row.players = "[]";
  const Game game = OnlyRow(Body(row));
  EXPECT_TRUE(Matches(game, Filter{}));
  EXPECT_TRUE(Matches(game, Filter{Kind::Casual, ""}));
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, "a"}));
  EXPECT_FALSE(Matches(game, Filter{std::nullopt, "?"}));
}

TEST(OrcaWatchList, FilterShowsOneKindAndAllShowsEveryKind)
{
  const List list = NineGames();
  ASSERT_EQ(list.games.size(), 9u);
  EXPECT_EQ(Shown(list, Filter{}, Sort::Server),
            (Ids{"g01", "g02", "g03", "g04", "g05", "g06", "g07", "g08", "g09"}));
  EXPECT_EQ(Shown(list, Filter{Kind::Ranked, ""}, Sort::Server), (Ids{"g02", "g07", "g08"}));
  EXPECT_EQ(Shown(list, Filter{Kind::Casual, ""}, Sort::Server),
            (Ids{"g01", "g04", "g06", "g09"}));
  // A tournament game played the ranked way is under Tournament, not under Ranked.
  EXPECT_EQ(Shown(list, Filter{Kind::Tournament, ""}, Sort::Server), (Ids{"g03"}));
  // With Friends rooms have no button of their own: they are seen under All only.
  for (const Kind kind : {Kind::Ranked, Kind::Casual, Kind::Tournament})
  {
    const Ids ids = Shown(list, Filter{kind, ""}, Sort::Server);
    EXPECT_EQ(std::count(ids.begin(), ids.end(), "g05"), 0);
  }
  const Ids all = Shown(list, Filter{}, Sort::Server);
  EXPECT_EQ(std::count(all.begin(), all.end(), "g05"), 1);
}

TEST(OrcaWatchList, FilterAndSearchTogether)
{
  const List list = NineGames();
  // "ia": Nia (g05), Pia (g06), Lia (g07).
  EXPECT_EQ(Shown(list, Filter{std::nullopt, "ia"}, Sort::Server), (Ids{"g05", "g06", "g07"}));
  EXPECT_EQ(Shown(list, Filter{std::nullopt, "IA"}, Sort::Server), (Ids{"g05", "g06", "g07"}));
  EXPECT_EQ(Shown(list, Filter{Kind::Ranked, "ia"}, Sort::Server), (Ids{"g07"}));
  EXPECT_EQ(Shown(list, Filter{Kind::Casual, "ia"}, Sort::Server), (Ids{"g06"}));
  EXPECT_TRUE(Shown(list, Filter{Kind::Tournament, "ia"}, Sort::Server).empty());
  // The third and the fourth player of a doubles game are searched too.
  EXPECT_EQ(Shown(list, Filter{std::nullopt, "jun"}, Sort::Server), (Ids{"g04"}));
  EXPECT_EQ(Shown(list, Filter{std::nullopt, "ivo"}, Sort::Server), (Ids{"g04"}));
  EXPECT_TRUE(Shown(list, Filter{std::nullopt, "nobody"}, Sort::Server).empty());
  EXPECT_TRUE(Shown(list, Filter{std::nullopt, "nobody"}, Sort::Time, 5000).empty());
  // Search and filter hold in every sort.
  EXPECT_EQ(Shown(list, Filter{std::nullopt, "ia"}, Sort::Time), (Ids{"g07", "g06", "g05"}));
  EXPECT_EQ(Shown(list, Filter{Kind::Ranked, ""}, Sort::Spectators), (Ids{"g02", "g07", "g08"}));
}

// ---------------------------------------------------------------------------------------------
// The sorts
// ---------------------------------------------------------------------------------------------

TEST(OrcaWatchList, OrderGivesEachShownRowOnce)
{
  const List list = NineGames();
  for (const Sort sort : {Sort::Server, Sort::Mode, Sort::Spectators, Sort::Time})
  {
    for (const s64 elapsed : {s64{0}, s64{7000}, s64{4000000000000}})
    {
      std::vector<size_t> order = Order(list, Filter{}, sort, elapsed);
      ASSERT_EQ(order.size(), 9u);
      std::sort(order.begin(), order.end());
      for (size_t i = 0; i < order.size(); ++i)
        EXPECT_EQ(order[i], i);
    }
  }
}

TEST(OrcaWatchList, SortServerKeepsTheOrderTheServerSent)
{
  const List list = NineGames();
  EXPECT_EQ(Order(list, Filter{}, Sort::Server, 0),
            (std::vector<size_t>{0, 1, 2, 3, 4, 5, 6, 7, 8}));
  EXPECT_EQ(Order(list, Filter{}, Sort::Server, 123456),
            (std::vector<size_t>{0, 1, 2, 3, 4, 5, 6, 7, 8}));
  EXPECT_EQ(Order(list, Filter{Kind::Ranked, ""}, Sort::Server, 0),
            (std::vector<size_t>{1, 6, 7}));
}

TEST(OrcaWatchList, SortModeIsTournamentRankedCasualFriends)
{
  const List list = NineGames();
  // Inside one mode: as the server sent them.
  EXPECT_EQ(Shown(list, Filter{}, Sort::Mode),
            (Ids{"g03", "g02", "g07", "g08", "g01", "g04", "g06", "g09", "g05"}));
  EXPECT_EQ(Shown(list, Filter{Kind::Casual, ""}, Sort::Mode),
            (Ids{"g01", "g04", "g06", "g09"}));
}

TEST(OrcaWatchList, SortSpectatorsIsMostFirst)
{
  const List list = NineGames();
  // 31, 7, 7, 3, 2, 1, 0, 0, 0: equal ones as the server sent them.
  EXPECT_EQ(Shown(list, Filter{}, Sort::Spectators),
            (Ids{"g03", "g02", "g07", "g04", "g08", "g05", "g01", "g06", "g09"}));
}

TEST(OrcaWatchList, SortTimeIsRunningGamesFirstTheLongestFirst)
{
  const List list = NineGames();
  const Ids want{"g07", "g06", "g05", "g04", "g03", "g02", "g01", "g08", "g09"};
  EXPECT_EQ(Shown(list, Filter{}, Sort::Time), want);
  // Every running clock has moved on by the same time: the order stays.
  EXPECT_EQ(Shown(list, Filter{}, Sort::Time, 9999), want);
  EXPECT_EQ(Shown(list, Filter{}, Sort::Time, 600000), want);
}

// A room between two games never comes before a running game, however long it has waited.
TEST(OrcaWatchList, SortTimeNeverPutsAWaitingRoomBeforeARunningGame)
{
  Row waiting;
  waiting.id = "wait";
  waiting.state = "between";
  waiting.seconds = 9000;
  Row fresh;
  fresh.id = "fresh";
  fresh.seconds = 0;
  Row old;
  old.id = "old";
  old.seconds = 500;
  const std::vector<std::string> rows{RowJson(waiting), RowJson(fresh), RowJson(old)};
  const List list = Read(Body(rows));
  EXPECT_EQ(Shown(list, Filter{}, Sort::Time), (Ids{"old", "fresh", "wait"}));
  EXPECT_EQ(Shown(list, Filter{}, Sort::Time, 20000), (Ids{"old", "fresh", "wait"}));
}

TEST(OrcaWatchList, EqualRowsKeepTheServersOrderInEverySort)
{
  std::vector<std::string> rows;
  Ids sent;
  for (int i = 0; i < 40; ++i)
  {
    Row row;
    row.id = "same" + std::to_string(i);
    rows.push_back(RowJson(row));
    sent.push_back(row.id);
  }
  const List list = Read(Body(rows));
  for (const Sort sort : {Sort::Server, Sort::Mode, Sort::Spectators, Sort::Time})
    EXPECT_EQ(Shown(list, Filter{}, sort, 3000), sent);
}

// ---------------------------------------------------------------------------------------------
// Stage names
// ---------------------------------------------------------------------------------------------

// The match server's REPLAY_STAGE_NAMES (Tools/subspace-server/subspace-server.py), written out
// a second time: a name changed in one place only is caught here.
TEST(OrcaWatchList, StageNamesAreTheServers)
{
  const std::pair<int, const char*> names[] = {
      {0x01, "Battlefield"},
      {0x02, "Final Destination"},
      {0x03, "Delfino Plaza"},
      {0x04, "Luigi's Mansion"},
      {0x05, "Mushroomy Kingdom"},
      {0x06, "Mario Circuit"},
      {0x07, "75m"},
      {0x08, "Rumble Falls"},
      {0x09, "Pirate Ship"},
      {0x0B, "Norfair"},
      {0x0C, "Frigate Orpheon"},
      {0x0D, "Yoshi's Island"},
      {0x0E, "Halberd"},
      {0x13, "Lylat Cruise"},
      {0x14, "Pokemon Stadium 2"},
      {0x15, "Spear Pillar"},
      {0x16, "Port Town Aero Dive"},
      {0x17, "Summit"},
      {0x18, "Flat Zone 2"},
      {0x19, "Castle Siege"},
      {0x1C, "WarioWare, Inc."},
      {0x1D, "Distant Planet"},
      {0x1E, "Skyworld"},
      {0x1F, "Mario Bros."},
      {0x20, "New Pork City"},
      {0x21, "Smashville"},
      {0x22, "Shadow Moses Island"},
      {0x23, "Green Hill Zone"},
      {0x24, "PictoChat"},
      {0x25, "Hanenbow"},
      {0x29, "Temple"},
      {0x2A, "Yoshi's Island (Melee)"},
      {0x2B, "Jungle Japes"},
      {0x2C, "Onett"},
      {0x2D, "Green Greens"},
      {0x2E, "Pokemon Stadium"},
      {0x2F, "Rainbow Cruise"},
      {0x30, "Corneria"},
      {0x31, "Big Blue"},
      {0x32, "Brinstar"},
      {0x33, "Bridge of Eldin"},
  };
  int named = 0;
  for (const auto& [stage, name] : names)
  {
    EXPECT_EQ(StageName(stage), name) << stage;
    ++named;
  }
  EXPECT_EQ(named, 41);
  // Every other number a server can send has no name: the row shows the stage's picture, or
  // nothing, and never a wrong name.
  int found = 0;
  for (int stage = -2; stage <= 65536; ++stage)
  {
    if (!StageName(stage).empty())
      ++found;
  }
  EXPECT_EQ(found, 41);
  for (const int stage : {-1, 0, 0x0A, 0x0F, 0x12, 0x1A, 0x1B, 0x26, 0x28, 0x34, 0x40, 255, 256,
                          65535, 65536, 2147483647, -2147483647 - 1})
  {
    EXPECT_EQ(StageName(stage), "") << stage;
  }
}
}

namespace
{
using Orca::WatchList::PlanStart;
using Orca::WatchList::StartPlan;
using Orca::WatchList::WATCHED_AT_ONCE_MOST;
using Places = std::vector<size_t>;

TEST(OrcaWatchListStart, SeveralSelectedGamesAreAllStarted)
{
  const StartPlan plan = PlanStart({"c", "a", "b"}, {});
  EXPECT_EQ(plan.start, (Places{0, 1, 2}));
  EXPECT_EQ(plan.already, 0u);
  EXPECT_EQ(plan.too_many, 0u);
  EXPECT_TRUE(PlanStart({}, {"a"}).start.empty());
}

TEST(OrcaWatchListStart, AWatchedGameIsNotStartedTwice)
{
  const StartPlan plan = PlanStart({"a", "b", "c"}, {"b", "x"});
  EXPECT_EQ(plan.start, (Places{0, 2}));
  EXPECT_EQ(plan.already, 1u);
  EXPECT_EQ(plan.too_many, 0u);
  // Named twice in one press: one game.
  const StartPlan twice = PlanStart({"a", "a"}, {});
  EXPECT_EQ(twice.start, (Places{0}));
  EXPECT_EQ(twice.already + twice.too_many, 0u);
}

TEST(OrcaWatchListStart, AtMostSixCountingTheRunningOnes)
{
  EXPECT_EQ(WATCHED_AT_ONCE_MOST, 6u);
  const StartPlan eight = PlanStart({"1", "2", "3", "4", "5", "6", "7", "8"}, {});
  EXPECT_EQ(eight.start, (Places{0, 1, 2, 3, 4, 5}));
  EXPECT_EQ(eight.too_many, 2u);
  const StartPlan more = PlanStart({"5", "a", "b", "c"}, {"1", "2", "3", "4", "5"});
  EXPECT_EQ(more.start, (Places{1}));
  EXPECT_EQ(more.already, 1u);
  EXPECT_EQ(more.too_many, 2u);
  const StartPlan full = PlanStart({"a"}, {"1", "2", "3", "4", "5", "6"});
  EXPECT_TRUE(full.start.empty());
  EXPECT_EQ(full.too_many, 1u);
}
}  // namespace
