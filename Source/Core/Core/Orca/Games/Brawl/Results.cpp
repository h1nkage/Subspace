// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/Results.h"
#include "Core/Orca/Session/Replay.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Rollback/Harness.h"

namespace Orca::UX
{
namespace
{
constexpr u32 GAME_GLOBAL = 0x805A00E0;
constexpr u32 GLOBAL_RESULT_INFO = 0x18;
constexpr u32 GLOBAL_SET_RULE = 0x1C;
constexpr u32 RESULT_MODE = 0x01;
constexpr u32 RESULT_IS_TEAMS = 0x02;
constexpr u32 RESULT_STAGE = 0x0C;
constexpr u32 RESULT_END = 0x0E;
constexpr u32 RESULT_FIRSTS = 0x0F;
constexpr u32 RESULT_FIRST_TEAMS = 0x10;
constexpr u32 RESULT_TEAMS = 0x12D8;
constexpr u32 RESULT_TEAM_SIZE = 0x30;
constexpr u32 TEAM_RANK = 0x2C;
constexpr u32 TEAM_PLAYING = 0x2E;
constexpr u32 RESULT_DECISION = 0x1378;
constexpr u32 RESULT_PORTS = 0x24;
constexpr u32 RESULT_PORT_SIZE = 0x2AC;
constexpr u32 PORT_CHARACTER = 0x00;
constexpr u32 PORT_TYPE = 0x01;
constexpr u32 PORT_TEAM = 0x06;
constexpr u32 PORT_STOCKS = 0x0A;
constexpr u32 PORT_PLACE = 0x0E;
constexpr u32 SCENE_MANAGER = 0x805A0060;
constexpr u32 SCENE_CURRENT = 0x04;
constexpr u32 MELEE_RULE = 0x54;
constexpr u32 MELEE_SUDDEN_RULE = 0x58;
constexpr u32 MELEE_END_OBJECT = 0x60;
constexpr u32 MELEE_OPERATOR_INFO = 0x68;
constexpr u32 MELEE_STATE = 0xD8;
constexpr u8 MELEE_STATE_GAME_SET = 0x80;
constexpr u32 OPERATOR_FLAGS = 0x11B;
constexpr u8 OPERATOR_QUIT = 0x30;
constexpr u32 RULE_RESULT_INFO = 0xCC;
constexpr int DECISION_TIME_UP = 1;
constexpr int DECISION_TEAM_WIN = 3;
constexpr int DECISION_NO_CONTEST = 9;
constexpr int DECISION_NO_CONTEST_2 = 10;
constexpr u8 TYPE_HUMAN = 0;
constexpr u8 TYPE_NONE = 3;
constexpr u32 RULE_MODE = 0x02;
constexpr u32 RULE_STOCKS = 0x04;
constexpr u32 RULE_HANDICAP = 0x05;
constexpr u32 RULE_RATIO = 0x06;
constexpr u32 RULE_STOCK_MINUTES = 0x08;
constexpr u32 RULE_ITEMS = 0x0C;
constexpr u8 RULE_MODE_MASK = 0x07;
constexpr u8 RULE_MODE_STOCK = 1;
constexpr u8 HANDICAP_OFF = 0;
constexpr u8 RATIO_ONE = 10;
constexpr u32 RECORD_ITEM_FREQUENCY = 0x9017BE50;
constexpr u8 ITEMS_OFF = 0;
constexpr size_t MAX_PENDING = 4096;

bool Pointer(const GuestMemory& m, u32 p)
{
  return p % 4 == 0 && m.Valid(p);
}

u32 GlobalField(const GuestMemory& m, u32 field)
{
  if (!Pointer(m, GAME_GLOBAL))
    return 0;
  const u32 global = m.Read32(GAME_GLOBAL);
  if (!Pointer(m, global + field))
    return 0;
  const u32 p = m.Read32(global + field);
  return Pointer(m, p) ? p : 0;
}

// The pointer held at `at`, or 0.
u32 Follow(const GuestMemory& m, u32 at)
{
  if (!Pointer(m, at))
    return 0;
  const u32 p = m.Read32(at);
  return p >= 0x80000000 && Pointer(m, p) ? p : 0;
}

u32 CurrentScene(const GuestMemory& m)
{
  const u32 manager = Follow(m, SCENE_MANAGER);
  return manager ? Follow(m, manager + SCENE_CURRENT) : 0;
}

std::atomic<bool> s_rules_pending{false};

std::string_view DifferingRule(const GuestMemory& m, const Orca::Mod::RankedRules& rules)
{
  const auto byte = [&m](u32 address) -> std::optional<u8> {
    return address != 0 && m.Valid(address) ? std::optional(m.Read8(address)) : std::nullopt;
  };
  const u32 rule = GlobalField(m, GLOBAL_SET_RULE);
  const std::optional<u8> mode = byte(rule ? rule + RULE_MODE : 0);
  if (!mode || (*mode & RULE_MODE_MASK) != RULE_MODE_STOCK ||
      byte(rule + RULE_STOCKS) != rules.stocks)
  {
    return "stocks";
  }
  if (byte(rule + RULE_STOCK_MINUTES) != rules.time_minutes)
    return "timeMinutes";
  if (byte(RECORD_ITEM_FREQUENCY) != ITEMS_OFF)
    return "items";
  if (byte(rule + RULE_HANDICAP) != HANDICAP_OFF)
    return "handicap";
  if (byte(rule + RULE_RATIO) != RATIO_ONE)
    return "damageRatio";
  return {};
}

std::optional<ResultBlock> ReadBlock(const GuestMemory& m, u32 info,
                                     const std::optional<Orca::Mod::RankedRules>& ranked_rules)
{
  if (!info || !m.Valid(info + RESULT_PORTS + 4 * RESULT_PORT_SIZE))
    return std::nullopt;
  ResultBlock b;
  b.mode = m.Read8(info + RESULT_MODE);
  if (ranked_rules)
    b.differing_rule = DifferingRule(m, *ranked_rules);
  b.stage = m.Read16(info + RESULT_STAGE);
  b.end = m.Read16(info + RESULT_END);
  if (m.Valid(info + RESULT_DECISION))
    b.decision = m.Read8(info + RESULT_DECISION);
  for (u32 port = 0; port < 4; ++port)
  {
    const u32 rec = info + RESULT_PORTS + port * RESULT_PORT_SIZE;
    PortResult& p = b.ports[port];
    const u8 type = m.Read8(rec + PORT_TYPE);
    p.present = type != TYPE_NONE;
    p.human = type == TYPE_HUMAN;
    if (!p.present)
      continue;
    p.character = m.Read8(rec + PORT_CHARACTER);
    p.team = m.Read8(rec + PORT_TEAM);
    const u8 stocks = m.Read8(rec + PORT_STOCKS);
    p.stocks = stocks == 0xFF ? -1 : stocks;
    p.place = m.Read8(rec + PORT_PLACE);
  }
  b.teams = m.Read8(info + RESULT_IS_TEAMS) != 0 && !EarlyResultsOff();
  b.firsts = m.Read8(info + RESULT_FIRSTS);
  b.first_teams = m.Read8(info + RESULT_FIRST_TEAMS);
  for (u32 i = 0; i < b.team.size(); ++i)
  {
    const u32 rec = info + RESULT_TEAMS + i * RESULT_TEAM_SIZE;
    if (!m.Valid(rec + TEAM_RANK) || !m.Valid(rec + TEAM_PLAYING))
      continue;
    b.team[i].playing = m.Read8(rec + TEAM_PLAYING) != 0;
    b.team[i].rank = m.Read8(rec + TEAM_RANK);
  }
  return b;
}

// A port of a team game whose team's rank was read.
bool TeamRanked(const ResultBlock& block, int port)
{
  const int team = block.ports[port].team;
  return block.teams && team >= 0 && team < static_cast<int>(block.team.size()) &&
         block.team[team].playing && block.team[team].rank >= 0;
}
}

bool EarlyResultsOff()
{
  static const bool s_off = [] {
    const char* v = std::getenv("ORCA_TEST_NO_EARLY_RESULT");
    const bool off = v && std::string_view(v) == "1" && TestKnobsAllowed();
    if (off)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Result at game set: off (ORCA_TEST_NO_EARLY_RESULT=1): results are "
                               "decided on the results screen, as before");
    }
    return off;
  }();
  return s_off;
}

GameResult FromRecord(const SetBlock::SetState& set, int index)
{
  GameResult g;
  if (index < 0 || index >= SetBlock::MAX_RECORDS)
  {
    g.why = "limit";
    return g;
  }
  g.from_set_block = true;
  const SetBlock::GameRecord& r = set.records[index];
  const auto value = [](u8 v) { return v == 0xFF ? -1 : int(v); };
  g.start = static_cast<int>(r.start & 0x7FFFFFFF);
  g.frame = g.start;
  g.number = index + 1;
  g.how = static_cast<int>(r.how);
  g.tiebreak = r.tiebreak;
  g.timeout = r.timeout;
  g.stage = value(r.stage);
  for (int i = 0; i < 2; ++i)
  {
    g.characters[i] = value(r.characters[i]);
    g.stocks[i] = value(r.stocks[i]);
    g.ledge[i] = r.ledge[i];
  }
  if (r.winner < 2)
  {
    g.kind = GameResult::Kind::Win;
    g.winner_port = r.winner;
  }
  else
  {
    g.kind = GameResult::Kind::Draw;
  }
  return g;
}

Reading ReadResults(const GuestMemory& m, const std::optional<Orca::Mod::RankedRules>& ranked_rules)
{
  Reading r;
  const std::string scene = ReadSceneName(m);
  if (scene == "scMelee")
    r.scene = Reading::Scene::Fight;
  else if (scene == "scMemoryChange")
    r.scene = Reading::Scene::Between;
  else if (scene == "scVsResult")
    r.scene = Reading::Scene::Results;
  if (r.scene != Reading::Scene::Results)
    return r;
  if (const auto block = ReadBlock(m, GlobalField(m, GLOBAL_RESULT_INFO), ranked_rules))
    r.block = *block;
  return r;
}

std::optional<EndRead> ReadEnd(const GuestMemory& m,
                               const std::optional<Orca::Mod::RankedRules>& ranked_rules)
{
  const u32 scene = CurrentScene(m);
  if (!scene || !m.Valid(scene + MELEE_STATE) || ReadSceneName(m) != "scMelee")
    return std::nullopt;
  EndRead end;
  end.state = m.Read8(scene + MELEE_STATE);
  // The scene object is kept between fights and only its start() clears the bit: on the first
  // frame of a later fight the byte still says game set, the fight before's, and the result block
  // is that fight's too. The rule operator is not made yet then (it is at every real game set).
  end.game_set = (end.state & MELEE_STATE_GAME_SET) != 0 && Follow(m, scene + MELEE_RULE) != 0;
  if (!end.game_set)
    return end;
  if (const u32 info = Follow(m, scene + MELEE_OPERATOR_INFO); info && m.Valid(info + OPERATOR_FLAGS))
    end.quit = (m.Read8(info + OPERATOR_FLAGS) & OPERATOR_QUIT) != 0;
  const u32 info = GlobalField(m, GLOBAL_RESULT_INFO);
  if (!info || !m.Valid(info + RESULT_DECISION))
    return end;
  end.decision = m.Read8(info + RESULT_DECISION);
  end.block = ReadBlock(m, info, ranked_rules);
  end.stats = RankedSet::ReadPlayerStats(m);
  if (const u32 rule = Follow(m, scene + MELEE_SUDDEN_RULE))
  {
    const u32 sudden = Follow(m, rule + RULE_RESULT_INFO);
    if (sudden && m.Valid(sudden + RESULT_DECISION))
      end.sudden = ReadBlock(m, sudden, std::nullopt);
  }
  return end;
}

GameResult Judge(const ResultBlock& block, int frame)
{
  GameResult g;
  g.frame = frame;
  if (!block.differing_rule.empty())
  {
    g.why = fmt::format("rules-{}", block.differing_rule);
    return g;
  }
  if (block.decision == 9 || (block.decision == 0 && block.end != 1))
  {
    g.why = "nocontest";
    return g;
  }
  const auto& p = block.ports;
  if (p[2].present || p[3].present)
  {
    g.players = 4;
    std::array<int, 3> teams{};
    int first = -1, winning_team = -1;
    bool tied = false;
    for (int port = 0; port < 4; ++port)
    {
      if (!p[port].present || !p[port].human)
      {
        g.why = "ports";
        return g;
      }
      if (p[port].team < 0 || p[port].team > 2)
      {
        g.why = "teams";
        return g;
      }
      ++teams[p[port].team];
      g.characters[port] = p[port].character;
      g.stocks[port] = p[port].stocks;
      if (block.teams && !TeamRanked(block, port))
      {
        g.why = "teams";
        return g;
      }
      if (block.teams ? block.team[p[port].team].rank == 0 : p[port].place == 0)
      {
        if (first < 0)
        {
          first = port;
          winning_team = p[port].team;
        }
        else
          tied |= winning_team != p[port].team;
      }
    }
    int pairs = 0;
    for (int count : teams)
      pairs += count == 2;
    if (pairs != 2 || first < 0)
    {
      g.why = "teams";
      return g;
    }
    g.stage = block.stage;
    g.timeout = block.mode == 0 || block.decision == 1;
    if (tied)
      g.kind = GameResult::Kind::Draw;
    else
    {
      g.kind = GameResult::Kind::Win;
      g.winner_port = first;
      for (int port = 3; port >= 0; --port)
      {
        if (p[port].team != winning_team)
          continue;
        g.winning_ports |= 1u << port;
        // Its best player's port, as an older build names the winner.
        if (p[port].place == 0)
          g.winner_port = port;
      }
    }
    return g;
  }
  if (!p[0].present || !p[1].present || !p[0].human || !p[1].human || p[2].present || p[3].present)
  {
    g.why = "ports";
    return g;
  }
  g.stage = block.stage;
  for (int i = 0; i < 2; ++i)
  {
    g.characters[i] = p[i].character;
    g.stocks[i] = p[i].stocks;
  }
  g.timeout = block.mode == 0 || (p[0].stocks > 0 && p[1].stocks > 0);
  bool first0 = p[0].place == 0, first1 = p[1].place == 0;
  if (TeamRanked(block, 0) && TeamRanked(block, 1) && p[0].team != p[1].team)
  {
    first0 = block.team[p[0].team].rank == 0;
    first1 = block.team[p[1].team].rank == 0;
  }
  if (first0 && first1)
  {
    g.kind = GameResult::Kind::Draw;
  }
  else if (first0 || first1)
  {
    g.kind = GameResult::Kind::Win;
    g.winner_port = first0 ? 0 : 1;
  }
  else
  {
    g.why = "nocontest";
  }
  return g;
}

bool TiedForFirst(const ResultBlock& block)
{
  return (block.teams ? block.first_teams : block.firsts) > 1;
}

namespace
{
EndVerdict Undecided(std::string why)
{
  EndVerdict v;
  v.why = std::move(why);
  return v;
}

// The record the results screen would make of `block`, or what its judge would say of it.
EndVerdict Verdict(const ResultBlock& block, const std::optional<SetBlock::SetState>& set,
                   const std::optional<SetBlock::Header>& header, int frame)
{
  EndVerdict v;
  if (set)
  {
    const auto after = RankedSet::StepAsResults(*set, header->ruleset, block,
                                                static_cast<u32>(frame), header->best_of_5);
    if (!after || set->games >= SetBlock::MAX_RECORDS)
      return Undecided("the set would record no game from this block");
    v.result = FromRecord(*after, set->games);
    v.result.set_done = after->done;
    v.result.set_winner = after->done == 1 && after->winner < 2 ? after->winner : -1;
  }
  else
  {
    v.result = Judge(block, frame);
    if (v.result.why == "nocontest")
      return Undecided("no player is in first place");
  }
  v.kind = EndVerdict::Kind::Decided;
  v.result.early = true;
  v.result.decided_frame = frame;
  return v;
}

// Whether every value the judges go by could be read.
std::string Unreadable(const ResultBlock& block)
{
  if ((block.teams ? block.first_teams : block.firsts) < 1)
    return "nobody is in first place";
  for (int port = 0; port < 4; ++port)
  {
    const PortResult& p = block.ports[port];
    if (block.teams && p.present && p.team >= 0 && p.team < 3 && !TeamRanked(block, port))
      return fmt::format("the rank of port {}'s team is not readable", port + 1);
  }
  return {};
}
}

EndVerdict DecideAtGameSet(const EndRead& end, const std::optional<SetBlock::SetState>& set,
                           const std::optional<SetBlock::Header>& header, int frame)
{
  if (!end.game_set || !end.block)
    return Undecided("the result block is not readable");
  if (end.decision < DECISION_TIME_UP || end.decision > DECISION_TEAM_WIN)
    return Undecided(fmt::format("decision {} is no win and no time-up", end.decision));
  if (set && !header)
    return Undecided("the set's header is not readable");
  if (std::string why = Unreadable(*end.block); !why.empty())
    return Undecided(std::move(why));
  if (set && RankedSet::JudgesTimeOut(header->ruleset))
  {
    // Without the snapshot the results screen would call the game a tie once the sudden death ran.
    if (end.decision == DECISION_TIME_UP && !(set->fight_flags & SetBlock::FIGHT_TIMEUP))
      return Undecided("time up with no snapshot of the stocks and percents");
  }
  else if (TiedForFirst(*end.block))
  {
    EndVerdict v;
    v.kind = EndVerdict::Kind::Pending;
    return v;
  }
  return Verdict(*end.block, set, header, frame);
}

EndVerdict DecideAtSuddenDeath(const ResultBlock& first, const EndRead& end,
                               const std::optional<SetBlock::SetState>& set,
                               const std::optional<SetBlock::Header>& header, int frame)
{
  if (!end.game_set || !end.block || !end.sudden)
    return Undecided("the sudden death's result is not readable");
  const ResultBlock& sudden = *end.sudden;
  if (end.decision == DECISION_NO_CONTEST || end.decision == DECISION_NO_CONTEST_2)
    return Undecided(fmt::format("the game's own result says no contest ({})", end.decision));
  if (sudden.decision < DECISION_TIME_UP || sudden.decision > DECISION_TEAM_WIN)
    return Undecided(fmt::format("the sudden death's decision is {}", sudden.decision));
  if (set && !header)
    return Undecided("the set's header is not readable");
  // Two in first place: Brawl breaks that tie by its statistics and then a random number.
  const int firsts = first.teams ? sudden.first_teams : sudden.firsts;
  if (firsts != 1)
    return Undecided(fmt::format("{} in first place in the sudden death", firsts));
  ResultBlock block = *end.block;
  int winner = -1;
  if (first.teams)
  {
    for (int team = 0; team < 3; ++team)
    {
      if (!sudden.team[team].playing || sudden.team[team].rank != 0)
        continue;
      if (winner >= 0)
        return Undecided("two teams are ranked first in the sudden death");
      winner = team;
    }
    if (winner < 0 || !first.team[winner].playing || first.team[winner].rank != 0)
      return Undecided("the sudden death's winner was not one of the tied teams");
    for (int team = 0; team < 3; ++team)
      block.team[team].rank = team == winner ? 0 : 1;
    block.first_teams = 1;
  }
  else
  {
    for (int port = 0; port < 4; ++port)
    {
      if (!sudden.ports[port].present || sudden.ports[port].place != 0)
        continue;
      if (winner >= 0)
        return Undecided("two players are ranked first in the sudden death");
      winner = port;
    }
    if (winner < 0 || !first.ports[winner].present || first.ports[winner].place != 0)
      return Undecided("the sudden death's winner was not one of the tied players");
    for (int port = 0; port < 4; ++port)
    {
      if (block.ports[port].present)
        block.ports[port].place = port == winner ? 0 : 1;
    }
    block.firsts = 1;
  }
  if (std::string why = Unreadable(block); !why.empty())
    return Undecided(std::move(why));
  return Verdict(block, set, header, frame);
}

namespace
{
std::string Describe(const GameResult& g)
{
  const char* const kind = g.kind == GameResult::Kind::Win  ? "win" :
                           g.kind == GameResult::Kind::Draw ? "draw" :
                                                              "void";
  return fmt::format("{}{}, winner port {}{}, how {}, stocks {}/{}/{}/{}, ledge {}/{}, timeout {}, "
                     "tiebreak {}",
                     kind, g.why.empty() ? std::string() : fmt::format(" ({})", g.why),
                     g.winner_port < 0 ? 0 : g.winner_port + 1,
                     g.winning_ports ? fmt::format(" (ports mask {:x})", g.winning_ports) :
                                       std::string(),
                     g.how, g.stocks[0], g.stocks[1], g.stocks[2], g.stocks[3], g.ledge[0],
                     g.ledge[1], g.timeout ? 1 : 0, g.tiebreak ? 1 : 0);
}

std::string Describe(const ResultBlock& b)
{
  std::string text =
      fmt::format("decision {}, firsts {}/teams {}, team game {}, mode {}, stage {}", b.decision,
                  b.firsts, b.first_teams, b.teams ? 1 : 0, b.mode, b.stage);
  for (int port = 0; port < 4; ++port)
  {
    const PortResult& p = b.ports[port];
    if (p.present)
    {
      text += fmt::format(", p{} {} char {} team {} place {} stocks {}", port + 1,
                          p.human ? "human" : "cpu", p.character, p.team, p.place, p.stocks);
    }
  }
  for (int team = 0; b.teams && team < 3; ++team)
  {
    text += fmt::format(", team {} {} rank {}", team, b.team[team].playing ? "plays" : "absent",
                        b.team[team].rank);
  }
  return text;
}

bool SameOutcome(const GameResult& a, const GameResult& b)
{
  return a.kind == b.kind && a.winner_port == b.winner_port && a.why == b.why &&
         a.winning_ports == b.winning_ports && a.players == b.players && a.stocks == b.stocks &&
         a.characters == b.characters && a.stage == b.stage && a.how == b.how &&
         a.ledge == b.ledge && a.timeout == b.timeout && a.tiebreak == b.tiebreak;
}
}
void ResultsTracker::Reset()
{
  m_pending.clear();
  m_have_last = false;
  m_last_frame = -1;
  m_last = {};
  m_in_game = false;
  m_after_fight = false;
  m_scene_start = -1;
  m_fight_left = -1;
  m_have_set = false;
  m_set_games = 0;
  m_have_fight = false;
  m_fight_start = -1;
  m_fight_counted = false;
  if (m_end.early)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Result at game set: WARNING: the game decided at frame {} is let go before its "
                   "results screen: its first replay stays",
                   m_end.frame);
  }
  m_end = {};
  m_later.clear();
  m_gate = {};
  m_read_frame = -1;
}

bool ResultsTracker::SetFightOpen(const SetBlock::SetState& set) const
{
  return m_have_fight && m_fight_counted && set.fight &&
         (set.fight_flags & SetBlock::FIGHT_SEEN) &&
         static_cast<int>(set.fight_start & 0x7FFFFFFF) == m_fight_start;
}

std::optional<ResultsTracker::OpenGame> ResultsTracker::OpenGameStart() const
{
  if (!m_started || !m_have_last || m_end.early)
    return std::nullopt;
  // A ranked set: the fight the set block says is running, by the start its record will carry.
  if (m_last.set)
  {
    if (SetFightOpen(*m_last.set))
      return OpenGame{m_fight_start, "set record", true};
    return std::nullopt;
  }
  if (m_in_game && m_scene_start >= 0)
    return OpenGame{m_scene_start, "scene start", false};
  return std::nullopt;
}

std::optional<Reading::Scene> ResultsTracker::FinalScene() const
{
  if (!m_have_last)
    return std::nullopt;
  return m_last.scene;
}

std::optional<Reading::Scene> ResultsTracker::LatestScene() const
{
  if (!m_pending.empty())
    return m_pending.rbegin()->second.scene;
  return FinalScene();
}

void ResultsTracker::Store(int frame, const Reading& reading, u64 resyncs)
{
  if (!m_started || resyncs != m_resyncs)
  {
    if (m_started && (m_in_game || m_scene_start >= 0 || m_have_fight || !m_pending.empty()))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Results: started over at frame {} (the frame count was set anew, {} -> {}): "
                     "{}; {} frames not yet confirmed are dropped, the last confirmed was {}",
                     frame, m_resyncs, resyncs,
                     m_in_game ? fmt::format("WARNING: the game that began at frame {} is dropped "
                                             "with no result", m_scene_start) :
                     m_have_fight ? fmt::format("the set's fight from frame {} is forgotten",
                                                m_fight_start) :
                                    std::string("no game was open"),
                     m_pending.size(), m_have_last ? m_last_frame : -1);
    }
    Reset();
    m_started = true;
    m_resyncs = resyncs;
  }
  if (m_have_last && frame <= m_last_frame)
    return;
  const bool game_set = reading.end && reading.end->game_set;
  if (const auto before = m_pending.find(frame); before != m_pending.end() && !game_set &&
                                                 before->second.end && before->second.end->game_set)
  {
    static int s_said = 0;
    if (++s_said <= 40)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Result at game set: game set went back: frame {} re-run without it",
                     frame);
    }
    if (m_read_frame == frame)
      m_read_frame = -1;
  }
  if (game_set && m_read_frame < 0)
  {
    m_read_frame = frame;
    m_read_at = std::chrono::steady_clock::now();
  }
  m_pending[frame] = reading;
  while (m_pending.size() > MAX_PENDING)
    m_pending.erase(m_pending.begin());
}

void ResultsTracker::Rebase(int frame, const Reading& reading, u64 resyncs)
{
  int scene_start = -1;
  if (m_have_last && !m_last.set && (frame == m_last_frame || frame == m_last_frame + 1))
    scene_start = m_scene_start;
  Reset();
  m_started = true;
  m_resyncs = resyncs;
  m_have_last = true;
  m_last_frame = frame;
  m_last = reading;
  if (reading.set)
  {
    m_have_set = true;
    m_set_games = reading.set->games;
    if (reading.set->fight && (reading.set->fight_flags & SetBlock::FIGHT_SEEN))
    {
      m_have_fight = true;
      m_fight_start = static_cast<int>(reading.set->fight_start & 0x7FFFFFFF);
    }
  }
  else if (reading.scene == Reading::Scene::Fight)
  {
    m_scene_start = scene_start >= 0 ? scene_start : frame;
  }
  else if (reading.scene == Reading::Scene::Between && scene_start >= 0)
  {
    m_scene_start = scene_start;
    m_after_fight = true;
  }
}

void ResultsTracker::Adopt(u64 resyncs)
{
  if (!m_started)
    return;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Results: kept across the session's end (count {} -> {}): {}, {} frames not yet "
                 "confirmed, the last confirmed was {}",
                 m_resyncs, resyncs,
                 m_in_game ? fmt::format("a game is open, begun at frame {}", m_scene_start) :
                 m_have_fight ? fmt::format("the set's fight from frame {} is known",
                                            m_fight_start) :
                                std::string("WARNING: no game is open, so the results screen will "
                                            "report nothing"),
                 m_pending.size(), m_have_last ? m_last_frame : -1);
  m_resyncs = resyncs;
}

void ResultsTracker::Shift(int delta)
{
  if (delta == 0)
    return;
  if (m_have_last)
    m_last_frame += delta;
  if (m_scene_start >= 0)
    m_scene_start += delta;
  if (m_fight_left >= 0)
    m_fight_left += delta;
  std::map<int, Reading> pending;
  for (auto& [frame, reading] : m_pending)
    pending.emplace(frame + delta, std::move(reading));
  m_pending = std::move(pending);
  for (int* frame : {&m_end.frame, &m_end.left_frame, &m_read_frame})
  {
    if (*frame >= 0)
      *frame += delta;
  }
  if (m_end.early)
  {
    GameResult& g = *m_end.early;
    g.decided_frame += delta;
    if (g.end_frame >= 0)
      g.end_frame += delta;
    // A set record's own numbers are not this PC's frames.
    if (!g.from_set_block)
    {
      g.frame += delta;
      g.start += delta;
    }
  }
}

void ResultsTracker::CloseEarly(const char* why)
{
  if (m_end.early || m_end.closed)
    return;
  m_end.closed = true;
  NOTICE_LOG_FMT(ROLLBACK, "Result at game set: this game will not be decided at game set: {}", why);
}

// A frame of the open counted game's fight scene.
void ResultsTracker::FightFrame(int frame, const Reading& r, const EarlyGate& gate, int start,
                                int confirmed, std::vector<GameResult>& out)
{
  End& e = m_end;
  const bool agreed = gate.session && gate.seats_plugged && frame < gate.stop_frame;
  if (agreed)
    e.had_session = true;
  else if (e.had_session)
    CloseEarly(gate.session ? "a player of it was unplugged" : "its session ended");
  if (!r.end)
    return;
  const EndRead& end = *r.end;
  if (e.early)
  {
    // The raw bit still set without a rule operator is the fight's last frames, not a sudden death.
    if (!end.game_set && !(end.state & MELEE_STATE_GAME_SET) && !e.sudden)
    {
      e.sudden = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Result at game set: sudden death began at frame {} (D8 {:02x}); it does not "
                     "count, the game was decided at frame {}",
                     frame, end.state, e.frame);
    }
    const bool no_contest =
        end.decision == DECISION_NO_CONTEST || end.decision == DECISION_NO_CONTEST_2;
    if ((end.quit || no_contest) && !e.later_noted)
    {
      e.later_noted = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Result at game set: later event ignored: {} at frame {} after the decision",
                     end.quit ? "quit bit" : fmt::format("decision {}", end.decision), frame);
    }
    return;
  }
  if (!end.game_set)
  {
    if (e.pending && !e.sudden && !(end.state & MELEE_STATE_GAME_SET))
    {
      e.sudden = true;
      m_read_frame = -1;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Result at game set: sudden death began at frame {} (D8 {:02x}, bit 0x20 {})",
                     frame, end.state, end.state & 0x20 ? 1 : 0);
    }
    return;
  }
  const bool second = e.pending && e.sudden;
  if (e.seen && !second)
    return;
  e.seen = true;
  e.pending = false;
  if (second)
    e.stats.percent = end.stats.percent;
  else
    e.stats = end.stats;
  const auto& percent = e.stats.percent;
  const auto& grabs = e.stats.edge_grabs;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Game end numbers: frame {}{}: percent {}/{}/{}/{}, edge grabs {}/{}/{}/{} (ports "
                 "1 to 4, -1: not known)",
                 frame, second ? " (sudden death, the grabs are those before it)" : "", percent[0],
                 percent[1], percent[2], percent[3], grabs[0], grabs[1], grabs[2], grabs[3]);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Result at game set: frame {} confirmed (confirmed frame {}, {} frames and {} ms "
                 "after first read)",
                 frame, confirmed,
                 (m_pending.empty() ? frame : m_pending.rbegin()->first) - frame,
                 m_read_frame < 0 ? -1 :
                                    std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - m_read_at)
                                        .count());
  const std::string block = end.block ? Describe(*end.block) : std::string("block not readable");
  if (e.closed || !agreed)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Result at game set: NOT decided at frame {}: {} ({})", frame,
                   e.had_session ? "the session ended before game set was final" :
                                   "no session agreed on this frame",
                   block);
    e.closed = true;
    return;
  }
  EndVerdict v = second ? DecideAtSuddenDeath(e.first, end, r.set, r.header, frame) :
                          DecideAtGameSet(end, r.set, r.header, frame);
  if (second)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Result at game set: sudden death game set at frame {}: R' {} -> {}",
                   frame, end.sudden ? Describe(*end.sudden) : std::string("not readable"),
                   v.kind == EndVerdict::Kind::Decided ?
                       Describe(v.result) :
                       fmt::format("NOT decided ({})", v.why));
  }
  if (v.kind == EndVerdict::Kind::Undecided)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Result at game set: NOT decided at frame {}: {} ({})", frame, v.why,
                   block);
    e.closed = true;
    return;
  }
  e.frame = frame;
  if (v.kind == EndVerdict::Kind::Pending)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Result at game set: PENDING at frame {}: tie (firsts {}, teams {}), "
                             "waiting for a sudden death",
                   frame, end.block->firsts, end.block->first_teams);
    e.pending = true;
    e.first = *end.block;
    return;
  }
  GameResult& g = v.result;
  if (g.start < 0)
    g.start = start;
  if (g.kind != GameResult::Kind::Void)
    g.stats = e.stats;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Result at game set: DECIDED at frame {}: {}, source {}, block hash {:016x} ({}){}",
                 frame, Describe(g), r.set ? "set record copy" : "results block",
                 Rollback::Harness::HashBytes(reinterpret_cast<const u8*>(block.data()),
                                              block.size()),
                 block, EarlyResultsOff() ? "; not acted on (ORCA_TEST_NO_EARLY_RESULT=1)" : "");
  if (EarlyResultsOff())
  {
    e.closed = true;
    return;
  }
  if (r.set)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Ranked set: early record of game {}: winner {}, how {}, ledge {}/{}, snapshot "
                   "stocks {}/{} percent {}/{}, set {}-{} before it{}",
                   g.number, g.winner_port + 1, g.how, g.ledge[0], g.ledge[1],
                   r.set->snap_stocks[0], r.set->snap_stocks[1], r.set->snap_percent[0],
                   r.set->snap_percent[1], r.set->wins[0], r.set->wins[1],
                   g.set_done ? " (set end not acted on until the results screen)" : "");
  }
  e.set_done = std::exchange(g.set_done, 0);
  e.set_winner = std::exchange(g.set_winner, -1);
  e.early = g;
  out.push_back(std::move(g));
}

// The fight scene can be left and come back to for a sudden death: the fight is over when a scene
// that is neither it nor the one between comes up.
void ResultsTracker::NoteFightLeft(int frame, Reading::Scene before, Reading::Scene scene)
{
  using Scene = Reading::Scene;
  if (before == Scene::Fight && scene != Scene::Fight)
    m_end.left_frame = frame;
  if (m_end.early && scene != Scene::Fight && scene != Scene::Between)
    TellFightLeft(frame);
}

void ResultsTracker::TellFightLeft(int frame)
{
  if (std::exchange(m_end.left_told, true))
    return;
  m_end.early->end_frame = m_end.left_frame >= 0 ? m_end.left_frame : frame;
  m_later.push_back({DecidedLater::Kind::FightLeft, *m_end.early});
}

// `later`: the result read the way it was before games were decided at game set, if there is one.
void ResultsTracker::FinishDecided(const GameResult* later, int frame)
{
  TellFightLeft(frame);
  DecidedLater over{DecidedLater::Kind::Over, *m_end.early};
  over.agrees = later && SameOutcome(*m_end.early, *later);
  // A set that recorded nothing here (a no contest after game set, the block gone with the room)
  // still had this game: the record made at game set says how it stands.
  const bool own = later && later->from_set_block;
  over.set_done = own ? later->set_done : m_end.set_done;
  over.set_winner = own ? later->set_winner : m_end.set_winner;
  NOTICE_LOG_FMT(ROLLBACK, "Result at game set: {}: early {{{}}} later {{{}}}, frame {}, set end {}",
                 over.agrees ? "results screen agrees" :
                 later       ? "WARNING: differs, the early result stands" :
                               "WARNING: no later result, the early result stands",
                 Describe(*m_end.early), later ? Describe(*later) : std::string("none"), frame,
                 over.set_done);
  m_later.push_back(std::move(over));
  m_end = {};
  m_end.closed = true;
  m_read_frame = -1;
}

std::vector<GameResult> ResultsTracker::Confirm(int confirmed, int plug_frame,
                                                std::vector<int>* starts)
{
  using Scene = Reading::Scene;
  std::vector<GameResult> out;
  const EarlyGate gate = std::exchange(m_gate, {});
  if (gate.session)
    confirmed = std::min(confirmed, gate.final_frame);
  for (auto it = m_pending.begin(); it != m_pending.end() && it->first <= confirmed;
       it = m_pending.erase(it))
  {
    const int frame = it->first;
    const Reading& r = it->second;
    const bool follows = m_have_last && frame == m_last_frame + 1;
    if (!follows)
    {
      m_in_game = false;
      m_after_fight = false;
      m_scene_start = -1;
      if (m_end.early && !m_end.early->from_set_block)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Result at game set: WARNING: the frames jumped ({} -> {}): the game decided "
                       "at frame {} is not followed further, its first replay stays",
                       m_last_frame, frame, m_end.frame);
        m_end = {};
      }
      if (m_have_last && !m_end.early)
        m_end.closed = true;
    }
    const Scene before = follows ? m_last.scene : Scene::Other;
    NoteFightLeft(frame, before, r.scene);
    if (r.set)
    {
      const SetBlock::SetState& set = *r.set;
      if (set.fight && (set.fight_flags & SetBlock::FIGHT_SEEN))
      {
        const int start = static_cast<int>(set.fight_start & 0x7FFFFFFF);
        if (!m_have_fight || start != m_fight_start)
        {
          if (follows)  // else the tracker only started over: the same fight
            ResultsSave::FightBegan();
          if (m_end.early)
            FinishDecided(nullptr, frame);
          m_end = {};
          if (m_read_frame < frame)  // the game before's
            m_read_frame = -1;
          m_have_fight = true;
          m_fight_start = start;
          m_fight_counted = start - 1 > plug_frame;
          if (starts && start - 1 > plug_frame)
            starts->push_back(start);
          m_fight_left = -1;
        }
      }
      // The frame this set's fight scene was left, for the replay code (the record's result
      // reports the fight's START as its frame; the recording is found by where the game ended).
      if (before == Scene::Fight && r.scene != Scene::Fight)
        m_fight_left = frame;
      if (r.scene == Scene::Fight && SetFightOpen(set))
        FightFrame(frame, r, gate, m_fight_start, confirmed, out);
      if (!m_have_set || set.games < m_set_games)
      {
        m_have_set = true;
        m_set_games = set.games;
      }
      for (; m_set_games < set.games; ++m_set_games)
      {
        GameResult g = FromRecord(set, m_set_games);
        // The set recorded a game: the fight that was open has its result (OpenGameStart).
        m_fight_counted = false;
        if (m_set_games + 1 == set.games && set.done)
        {
          g.set_done = set.done;
          g.set_winner = set.done == 1 && set.winner < 2 ? set.winner : -1;
        }
        // Whoever has left since: the game was counted when it was decided.
        if (m_end.early && g.start == m_end.early->start)
        {
          FinishDecided(&g, frame);
          continue;
        }
        if (g.start >= 0 && g.start - 1 <= plug_frame)
          continue;
        g.end_frame = m_fight_left >= 0 ? m_fight_left : frame;
        if (g.start == m_fight_start && g.kind != GameResult::Kind::Void)
          g.stats = m_end.stats;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay result frames: source set record, game {}: reported frame {} (the "
                       "fight's start {}, unchanged), end frame {} ({}); the record was seen at "
                       "frame {}, scene {} (before it {})",
                       g.number, g.frame, g.start, g.end_frame,
                       m_fight_left >= 0 ? "the first frame after the fight scene" :
                                           "WARNING: the fight scene was not seen to end, the "
                                           "frame the record was seen at is used",
                       frame, static_cast<int>(r.scene), static_cast<int>(before));
        out.push_back(std::move(g));
      }
      // The set may record the game a frame after its results screen came up.
      if (m_end.early && m_end.left_told && !SetFightOpen(set))
        FinishDecided(nullptr, frame);
      m_in_game = false;
      m_after_fight = false;
      m_scene_start = -1;
      m_last = r;
      m_last_frame = frame;
      m_have_last = true;
      continue;
    }
    m_have_set = false;
    switch (r.scene)
    {
    case Scene::Fight:
      if (before != Scene::Fight)
      {
        if (m_scene_start >= 0 && m_after_fight)
        {
          m_after_fight = false;
        }
        else
        {
          if (follows)
            ResultsSave::FightBegan();
          m_in_game = follows && frame - 1 > plug_frame;
          m_after_fight = false;
          m_scene_start = frame;
          m_fight_left = -1;
          if (m_end.early)
            FinishDecided(nullptr, frame);
          m_end = {};
          if (m_read_frame < frame)  // the game before's
            m_read_frame = -1;
          if (m_in_game && starts)
            starts->push_back(m_scene_start);
        }
      }
      if (m_in_game)
        FightFrame(frame, r, gate, m_scene_start, confirmed, out);
      break;
    case Scene::Between:
      if (m_scene_start >= 0 && before == Scene::Fight)
      {
        m_after_fight = true;
        m_fight_left = frame;
      }
      break;
    case Scene::Results:
      if (m_in_game)
      {
        // The frame the fight was left, equal on both PCs in all 29 fights looked at; the
        // results scene's own first frame was one apart in 5 of 25.
        const int end_frame = m_fight_left >= 0 ? m_fight_left : frame;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Results: the game's result carries frame {} ({}); the results scene came up "
                       "at frame {}",
                       end_frame,
                       m_fight_left >= 0 ? "the first frame after the fight scene" :
                                           "WARNING: the fight's end was not seen",
                       frame);
        GameResult g = Judge(r.block, end_frame);
        g.start = m_scene_start;
        if (g.kind != GameResult::Kind::Void)
          g.stats = m_end.stats;
        if (m_end.early)
          FinishDecided(&g, frame);
        else
          out.push_back(std::move(g));
        m_fight_left = -1;
        if (!r.block.differing_rule.empty())
        {
          NOTICE_LOG_FMT(ROLLBACK, "Orca result: frame {}: not rated, its {} is not the ranked rules'",
                         frame, r.block.differing_rule);
        }
      }
      m_in_game = false;
      m_scene_start = -1;
      m_after_fight = false;
      break;
    case Scene::Other:
      if (m_in_game && !m_end.early)
      {
        GameResult g;
        g.frame = frame;
        g.start = m_scene_start;
        g.why = "nocontest";
        out.push_back(g);
      }
      m_in_game = false;
      m_scene_start = -1;
      m_after_fight = false;
      break;
    }
    if (m_end.early && m_end.left_told)
      FinishDecided(nullptr, frame);
    m_last = r;
    m_last_frame = frame;
    m_have_last = true;
  }
  return out;
}

ResultsTracker& Tracker()
{
  static ResultsTracker tracker;
  return tracker;
}

bool ResultsVerified()
{
  return Builtin().Active() && Builtin().Describe().results;
}

namespace
{
void NoteFightEdge(const GuestMemory& memory, const Reading& reading, int frame,
                   bool resimulating)
{
  constexpr int MOST_FIGHT_EDGE_NOTES = 400;
  static Reading::Scene s_scene_before = Reading::Scene::Other;
  static int s_notes = 0;
  const bool fight = reading.scene == Reading::Scene::Fight;
  const bool fight_before = s_scene_before == Reading::Scene::Fight;
  s_scene_before = reading.scene;
  if (fight == fight_before || s_notes >= MOST_FIGHT_EDGE_NOTES)
    return;
  ++s_notes;
  NOTICE_LOG_FMT(ROLLBACK, "Results: {} the fight at frame {}{}: {}",
                 fight ? "entered" : "left", frame, resimulating ? " (re-run)" : "",
                 DescribeSceneRead(memory));
}

// Once per fight and kind of pass (live, re-run): what the first game set looked like.
void NoteGameSet(const GuestMemory& memory, const Reading& reading, int frame, bool resimulating)
{
  static std::array<bool, 2> s_noted{};
  if (reading.scene != Reading::Scene::Fight)
    s_noted = {};
  if (!reading.end || !reading.end->game_set || std::exchange(s_noted[resimulating ? 1 : 0], true))
    return;
  const u32 scene = CurrentScene(memory);
  const u32 rule = Follow(memory, scene + MELEE_RULE);
  const u32 end_object = Pointer(memory, scene + MELEE_END_OBJECT) ?
                             memory.Read32(scene + MELEE_END_OBJECT) :
                             0;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Result at game set: game set first read at frame {} (pass {}): D8 {:02x}, {}, quit "
                 "{}; scMelee+0x60 {:08x}, rule {:08x} vtable {:08x}",
                 frame, resimulating ? "re-run" : "live", reading.end->state,
                 reading.end->block ? Describe(*reading.end->block) :
                                      fmt::format("decision {}, block not readable",
                                                  reading.end->decision),
                 reading.end->quit ? 1 : 0, end_object, rule, rule ? memory.Read32(rule) : 0);
}
}

void ReadResultsFrame(const Core::CPUThreadGuard& guard, int frame, bool resimulating)
{
  if (!ResultsVerified())
    return;
  GuardMemory memory(guard);
  const Orca::Mod::ModInfo* mod = Orca::Mod::ActiveMod();
  const std::optional<Orca::Mod::RankedRules> ranked_rules =
      mod ? mod->manifest.ranked_rules : std::nullopt;
  Reading reading = ReadResults(memory, ranked_rules);
  if (reading.scene == Reading::Scene::Fight)
    reading.end = ReadEnd(memory, ranked_rules);
  if (reading.end && !reading.end->game_set && (reading.end->state & MELEE_STATE_GAME_SET))
  {
    // One line per run of such frames: a later fight's first frame, or an ended fight's last ones.
    static int s_stale_said = 0;
    static int s_stale_last = -2;
    const bool first_of_run = frame != s_stale_last && frame != s_stale_last + 1;
    s_stale_last = frame;
    if (first_of_run && ++s_stale_said <= 200)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Result at game set: stale game set bit ignored at frame {} (pass {}): "
                     "D8 {:02x} with no rule operator (the first frame of a later fight, or the "
                     "last frames of an ended one)",
                     frame, resimulating ? "re-run" : "live", reading.end->state);
    }
  }
  NoteFightEdge(memory, reading, frame, resimulating);
  NoteGameSet(memory, reading, frame, resimulating);
  if (Builtin().Describe().ruleset != Orca::Engine::Ruleset::None)
  {
    if (const auto header = SetBlock::ReadHeader(memory);
        header && header->mode == SetBlock::Mode::Ranked)
    {
      reading.set = SetBlock::ReadSet(memory);
      reading.header = header;
    }
  }
  if (Orca::Net::ReplayScope::NetworkPlaying())
    Tracker().Rebase(frame, reading, Orca::Events::Resyncs());
  else
    Tracker().Store(frame, reading, Orca::Events::Resyncs());
}

void RequestQueueRules()
{
  if (Builtin().ProfileRuleset() == Orca::Engine::Ruleset::Brawl)
    s_rules_pending = true;
}

int WriteQueueRules(GuestMemory& memory)
{
  const u32 rule = GlobalField(memory, GLOBAL_SET_RULE);
  if (!rule || !memory.Valid(rule + RULE_ITEMS))
    return 0;
  int changed = 0;
  const auto set = [&](u32 offset, u8 value) {
    if (memory.Read8(rule + offset) == value)
      return;
    memory.Write8(rule + offset, value);
    ++changed;
  };
  set(RULE_MODE, 1);
  set(RULE_STOCKS, 3);
  set(RULE_STOCK_MINUTES, 8);
  set(RULE_ITEMS, 0);
  return changed;
}

void ApplyQueueRules(const Core::CPUThreadGuard& guard, bool alone)
{
  if (!s_rules_pending.exchange(false))
    return;
  if (!alone)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Matchmaking: no rules preset: the game wasn't alone");
    return;
  }
  GuardMemory memory(guard);
  const int changed = WriteQueueRules(memory);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Matchmaking: the rules preset (3 stocks, 8:00, items off), {} byte(s) "
                 "changed",
                 changed);
}
}
