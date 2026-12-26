// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <climits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/MatchTypes.h"
#include "Core/Orca/Games/Brawl/SetBlock.h"
#include "Core/Orca/Mod.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::UX
{
class GuestMemory;

struct PortResult
{
  bool present = false;
  bool human = false;
  int character = -1;
  int stocks = -1;
  int place = -1;
  int team = -1;
  bool operator==(const PortResult&) const = default;
};

struct TeamResult
{
  bool playing = false;
  int rank = -1;
  bool operator==(const TeamResult&) const = default;
};

struct ResultBlock
{
  int mode = -1;
  int stage = -1;
  int end = 0;
  int decision = 0;
  std::array<PortResult, 4> ports{};
  std::string_view differing_rule;
  // A team game: the winner is the team ranked first. A port's `place` is the player's OWN rank
  // there, and the best single player can be on the losing team.
  bool teams = false;
  int firsts = -1;       // players in first place
  int first_teams = -1;  // teams in first place
  std::array<TeamResult, 3> team{};
  bool operator==(const ResultBlock&) const = default;
};

// What a frame of the fight scene says of the game's end (nothing is written to the game).
struct EndRead
{
  u8 state = 0;           // the byte at scMelee + 0xD8
  bool game_set = false;  // its bit 0x80
  bool quit = false;
  int decision = -1;
  // Only on a game set frame, and only when every pointer to it could be followed.
  std::optional<ResultBlock> block;
  // The sudden death's own result, which Brawl keeps apart until the fight ends. Means nothing
  // unless a sudden death was played.
  std::optional<ResultBlock> sudden;
  Orca::Engine::PlayerStats stats;  // only on a game set frame
  bool operator==(const EndRead&) const = default;
};

struct Reading
{
  using Scene = Orca::Engine::SceneKind;
  Scene scene = Scene::Other;
  ResultBlock block;
  std::optional<SetBlock::SetState> set;
  std::optional<SetBlock::Header> header;  // beside `set`
  std::optional<EndRead> end;              // the fight scene only
  bool operator==(const Reading&) const = default;
};

Reading ReadResults(const GuestMemory& memory,
                    const std::optional<Orca::Mod::RankedRules>& ranked_rules = std::nullopt);

std::optional<EndRead> ReadEnd(const GuestMemory& memory,
                               const std::optional<Orca::Mod::RankedRules>& ranked_rules =
                                   std::nullopt);

using Orca::Engine::GameResult;

GameResult FromRecord(const SetBlock::SetState& set, int index);

GameResult Judge(const ResultBlock& block, int frame);

// ORCA_TEST_NO_EARLY_RESULT=1: everything as before results were decided at "GAME!" (the logs stay).
// Both PCs must have it or neither: in ranked it changes what is counted.
bool EarlyResultsOff();

// Brawl's own test for a sudden death.
bool TiedForFirst(const ResultBlock& block);

struct EndVerdict
{
  enum class Kind
  {
    Undecided,  // left to the results screen, as before
    Pending,    // a tie: a sudden death should follow
    Decided,
  };
  Kind kind = Kind::Undecided;
  std::string why;
  // Decided. `frame` and `start` are what the results screen would report; set_done as the set's
  // record has it.
  GameResult result;
};
// The game set at `frame`. `set` and `header`: a ranked set's block as of that frame.
EndVerdict DecideAtGameSet(const EndRead& end, const std::optional<SetBlock::SetState>& set,
                           const std::optional<SetBlock::Header>& header, int frame);
// The game set of the sudden death that broke the tie in `first` (the block at the first game set).
EndVerdict DecideAtSuddenDeath(const ResultBlock& first, const EndRead& end,
                               const std::optional<SetBlock::SetState>& set,
                               const std::optional<SetBlock::Header>& header, int frame);

// Whether the frames the next Confirm consumes may decide a game before its results screen: only
// frames every player of the game really played, and that no rollback can change any more.
struct EarlyGate
{
  bool session = false;        // the fight's session exists now
  bool seats_plugged = false;  // every seat the open game needs is still plugged
  int final_frame = -1;        // Session::FinalFrame()
  int stop_frame = INT_MAX;    // the frame an unplug leaves too few players at
};

class ResultsTracker
{
public:
  void Store(int frame, const Reading& reading, u64 resyncs);
  std::vector<GameResult> Confirm(int confirmed, int plug_frame,
                                  std::vector<int>* starts = nullptr);
  // Holds for the next Confirm alone. Without it that Confirm decides nothing early.
  void SetEarlyGate(const EarlyGate& gate) { m_gate = gate; }
  // The open game was cut short: it is not decided early any more, its results screen finishes it.
  void CloseEarly(const char* why);
  // The game that was decided at game set and whose results screen has not been reached yet.
  const std::optional<GameResult>& DecidedGame() const { return m_end.early; }
  // What came later of a game decided at game set. Filled by Confirm, which returns none of it: the
  // game was reported when it was decided. In order, FightLeft and then Over, once each.
  struct DecidedLater
  {
    enum class Kind
    {
      FightLeft,  // the fight is over (a sudden death included): game.end_frame is its end
      Over,       // the results screen came up, or was skipped
    };
    Kind kind = Kind::FightLeft;
    GameResult game;  // the result decided at game set, never the later reading
    bool agrees = true;
    // Over, a ranked set's game: how the set stands with it (GameResult::set_done / set_winner).
    int set_done = 0;
    int set_winner = -1;
  };
  std::vector<DecidedLater> TakeDecidedLater() { return std::exchange(m_later, {}); }
  void Reset();
  void Rebase(int frame, const Reading& reading, u64 resyncs);
  // Local menus: this PC's frame count jumps forward by `delta` when a fight's session starts
  // (both PCs take one agreed number). Everything the tracker holds by frame moves with it, so
  // the frames after the jump still follow the ones before it.
  void Shift(int delta);
  // Local menus: a fight's session ended with its scene and this PC's frames run straight on into
  // the results screen. That end counts as a resync for everything else, and Store starts over
  // on one, which dropped the open game before its result was read (runs 132538 and 134349: "a
  // game began" and never "a game ended"; in ranked "a game began" twice). The tracker keeps what
  // it holds and takes the new count as its own.
  void Adopt(u64 resyncs);
  std::optional<Reading::Scene> FinalScene() const;
  std::optional<Reading::Scene> LatestScene() const;
  // Partial replays (2026-12-22): the start of the counted game that is open now (it began with
  // every player plugged and no result has been confirmed for it), and where the number comes
  // from. None when no counted game is open. Reads confirmed frames only; changes nothing.
  struct OpenGame
  {
    int start = -1;
    const char* source = "";
    // From a ranked set's record: under local menus `start` is then the number both PCs agreed
    // on, not a frame of this PC.
    bool from_set = false;
  };
  // None for a game that was decided at game set: nothing of it is left to cut.
  std::optional<OpenGame> OpenGameStart() const;

private:
  bool SetFightOpen(const SetBlock::SetState& set) const;
  void FightFrame(int frame, const Reading& reading, const EarlyGate& gate, int start,
                  int confirmed, std::vector<GameResult>& out);
  void NoteFightLeft(int frame, Reading::Scene before, Reading::Scene scene);
  void TellFightLeft(int frame);
  void FinishDecided(const GameResult* later, int frame);
  std::map<int, Reading> m_pending;
  u64 m_resyncs = 0;
  bool m_started = false;
  bool m_have_last = false;
  int m_last_frame = -1;
  Reading m_last;
  bool m_in_game = false;
  bool m_after_fight = false;
  int m_scene_start = -1;
  // The first frame after the fight scene, for the result's frame: the results scene itself
  // comes up 4-7 frames later and not on the same frame on both PCs (gameplay-only rollback).
  int m_fight_left = -1;
  bool m_have_set = false;
  int m_set_games = 0;
  bool m_have_fight = false;
  int m_fight_start = -1;
  // The set's fight from m_fight_start began with every player plugged (OpenGameStart).
  bool m_fight_counted = false;
  EarlyGate m_gate;
  // The open game's end, from its first game set on.
  struct End
  {
    bool had_session = false;
    bool closed = false;  // never decided early
    bool seen = false;
    bool pending = false;  // tied at `first`
    bool sudden = false;   // the sudden death began
    int frame = -1;
    ResultBlock first;
    // Of the last game set seen; the grabs stay the first one's.
    Orca::Engine::PlayerStats stats;
    std::optional<GameResult> early;
    int set_done = 0;  // as the record made at game set has them; `early` carries none
    int set_winner = -1;
    int left_frame = -1;
    bool left_told = false;
    bool later_noted = false;
  };
  End m_end;
  std::vector<DecidedLater> m_later;
  // When this PC first read the game set, for the log alone.
  int m_read_frame = -1;
  std::chrono::steady_clock::time_point m_read_at;
};

ResultsTracker& Tracker();

void ReadResultsFrame(const Core::CPUThreadGuard& guard, int frame, bool resimulating);

bool ResultsVerified();

void RequestQueueRules();
void ApplyQueueRules(const Core::CPUThreadGuard& guard, bool alone);
int WriteQueueRules(GuestMemory& memory);
}
