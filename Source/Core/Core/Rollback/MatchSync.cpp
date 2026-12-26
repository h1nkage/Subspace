// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/MatchSync.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <random>
#include <set>

#include <fmt/format.h>
#include <xxh3.h>

#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/MMU.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/System.h"

namespace Rollback::MatchSync
{
namespace
{
using Region::GuestRead;

// Addresses: vanilla RSBE01 rev 2 (port guide "Address check against vanilla rev 2"). The two
// marked "run time" are not checkable from the files (allocated or .bss): every read checks the
// pointer, and the fight-start log lines show what was found.
constexpr u32 TASK_SCHEDULER_PTR = 0x805A0068;     // g_taskScheduler
constexpr u32 OBJECT_SERIAL_COUNTER = 0x8059C668;  // TaskIdCounter
constexpr u32 MTRAND_DEFAULT_SEED = 0x805A00BC;    // g_mtRand +4
constexpr u32 MTRAND_OTHER_SEED = 0x805A0424;      // the second generator +4
constexpr u32 LIBC_RAND_NEXT = 0x8059FF58;
constexpr u32 APPLICATION_PTR = 0x8059FFAC;        // g_gfApplication
constexpr u32 APP_FRAME_COUNTER = 0x100;
constexpr u32 GAME_FRAME = 0x901812A0;             // g_GameFrame (run time)
constexpr u32 GAME_FRAME_SIZE = 0x18;
constexpr u32 GAME_FRAME_COUNTER = 0x04;
constexpr u32 GAME_FRAME_DELTA = 0x0C;
constexpr u32 GAME_FRAME_PERSISTENT = 0x14;
constexpr u32 STAGE_PTR = 0x80B8A428;              // Stage* of the match (run time)
constexpr u32 STAGE_START_POS = 0x1B4;
constexpr u32 GAME_GLOBAL_PTR = 0x805A00E0;        // g_GameGlobal
constexpr u32 GG_MODE_MELEE = 0x08;
constexpr u32 GG_SET_RULE = 0x1C;
constexpr u32 MODE_MELEE_SIZE = 0x320;
constexpr u32 MM_INIT = 0x08;
constexpr u32 MM_IS_TEAMS = 0x13;                  // init block +0x0B
constexpr u32 MM_ITEM_SWITCH = 0x30;
constexpr u32 ITEM_SWITCH_SIZE = 0x10;
constexpr u32 MM_PLAYERS = 0x98;
constexpr u32 MM_PLAYER_SIZE = 0x5C;
constexpr u32 PI_CHARACTER = 0x00, PI_KIND = 0x01, PI_STOCKS = 0x04, PI_COSTUME = 0x05;
constexpr u32 PI_TEAM = 0x0B, PI_HANDICAP = 0x26;
constexpr u32 SET_RULE_SIZE = 0x10;
constexpr u32 SET_RULE_HANDICAP = 5;
constexpr u32 SET_RULE_SPECIAL = 0x18, SET_RULE_SPECIAL_SIZE = 8;
constexpr u32 PAD_CONFIG = 0x805B7480;             // g_PadConfig: controller layouts (run time)
constexpr u32 PAD_CONFIG_SIZE = 0xB9;

// gfTask and gfTaskScheduler.
constexpr u32 TASK_ID_OFF = 0x28;
constexpr u32 TASK_NEXT_OFF = 8;
constexpr u32 SCHED_LISTS = 0x14;
constexpr u32 SCHED_LIST_COUNT = 17;
constexpr u32 SCHED_SUSPEND_LIST = 0x130;
constexpr u32 KEPT_TASK_ID_BASE = 0x7FFF0000;
struct TaskListKind
{
  u32 head_base, prev_off, next_off, count;
};
constexpr std::array<TaskListKind, 3> TASK_LISTS{
    {{0x14, 4, 8, 17}, {0x58, 0xC, 0x10, 40}, {0xF8, 0x14, 0x18, 14}}};
constexpr std::size_t MAX_TASK_LISTS = 128;
constexpr std::size_t MAX_TASKS_PER_LIST = 4096;
constexpr std::size_t MAX_TASK_NAME = 64;

void WriteU32(const Core::CPUThreadGuard& guard, u32 address, u32 value)
{
  if (Region::IsMemAddr(address, 4))
    PowerPC::MMU::HostWrite<u32>(guard, value, address);
}

std::string Hex(std::span<const u8> bytes)
{
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const u8 b : bytes)
    out += fmt::format("{:02x}", b);
  return out;
}

std::optional<u32> ModeMelee(const GuestRead& g)
{
  const auto global = g.Ptr32(GAME_GLOBAL_PTR);
  return global ? g.Ptr32(*global + GG_MODE_MELEE) : std::nullopt;
}

std::optional<u32> StageStartPosAddr(const GuestRead& g)
{
  const auto stage = g.Ptr32(STAGE_PTR);
  if (!stage || !g.Ptr(*stage + STAGE_START_POS, 16))
    return std::nullopt;
  return *stage + STAGE_START_POS;
}

std::vector<std::vector<std::pair<u32, std::string>>> ReadTaskLists(const GuestRead& g)
{
  std::vector<std::vector<std::pair<u32, std::string>>> out;
  const auto sched = g.Ptr32(TASK_SCHEDULER_PTR);
  for (const auto& kind : TASK_LISTS)
  {
    for (u32 i = 0; i < kind.count; ++i)
    {
      std::vector<std::pair<u32, std::string>> seq;
      if (sched)
      {
        auto t = g.Ptr32(*sched + kind.head_base + 4 * i);
        while (t && seq.size() < MAX_TASKS_PER_LIST)
        {
          std::string name = "?";
          if (const auto np = g.Ptr32(*t))
            name = g.CStr(*np, 48).value_or("?");
          // The wire form's separators never appear in a name.
          if (name.empty() || name.size() > MAX_TASK_NAME ||
              name.find_first_of(",\n") != std::string::npos)
          {
            name = "?";
          }
          seq.emplace_back(*t, std::move(name));
          t = g.Ptr32(*t + kind.next_off);
        }
      }
      out.push_back(std::move(seq));
    }
  }
  return out;
}

void PutU32(std::vector<u8>& out, u32 value)
{
  for (int shift = 24; shift >= 0; shift -= 8)
    out.push_back(static_cast<u8>(value >> shift));
}

u32 GetU32(std::span<const u8> bytes, std::size_t at)
{
  return (u32{bytes[at]} << 24) | (u32{bytes[at + 1]} << 16) | (u32{bytes[at + 2]} << 8) |
         bytes[at + 3];
}
}  // namespace

std::array<u32, 3> MatchSeeds(u32 session_seed, u32 match_index)
{
  // The third word is a tag of its own: a seed for Subspace's sync.
  std::seed_seq seq{session_seed, match_index, 0x53534d31u};
  std::array<u32, 3> out;
  seq.generate(out.begin(), out.end());
  out[0] &= 0x7fffffff;
  out[1] &= 0x7fffffff;
  return out;
}

int MoveTaskIdsOutOf(const Core::CPUThreadGuard& guard, u32 counter, std::string* names)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto sched = g.Ptr32(TASK_SCHEDULER_PTR);
  if (!sched)
    return 0;
  std::vector<u32> tasks;
  std::set<u32> seen;
  for (u32 i = 0; i <= SCHED_LIST_COUNT; ++i)
  {
    const u32 head = i < SCHED_LIST_COUNT ? SCHED_LISTS + 4 * i : SCHED_SUSPEND_LIST;
    auto t = g.Ptr32(*sched + head);
    for (int n = 0; t && n < 4096 && seen.insert(*t).second; ++n)
    {
      tasks.push_back(*t);
      t = g.Ptr32(*t + TASK_NEXT_OFF);
    }
  }
  std::set<u32> kept;
  std::vector<u32> move;
  for (const u32 t : tasks)
  {
    const auto id = g.U32(t + TASK_ID_OFF);
    if (!id)
      continue;
    if (*id >= KEPT_TASK_ID_BASE && *id < 0x80000000u)
      kept.insert(*id);
    else if (*id >= counter && *id < KEPT_TASK_ID_BASE)
      move.push_back(t);
  }
  u32 next = KEPT_TASK_ID_BASE;
  for (const u32 t : move)
  {
    while (kept.contains(next))
      ++next;
    const u32 old = g.U32(t + TASK_ID_OFF).value_or(0);
    WriteU32(guard, t + TASK_ID_OFF, next);
    kept.insert(next);
    if (names && names->size() < 400)
    {
      std::string name = "?";
      if (const auto np = g.Ptr32(t))
        name = g.CStr(*np, 48).value_or("?");
      *names += fmt::format("{}{} {:#x} -> {:#x}", names->empty() ? "" : ", ", name, old, next);
    }
  }
  return static_cast<int>(move.size());
}

SyncBlock ReadSyncBlock(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  SyncBlock b;
  if (const u8* p = g.Ptr(GAME_FRAME, GAME_FRAME_SIZE))
    std::memcpy(b.game_frame.data(), p, b.game_frame.size());
  if (const auto app = g.Ptr32(APPLICATION_PTR))
    b.app_counter = g.U32(*app + APP_FRAME_COUNTER).value_or(0);
  b.rng = {g.U32(MTRAND_DEFAULT_SEED).value_or(0), g.U32(MTRAND_OTHER_SEED).value_or(0),
           g.U32(LIBC_RAND_NEXT).value_or(0)};
  b.serial = g.U32(OBJECT_SERIAL_COUNTER).value_or(0);
  if (const auto sp = StageStartPosAddr(g))
  {
    for (u32 i = 0; i < 4; ++i)
      b.start_pos[i] = g.U32(*sp + 4 * i).value_or(0);
    b.has_start_pos = true;
  }
  b.valid = true;
  return b;
}

std::string WriteSyncBlock(const Core::CPUThreadGuard& guard, const SyncBlock& b)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const SyncBlock mine = ReadSyncBlock(guard.GetSystem().GetMemory());
  std::string log;
  const auto note = [&log](std::string text) {
    log += (log.empty() ? "" : "; ") + std::move(text);
  };
  // g_GameFrame: only the two counters and, when it is a finite number, the delta are taken
  // from the host. The other words are kept (not known to differ; said so when they do).
  if (g.Ptr(GAME_FRAME, GAME_FRAME_SIZE))
  {
    for (const u32 off : {GAME_FRAME_COUNTER, GAME_FRAME_PERSISTENT})
    {
      const u32 theirs = GetU32(b.game_frame, off), ours = GetU32(mine.game_frame, off);
      if (theirs != ours)
      {
        WriteU32(guard, GAME_FRAME + off, theirs);
        note(fmt::format("g_GameFrame+{:#x} {} -> {}", off, ours, theirs));
      }
    }
    const u32 delta = GetU32(b.game_frame, GAME_FRAME_DELTA);
    if (std::isfinite(std::bit_cast<float>(delta)) &&
        delta != GetU32(mine.game_frame, GAME_FRAME_DELTA))
    {
      WriteU32(guard, GAME_FRAME + GAME_FRAME_DELTA, delta);
      note(fmt::format("frame delta {:08x} -> {:08x}", GetU32(mine.game_frame, GAME_FRAME_DELTA),
                       delta));
    }
    for (const u32 off : {0x00u, 0x08u, 0x10u})
    {
      if (GetU32(b.game_frame, off) != GetU32(mine.game_frame, off))
      {
        note(fmt::format("g_GameFrame+{:#x} differs from the host's and was kept ({:08x} "
                         "against {:08x})",
                         off, GetU32(mine.game_frame, off), GetU32(b.game_frame, off)));
      }
    }
  }
  else
  {
    note("g_GameFrame not readable");
  }
  if (const auto app = g.Ptr32(APPLICATION_PTR); app && mine.app_counter != b.app_counter)
  {
    WriteU32(guard, *app + APP_FRAME_COUNTER, b.app_counter);
    note(fmt::format("app counter {} -> {}", mine.app_counter, b.app_counter));
  }
  constexpr std::array<u32, 3> RNG{MTRAND_DEFAULT_SEED, MTRAND_OTHER_SEED, LIBC_RAND_NEXT};
  for (std::size_t i = 0; i < RNG.size(); ++i)
  {
    if (mine.rng[i] == b.rng[i])
      continue;
    WriteU32(guard, RNG[i], b.rng[i]);
    note(fmt::format("rng {} {:08x} -> {:08x}", i, mine.rng[i], b.rng[i]));
  }
  if (mine.serial != b.serial)
    note(fmt::format("task id counter {:#x} -> {:#x}", mine.serial, b.serial));
  WriteU32(guard, OBJECT_SERIAL_COUNTER, b.serial);
  std::string moved_names;
  if (const int moved = MoveTaskIdsOutOf(guard, b.serial, &moved_names))
    note(fmt::format("{} task id(s) moved out of the counter's way: {}", moved, moved_names));
  // The fighters enter after the barrier at the start points of this table: if the two PCs'
  // loads shuffled it differently, P1 would start on the other side.
  if (const auto sp = StageStartPosAddr(g); sp && b.has_start_pos)
  {
    if (mine.start_pos != b.start_pos &&
        !std::is_permutation(mine.start_pos.begin(), mine.start_pos.end(), b.start_pos.begin()))
    {
      note(fmt::format("WARNING: the host's start points are not ours shuffled; kept ours ({} {} "
                       "{} {} against {} {} {} {})",
                       mine.start_pos[0], mine.start_pos[1], mine.start_pos[2], mine.start_pos[3],
                       b.start_pos[0], b.start_pos[1], b.start_pos[2], b.start_pos[3]));
    }
    else if (mine.start_pos != b.start_pos)
    {
      for (u32 i = 0; i < 4; ++i)
        WriteU32(guard, *sp + 4 * i, b.start_pos[i]);
      note(fmt::format("start points {} {} {} {} -> {} {} {} {}", mine.start_pos[0],
                       mine.start_pos[1], mine.start_pos[2], mine.start_pos[3], b.start_pos[0],
                       b.start_pos[1], b.start_pos[2], b.start_pos[3]));
    }
  }
  else if (b.has_start_pos)
  {
    note("WARNING: no start-point table here (the host has one)");
  }
  return log.empty() ? "nothing differed" : log;
}

std::string Describe(const SyncBlock& b)
{
  if (!b.valid)
    return "not read";
  return fmt::format(
      "game frame {} persistent {} delta {:08x} (other words {:08x} {:08x} {:08x}); app counter "
      "{}; rng {:08x} {:08x} {:08x}; task id counter {:#x}; start points {}",
      GetU32(b.game_frame, GAME_FRAME_COUNTER), GetU32(b.game_frame, GAME_FRAME_PERSISTENT),
      GetU32(b.game_frame, GAME_FRAME_DELTA), GetU32(b.game_frame, 0), GetU32(b.game_frame, 8),
      GetU32(b.game_frame, 0x10), b.app_counter, b.rng[0], b.rng[1], b.rng[2], b.serial,
      b.has_start_pos ? fmt::format("{} {} {} {}", b.start_pos[0], b.start_pos[1], b.start_pos[2],
                                    b.start_pos[3]) :
                        std::string("none (no stage)"));
}

std::vector<u8> Pack(const SyncBlock& b)
{
  std::vector<u8> out(b.game_frame.begin(), b.game_frame.end());
  PutU32(out, b.app_counter);
  for (const u32 word : b.rng)
    PutU32(out, word);
  PutU32(out, b.serial);
  for (const u32 word : b.start_pos)
    PutU32(out, word);
  PutU32(out, b.has_start_pos ? 1 : 0);
  return out;  // 0x18 + 4 + 12 + 4 + 16 + 4 = 0x40
}

std::optional<SyncBlock> Unpack(std::span<const u8> bytes)
{
  if (bytes.size() != 0x40)
    return std::nullopt;
  SyncBlock b;
  std::memcpy(b.game_frame.data(), bytes.data(), b.game_frame.size());
  b.app_counter = GetU32(bytes, 0x18);
  for (std::size_t i = 0; i < 3; ++i)
    b.rng[i] = GetU32(bytes, 0x1C + 4 * i);
  b.serial = GetU32(bytes, 0x28);
  for (std::size_t i = 0; i < 4; ++i)
    b.start_pos[i] = GetU32(bytes, 0x2C + 4 * i);
  const u32 has = GetU32(bytes, 0x3C);
  if (has > 1)
    return std::nullopt;
  b.has_start_pos = has == 1;
  b.valid = true;
  return b;
}

TaskOrder TaskOrderNames(const Memory::MemoryManager& memory)
{
  TaskOrder out;
  for (const auto& seq : ReadTaskLists(GuestRead(memory)))
  {
    std::vector<std::string> names;
    names.reserve(seq.size());
    for (const auto& [address, name] : seq)
      names.push_back(name);
    out.push_back(std::move(names));
  }
  return out;
}

int ApplyTaskOrder(const Core::CPUThreadGuard& guard, const TaskOrder& want)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto sched = g.Ptr32(TASK_SCHEDULER_PTR);
  if (!sched)
    return -1;
  const auto lists = ReadTaskLists(g);
  if (lists.size() != want.size())
    return -1;
  // Every list is checked before any is written: a half-applied order is worse than ours.
  std::vector<std::vector<u32>> orders(lists.size());
  for (std::size_t li = 0; li < lists.size(); ++li)
  {
    const auto& seq = lists[li];
    std::vector<std::string> names;
    for (const auto& entry : seq)
      names.push_back(entry.second);
    if (names == want[li])
      continue;
    std::vector<std::string> a = names, b = want[li];
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b)
      return -1;
    std::map<std::string, std::deque<u32>> pools;
    for (const auto& [address, name] : seq)
      pools[name].push_back(address);
    for (const auto& name : want[li])
    {
      orders[li].push_back(pools[name].front());
      pools[name].pop_front();
    }
  }
  int changed = 0;
  std::size_t li = 0;
  for (const auto& kind : TASK_LISTS)
  {
    for (u32 i = 0; i < kind.count; ++i, ++li)
    {
      const std::vector<u32>& order = orders[li];
      if (order.empty())
        continue;
      WriteU32(guard, *sched + kind.head_base + 4 * i, order.front());
      for (std::size_t k = 0; k < order.size(); ++k)
      {
        WriteU32(guard, order[k] + kind.prev_off, k ? order[k - 1] : 0);
        WriteU32(guard, order[k] + kind.next_off, k + 1 < order.size() ? order[k + 1] : 0);
      }
      ++changed;
    }
  }
  return changed;
}

std::string Pack(const TaskOrder& order)
{
  std::string out;
  for (std::size_t li = 0; li < order.size(); ++li)
  {
    if (li)
      out += '\n';
    for (std::size_t k = 0; k < order[li].size(); ++k)
    {
      if (k)
        out += ',';
      out += order[li][k];
    }
  }
  return out;
}

std::optional<TaskOrder> UnpackTaskOrder(std::string_view text)
{
  TaskOrder out;
  std::size_t at = 0;
  for (;;)
  {
    const std::size_t end = std::min(text.find('\n', at), text.size());
    std::vector<std::string> names;
    std::string_view line = text.substr(at, end - at);
    // An empty line is an empty list; otherwise every name between commas must be non-empty.
    bool more = !line.empty();
    while (more)
    {
      const std::size_t comma = line.find(',');
      const std::string_view name = line.substr(0, comma);
      if (name.empty() || name.size() > MAX_TASK_NAME || names.size() >= MAX_TASKS_PER_LIST)
        return std::nullopt;
      names.emplace_back(name);
      more = comma != std::string_view::npos;
      if (more)
        line = line.substr(comma + 1);
    }
    out.push_back(std::move(names));
    if (out.size() > MAX_TASK_LISTS)
      return std::nullopt;
    if (end >= text.size())
      break;
    at = end + 1;
  }
  return out;
}

u64 TaskOrderHash(const TaskOrder& order)
{
  const std::string packed = Pack(order);
  return XXH3_64bits(packed.data(), packed.size());
}

std::size_t TaskCount(const TaskOrder& order)
{
  std::size_t count = 0;
  for (const auto& list : order)
    count += list.size();
  return count;
}

std::vector<SetupPart> SetupParts(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  std::vector<SetupPart> parts;
  const auto global = g.Ptr32(GAME_GLOBAL_PTR);
  const auto mm = ModeMelee(g);
  const u8* p = mm ? g.Ptr(*mm, MODE_MELEE_SIZE) : nullptr;
  if (!global || !p)
    return parts;
  parts.push_back({"init block", {p + MM_INIT, p + MM_INIT + INIT_BLOCK_SIZE}});
  const bool teams = p[MM_IS_TEAMS] != 0;
  for (u32 port = 0; port < 4; ++port)
  {
    const u8* pl = p + MM_PLAYERS + port * MM_PLAYER_SIZE;
    std::vector<u8> bytes{pl[PI_CHARACTER], pl[PI_KIND], pl[PI_STOCKS], pl[PI_COSTUME]};
    // The team in team battles only: outside them the byte holds whatever the character select
    // last left there.
    if (teams)
      bytes.push_back(pl[PI_TEAM]);
    parts.push_back({fmt::format("P{}", port + 1), std::move(bytes)});
  }
  if (const auto rule = g.Ptr32(*global + GG_SET_RULE))
  {
    if (const u8* r = g.Ptr(*rule, SET_RULE_SPECIAL + SET_RULE_SPECIAL_SIZE))
    {
      parts.push_back({"rules", {r, r + SET_RULE_SIZE}});
      // Handicap on: each port's handicap values count.
      if (r[SET_RULE_HANDICAP] == 2)
      {
        std::vector<u8> bytes;
        for (u32 port = 0; port < 4; ++port)
        {
          const u8* pl = p + MM_PLAYERS + port * MM_PLAYER_SIZE;
          bytes.push_back(pl[PI_HANDICAP]);
          bytes.push_back(pl[PI_HANDICAP + 1]);
        }
        parts.push_back({"handicaps", std::move(bytes)});
      }
      parts.push_back(
          {"special brawl", {r + SET_RULE_SPECIAL, r + SET_RULE_SPECIAL + SET_RULE_SPECIAL_SIZE}});
    }
  }
  parts.push_back({"item switch", {p + MM_ITEM_SWITCH, p + MM_ITEM_SWITCH + ITEM_SWITCH_SIZE}});
  // Controller layouts are each PC's own until they travel with the picks (step 3, gap 2):
  // logged so the two sides can be compared, not part of the key yet.
  if (const u8* cfg = g.Ptr(PAD_CONFIG, PAD_CONFIG_SIZE))
    parts.push_back({"pad layouts", {cfg, cfg + PAD_CONFIG_SIZE}, false});
  // Stage 3d: everything else of the setup (the init data past the init block, the entries'
  // other bytes), with each entry's name-tag number left out (a slot in each PC's own save).
  // Logged, not in the key, until a run shows no byte of it is each PC's own.
  {
    std::vector<u8> whole(p + MM_INIT, p + MODE_MELEE_SIZE);
    for (u32 port = 0; port < 7; ++port)
      whole[MM_PLAYERS - MM_INIT + port * MM_PLAYER_SIZE + 0x18] = 0;
    parts.push_back({"whole setup", std::move(whole), false});
    parts.push_back({"setup head", {p, p + MM_INIT}, false});
  }
  return parts;
}

u64 SetupHash(const std::vector<SetupPart>& parts, u32 start_frame, u8 countdown_version)
{
  std::vector<u8> key;
  for (const SetupPart& part : parts)
  {
    if (!part.in_key)
      continue;
    // Name and length too: a part missing on one side can't hash like the next part's bytes.
    key.insert(key.end(), part.name.begin(), part.name.end());
    PutU32(key, static_cast<u32>(part.bytes.size()));
    key.insert(key.end(), part.bytes.begin(), part.bytes.end());
  }
  if (key.empty())
    return 0;
  PutU32(key, start_frame);
  key.push_back(countdown_version);
  return XXH3_64bits(key.data(), key.size());
}

std::string DescribeSetup(const std::vector<SetupPart>& parts)
{
  if (parts.empty())
    return "not readable";
  std::string out;
  for (const SetupPart& part : parts)
  {
    // Short parts in full, long ones as a hash.
    const std::string value =
        part.bytes.size() <= 0x20 ?
            Hex(part.bytes) :
            fmt::format("#{:016x}", XXH3_64bits(part.bytes.data(), part.bytes.size()));
    out += fmt::format("{}{}{} {}", out.empty() ? "" : "; ", part.name,
                       part.in_key ? "" : " (not in the key)", value);
  }
  return out;
}

std::vector<std::string> SetupDifference(const std::vector<SetupPart>& mine,
                                         const std::vector<SetupPart>& theirs)
{
  std::vector<std::string> out;
  const auto find = [](const std::vector<SetupPart>& parts, const std::string& name) {
    return std::find_if(parts.begin(), parts.end(),
                        [&](const SetupPart& part) { return part.name == name; });
  };
  for (const SetupPart& part : mine)
  {
    if (!part.in_key)
      continue;
    const auto other = find(theirs, part.name);
    if (other == theirs.end())
      out.push_back(part.name + " (only here)");
    else if (other->bytes != part.bytes)
      out.push_back(part.name);
  }
  for (const SetupPart& part : theirs)
  {
    if (part.in_key && find(mine, part.name) == mine.end())
      out.push_back(part.name + " (only there)");
  }
  return out;
}

std::vector<u8> InitBlock(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  const auto mm = ModeMelee(g);
  const u8* p = mm ? g.Ptr(*mm + MM_INIT, INIT_BLOCK_SIZE) : nullptr;
  return p ? std::vector<u8>(p, p + INIT_BLOCK_SIZE) : std::vector<u8>();
}

u32 HumanPorts(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  const auto mm = ModeMelee(g);
  u32 ports = 0;
  for (u32 port = 0; mm && port < 4; ++port)
  {
    const u8* kind = g.Ptr(*mm + MM_PLAYERS + port * MM_PLAYER_SIZE + PI_KIND, 1);
    if (kind && *kind == 0)
      ports |= 1u << port;
  }
  return ports;
}

bool IsSimStart(const Memory::MemoryManager& memory, u32* game_frame)
{
  const GuestRead g(memory);
  const u32 fc = g.U32(GAME_FRAME + GAME_FRAME_COUNTER).value_or(0);
  const u32 pc = g.U32(GAME_FRAME + GAME_FRAME_PERSISTENT).value_or(0);
  if (game_frame)
    *game_frame = fc;
  return fc == 1 && pc > fc;
}

u32 GameFrame(const Memory::MemoryManager& memory)
{
  return GuestRead(memory).U32(GAME_FRAME + GAME_FRAME_COUNTER).value_or(0);
}

bool NextSceneIsMelee(const Memory::MemoryManager& memory)
{
  constexpr u32 SCENE_MANAGER_PTR = 0x805A0060;  // as Region::ReadSceneState
  const GuestRead g(memory);
  const auto manager = g.Ptr32(SCENE_MANAGER_PTR);
  if (!manager)
    return false;
  const u32 current = g.U32(*manager + 0x4).value_or(0);
  const u32 next = g.U32(*manager + 0x8).value_or(0);
  if (!Region::IsMemAddr(next, 4) || next == current)
    return false;
  const auto name = g.Ptr32(next);
  return name && g.CStr(*name, 40).value_or("") == "scMelee";
}

std::string WriteMatchStart(const Core::CPUThreadGuard& guard, const std::array<u32, 3>& seeds)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const std::array<u32, 3> before{g.U32(MTRAND_DEFAULT_SEED).value_or(0),
                                  g.U32(MTRAND_OTHER_SEED).value_or(0),
                                  g.U32(LIBC_RAND_NEXT).value_or(0)};
  const u32 serial_before = g.U32(OBJECT_SERIAL_COUNTER).value_or(0);
  WriteU32(guard, MTRAND_DEFAULT_SEED, seeds[0]);
  WriteU32(guard, MTRAND_OTHER_SEED, seeds[1]);
  WriteU32(guard, LIBC_RAND_NEXT, seeds[2]);
  WriteU32(guard, OBJECT_SERIAL_COUNTER, SERIAL_COUNTER_START);
  std::string moved_names;
  const int moved = MoveTaskIdsOutOf(guard, SERIAL_COUNTER_START, &moved_names);
  return fmt::format("rng {:08x} {:08x} {:08x} -> {:08x} {:08x} {:08x}; task id counter {:#x} -> "
                     "{:#x}; {} task id(s) moved out of its way{}{}",
                     before[0], before[1], before[2], seeds[0], seeds[1], seeds[2], serial_before,
                     SERIAL_COUNTER_START, moved, moved ? ": " : "", moved_names);
}

namespace
{
constexpr u32 MM_PLAYER_COUNT = 7;
constexpr u32 PI_NAME_TAG = 0x18;
constexpr u32 INIT_STAGE_KIND = 0x12;  // gmMeleeInitData m_stageKind (u16)
static_assert(MM_INIT + MATCH_SETUP_SIZE == MODE_MELEE_SIZE);
static_assert(MM_PLAYERS + MM_PLAYER_COUNT * MM_PLAYER_SIZE + 4 == MODE_MELEE_SIZE);
static_assert(MM_PLAYER_SIZE == PLAYER_ENTRY_SIZE);

// Writes `want` over the `have.size()` bytes at `address` where they differ and `keep` does not
// hold the byte back. Returns how many were written; `text` gets "+offset ours/theirs" for the
// first few.
template <typename Keep>
u32 WriteDifferent(const Core::CPUThreadGuard& guard, u32 address, std::span<const u8> have,
                   std::span<const u8> want, std::string* text, Keep keep, u32 most_named = 24)
{
  u32 written = 0;
  for (u32 i = 0; i < have.size() && i < want.size(); ++i)
  {
    if (have[i] == want[i] || keep(i) || !Region::IsMemAddr(address + i, 1))
      continue;
    PowerPC::MMU::HostWrite<u8>(guard, want[i], address + i);
    if (written < most_named)
      *text += fmt::format(" +{:#x} {:02x}/{:02x}", i, have[i], want[i]);
    else if (written == most_named)
      *text += " ...";
    ++written;
  }
  return written;
}
}  // namespace

std::vector<u8> MatchSetup(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  const auto mm = ModeMelee(g);
  const u8* p = mm ? g.Ptr(*mm, MODE_MELEE_SIZE) : nullptr;
  return p ? std::vector<u8>(p + MM_INIT, p + MODE_MELEE_SIZE) : std::vector<u8>();
}

std::string TakeHostSetup(const Core::CPUThreadGuard& guard, std::span<const u8> host_setup)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto mm = ModeMelee(g);
  const std::vector<u8> mine = MatchSetup(guard.GetSystem().GetMemory());
  if (!mm || mine.size() != MATCH_SETUP_SIZE)
    return "WARNING: this game's match setup is not readable; nothing taken";
  if (host_setup.size() != MATCH_SETUP_SIZE)
  {
    return fmt::format("WARNING: the host's match setup is {} bytes, not {}; nothing taken",
                       host_setup.size(), MATCH_SETUP_SIZE);
  }
  const u32 players = MM_PLAYERS - MM_INIT;
  // Each entry's name-tag number is a slot in this PC's own save.
  const auto keep = [&](u32 i) {
    return i >= players && i < players + MM_PLAYER_COUNT * MM_PLAYER_SIZE &&
           (i - players) % MM_PLAYER_SIZE == PI_NAME_TAG;
  };
  u32 in_init = 0, in_players = 0, in_tail = 0;
  for (u32 i = 0; i < MATCH_SETUP_SIZE; ++i)
  {
    if (mine[i] == host_setup[i] || keep(i))
      continue;
    ++(i < players ? in_init : i < players + MM_PLAYER_COUNT * MM_PLAYER_SIZE ? in_players :
                                                                                in_tail);
  }
  std::string text;
  const u32 written = WriteDifferent(guard, *mm + MM_INIT, mine, host_setup, &text, keep);
  if (written == 0)
    return "the same as this game's already (name-tag numbers aside)";
  return fmt::format("{} bytes taken ({} in the init data, {} in the player entries, {} after "
                     "them; offsets from the setup's start, the entries start at {:#x}, ours/"
                     "host's):{}",
                     written, in_init, in_players, in_tail, players, text);
}

std::vector<u8> PlayerEntry(const Memory::MemoryManager& memory, u32 port)
{
  const GuestRead g(memory);
  const auto mm = ModeMelee(g);
  const u8* p = mm && port < MM_PLAYER_COUNT ?
                    g.Ptr(*mm + MM_PLAYERS + port * MM_PLAYER_SIZE, MM_PLAYER_SIZE) :
                    nullptr;
  return p ? std::vector<u8>(p, p + MM_PLAYER_SIZE) : std::vector<u8>();
}

std::string TakePlayerPicks(const Core::CPUThreadGuard& guard, u32 port,
                            std::span<const u8> their_entry)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto mm = ModeMelee(g);
  const std::vector<u8> mine = PlayerEntry(guard.GetSystem().GetMemory(), port);
  if (!mm || mine.size() != MM_PLAYER_SIZE)
    return "WARNING: this game's entry for the port is not readable; nothing taken";
  if (their_entry.size() != MM_PLAYER_SIZE)
  {
    return fmt::format("WARNING: their entry is {} bytes, not {}; nothing taken",
                       their_entry.size(), MM_PLAYER_SIZE);
  }
  // Loose bounds: a value no menu can produce is not written into the game.
  if (their_entry[PI_KIND] != 0 || their_entry[PI_CHARACTER] >= 0x40 ||
      their_entry[PI_COSTUME] >= 0x20 || their_entry[PI_COSTUME + 1] >= 0x20)
  {
    return fmt::format("WARNING: their entry is not a human's pick (kind {:#x}, character {:#x}, "
                       "costume {:#x}/{:#x}, team {:#x}); nothing taken, the picks their button "
                       "presses made here stay",
                       their_entry[PI_KIND], their_entry[PI_CHARACTER], their_entry[PI_COSTUME],
                       their_entry[PI_COSTUME + 1], their_entry[PI_TEAM]);
  }
  const auto owned = [](u32 i) {
    return i == PI_CHARACTER || i == PI_COSTUME || i == PI_COSTUME + 1 || i == PI_TEAM ||
           (i >= 0x0C && i < 0x16);
  };
  std::string text;
  const u32 written = WriteDifferent(guard, *mm + MM_PLAYERS + port * MM_PLAYER_SIZE, mine,
                                     their_entry, &text, [&](u32 i) { return !owned(i); });
  std::string elsewhere;
  for (u32 i = 0; i < MM_PLAYER_SIZE; ++i)
  {
    if (!owned(i) && i != PI_NAME_TAG && mine[i] != their_entry[i])
      elsewhere += fmt::format(" +{:#x} {:02x}/{:02x}", i, mine[i], their_entry[i]);
  }
  return fmt::format("character {:#x}, costume {:#x}/{:#x}, team {:#x}: {}{}{}{}",
                     their_entry[PI_CHARACTER], their_entry[PI_COSTUME],
                     their_entry[PI_COSTUME + 1], their_entry[PI_TEAM],
                     written == 0 ? "the same as their button presses made here" :
                                    fmt::format("{} bytes DIFFERED from what their button presses "
                                                "made here and were taken (ours/theirs):",
                                                written),
                     text,
                     elsewhere.empty() ? "" : "; not theirs to pick and left alone (ours/theirs):",
                     elsewhere);
}

u32 NameTagOf(const Memory::MemoryManager& memory, u32 port)
{
  const std::vector<u8> entry = PlayerEntry(memory, port);
  return entry.empty() ? NO_NAME_TAG : entry[PI_NAME_TAG];
}

bool WriteNameTag(const Core::CPUThreadGuard& guard, u32 port, u32 tag)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto mm = ModeMelee(g);
  if (!mm || port >= MM_PLAYER_COUNT || tag > NO_NAME_TAG)
    return false;
  const u32 at = *mm + MM_PLAYERS + port * MM_PLAYER_SIZE + PI_NAME_TAG;
  if (!Region::IsMemAddr(at, 1))
    return false;
  PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(tag), at);
  return true;
}

std::vector<u8> RuleBlock(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  const auto global = g.Ptr32(GAME_GLOBAL_PTR);
  const auto rule = global ? g.Ptr32(*global + GG_SET_RULE) : std::nullopt;
  const u8* p = rule ? g.Ptr(*rule, RULE_BLOCK_SIZE) : nullptr;
  return p ? std::vector<u8>(p, p + RULE_BLOCK_SIZE) : std::vector<u8>();
}

std::string WriteRuleBlock(const Core::CPUThreadGuard& guard, std::span<const u8> rule)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto global = g.Ptr32(GAME_GLOBAL_PTR);
  const auto at = global ? g.Ptr32(*global + GG_SET_RULE) : std::nullopt;
  const std::vector<u8> mine = RuleBlock(guard.GetSystem().GetMemory());
  if (!at || mine.size() != RULE_BLOCK_SIZE)
    return "WARNING: this game's rules are not readable; nothing written";
  if (rule.size() != RULE_BLOCK_SIZE)
    return fmt::format("WARNING: {} bytes of rules, not {}; nothing written", rule.size(),
                       RULE_BLOCK_SIZE);
  std::string text;
  const u32 written = WriteDifferent(guard, *at, mine, rule, &text, [](u32) { return false; });
  return written == 0 ? std::string("the same already") :
                        fmt::format("{} bytes written (before/after):{}", written, text);
}

std::vector<u8> PadLayouts(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  const u8* p = g.Ptr(PAD_CONFIG, PAD_CONFIG_SIZE);
  return p ? std::vector<u8>(p, p + PAD_CONFIG_SIZE) : std::vector<u8>();
}

std::string WritePadLayouts(const Core::CPUThreadGuard& guard, std::span<const u8> layouts)
{
  const std::vector<u8> mine = PadLayouts(guard.GetSystem().GetMemory());
  if (mine.size() != PAD_CONFIG_SIZE)
    return "WARNING: this game's controller layouts are not readable; nothing written";
  if (layouts.size() != PAD_CONFIG_SIZE)
    return fmt::format("WARNING: {} bytes of controller layouts, not {}; nothing written",
                       layouts.size(), PAD_CONFIG_SIZE);
  std::string text;
  const u32 written =
      WriteDifferent(guard, PAD_CONFIG, mine, layouts, &text, [](u32) { return false; });
  return written == 0 ? std::string("the same already") :
                        fmt::format("{} bytes written (before/after; a port's row is 0x2e bytes "
                                    "if the table is four rows):{}",
                                    written, text);
}

std::string TestWritePick(const Core::CPUThreadGuard& guard, u32 port, u8 character, u8 costume)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto mm = ModeMelee(g);
  const std::vector<u8> mine = PlayerEntry(guard.GetSystem().GetMemory(), port);
  if (!mm || mine.size() != MM_PLAYER_SIZE)
    return "the entry is not readable; nothing written";
  const u32 at = *mm + MM_PLAYERS + port * MM_PLAYER_SIZE;
  PowerPC::MMU::HostWrite<u8>(guard, character, at + PI_CHARACTER);
  PowerPC::MMU::HostWrite<u8>(guard, costume, at + PI_COSTUME);
  PowerPC::MMU::HostWrite<u8>(guard, costume, at + PI_COSTUME + 1);
  return fmt::format("P{} character {:#x} -> {:#x}, costume {:#x}/{:#x} -> {:#x}/{:#x}", port + 1,
                     mine[PI_CHARACTER], character, mine[PI_COSTUME], mine[PI_COSTUME + 1],
                     costume, costume);
}

std::string TestWriteStage(const Core::CPUThreadGuard& guard, u16 stage, std::optional<u32> song)
{
  const GuestRead g(guard.GetSystem().GetMemory());
  const auto mm = ModeMelee(g);
  const std::vector<u8> block = InitBlock(guard.GetSystem().GetMemory());
  if (!mm || block.size() != INIT_BLOCK_SIZE)
    return "the init block is not readable; nothing written";
  const u32 at = *mm + MM_INIT;
  PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(stage >> 8), at + INIT_STAGE_KIND);
  PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(stage), at + INIT_STAGE_KIND + 1);
  PowerPC::MMU::HostWrite<u8>(guard, 0, at + INIT_BLOCK_VARIANT);
  std::string out = fmt::format("stage {:02x}{:02x} variant {:#x} -> stage {:04x} variant 0",
                                block[INIT_STAGE_KIND], block[INIT_STAGE_KIND + 1],
                                block[INIT_BLOCK_VARIANT], stage);
  // The match's song (init data +0x54, st_operator_bgm.cpp 20-30): the top byte is the song
  // category (0xFF: a bare sound id), the rest the song; 0 lets the stage roll one.
  constexpr u32 INIT_SONG = 0x54;
  const u32 song_before = g.U32(at + INIT_SONG).value_or(0);
  if (song && Region::IsMemAddr(at + INIT_SONG, 4))
  {
    // A song given without a category keeps the one already there.
    const u32 value = (*song >> 24) != 0 ? *song : (song_before & 0xFF000000) | *song;
    PowerPC::MMU::HostWrite<u32>(guard, value, at + INIT_SONG);
    out += fmt::format("; song {:08x} -> {:08x}", song_before, value);
  }
  else
  {
    out += fmt::format("; song {:08x} kept", song_before);
  }
  return out;
}

std::string TaskNames(const TaskOrder& order, std::size_t most_chars)
{
  std::set<std::string> names;
  for (const auto& list : order)
    names.insert(list.begin(), list.end());
  std::string out;
  for (const std::string& name : names)
  {
    if (out.size() + name.size() + 1 > most_chars)
    {
      out += " ...";
      break;
    }
    out += out.empty() ? "" : " ";
    out += name;
  }
  return fmt::format("{} distinct: {}", names.size(), out);
}

// Stage 3d slice 2: the menus' own exits, written from outside (decomp sc_sel_char.cpp 263-283,
// mu_selchar.cpp 1076-1089 and 2881-2960, sc_sel_stage.cpp 234-304, sq_vs_melee.cpp 52-193).
namespace
{
constexpr u32 SCENE_MANAGER = 0x805A0060;
constexpr u32 MGR_CURRENT = 0x4;
constexpr u32 MGR_EXIT_CODE = 0x284;
constexpr u32 MGR_STEP = 0x288;
constexpr u32 STEP_RUNNING = 1, STEP_EXIT = 2;
constexpr u32 SCENE_CSS_TASK = 0x400;
constexpr u32 CSS_RESULT = 0x40;      // 0 choosing, 1 leaving forward (counts +0x5F8 down), 2 left
constexpr u32 CSS_COUNTDOWN = 0x5F8;
constexpr u32 CSS_AREAS = 0x44;
constexpr u32 AREA_PLAYER_KIND = 0x1B4;  // 0 none, 1 human, 2 CPU
constexpr u32 AREA_CHAR_KIND = 0x1B8;    // 0x28 none, 0x29 random
constexpr u32 AREA_COLOUR = 0x1BC;       // m_charColorNo
constexpr u32 AREA_GM_KIND = 0x444;      // unk444, unk445: the game-side character and file
// The screen's exit (muSelCharTask::setToGlobal, sora_menu_sel_char.rel .text 0x1E1C, read from
// the disassembly): for each area it takes exchangeCharKindDetail(m_charKind) and m_charColorNo,
// UNLESS the area's coin is still on a hand (coin +0x10 not null): then the player counts as
// "random" and gets the area's pre-drawn random character and colour (+0x410, +0x414). It then
// calls sendSystemCharKindDirect itself, so +0x444/+0x445 are results, not inputs.
constexpr u32 AREA_COIN = 0x1AC;         // m_selCharCoin
constexpr u32 COIN_HAND = 0x10;          // muSelCharCoin::m_hand: null once the coin is put down
constexpr u32 COIN_MODE = 0x18;          // 0 free, 1 jumping to the hand, 2 held (both read m_hand)
constexpr u32 HAND_COIN = 0xA0;          // muSelCharHand::m_selCharCoin
constexpr u32 HAND_MODE = 0xA4;          // 0 normal; 1 catch reads its coin without a null test
constexpr u32 GG_SEL_CHAR = 0x10;
constexpr u32 SEL_CHAR_STARTER = 0x05;   // the area that pressed Start
constexpr u32 GG_SEL_STAGE = 0x14;
constexpr u32 SEL_STAGE_KIND = 0x22;     // u16
constexpr u32 SEL_STAGE_VARIANT = 0x24;
// muSelectStageTask, as Orca BrawlStages.cpp reads and writes it on this build.
constexpr u32 SCENE_SSS_TASK = 0x3AC;
constexpr u32 SSS_STATE = 0x224;
constexpr u32 SSS_STATE_TAKEN = 2;
constexpr u32 SSS_CLOCK = 0x250;
constexpr u32 SSS_SEL_KIND = 0x254;
constexpr u32 SSS_TAKEN = 0x258;
constexpr u32 SSS_VARIANT = 0x25C;

struct Manager
{
  u32 at = 0;
  std::string scene;
  u32 scene_at = 0;
};
std::optional<Manager> ReadManager(const GuestRead& g)
{
  const auto manager = g.Ptr32(SCENE_MANAGER);
  const auto scene = manager ? g.Ptr32(*manager + MGR_CURRENT) : std::nullopt;
  const auto name = scene ? g.Ptr32(*scene) : std::nullopt;
  if (!name || !g.Ptr(*manager + MGR_EXIT_CODE, 8))
    return std::nullopt;
  return Manager{*manager, g.CStr(*name, 40).value_or(""), *scene};
}
}  // namespace

MenuState ReadMenuState(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  MenuState out;
  const auto manager = ReadManager(g);
  if (!manager)
    return out;
  out.readable = true;
  out.scene = manager->scene;
  out.exit_code = g.U32(manager->at + MGR_EXIT_CODE).value_or(0);
  out.step = g.U32(manager->at + MGR_STEP).value_or(0);
  if (const auto global = g.Ptr32(GAME_GLOBAL_PTR))
  {
    const auto stage = g.Ptr32(*global + GG_SEL_STAGE);
    if (const u8* p = stage ? g.Ptr(*stage + SEL_STAGE_KIND, 3) : nullptr)
    {
      out.stage = static_cast<u16>(p[0] << 8 | p[1]);
      out.variant = p[2];
      out.stage_readable = true;
    }
  }
  if (out.scene == "scSelctCharacter")
  {
    if (const auto task = g.Ptr32(manager->scene_at + SCENE_CSS_TASK))
    {
      out.css_task = true;
      out.css_result = g.U32(*task + CSS_RESULT).value_or(0xFFFFFFFF);
      out.css_countdown = g.U32(*task + CSS_COUNTDOWN).value_or(0);
      for (u32 port = 0; port < 4; ++port)
      {
        const auto area = g.Ptr32(*task + CSS_AREAS + 4 * port);
        out.player_kind[port] = area ? g.U32(*area + AREA_PLAYER_KIND).value_or(0) : 0;
        out.char_kind[port] = area ? g.U32(*area + AREA_CHAR_KIND).value_or(0x28) : 0x28;
      }
    }
  }
  if (out.scene == "scSelStage")
  {
    if (const auto task = g.Ptr32(manager->scene_at + SCENE_SSS_TASK))
    {
      out.sss_task = true;
      out.sss_state = g.U32(*task + SSS_STATE).value_or(0xFFFFFFFF);
      out.sss_clock = g.U32(*task + SSS_CLOCK).value_or(0);
      out.sss_sel_kind = g.U32(*task + SSS_SEL_KIND).value_or(0);
      out.sss_taken = g.U32(*task + SSS_TAKEN).value_or(0);
    }
  }
  return out;
}

std::string WriteTakenStage(const Core::CPUThreadGuard& guard, u16 stage, u8 variant, bool* done)
{
  *done = false;
  const auto& memory = guard.GetSystem().GetMemory();
  const GuestRead g(memory);
  const MenuState state = ReadMenuState(memory);
  const auto manager = ReadManager(g);
  // State 0 is choosing and 1 backing out; from 2 on a stage is taken and the scene has not
  // read it yet (sc_sel_stage.cpp 255-284 reads +0x254, +0x258 and +0x25C on the decision).
  if (!manager || !state.sss_task || state.sss_state < SSS_STATE_TAKEN ||
      state.sss_state == 0xFFFFFFFF)
    return "no stage is taken on a readable stage select; nothing written (" +
           DescribeMenu(state) + ")";
  if (stage == 0 || stage > 0xFF || variant > 0x0F)
    return fmt::format("WARNING: stage {:04x} variant {:#x} can't be written ({})", stage, variant,
                       DescribeMenu(state));
  const u32 task = *g.Ptr32(manager->scene_at + SCENE_SSS_TASK);
  const u8 variant_before = g.Ptr(task + SSS_VARIANT, 1) ? *g.Ptr(task + SSS_VARIANT, 1) : 0xFF;
  WriteU32(guard, task + SSS_SEL_KIND, 1);
  WriteU32(guard, task + SSS_TAKEN, stage);
  if (Region::IsMemAddr(task + SSS_VARIANT, 1))
    PowerPC::MMU::HostWrite<u8>(guard, variant, task + SSS_VARIANT);
  *done = true;
  return fmt::format("taken stage {:#x} (kind {}) variant {:#x} -> stage {:#x} (kind 1) variant "
                     "{:#x}",
                     state.sss_taken, state.sss_sel_kind, variant_before, stage, variant);
}

std::string DescribeMenu(const MenuState& state)
{
  if (!state.readable)
    return "not readable";
  std::string out = fmt::format("scene '{}', step {}, exit code {}", state.scene, state.step,
                                state.exit_code);
  if (state.sss_task)
  {
    out += fmt::format(", stage select state {} clock {} taken {:#x} (kind {})", state.sss_state,
                       state.sss_clock, state.sss_taken, state.sss_sel_kind);
  }
  if (state.stage_readable)
    out += fmt::format(", chosen stage {:04x} variant {:#x}", state.stage, state.variant);
  if (state.css_task)
  {
    out += fmt::format(", character select result {} countdown {}, panels (kind/character)",
                       state.css_result, state.css_countdown);
    for (u32 port = 0; port < 4; ++port)
      out += fmt::format(" P{} {}/{:#x}", port + 1, state.player_kind[port], state.char_kind[port]);
  }
  return out;
}

CssPanel ReadCssPanel(const Memory::MemoryManager& memory, u32 port)
{
  CssPanel out;
  const GuestRead g(memory);
  const auto manager = ReadManager(g);
  if (!manager || manager->scene != "scSelctCharacter" || port >= 4)
    return out;
  const auto task = g.Ptr32(manager->scene_at + SCENE_CSS_TASK);
  const auto area = task ? g.Ptr32(*task + CSS_AREAS + 4 * port) : std::nullopt;
  const u8* game = area ? g.Ptr(*area + AREA_GM_KIND, 2) : nullptr;
  const auto kind = area ? g.U32(*area + AREA_PLAYER_KIND) : std::nullopt;
  const auto character = area ? g.U32(*area + AREA_CHAR_KIND) : std::nullopt;
  const auto colour = area ? g.U32(*area + AREA_COLOUR) : std::nullopt;
  if (!game || !kind || !character || !colour)
    return out;
  out.readable = true;
  out.player_kind = *kind;
  out.char_kind = *character;
  out.colour = *colour;
  out.gm_kind = game[0];
  out.gm_file = game[1];
  if (const auto coin = g.Ptr32(*area + AREA_COIN))
  {
    out.coin_readable = true;
    out.coin_on_hand = g.U32(*coin + COIN_HAND).value_or(0) != 0;
  }
  return out;
}

std::string DescribePanel(const CssPanel& panel)
{
  if (!panel.readable)
    return "not readable";
  return fmt::format("kind {} character {:#x} colour {} game bytes {:02x} {:02x}{}",
                     panel.player_kind, panel.char_kind, panel.colour, panel.gm_kind,
                     panel.gm_file,
                     !panel.coin_readable ? "" :
                     panel.coin_on_hand   ? ", coin on a hand" :
                                            ", coin down");
}

std::string WriteCssPanel(const Core::CPUThreadGuard& guard, u32 port, const CssPanel& theirs,
                          bool* done)
{
  *done = false;
  const auto& memory = guard.GetSystem().GetMemory();
  const GuestRead g(memory);
  const CssPanel here = ReadCssPanel(memory, port);
  const MenuState state = ReadMenuState(memory);
  const auto manager = ReadManager(g);
  if (!manager || !here.readable || state.step != STEP_RUNNING || state.css_result != 0)
    return "no running character select with a readable panel; nothing written";
  // Their seat itself (the press that joined) is not made here: only a seated human's pick.
  if (here.player_kind != 1 || theirs.player_kind != 1 || theirs.char_kind == 0x28 ||
      theirs.char_kind > 0x29 || theirs.colour >= 0x20)
  {
    return fmt::format("WARNING: P{}'s panel can't take their pick (here: {}; theirs: {}); "
                       "nothing written",
                       port + 1, DescribePanel(here), DescribePanel(theirs));
  }
  const u32 area = *g.Ptr32(*g.Ptr32(manager->scene_at + SCENE_CSS_TASK) + CSS_AREAS + 4 * port);
  WriteU32(guard, area + AREA_CHAR_KIND, theirs.char_kind);
  WriteU32(guard, area + AREA_COLOUR, theirs.colour);
  // +0x444/+0x445 are not written: the screen's exit works them out again from the two above.
  // Their coin is put down here too: the exit reads a coin on a hand as "random" (run 091019:
  // the joiner's game built Pikachu for a host whose coin hovered over Ike). The coin's own
  // main reads m_hand in modes 1 and 2 without a null test, so it goes to mode 0; the hand lets
  // go only when it is in its normal mode (its catch mode reads its coin without a null test,
  // and ends by itself once the coin is in mode 0).
  std::string coin_line = "coin not readable";
  if (const auto coin = g.Ptr32(area + AREA_COIN))
  {
    const u32 hand = g.U32(*coin + COIN_HAND).value_or(0);
    const u32 coin_mode = g.U32(*coin + COIN_MODE).value_or(0xFFFFFFFF);
    if (hand == 0)
    {
      coin_line = fmt::format("coin already down (mode {})", coin_mode);
    }
    else
    {
      const auto hand_mode = Region::IsMemAddr(hand + HAND_MODE, 4) ? g.U32(hand + HAND_MODE) :
                                                                      std::nullopt;
      const auto hand_coin = Region::IsMemAddr(hand + HAND_COIN, 4) ? g.U32(hand + HAND_COIN) :
                                                                      std::nullopt;
      WriteU32(guard, *coin + COIN_HAND, 0);
      WriteU32(guard, *coin + COIN_MODE, 0);
      const bool let_go = hand_mode && *hand_mode == 0 && hand_coin && *hand_coin == *coin;
      if (let_go)
        WriteU32(guard, hand + HAND_COIN, 0);
      coin_line = fmt::format("coin taken off the hand at {:#x} (coin mode {} -> 0; hand mode {}, "
                              "{})",
                              hand, coin_mode, hand_mode ? static_cast<int>(*hand_mode) : -1,
                              let_go ? "hand let go" : "hand left as it is");
    }
  }
  *done = true;
  return fmt::format("P{}'s panel: {} -> {}; {}", port + 1, DescribePanel(here),
                     DescribePanel(theirs), coin_line);
}

std::string ForceCharacterSelectForward(const Core::CPUThreadGuard& guard, u32 human_ports,
                                        u32 starter_port, bool* done)
{
  *done = false;
  const auto& memory = guard.GetSystem().GetMemory();
  const GuestRead g(memory);
  const MenuState state = ReadMenuState(memory);
  const auto manager = ReadManager(g);
  if (!manager || state.scene != "scSelctCharacter" || !state.css_task)
    return "WARNING: not on a readable character select; nothing written (" +
           DescribeMenu(state) + ")";
  if (state.step != STEP_RUNNING || state.css_result != 0)
    return "the character select is already leaving; nothing written (" + DescribeMenu(state) + ")";
  // The game's own exit copies every panel into the match's players without a check: a human
  // panel with no character would reach the fighter loader as character 0x28.
  for (u32 port = 0; port < 4; ++port)
  {
    if ((human_ports & (1u << port)) == 0)
      continue;
    if (state.player_kind[port] != 1 || state.char_kind[port] == 0x28)
    {
      return fmt::format("WARNING: P{}'s panel has no character here (kind {}, character {:#x}); "
                         "the character select cannot be left for them ({})",
                         port + 1, state.player_kind[port], state.char_kind[port],
                         DescribeMenu(state));
    }
  }
  const u32 task = *g.Ptr32(manager->scene_at + SCENE_CSS_TASK);
  // muSelCharTask::setState(1, area): result 1, a countdown, who pressed. The task's next
  // update runs its own setToGlobal and exit.
  if (const auto global = g.Ptr32(GAME_GLOBAL_PTR))
  {
    const auto sel = g.Ptr32(*global + GG_SEL_CHAR);
    if (sel && Region::IsMemAddr(*sel + SEL_CHAR_STARTER, 1))
      PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(starter_port), *sel + SEL_CHAR_STARTER);
  }
  WriteU32(guard, task + CSS_COUNTDOWN, 1);
  WriteU32(guard, task + CSS_RESULT, 1);
  *done = true;
  return "written: character select result 0 -> 1, countdown 1, starter P" +
         std::to_string(starter_port + 1) + " (" + DescribeMenu(state) + ")";
}

std::string ForceStageSelectBack(const Core::CPUThreadGuard& guard, bool* done)
{
  *done = false;
  const auto& memory = guard.GetSystem().GetMemory();
  const GuestRead g(memory);
  const MenuState state = ReadMenuState(memory);
  const auto manager = ReadManager(g);
  if (!manager || state.scene != "scSelStage")
    return "WARNING: not on a readable stage select; nothing written (" + DescribeMenu(state) + ")";
  if (state.step != STEP_RUNNING)
    return "the stage select is already leaving; nothing written (" + DescribeMenu(state) + ")";
  // Exit code 0 is "back to the character select". Forward is never written here: 1 skips the
  // stage select's own exit (run 073014 crashed in the audio library 21 s into the fight; A is
  // pressed for them instead, OnlineMatch LmFollow), and 2 has no case in sqVsMelee state 7.
  WriteU32(guard, manager->at + MGR_EXIT_CODE, 0);
  WriteU32(guard, manager->at + MGR_STEP, STEP_EXIT);
  *done = true;
  return fmt::format("written: exit code {} -> 0, step 1 -> 2 ({})", state.exit_code,
                     DescribeMenu(state));
}

Snapshot TakeSnapshot(const Memory::MemoryManager& memory)
{
  return {ReadSyncBlock(memory), SetupParts(memory), TaskOrderNames(memory)};
}

std::string Pack(const Snapshot& snapshot)
{
  std::string out = Hex(Pack(snapshot.block));
  out += '\n';
  for (const SetupPart& part : snapshot.parts)
  {
    out += fmt::format("{}{}{}={}", &part == snapshot.parts.data() ? "" : ";",
                       part.in_key ? "" : "~", part.name, Hex(part.bytes));
  }
  out += '\n';
  out += Pack(snapshot.order);
  return out;
}

std::optional<Snapshot> UnpackSnapshot(std::string_view text)
{
  const auto unhex = [](std::string_view hex) -> std::optional<std::vector<u8>> {
    if (hex.size() % 2 != 0)
      return std::nullopt;
    const auto digit = [](char c) {
      return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    std::vector<u8> out;
    for (std::size_t i = 0; i < hex.size(); i += 2)
    {
      const int high = digit(hex[i]), low = digit(hex[i + 1]);
      if (high < 0 || low < 0)
        return std::nullopt;
      out.push_back(static_cast<u8>(high << 4 | low));
    }
    return out;
  };
  const std::size_t first = text.find('\n');
  const std::size_t second = first == std::string_view::npos ? first : text.find('\n', first + 1);
  if (second == std::string_view::npos)
    return std::nullopt;
  Snapshot out;
  const auto block_bytes = unhex(text.substr(0, first));
  const auto block = block_bytes ? Unpack(*block_bytes) : std::nullopt;
  if (!block)
    return std::nullopt;
  out.block = *block;
  std::string_view parts = text.substr(first + 1, second - first - 1);
  while (!parts.empty())
  {
    const std::size_t end = std::min(parts.find(';'), parts.size());
    std::string_view item = parts.substr(0, end);
    parts = end < parts.size() ? parts.substr(end + 1) : std::string_view();
    const bool in_key = item.empty() || item[0] != '~';
    if (!in_key)
      item.remove_prefix(1);
    const std::size_t equals = item.find('=');
    if (equals == std::string_view::npos || equals == 0 || equals > 32 || out.parts.size() >= 32)
      return std::nullopt;
    auto bytes = unhex(item.substr(equals + 1));
    if (!bytes || bytes->size() > 0x400)
      return std::nullopt;
    out.parts.push_back({std::string(item.substr(0, equals)), std::move(*bytes), in_key});
  }
  auto order = UnpackTaskOrder(text.substr(second + 1));
  if (!order)
    return std::nullopt;
  out.order = std::move(*order);
  return out;
}

std::string Compare(const Snapshot& mine, const Snapshot& theirs, bool* all_same)
{
  std::string out;
  bool same = true;
  // The sync block, field by field as WriteSyncBlock would take it.
  std::string block;
  const auto field = [&block](const char* name, u32 ours, u32 host) {
    if (ours != host)
      block += fmt::format("{}{} {:#x} -> {:#x}", block.empty() ? "" : ", ", name, ours, host);
  };
  field("frame counter", GetU32(mine.block.game_frame, GAME_FRAME_COUNTER),
        GetU32(theirs.block.game_frame, GAME_FRAME_COUNTER));
  field("persistent counter", GetU32(mine.block.game_frame, GAME_FRAME_PERSISTENT),
        GetU32(theirs.block.game_frame, GAME_FRAME_PERSISTENT));
  field("frame delta", GetU32(mine.block.game_frame, GAME_FRAME_DELTA),
        GetU32(theirs.block.game_frame, GAME_FRAME_DELTA));
  for (const u32 off : {0x00u, 0x08u, 0x10u})
  {
    field(off == 0 ? "g_GameFrame+0 (kept)" : off == 8 ? "g_GameFrame+8 (kept)" :
                                                         "g_GameFrame+0x10 (kept)",
          GetU32(mine.block.game_frame, off), GetU32(theirs.block.game_frame, off));
  }
  field("app counter", mine.block.app_counter, theirs.block.app_counter);
  field("rng 0", mine.block.rng[0], theirs.block.rng[0]);
  field("rng 1", mine.block.rng[1], theirs.block.rng[1]);
  field("rng 2", mine.block.rng[2], theirs.block.rng[2]);
  field("task id counter", mine.block.serial, theirs.block.serial);
  if (mine.block.has_start_pos != theirs.block.has_start_pos ||
      mine.block.start_pos != theirs.block.start_pos)
  {
    block += fmt::format(
        "{}start points {} {} {} {} -> {} {} {} {}{}", block.empty() ? "" : ", ",
        mine.block.start_pos[0], mine.block.start_pos[1], mine.block.start_pos[2],
        mine.block.start_pos[3], theirs.block.start_pos[0], theirs.block.start_pos[1],
        theirs.block.start_pos[2], theirs.block.start_pos[3],
        std::is_permutation(mine.block.start_pos.begin(), mine.block.start_pos.end(),
                            theirs.block.start_pos.begin()) ?
            "" :
            " (NOT a shuffle of ours)");
  }
  same = same && block.empty();
  out += "sync block: " + (block.empty() ? std::string("same") : block);

  const std::vector<std::string> differ = SetupDifference(mine.parts, theirs.parts);
  same = same && differ.empty();
  out += fmt::format("; setup: hash {:016x} here, {:016x} there", SetupHash(mine.parts),
                     SetupHash(theirs.parts));
  if (!differ.empty())
  {
    out += ", DIFFERENT in";
    for (const std::string& name : differ)
      out += " [" + name + "]";
  }
  // Parts outside the key, for information.
  for (const SetupPart& part : mine.parts)
  {
    if (part.in_key)
      continue;
    const auto other = std::find_if(theirs.parts.begin(), theirs.parts.end(),
                                    [&](const SetupPart& p) { return p.name == part.name; });
    out += fmt::format(", {} {}", part.name,
                       other != theirs.parts.end() && other->bytes == part.bytes ?
                           "same" :
                           "differs (not in the key)");
  }

  // The task order: lists that would be relinked, or sets that differ (nothing could be applied).
  int relink = 0, sets_differ = 0;
  std::string first;
  if (mine.order.size() != theirs.order.size())
  {
    sets_differ = -1;
  }
  else
  {
    for (std::size_t li = 0; li < mine.order.size(); ++li)
    {
      if (mine.order[li] == theirs.order[li])
        continue;
      std::vector<std::string> a = mine.order[li], b = theirs.order[li];
      std::sort(a.begin(), a.end());
      std::sort(b.begin(), b.end());
      ++(a == b ? relink : sets_differ);
      if (first.empty())
      {
        std::size_t at = 0;
        while (at < mine.order[li].size() && at < theirs.order[li].size() &&
               mine.order[li][at] == theirs.order[li][at])
        {
          ++at;
        }
        first = fmt::format(
            "; first difference in list {} at place {}: {} here, {} there", li, at,
            at < mine.order[li].size() ? mine.order[li][at] : std::string("(end)"),
            at < theirs.order[li].size() ? theirs.order[li][at] : std::string("(end)"));
      }
    }
  }
  same = same && relink == 0 && sets_differ == 0;
  if (sets_differ < 0)
  {
    out += fmt::format("; task order: {} lists here, {} there (can't be applied)",
                       mine.order.size(), theirs.order.size());
  }
  else if (relink == 0 && sets_differ == 0)
  {
    out += fmt::format("; task order: same ({} tasks)", TaskCount(mine.order));
  }
  else
  {
    out += fmt::format("; task order: {} list(s) to relink, {} list(s) whose tasks differ{}{}",
                       relink, sets_differ, sets_differ ? " (can't be applied)" : "", first);
  }
  if (all_same)
    *all_same = same;
  return out;
}

void LogSceneEntry(const Memory::MemoryManager& memory, u32 fight)
{
  // What the match start will overwrite on every PC (seeds, task id counter) and what the
  // joiner takes from the host (the init block's stage variant). "Match sync" lines carry no
  // frame numbers of the session: the summary script compares them between the two PCs as text.
  const SyncBlock b = ReadSyncBlock(memory);
  const std::vector<u8> init = InitBlock(memory);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Match sync: fight {} scene entry: rng {:08x} {:08x} {:08x}; task id counter "
                 "{:#x}; game frame {} persistent {}; init block {}; human ports {:#x}; tasks {} "
                 "(order {:016x})",
                 fight, b.rng[0], b.rng[1], b.rng[2], b.serial,
                 GetU32(b.game_frame, GAME_FRAME_COUNTER),
                 GetU32(b.game_frame, GAME_FRAME_PERSISTENT),
                 init.empty() ? std::string("not readable") : Hex(init), HumanPorts(memory),
                 TaskCount(TaskOrderNames(memory)), TaskOrderHash(TaskOrderNames(memory)));
}

void LogSimStart(const Memory::MemoryManager& memory, u32 fight)
{
  const SyncBlock b = ReadSyncBlock(memory);
  const TaskOrder order = TaskOrderNames(memory);
  const std::vector<SetupPart> parts = SetupParts(memory);
  NOTICE_LOG_FMT(ROLLBACK, "Match sync: fight {} first simulated frame: sync block: {}", fight,
                 Describe(b));
  NOTICE_LOG_FMT(ROLLBACK,
                 "Match sync: fight {} first simulated frame: setup hash {:016x}; human ports "
                 "{:#x}; {}",
                 fight, SetupHash(parts), HumanPorts(memory), DescribeSetup(parts));
  NOTICE_LOG_FMT(ROLLBACK,
                 "Match sync: fight {} first simulated frame: task order {:016x} ({} tasks in {} "
                 "lists, {} bytes packed)",
                 fight, TaskOrderHash(order), TaskCount(order), order.size(),
                 Pack(order).size());
  // The lists themselves, so that when the hashes differ the two logs show which list and where.
  static const std::array<const char*, 3> KIND_NAMES{"category", "group", "priority"};
  std::size_t li = 0;
  for (std::size_t kind = 0; kind < TASK_LISTS.size(); ++kind)
  {
    for (u32 i = 0; i < TASK_LISTS[kind].count; ++i, ++li)
    {
      if (li >= order.size() || order[li].empty())
        continue;
      std::string names;
      for (const std::string& name : order[li])
        names += (names.empty() ? "" : ",") + name;
      // A long list as its count and hash, with its first names.
      if (names.size() > 900)
      {
        names = fmt::format("{}... (#{:016x})", names.substr(0, 900),
                            XXH3_64bits(names.data(), names.size()));
      }
      NOTICE_LOG_FMT(ROLLBACK, "Match sync: fight {} tasks {} {} ({}): {}", fight,
                     KIND_NAMES[kind], i, order[li].size(), names);
    }
  }
}
}  // namespace Rollback::MatchSync
