// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Match-start sync for gameplay-only rollback (port guide G4 steps 2-5, roadmap step 3 "local
// menus"). Two PCs that reached a fight by their own menus differ everywhere outside the fight;
// these are the values that must be made equal before the fight's first simulated frame, and the
// key both sides compare before they play.
//
// Everything here reads or writes guest memory only; the messages and the barrier that carry
// these between the PCs are the session's (OnlineMatch).

#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}
namespace Memory
{
class MemoryManager;
}

namespace Rollback::MatchSync
{
// The countdown runs on fixed input up to this game frame; the session's frame 0 is this frame
// (the loader thread writes the set until about game frame 95).
constexpr u32 DEFAULT_START_FRAME = 120;
// Part of the setup hash: a change in how the countdown's input is built must not pair with an
// older build.
constexpr u8 COUNTDOWN_INPUT_VERSION = 1;
// The task id counter's value at every match start.
constexpr u32 SERIAL_COUNTER_START = 0x10000;

// The three RNG words every match starts from (g_mtRand's seed, the second generator's seed,
// libc's rand state), from the room's seed and the match's number in the room. std::seed_seq is
// fully specified, so every compiler gives the same words.
std::array<u32, 3> MatchSeeds(u32 session_seed, u32 match_index);

// gfTask ids: every live task whose id the counter would hand out again moves to
// an id of its own (0x7FFF0000 and up). Call whenever the counter is written back. Returns how
// many moved; `names` (optional) receives "name old -> new" for the log.
int MoveTaskIdsOutOf(const Core::CPUThreadGuard& guard, u32 counter, std::string* names = nullptr);

struct SyncBlock
{
  std::array<u8, 0x18> game_frame{};  // g_GameFrame: +4 frame counter, +0xC delta, +0x14 persistent
  u32 app_counter = 0;                // gfApplication +0x100
  std::array<u32, 3> rng{};
  u32 serial = 0;                     // the task id counter
  std::array<u32, 4> start_pos{};     // the stage's fighter start points (stMelee +0x1B4)
  bool has_start_pos = false;
  bool valid = false;
  bool operator==(const SyncBlock&) const = default;
};
SyncBlock ReadSyncBlock(const Memory::MemoryManager& memory);
// The joiner takes the host's block: the frame counters, the delta when finite, the app counter,
// the RNG words, the task id counter (with MoveTaskIdsOutOf) and the start points when the host's
// are a shuffle of its own. Returns a line for the log saying what changed.
std::string WriteSyncBlock(const Core::CPUThreadGuard& guard, const SyncBlock& block);
std::string Describe(const SyncBlock& block);
// Wire form: fixed 0x40 bytes, big-endian. Unpack rejects any other size.
std::vector<u8> Pack(const SyncBlock& block);
std::optional<SyncBlock> Unpack(std::span<const u8> bytes);

// The scheduler's 71 task lists (17 category, 40 group, 14 priority) as task names in list
// order. Two PCs that built the same scene by different routes can hold the same tasks in a
// different order, and the order is the order they update in.
using TaskOrder = std::vector<std::vector<std::string>>;
TaskOrder TaskOrderNames(const Memory::MemoryManager& memory);
// Relinks the lists to `want`'s name order (tasks of one name keep their order). The number of
// lists changed, or -1 if the task sets differ (nothing is written then).
int ApplyTaskOrder(const Core::CPUThreadGuard& guard, const TaskOrder& want);
u64 TaskOrderHash(const TaskOrder& order);
std::size_t TaskCount(const TaskOrder& order);
// Wire form: names joined by ',' and lists by '\n'. Limits (128 lists, 4096 tasks a
// list, 64 characters a name).
std::string Pack(const TaskOrder& order);
std::optional<TaskOrder> UnpackTaskOrder(std::string_view text);

// The match setup both PCs must agree on, part by part so a mismatch can name the part: the
// init block (stage, mode, time), each port's character, kind, stocks, costume and team, the
// rules, the item switch, the Special Brawl rows.
struct SetupPart
{
  std::string name;
  std::vector<u8> bytes;
  bool in_key = true;  // false: logged for comparison, not hashed (per-PC until it is synced)
};
std::vector<SetupPart> SetupParts(const Memory::MemoryManager& memory);
// 0 when the setup can't be read.
u64 SetupHash(const std::vector<SetupPart>& parts, u32 start_frame = DEFAULT_START_FRAME,
              u8 countdown_version = COUNTDOWN_INPUT_VERSION);
// "name hash" for every part, for the log; `other`, when given, marks the parts that differ.
std::string DescribeSetup(const std::vector<SetupPart>& parts);
// The names of the parts in the key whose bytes differ (or exist on one side only).
std::vector<std::string> SetupDifference(const std::vector<SetupPart>& mine,
                                         const std::vector<SetupPart>& theirs);

// gmGlobalModeMelee's init block (+0x08, 0x20 bytes); empty when unreadable. The joiner takes
// only the stage-variant byte (+0x14) from the host's.
constexpr u32 INIT_BLOCK_SIZE = 0x20;
constexpr u32 INIT_BLOCK_VARIANT = 0x14;
std::vector<u8> InitBlock(const Memory::MemoryManager& memory);
// Bit per port whose kind is human in the match setup.
u32 HumanPorts(const Memory::MemoryManager& memory);

// The first frame of the match simulation: the game frame counter is 1 and the persistent
// counter is past it. The barrier stands here.
bool IsSimStart(const Memory::MemoryManager& memory, u32* game_frame = nullptr);
// The game frame counter alone (g_GameFrame +4); 0 when unreadable.
u32 GameFrame(const Memory::MemoryManager& memory);

// The scene manager's queued scene is the fight (scMelee) and the current one is not: the pass
// about to run switches to it.
bool NextSceneIsMelee(const Memory::MemoryManager& memory);

// The start of a match, before the fight scene loads anything: the three RNG words from `seeds`,
// the task id counter to SERIAL_COUNTER_START, live task ids moved out of its way. Returns a line
// for the log.
std::string WriteMatchStart(const Core::CPUThreadGuard& guard, const std::array<u32, 3>& seeds);

// Stage 3d, the setup by message. The whole match setup is gmGlobalModeMelee from +0x08 to its
// end (0x318 bytes): the match's init data (stage, mode, time, item switch, ratios; 0x90 bytes)
// and the seven player entries (0x5C each). Local menus: the host's is the match's; the joiner
// takes all of it but each entry's name-tag number (+0x18), which is a slot in each PC's own save.
constexpr u32 MATCH_SETUP_SIZE = 0x318;
constexpr u32 PLAYER_ENTRY_SIZE = 0x5C;
constexpr u32 NO_NAME_TAG = 0x78;
std::vector<u8> MatchSetup(const Memory::MemoryManager& memory);
// Writes the host's setup over this game's. Returns a line for the log naming what changed.
std::string TakeHostSetup(const Core::CPUThreadGuard& guard, std::span<const u8> host_setup);
// One port's entry (0x5C bytes); empty when unreadable.
std::vector<u8> PlayerEntry(const Memory::MemoryManager& memory, u32 port);
// The picks that are the player's own, from the entry their PC built: character (+0), costume
// (+5, +6), team (+0xB) and name (+0xC, 5 characters). Nothing is taken from an entry that is not
// a human's or whose values are out of range. Returns a line for the log.
std::string TakePlayerPicks(const Core::CPUThreadGuard& guard, u32 port,
                            std::span<const u8> their_entry);
// A port's name-tag number in the setup (NO_NAME_TAG: none, or unreadable).
u32 NameTagOf(const Memory::MemoryManager& memory, u32 port);
bool WriteNameTag(const Core::CPUThreadGuard& guard, u32 port, u32 tag);
// The rule struct the menus build the setup from (g_GameGlobal +0x1C, 0x20 bytes with the Special
// Brawl rows); empty when unreadable. Write returns a line for the log.
constexpr u32 RULE_BLOCK_SIZE = 0x20;
std::vector<u8> RuleBlock(const Memory::MemoryManager& memory);
std::string WriteRuleBlock(const Core::CPUThreadGuard& guard, std::span<const u8> rule);
// The controller layouts the fight plays with (g_PadConfig, 0xB9 bytes); empty when unreadable.
std::vector<u8> PadLayouts(const Memory::MemoryManager& memory);
std::string WritePadLayouts(const Core::CPUThreadGuard& guard, std::span<const u8> layouts);
// Test knobs (this PC's own setup, before it is sent): a character and costume for a port, a
// stage. Each returns a line for the log.
std::string TestWritePick(const Core::CPUThreadGuard& guard, u32 port, u8 character, u8 costume);
// `song`: also the match's song (init data +0x54: category << 24 | song id; a value with no
// category keeps the category already there).
std::string TestWriteStage(const Core::CPUThreadGuard& guard, u16 stage,
                           std::optional<u32> song = std::nullopt);
// The distinct task names of a snapshot's lists, for the log (what the scene really built).
std::string TaskNames(const TaskOrder& order, std::size_t most_chars = 1800);

// Stage 3d slice 2: following the other PC through the menus by writing the menus' own exits.
struct MenuState
{
  bool readable = false;
  std::string scene;
  u32 exit_code = 0;  // scene manager +0x284
  u32 step = 0;       // scene manager +0x288: 1 running, 2 the scene asks to leave
  bool stage_readable = false;
  u16 stage = 0;      // the stage the stage select last chose (g_GameGlobal +0x14, +0x22)
  u8 variant = 0;     // +0x24
  bool css_task = false;
  u32 css_result = 0;     // muSelCharTask +0x40: 0 while choosing
  u32 css_countdown = 0;  // +0x5F8
  std::array<u32, 4> player_kind{};  // each panel: 0 none, 1 human, 2 CPU
  std::array<u32, 4> char_kind{};    // 0x28 none, 0x29 random
  // The stage select's task (scene +0x3AC), as Subspace's stage code reads it.
  bool sss_task = false;
  u32 sss_state = 0;      // +0x224: 0 choosing, 2 a stage was taken
  u32 sss_clock = 0;      // +0x250
  u32 sss_sel_kind = 0;   // +0x254: 1 a stage, 0 random
  u32 sss_taken = 0;      // +0x258: the stage taken
};
// While the stage select shows a stage as taken (state 2): makes that stage `stage` with
// `variant`, as Subspace's stage strikes do. `done`: the task now holds them.
std::string WriteTakenStage(const Core::CPUThreadGuard& guard, u16 stage, u8 variant, bool* done);
MenuState ReadMenuState(const Memory::MemoryManager& memory);
// A player's panel on the character select (muSelCharPlayerArea): what the screen's own exit
// copies into the match's players. Stage 3d slice 3 (lock-in): each PC sends its own with the
// "scene" message when it leaves the character select, and a PC that has to follow without the
// other player's coin press writes theirs here first.
struct CssPanel
{
  bool readable = false;
  u32 player_kind = 0;    // +0x1B4: 0 none, 1 human, 2 CPU
  u32 char_kind = 0x28;   // +0x1B8: 0x28 none, 0x29 random
  u32 colour = 0;         // +0x1BC
  u8 gm_kind = 0;         // +0x444
  u8 gm_file = 0;         // +0x445
  // This PC's reading only (never sent): the panel's coin is still on a hand. The screen's exit
  // then treats the player as "random" whatever the panel holds.
  bool coin_readable = false;
  bool coin_on_hand = false;
  bool Same(const CssPanel& o) const
  {
    // The two game-side bytes are results of these two, so they are not compared.
    return char_kind == o.char_kind && colour == o.colour;
  }
};
CssPanel ReadCssPanel(const Memory::MemoryManager& memory, u32 port);
std::string DescribePanel(const CssPanel& panel);
// Writes their character and colour into this PC's panel for `port` and puts their coin down.
// Only a human panel on a running character select; `done`: the panel now holds them.
std::string WriteCssPanel(const Core::CPUThreadGuard& guard, u32 port, const CssPanel& theirs,
                          bool* done);
std::string DescribeMenu(const MenuState& state);
// Character select to the stage select, as if `starter_port` had pressed Start; only when every
// port of `human_ports` has a character on its panel. `done`: something was written.
std::string ForceCharacterSelectForward(const Core::CPUThreadGuard& guard, u32 human_ports,
                                        u32 starter_port, bool* done);
// Stage select back to the character select (forward goes by a pressed A, never by a write).
std::string ForceStageSelectBack(const Core::CPUThreadGuard& guard, bool* done);

// Everything one PC holds at the first simulated frame that the barrier compares or copies, and
// its wire form (one text body: the sync block in hex, the setup parts, then the task order).
struct Snapshot
{
  SyncBlock block;
  std::vector<SetupPart> parts;
  TaskOrder order;
};
Snapshot TakeSnapshot(const Memory::MemoryManager& memory);
std::string Pack(const Snapshot& snapshot);
std::optional<Snapshot> UnpackSnapshot(std::string_view text);
// What taking `theirs` would change here, without changing anything: one line for the log.
// `all_same`, when given, is set when nothing differs.
std::string Compare(const Snapshot& mine, const Snapshot& theirs, bool* all_same = nullptr);

// Diagnostic lines (NOTICE), one fight's worth on each PC for the summary script to compare:
// at the fight scene's first loop top (what ApplyMatchStart would overwrite), and at the first
// simulated frame (what the barrier would compare and copy).
void LogSceneEntry(const Memory::MemoryManager& memory, u32 fight);
void LogSimStart(const Memory::MemoryManager& memory, u32 fight);
}  // namespace Rollback::MatchSync
