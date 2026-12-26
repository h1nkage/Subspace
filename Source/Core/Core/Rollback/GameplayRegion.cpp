// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/GameplayRegion.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <xxh3.h>

#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Games/Brawl/FreeSpace.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Session.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/LoopTop.h"
#include "Core/Rollback/MatchSync.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/Step5Log.h"
#include "Core/System.h"

namespace Rollback::Region
{
// ---------------------------------------------------------------------------------------------
// Guest reads

bool IsMemAddr(u32 address, u32 size)
{
  const u64 end = u64{address} + size;
  if (address >= 0x80000000u && end <= 0x81800000u)
    return true;
  if (address >= 0x90000000u && end <= 0x94000000u)
    return true;
  return false;
}

const u8* GuestRead::Ptr(u32 address, u32 size) const
{
  if (!IsMemAddr(address, size))
    return nullptr;
  return m_memory.GetPointerForRangeReadOnly(address, size);
}

std::optional<u32> GuestRead::U32(u32 address) const
{
  const u8* p = Ptr(address, 4);
  if (!p)
    return std::nullopt;
  u32 value;
  std::memcpy(&value, p, 4);
  return Common::swap32(value);
}

std::optional<u32> GuestRead::Ptr32(u32 address) const
{
  const std::optional<u32> value = U32(address);
  if (!value || !IsMemAddr(*value))
    return std::nullopt;
  return value;
}

std::optional<std::string> GuestRead::CStr(u32 address, u32 max_length) const
{
  std::string out;
  for (u32 i = 0; i < max_length; ++i)
  {
    const u8* p = Ptr(address + i, 1);
    if (!p)
      return std::nullopt;
    if (*p == 0)
      return out;
    out.push_back(static_cast<char>(*p));
  }
  return std::nullopt;
}

namespace
{
// ---------------------------------------------------------------------------------------------
// Brawl's tables (addresses checked against vanilla rev 2, port guide "Address check")

constexpr u32 HEAP_INFOS = 0x80494958;  // g_HeapInfos[0x48] {name*, pool*, size, arena}
constexpr u32 HEAP_INFO_COUNT = 0x48;
constexpr u32 OS_MODULE_LIST_HEAD = 0x800030C8;
constexpr u32 SND_SYSTEM_PTR = 0x805A01D0;  // g_sndSystem
constexpr u32 SND_HEAP_SYS = 0x2D0;         // sndSystem: sndHeapSys*
constexpr u32 SND_LOADER = 0xB98;           // sndSystem: the sound group loader
constexpr u32 SND_ARCHIVE_PLAYER = 0x18C;   // sndSystem: nw4r::snd::SoundArchivePlayer (inline)
constexpr u32 SAP_GROUP_TABLE = 0x14;       // SoundArchivePlayer: GroupAddressTable*
constexpr u32 APPLICATION_PTR = 0x8059FFAC;  // gfApplication*
constexpr u32 APP_FRAME_BUFFER_SLOTS = 0x5C;  // gfFrameBuffer's slot bookkeeping (gp-v29)
constexpr u32 FRAME_BUFFER_SLOTS_SIZE = 0x20;

struct HeapInfo
{
  std::string name;
  u32 start;
  u32 end;
};

std::vector<HeapInfo> ReadHeapTable(const GuestRead& g)
{
  std::vector<HeapInfo> out;
  for (u32 i = 1; i < HEAP_INFO_COUNT; ++i)
  {
    const u32 entry = HEAP_INFOS + 16 * i;
    const auto name_p = g.U32(entry);
    const auto pool = g.U32(entry + 4);
    const auto size = g.U32(entry + 8);
    if (!name_p || !pool || !size || !IsMemAddr(*pool) || !IsMemAddr(*name_p) || *size == 0)
      continue;
    if (!IsMemAddr(*pool, *size))
      continue;
    const auto name = g.CStr(*name_p, 40);
    if (!name || name->empty())
      continue;
    if (!std::all_of(name->begin(), name->end(), [](char c) { return c >= 0x20 && c < 0x7f; }))
      continue;
    out.push_back({*name, *pool, *pool + *size});
  }
  return out;
}

struct ModuleSection
{
  u32 module_id;
  u32 address;
  u32 size;
  bool exec;
  bool bss;
};

std::vector<ModuleSection> ReadModuleSections(const GuestRead& g)
{
  std::vector<ModuleSection> out;
  std::vector<u32> seen;
  auto mod = g.Ptr32(OS_MODULE_LIST_HEAD);
  while (mod && seen.size() < 64 && std::find(seen.begin(), seen.end(), *mod) == seen.end())
  {
    seen.push_back(*mod);
    const u32 m = *mod;
    const auto id = g.U32(m);
    const auto next = g.U32(m + 4);
    const auto num_sections = g.U32(m + 0xC);
    const auto section_info = g.U32(m + 0x10);
    const u8* bss_section = g.Ptr(m + 0x33, 1);
    if (!id || !num_sections || !section_info || !bss_section || *num_sections > 64)
      break;
    for (u32 i = 0; i < *num_sections; ++i)
    {
      const auto offset = g.U32(*section_info + 8 * i);
      const auto size = g.U32(*section_info + 8 * i + 4);
      if (!offset || !size || *size == 0)
        continue;
      const u32 address = *offset & ~1u;
      if (!IsMemAddr(address, *size))
        continue;
      out.push_back({*id, address, *size, (*offset & 1) != 0, i == *bss_section});
    }
    if (!next || *next == 0)
      break;
    mod = IsMemAddr(*next) ? std::optional<u32>(*next) : std::nullopt;
  }
  return out;
}

// sndHeapSys without its vtables and mutexes,
// and each sound frame heap's memory.
std::vector<Range> ReadSoundHeaps(const GuestRead& g)
{
  std::vector<Range> out;
  constexpr u32 HEAP_SYS_SIZE = 0x504, HEAPS = 0x258, HEAP_SIZE = 0x2C, HEAP_COUNT = 12;
  const auto snd = g.Ptr32(SND_SYSTEM_PTR);
  const auto hs = snd ? g.Ptr32(*snd + SND_HEAP_SYS) : std::nullopt;
  if (!hs || !IsMemAddr(*hs, HEAP_SYS_SIZE))
    return out;
  out.push_back({*hs, HEAPS, "sndHeapSys groups"});
  for (u32 i = 0; i < HEAP_COUNT; ++i)
    out.push_back({*hs + HEAPS + HEAP_SIZE * i + 0x1C, 0x10, "sndHeapSys frame heap"});
  const u32 arrays = HEAPS + HEAP_SIZE * HEAP_COUNT;
  out.push_back({*hs + arrays, HEAP_SYS_SIZE - arrays, "sndHeapSys heaps"});
  for (u32 i = 0; i < HEAP_COUNT; ++i)
  {
    const auto base = g.U32(*hs + 0x474 + 4 * i);
    const auto size = g.U32(*hs + 0x4A4 + 4 * i);
    if (!base || !size || *base == 0 || *size == 0 || *size > 0x01000000 ||
        !IsMemAddr(*base, *size))
    {
      continue;
    }
    out.push_back({*base, *size, fmt::format("sound heap {}", i)});
  }
  return out;
}

std::vector<Range> ReadSoundGroupTable(const GuestRead& g)
{
  std::vector<Range> out;
  const auto snd = g.Ptr32(SND_SYSTEM_PTR);
  const auto table = snd ? g.Ptr32(*snd + SND_ARCHIVE_PLAYER + SAP_GROUP_TABLE) : std::nullopt;
  const auto count = table ? g.U32(*table) : std::nullopt;
  if (!count || *count == 0 || *count > 0x10000 || !IsMemAddr(*table, 4 + 8 * *count))
    return out;
  out.push_back({*table, 4 + 8 * *count, "nw4r group address table"});
  return out;
}

std::vector<Range> SubtractHoles(std::vector<Range> in, const std::vector<Range>& holes)
{
  for (const Range& hole : holes)
  {
    const u64 hole_end = u64{hole.address} + hole.size;
    std::vector<Range> next;
    for (const Range& r : in)
    {
      const u64 end = u64{r.address} + r.size;
      if (hole_end <= r.address || hole.address >= end)
      {
        next.push_back(r);
        continue;
      }
      if (hole.address > r.address)
        next.push_back({r.address, hole.address - r.address, r.label});
      if (hole_end < end)
        next.push_back({static_cast<u32>(hole_end), static_cast<u32>(end - hole_end), r.label});
    }
    in = std::move(next);
  }
  return in;
}

// ---------------------------------------------------------------------------------------------
// The vanilla set: gp-v29 without the P+ entries
// 0x807824D4, 0x935F0000, 0x805A7400, 0x80584080 and 0x80588000, which vanilla Brawl never writes
// (port guide G2.1; 0x807824D4 is live vanilla code). Every other entry fixed a real failure
// (port guide G2 table v18-v29): keep them.

const std::array<const char*, 41> VANILLA_HEAPS{
    "System",
    "Effect",
    "Fighter1Instance",
    "Fighter2Instance",
    "Fighter3Instance",
    "Fighter4Instance",
    "FighterTechqniq",
    "StageInstance",
    "ItemInstance",
    "WeaponInstance",
    "EnemyInstance",
    "Physics",
    "InfoInstance",
    "GameGlobal",
    "GlobalMode",
    "FighterEffect",
    "Fighter1Resoruce",
    "Fighter2Resoruce",
    "Fighter3Resoruce",
    "Fighter4Resoruce",
    "Fighter1Resoruce2",
    "Fighter2Resoruce2",
    "Fighter3Resoruce2",
    "Fighter4Resoruce2",
    "StageResoruce",
    "IteamResource",
    "PokemonResource",
    "AssistFigureResource",
    "ItemExtraResource",
    "WiiPad",
    "Replay",
    "Tmp",
    "MenuInstance",
    "OverlayFighter1",
    "OverlayFighter2",
    "OverlayFighter3",
    "OverlayFighter4",
    "FighterKirbyResource1",
    "FighterKirbyResource2",
    "FighterKirbyResource3",
    "CommonResource",
};

struct StaticRange
{
  u32 address;
  u32 size;
  const char* label;
};

constexpr StaticRange VANILLA_ADD[] = {
    {0x805A00B8, 0x8, "g_mtRand"},
    {0x805A0420, 0x8, "g_mtRandOther"},
    {0x8059FF58, 0x4, "libc rand next"},
    {0x804977B4, 0xC, "g_mtPrngLogManager"},
    {0x80494F20, 0x40, "dolw-g1"},
    {0x80494FA0, 0x20, "dolw-g1"},
    {0x8049E020, 0x40, "dolw-g1"},
    {0x8049EDE0, 0x60, "dolw-g1"},
    {0x804A3DE0, 0x60, "dolw-g1"},
    {0x804A3E60, 0x20, "dolw-g1"},
    {0x804A3EC0, 0x40, "dolw-g1"},
    {0x804A3F20, 0x20, "dolw-g1"},
    {0x804A3F60, 0x20, "dolw-g1"},
    {0x804A3FE0, 0x20, "dolw-g1"},
    {0x804A4580, 0x40, "dolw-g1"},
    {0x804A4680, 0x20, "dolw-g1"},
    {0x804A56C0, 0x20, "dolw-g1"},
    {0x804A5700, 0x20, "dolw-g1"},
    {0x804A5740, 0x20, "dolw-g1"},
    {0x804A7F40, 0x40, "dolw-g1"},
    {0x804A9A80, 0xB20, "dolw-g1"},
    {0x804AA640, 0x40, "dolw-g1"},
    {0x804AA6E0, 0x40, "dolw-g1"},
    {0x804AA740, 0x2E0, "dolw-g1"},
    {0x804ADB20, 0x140, "dolw-g1"},
    {0x804ADC80, 0x100, "dolw-g1"},
    {0x804AFA80, 0x20, "dolw-g1"},
    {0x805BAF04, 0x700, "gfPadSystem debug/game/menu/merged pads"},
    {0x805BB608, 0x238, "gfPadSystem updateSystem bookkeeping"},
    {0x805BBFC0, 0x100, "controller config/ipSwitch pad struct"},
    {0x805A0000, 0x40, ".sbss main-thread globals"},
    {0x805A0100, 0x80, ".sbss main-thread globals"},
    {0x805A0280, 0x80, ".sbss main-thread globals"},
    {0x805A0340, 0x40, ".sbss main-thread globals"},
    {0x805A03C0, 0x40, ".sbss main-thread globals"},
    {0x8059C480, 0x40, ".sdata main-thread globals (gameProc)"},
    {0x8059E900, 0x40, ".sdata main-thread globals"},
    {0x805B8A00, 0x140, "gfTaskScheduler"},
    {0x805B6200, 0x200, "AreaManager gfTask and WiiPad's list owner"},
    {0x805B4E80, 0x2E0, "main thread stack above the game loop"},
    {0x805B6D20, 0x740, "gfCameraManager"},
    {0x804953B0, 0x20, "gfSlowManager requests"},
    {0x805A0080, 0x8, "gfSlowManager s_needsUpdate"},
    {0x8059C690, 0x8, "gfSlowManager s_maxSlowRate"},
    {0x8049E570, 0x30, "ground collision object lists"},
    {0x8049EE40, 0x20, "tail of the record array at 0x8049EDE0"},
    {0x805B69E0, 0x280, "camera quake controller"},
    {0x8049DEDC, 0xC, "camera subject list head"},
    {0x805BF860, 0x5760, "file IO manager request queues and pool"},
    {0x805CA1C0, 0xA0, "gfFileIOManager"},
    {0x805BB860, 0x20, "gfArchiveManager"},
    {0x80494E00, 0x3C0, "scene/model render records"},
    {0x805B7480, 0x1E0, "controller configuration and per-port stick state"},
    {0x8049EDD8, 0x5068, "nw4r::ef EffectSystem"},
    {0x804A3E70, 0x20, "nw4r::ef resource list"},
    {0x800030C8, 0x8, "OS module list head and tail"},
    {0x805BC0C0, 0x3C8, "gfModuleManager"},
};

constexpr StaticRange VANILLA_REMOVE[] = {
    {0x804A3E90, 0x578, "nw4r::ef draw strategies"},
};

constexpr StaticRange VANILLA_EXCLUDE[] = {
    {0x805B7660, 0x20, "bottom of the thread stack after the controller configuration"},
    {0x804A3E90, 0x578, "nw4r::ef draw strategies (granule shared with the ef resource list)"},
    // Brawl's framebuffer.
    {0x90000800, 0x12C800, "framebuffer"},
};

// gp-v29's fixed values of the two GPU-owned excludes, used when the live tables can't be read.
constexpr StaticRange FALLBACK_FIFO_TAIL{0x80611F40, 0x20, "GX FIFO ring tail (fixed)"};
constexpr StaticRange FALLBACK_FRAME_BUFFER_SLOTS{0x805B5034, 0x20,
                                                  "gfFrameBuffer slot bookkeeping (fixed)"};
}  // namespace

// The read hold's schedule as a range of the rollback set, when the hold is on (2026-12-24: the
// lines ResolveVanilla had in place, as a function the unit tests can call).
void AddReadHoldRange(std::vector<Range>& ranges, bool hold_on)
{
  if (hold_on)
  {
    ranges.push_back({Orca::UX::FreeSpace::kReadHoldTable.begin,
                      Orca::UX::FreeSpace::kReadHoldTable.Size(), "Subspace read-hold schedule"});
  }
}

Resolved ResolveVanilla(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  Resolved out;
  out.name = "vanilla-gp29";
  std::vector<Range> ranges;
  const std::vector<HeapInfo> heaps = ReadHeapTable(g);
  for (const char* name : VANILLA_HEAPS)
  {
    const auto heap = std::find_if(heaps.begin(), heaps.end(),
                                   [name](const HeapInfo& h) { return h.name == name; });
    if (heap == heaps.end())
    {
      out.notes.push_back(fmt::format("heap {} not found", name));
      continue;
    }
    ranges.push_back({heap->start, heap->end - heap->start, heap->name});
  }
  for (const ModuleSection& section : ReadModuleSections(g))
  {
    if (!section.exec)
    {
      ranges.push_back({section.address, section.size,
                        fmt::format("rel{}.{}", section.module_id, section.bss ? "bss" : "data")});
    }
  }
  std::vector<Range> sound = ReadSoundHeaps(g);
  if (sound.empty())
    out.notes.push_back("sound heaps not found");
  for (Range& r : sound)
    ranges.push_back(std::move(r));
  std::vector<Range> groups = ReadSoundGroupTable(g);
  if (groups.empty())
    out.notes.push_back("sound group table not found");
  for (Range& r : groups)
    ranges.push_back(std::move(r));
  for (const StaticRange& r : VANILLA_ADD)
    ranges.push_back({r.address, r.size, r.label});
  // Three of the fixed ranges above hold objects the game allocates on the System FW heap at boot
  // (ipPadConfig with the C-stick edge history, ipSwitch, gfPadSystem). Their addresses are fixed
  // only as long as the boot allocates in the same order, so follow the game's own pointers too:
  // where a pointer is not where the fixed range expects it, the object is added and a note says so.
  // gfPadSystem +0x00..+0x240 (the pad thread's alarm, the raw slots) stays out on purpose.
  struct BootObject
  {
    u32 pointer;
    u32 expected;
    u32 offset;
    u32 size;
    const char* label;
  };
  static constexpr BootObject BOOT_OBJECTS[] = {
      {0x805A00C8, 0x805B7480, 0x0, 0x1AC, "ipPadConfig (by pointer)"},
      {0x805A00D0, 0x805BC060, 0x0, 0x28, "ipSwitch (by pointer)"},
      {0x805A0040, 0x805BACC0, 0x240, 0x938, "gfPadSystem game pads and bookkeeping (by pointer)"},
  };
  for (const BootObject& o : BOOT_OBJECTS)
  {
    const auto at = g.Ptr32(o.pointer);
    if (!at)
    {
      out.notes.push_back(fmt::format("{}: no object at pointer {:08x} yet, fixed range only",
                                      o.label, o.pointer));
      continue;
    }
    if (*at != o.expected)
    {
      out.notes.push_back(fmt::format("{}: at {:08x}, not the expected {:08x}; added by pointer",
                                      o.label, *at, o.expected));
    }
    ranges.push_back({*at + o.offset, o.size, o.label});
  }
  // Counters that number things a re-run frame creates; left out, each rollback leaves the numbers
  // apart between two PCs for the rest of the match (run 102029). In the set unless
  // ORCA_TASKID_ROLLBACK=0.
  //  - 0x8059C66C (gUnk8059c66c): fn_8002DB20 stores 0x80000000 | counter at +0x28 of each new
  //    object (the 0x800000xx ids).
  //  - 0x805A01D4: sound handles are counter + slot, counter += 0x100 per sound started
  //    (fn_800742B0); held in ftAudienceImpl and the stages' sound lists. Not checked: whether
  //    the sound manager's slot table (via lbl_805A01D0) is in the set too.
  if (Orca::GetEnv("ORCA_TASKID_ROLLBACK") != "0")
  {
    ranges.push_back({0x8059C66C, 0x4, "object ID counter (gUnk8059c66c)"});
    ranges.push_back({0x805A01D4, 0x4, "sound handle serial"});
  }
  // Subspace's own set block (the match block's +0x210..+0x230, SetBlock.h SET_GAMES to
  // SET_RECORDS): the ranked set's fight tracking, counted every frame by RankedSet's frame hook,
  // re-run frames included (ledge grabs on the rise of "on a ledge", the time-up snapshot, the
  // fight flags). Left out, a rollback that rewinds across a ledge grab counts it again, and the
  // two PCs' counts come apart (run 095611: ledge 1 on one PC, 2 on the other after one ranked
  // fight). The game records (+0x230 on) are written outside fights only. In the set unless
  // ORCA_RANKED_SET_ROLLBACK=0.
  if (Orca::GetEnv("ORCA_RANKED_SET_ROLLBACK") != "0")
    ranges.push_back({0x806F2590, 0x20, "Subspace set block: fight tracking"});
  // The read hold's schedule (ReadHold* below), only with the hold on: which reads are
  // held and until which frame must come back with the requests a load restores.
  AddReadHoldRange(ranges, Orca::ReadHoldOn());

  std::vector<Range> holes;
  for (const StaticRange& r : VANILLA_REMOVE)
    holes.push_back({r.address, r.size, r.label});
  ranges = SubtractHoles(std::move(ranges), holes);

  std::sort(ranges.begin(), ranges.end(),
            [](const Range& a, const Range& b) { return a.address < b.address; });
  for (const Range& r : ranges)
  {
    if (r.size == 0)
      continue;
    if (!out.ranges.empty() && u64{out.ranges.back().address} + out.ranges.back().size >= r.address)
    {
      const u64 end = std::max<u64>(u64{out.ranges.back().address} + out.ranges.back().size,
                                    u64{r.address} + r.size);
      out.ranges.back().size = static_cast<u32>(end - out.ranges.back().address);
      continue;
    }
    out.ranges.push_back(r);
  }
  for (const Range& r : out.ranges)
    out.bytes += r.size;

  for (const StaticRange& r : VANILLA_EXCLUDE)
    out.exclude.push_back({r.address, r.size, r.label});
  // The GX FIFO ring's tail shares a granule with the System heap's start (gp-v10): the bytes of
  // that granule below the heap.
  const auto system = std::find_if(heaps.begin(), heaps.end(),
                                   [](const HeapInfo& h) { return h.name == "System"; });
  if (system != heaps.end())
  {
    const u32 granule = system->start & ~(Mask::GRANULE - 1);
    if (granule != system->start)
      out.exclude.push_back({granule, system->start - granule, "GX FIFO ring tail"});
  }
  else
  {
    out.exclude.push_back(
        {FALLBACK_FIFO_TAIL.address, FALLBACK_FIFO_TAIL.size, FALLBACK_FIFO_TAIL.label});
  }
  // gfFrameBuffer's slot states, written by GX draw-done and VI retrace callbacks (gp-v29).
  if (const auto app = g.Ptr32(APPLICATION_PTR))
  {
    out.exclude.push_back({*app + APP_FRAME_BUFFER_SLOTS, FRAME_BUFFER_SLOTS_SIZE,
                           "gfFrameBuffer slot bookkeeping"});
  }
  else
  {
    out.exclude.push_back({FALLBACK_FRAME_BUFFER_SLOTS.address, FALLBACK_FRAME_BUFFER_SLOTS.size,
                           FALLBACK_FRAME_BUFFER_SLOTS.label});
  }
  return out;
}

u64 LayoutSignature(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  // The whole module list (ReadModuleSections walks up to 64). It was the first 8: with two
  // fighter modules the stage module is the 10th, linked after region mode begins, so the set was
  // never resolved again and the stage module's data and bss stayed out of it. Two-PC sessions
  // 1 and 2 (2026-12-20) desynced on Yoshi's Island both times: grCrayonGimic::updateYL/YR keep
  // the side creature's countdown in a function-static float (st_crayon.rel's bss), which no
  // rollback restored.
  constexpr int MODULES = 64;
  std::array<u32, HEAP_INFO_COUNT * 4 + MODULES> words{};
  std::size_t n = 0;
  for (u32 i = 0; i < HEAP_INFO_COUNT * 4; ++i)
    words[n++] = g.U32(HEAP_INFOS + 4 * i).value_or(0);
  auto mod = g.Ptr32(OS_MODULE_LIST_HEAD);
  for (int k = 0; mod && k < MODULES; ++k)
  {
    words[n++] = *mod;
    mod = g.Ptr32(*mod + 4);
  }
  return XXH3_64bits(words.data(), sizeof(words));
}

// ---------------------------------------------------------------------------------------------
// The mask

std::optional<std::size_t> Mask::Index(u32 physical) const
{
  if (physical < m_mem1_size)
    return physical / GRANULE;
  if (physical >= MEM2_PHYSICAL && physical - MEM2_PHYSICAL < m_mem2_size)
    return m_mem1_size / GRANULE + (physical - MEM2_PHYSICAL) / GRANULE;
  return std::nullopt;
}

void Mask::Build(const Resolved& resolved, u32 mem1_size, u32 mem2_size)
{
  m_mem1_size = mem1_size;
  m_mem2_size = mem2_size;
  m_granules.assign(mem1_size / GRANULE + mem2_size / GRANULE, 0);
  m_keep.clear();
  for (const Range& r : resolved.ranges)
  {
    const u32 first = (r.address & 0x1FFFFFFF) & ~(GRANULE - 1);
    const u64 end = u64{r.address & 0x1FFFFFFF} + r.size;
    for (u64 physical = first; physical < end; physical += GRANULE)
    {
      if (const auto index = Index(static_cast<u32>(physical)))
        m_granules[*index] = 1;
    }
  }
  for (const Range& r : resolved.exclude)
  {
    const u32 start = r.address & 0x1FFFFFFF;
    const u64 end = u64{start} + r.size;
    for (u64 granule = start & ~(GRANULE - 1); granule < end; granule += GRANULE)
    {
      const auto index = Index(static_cast<u32>(granule));
      if (!index || m_granules[*index] == 0)
        continue;
      const u64 lo = std::max<u64>(start, granule) - granule;
      const u64 hi = std::min<u64>(end, granule + GRANULE) - granule;
      // Bits lo..hi-1: the excluded bytes of this granule (hi - lo == 64: all of them).
      const u64 excluded = hi - lo == 64 ? ~u64{0} : ((u64{1} << (hi - lo)) - 1) << lo;
      u64 keep = m_granules[*index] == 2 ? m_keep[*index] : ~u64{0};
      keep &= ~excluded;
      if (keep == 0)
      {
        m_granules[*index] = 0;
        m_keep.erase(*index);
      }
      else
      {
        m_granules[*index] = 2;
        m_keep[*index] = keep;
      }
    }
  }
  m_in_set = static_cast<u64>(std::count_if(m_granules.begin(), m_granules.end(),
                                            [](u8 value) { return value != 0; }));
}

u8 Mask::Granule(u32 physical) const
{
  const auto index = Index(physical);
  return index ? m_granules[*index] : 0;
}

u64 Mask::Keep(u32 physical) const
{
  const auto index = Index(physical);
  if (!index)
    return 0;
  if (m_granules[*index] == 1)
    return ~u64{0};
  const auto keep = m_keep.find(*index);
  return keep == m_keep.end() ? 0 : keep->second;
}

bool Mask::AnyInSet(u32 physical, u32 size) const
{
  for (u64 at = physical & ~(GRANULE - 1); at < u64{physical} + size; at += GRANULE)
  {
    if (Granule(static_cast<u32>(at)) != 0)
      return true;
  }
  return false;
}

std::string DescribeHavokCoverage(const Memory::MemoryManager& memory, const Mask& mask)
{
  const GuestRead g(memory);
  // Addresses from the humboldt123 rev 2 symbols (config/RSBE01_02/symbols.txt).
  struct Item
  {
    const char* name;
    u32 address;
    bool pointer;  // the address holds a pointer to the object
  };
  constexpr Item ITEMS[] = {
      {"hkMemory", 0x805A0EB8, true},
      {"hkThreadMemory", 0x805A0EC8, true},
      {"hkScratchpad", 0x805A0EC0, true},
      {"g_hkRevolutionAllocator", 0x804E4840, false},
      {"hkMonitorStream", 0x80532448, false},
  };
  const auto covered = [&mask](u32 address) {
    return mask.Granule(address & 0x1FFFFFFF) != 0 ? "in set" : "NOT in set";
  };
  std::string out;
  for (const Item& item : ITEMS)
  {
    std::string part;
    if (item.pointer)
    {
      const auto object = g.U32(item.address);
      if (!object || !IsMemAddr(*object))
        part = fmt::format("{} none", item.name);
      else
        part = fmt::format("{} at {:08x} {}", item.name, *object, covered(*object));
    }
    else
    {
      part = fmt::format("{} {:08x} {}", item.name, item.address, covered(item.address));
      // The allocator object's words, which may point at the pool it carves from.
      for (u32 w = 0; w < 4; ++w)
      {
        const auto word = g.U32(item.address + 4 * w);
        if (word && IsMemAddr(*word))
          part += fmt::format(" [+{:x} -> {:08x} {}]", 4 * w, *word, covered(*word));
      }
    }
    out += (out.empty() ? "" : "; ") + part;
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// Gameplay checksum (the same fields Subspace's harness logs, Harness.cpp:778-884)

namespace
{
constexpr u32 GAME_FRAME_COUNTER = 0x901812A4;  // g_GameFrame.frameCounter
constexpr std::array<u32, 3> RNG_WORDS{0x805A00BC, 0x805A0424, 0x8059FF58};
constexpr u32 GAME_GLOBAL_POINTER = 0x805A00E0;
constexpr u32 GAME_GLOBAL_MELEE = 0x08;
constexpr u32 MELEE_PLAYERS = 0x98;
constexpr u32 MELEE_PLAYER_BYTES = 0x5C;
constexpr u32 MELEE_PORTS = 4;
constexpr u32 PLAYER_STATE = 0x01;
constexpr u8 PLAYER_HUMAN = 0;
constexpr u8 PLAYER_CPU = 1;
constexpr u32 FIGHTER_ENTRIES_POINTER = 0x80624780;
constexpr u32 FIGHTER_ENTRY_COUNT = 0x80624784;
constexpr u32 FIGHTER_ENTRY_BYTES = 0x244;
constexpr u32 FIGHTER_ENTRIES_MAX = 9;
constexpr u32 ENTRY_ID = 0x04;
constexpr u32 ENTRY_INSTANCE = 0x0A;
constexpr u32 ENTRY_OWNER = 0x28;
constexpr u32 ENTRY_FIGHTERS = 0x34;
constexpr u32 ENTRY_FIGHTER_BYTES = 8;
constexpr u32 ENTRY_PLAYER = 0x58;
constexpr u32 NO_ENTRY = 0xFFFFFFFFu;
constexpr u32 OWNER_DAMAGE = 0x24;
constexpr u32 OWNER_STOCKS = 0x34;
constexpr u32 FIGHTER_ACCESSER = 0x60;
constexpr u32 ACCESSER_MODULES = 0xD8;
constexpr u32 MODULES_POSTURE = 0x0C;
constexpr u32 POSTURE_X = 0x0C;
constexpr u32 POSTURE_Y = 0x10;
constexpr u32 MODULES_STATUS = 0x70;
constexpr u32 STATUS_KIND = 0x34;
}  // namespace

u64 GameplayChecksum(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  // Values in a fixed order and byte order, the same on every peer.
  std::array<u32, 4 + MELEE_PORTS * 6> words{};
  words[0] = g.U32(GAME_FRAME_COUNTER).value_or(0);
  for (std::size_t i = 0; i < RNG_WORDS.size(); ++i)
    words[1 + i] = g.U32(RNG_WORDS[i]).value_or(0);

  u32 ports = 0, player_count = 0;
  if (const auto global = g.U32(GAME_GLOBAL_POINTER))
  {
    if (const auto melee = g.U32(*global + GAME_GLOBAL_MELEE))
    {
      for (u32 port = 0; port < MELEE_PORTS; ++port)
      {
        const u8* state =
            g.Ptr(*melee + MELEE_PLAYERS + port * MELEE_PLAYER_BYTES + PLAYER_STATE, 1);
        if (state && (*state == PLAYER_HUMAN || *state == PLAYER_CPU))
        {
          ports |= 1u << port;
          ++player_count;
        }
      }
    }
  }
  // Only the match's own entries: the first n, n = players in the setup, entry id set, the first
  // entry per port wins (port guide G5.1).
  const auto entries = g.U32(FIGHTER_ENTRIES_POINTER);
  const u32 count =
      std::min({g.U32(FIGHTER_ENTRY_COUNT).value_or(0), FIGHTER_ENTRIES_MAX, player_count});
  u32 seen = 0;
  for (u32 index = 0; entries && index < count; ++index)
  {
    const u32 entry = *entries + index * FIGHTER_ENTRY_BYTES;
    const auto entry_id = g.U32(entry + ENTRY_ID);
    const auto player = g.U32(entry + ENTRY_PLAYER);
    if (!entry_id || *entry_id == NO_ENTRY || !player || *player >= MELEE_PORTS ||
        (ports & (1u << *player)) == 0 || (seen & (1u << *player)) != 0)
    {
      continue;
    }
    seen |= 1u << *player;
    const u8* instance_byte = g.Ptr(entry + ENTRY_INSTANCE, 1);
    const u32 instance = instance_byte ? *instance_byte : 0xFF;
    u32 damage = 0, stocks = 0, x = 0, y = 0, status = 0;
    if (const auto owner = g.U32(entry + ENTRY_OWNER))
    {
      if (const auto owner_data = g.U32(*owner))
      {
        damage = g.U32(*owner_data + OWNER_DAMAGE).value_or(0);
        stocks = g.U32(*owner_data + OWNER_STOCKS).value_or(0);
      }
    }
    if (instance < MELEE_PORTS)
    {
      if (const auto fighter = g.U32(entry + ENTRY_FIGHTERS + ENTRY_FIGHTER_BYTES * instance))
      {
        if (const auto accesser = g.U32(*fighter + FIGHTER_ACCESSER))
        {
          if (const auto modules = g.U32(*accesser + ACCESSER_MODULES))
          {
            if (const auto posture = g.U32(*modules + MODULES_POSTURE))
            {
              x = g.U32(*posture + POSTURE_X).value_or(0);
              y = g.U32(*posture + POSTURE_Y).value_or(0);
            }
            if (const auto status_module = g.U32(*modules + MODULES_STATUS))
              status = g.U32(*status_module + STATUS_KIND).value_or(0);
          }
        }
      }
    }
    u32* fields = &words[4 + *player * 6];
    fields[0] = instance;
    fields[1] = damage;
    fields[2] = stocks;
    fields[3] = x;
    fields[4] = y;
    fields[5] = status;
  }
  return XXH3_64bits(words.data(), sizeof(words));
}

MatchEndSignals ReadMatchEnd(const Memory::MemoryManager& memory)
{
  constexpr u32 SCENE_MANAGER_PTR = 0x805A0060;  // gfSceneManager* (JitWarm.cpp)
  constexpr u32 CURRENT_SCENE = 0x4, NEXT_SCENE = 0x8;  // gf_scene.h
  const GuestRead g(memory);
  MatchEndSignals out;
  constexpr u32 SCM_STATE_FLAGS = 0xD8;
  constexpr u8 SCM_GAME_SET_FLAG = 0x80;
  constexpr u32 SCM_OPERATOR_INFO = 0x68;
  constexpr u32 OPI_FLAGS = 0x11B;
  constexpr u8 OPI_QUIT = 0x30;
  const auto manager = g.Ptr32(SCENE_MANAGER_PTR);
  if (!manager)
    return out;
  const u32 current = g.U32(*manager + CURRENT_SCENE).value_or(0);
  const u32 next = g.U32(*manager + NEXT_SCENE).value_or(0);
  out.next_scene = IsMemAddr(next) && next != current;
  if (!IsMemAddr(current))
    return out;
  const auto name_p = g.Ptr32(current);
  if (!name_p || g.CStr(*name_p, 16).value_or("") != "scMelee")
    return out;
  out.in_fight_scene = true;
  out.game_frame = g.U32(GAME_FRAME_COUNTER).value_or(0);
  out.countdown = out.game_frame < COUNTDOWN_LOADS_DONE;
  if (const u8* flags = g.Ptr(current + SCM_STATE_FLAGS, 1))
    out.game_set = (*flags & SCM_GAME_SET_FLAG) != 0;
  if (const auto info = g.Ptr32(current + SCM_OPERATOR_INFO))
  {
    const auto info_name = g.Ptr32(*info);
    if (info_name && g.CStr(*info_name, 32).value_or("") == "StOperatorInfoMelee")
    {
      if (const u8* p = g.Ptr(*info + OPI_FLAGS, 1))
        out.quit = (*p & OPI_QUIT) != 0;
    }
  }
  return out;
}

SceneState ReadSceneState(const Memory::MemoryManager& memory)
{
  constexpr u32 SCENE_MANAGER_PTR = 0x805A0060;
  const GuestRead g(memory);
  SceneState out;
  const auto manager = g.Ptr32(SCENE_MANAGER_PTR);
  if (!manager)
    return out;
  out.current = g.U32(*manager + 0x4).value_or(0);
  const u32 next = g.U32(*manager + 0x8).value_or(0);
  out.next_queued = IsMemAddr(next) && next != out.current;
  if (IsMemAddr(out.current))
  {
    if (const auto name_p = g.Ptr32(out.current))
      out.name = g.CStr(*name_p, 40).value_or("");
  }
  return out;
}

ThreadCheck CheckThreadsAtLoopTop(const Memory::MemoryManager& memory, bool describe)
{
  // Dolphin's Core/Debugger/OSThread.h layout; the OS globals as its ThreadWidget reads them.
  constexpr u32 OS_ACTIVE_THREADS_HEAD = 0x800000DC;
  constexpr u32 OS_CURRENT_THREAD = 0x800000E4;
  constexpr u32 SRR0 = 0x198, STATE = 0x2C8, SUSPEND = 0x2CC, PRIORITY = 0x2D0, QUEUE = 0x2DC,
                ACTIVE_NEXT = 0x2FC;
  constexpr u16 READY = 1;
  constexpr u32 MOST_THREADS = 64;
  const GuestRead g(memory);
  ThreadCheck out;
  const u32 current = g.U32(OS_CURRENT_THREAD).value_or(0);
  out.current_priority = static_cast<s32>(g.U32(current + PRIORITY).value_or(0));
  auto thread = g.Ptr32(OS_ACTIVE_THREADS_HEAD);
  for (; thread && out.threads < MOST_THREADS; thread = g.Ptr32(*thread + ACTIVE_NEXT))
  {
    ++out.threads;
    const u8* state_p = g.Ptr(*thread + STATE, 2);
    const u16 state = state_p ? static_cast<u16>((state_p[0] << 8) | state_p[1]) : 0;
    const s32 suspend = static_cast<s32>(g.U32(*thread + SUSPEND).value_or(0));
    const s32 priority = static_cast<s32>(g.U32(*thread + PRIORITY).value_or(0));
    if (*thread != current && state == READY && suspend <= 0 && priority < out.current_priority)
      ++out.ready_higher;
    if (describe)
    {
      out.text += fmt::format("{}{:08x}{} prio {} state {} suspend {} pc {:08x} queue {:08x}",
                              out.text.empty() ? "" : "; ", *thread,
                              *thread == current ? " (current)" : "", priority, state, suspend,
                              g.U32(*thread + SRR0).value_or(0), g.U32(*thread + QUEUE).value_or(0));
    }
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// Sound diagnostics (port guide, "Decomp research for the next logs")

namespace
{
constexpr u32 AX_OUT_DSP_READY = 0x805A0AC8;  // __AXOutDspReady
constexpr u32 AX_DSP_DONE_FLAG = 0x805A0ABC;  // __AXDSPDoneFlag
// GetInstance of each nw4r::snd::detail singleton (symbols.txt) and its size in words.
constexpr u32 SOUND_THREAD_GET_INSTANCE = 0x801CC2E4, SOUND_THREAD_GET_INSTANCE_WORDS = 0xC4 / 4;
constexpr u32 AX_VOICE_MANAGER_GET_INSTANCE = 0x801BB188,
              AX_VOICE_MANAGER_GET_INSTANCE_WORDS = 0xA4 / 4;
// SoundThread (snd_SoundThread.h).
constexpr u32 ST_MSG_QUEUE = 0x320, ST_MSG_BUFFER = 0x340, ST_PLAYER_CALLBACKS = 0x384;
constexpr u32 ST_MSG_CAPACITY = 4;
// OSMessageQueue: queueSend +0x0, queueReceive +0x8, msgArray +0x10, msgCount +0x14.
constexpr u32 MQ_RECEIVE = 0x8, MQ_ARRAY = 0x10, MQ_COUNT = 0x14;
// OSThread (Dolphin Core/Debugger/OSThread.h).
constexpr u32 TH_SRR0 = 0x198, TH_STATE = 0x2C8, TH_PRIORITY = 0x2D0, TH_QUEUE = 0x2DC;
// ut::LinkList: mSize +0x0, end node +0x4 (next +0x4, prev +0x8).
constexpr u32 LL_END = 0x4;
// PlayerCallback: list node +0x0, vtable pointer +0x8; OnUpdateFrameSoundThread at vtable +0xC.
// Its thunks name the player class and the this-adjustment (@116@ = 0x74, @128@ = 0x80).
constexpr u32 PC_VTABLE = 0x8, VT_ON_UPDATE_FRAME = 0xC;
constexpr u32 STRM_PLAYER_THUNK = 0x801CF654, STRM_PLAYER_ADJUST = 0x74;
constexpr u32 SEQ_PLAYER_THUNK = 0x801C1118, WSD_PLAYER_THUNK = 0x801D4FCC;
// StrmPlayer (snd_StrmPlayer.h).
constexpr u32 SP_ACTIVE = 0xB9, SP_STARTED = 0xBA, SP_BUFFER_POOL = 0x7B8, SP_VOICE = 0x7C0,
              SP_CHANNELS = 0x7C4;
// Voice: AxVoice* mAxVoice[2][4] at +0xC. AxVoice: AXVPB* at +0x0, list node at +0x40.
constexpr u32 VO_AX_VOICES = 0xC, VO_CHANNELS = 2, VO_OUTS = 4, AXV_NODE = 0x40;
// AxVoiceManager: mActiveVoiceList +0x0, mFreeVoiceList +0xC, mFreeReservedVoiceList +0x18,
// mInitialized +0x24, mVoiceCount +0x28; at most 96 + 16 voices.
constexpr u32 AVM_INITIALIZED = 0x24, AVM_VOICE_COUNT = 0x28, AVM_MOST_VOICES = 112;
// AXVPB: index at +0x18.
constexpr u32 VPB_INDEX = 0x18;

// Every lis/addi (or lis/ori) address formed in a function's code.
std::vector<u32> FormedAddresses(const GuestRead& g, u32 function, u32 words)
{
  std::array<std::optional<u32>, 32> high{};
  std::vector<u32> out;
  for (u32 i = 0; i < words; ++i)
  {
    const auto word = g.U32(function + i * 4);
    if (!word)
      break;
    const u32 op = *word >> 26, d = (*word >> 21) & 31, a = (*word >> 16) & 31;
    const u32 imm = *word & 0xFFFF;
    if (op == 15 && a == 0)  // lis rD, imm
      high[d] = imm << 16;
    else if (op == 14 && a != 0 && high[a])  // addi rD, rA, simm
      out.push_back(*high[a] + static_cast<u32>(static_cast<s32>(static_cast<s16>(imm))));
    else if (op == 24 && high[d])  // ori rA, rS, uimm: rS is the d field
      out.push_back(*high[d] | imm);
  }
  return out;
}

bool LooksLikeSoundThread(const GuestRead& g, u32 c)
{
  return IsMemAddr(c, ST_PLAYER_CALLBACKS + 0xC) &&
         g.U32(c + ST_MSG_QUEUE + MQ_ARRAY).value_or(0) == c + ST_MSG_BUFFER &&
         g.U32(c + ST_MSG_QUEUE + MQ_COUNT).value_or(0) == ST_MSG_CAPACITY;
}

bool LooksLikeAxVoiceManager(const GuestRead& g, u32 c)
{
  if (!IsMemAddr(c, AVM_VOICE_COUNT + 4))
    return false;
  const u8* init = g.Ptr(c + AVM_INITIALIZED, 1);
  const u32 count = g.U32(c + AVM_VOICE_COUNT).value_or(0);
  if (!init || *init != 1 || count == 0 || count > AVM_MOST_VOICES)
    return false;
  for (const u32 list : {0x0u, 0xCu, 0x18u})
  {
    if (g.U32(c + list).value_or(~0u) > AVM_MOST_VOICES ||
        !g.Ptr32(c + list + LL_END) || !g.Ptr32(c + list + LL_END + 4))
      return false;
  }
  return true;
}

// The singleton, once its layout checks out; until then retried at most every call (cheap: one
// function's words).
template <typename Check>
u32 FindSingleton(const GuestRead& g, u32 get_instance, u32 words, u32* cache, Check check)
{
  if (*cache != 0 && check(g, *cache))
    return *cache;
  *cache = 0;
  for (const u32 c : FormedAddresses(g, get_instance, words))
  {
    if (check(g, c))
      return *cache = c;
  }
  return 0;
}

u32 s_sound_thread = 0;
u32 s_ax_voice_manager = 0;

// Nodes of a ut::LinkList at `list`, at most `most`.
std::vector<u32> ListNodes(const GuestRead& g, u32 list, u32 most)
{
  std::vector<u32> out;
  const u32 end = list + LL_END;
  auto node = g.Ptr32(end);
  while (node && *node != end && out.size() < most)
  {
    out.push_back(*node);
    node = g.Ptr32(*node);
  }
  return out;
}
}  // namespace

SoundCheck ReadSoundAtLoopTop(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  SoundCheck out;
  out.dsp_ready = g.U32(AX_OUT_DSP_READY).value_or(~0u);
  out.dsp_done = g.U32(AX_DSP_DONE_FLAG).value_or(~0u);
  out.instance = FindSingleton(g, SOUND_THREAD_GET_INSTANCE, SOUND_THREAD_GET_INSTANCE_WORDS,
                               &s_sound_thread, LooksLikeSoundThread);
  if (out.instance == 0)
    return out;
  // mThread is the instance's first member.
  out.expected_queue = out.instance + ST_MSG_QUEUE + MQ_RECEIVE;
  out.queue = g.U32(out.instance + TH_QUEUE).value_or(0);
  out.pc = g.U32(out.instance + TH_SRR0).value_or(0);
  if (const u8* s = g.Ptr(out.instance + TH_STATE, 2))
    out.state = static_cast<u16>((s[0] << 8) | s[1]);
  out.priority = static_cast<s32>(g.U32(out.instance + TH_PRIORITY).value_or(0));
  return out;
}

std::string DescribeMusicVoices(const Memory::MemoryManager& memory)
{
  const GuestRead g(memory);
  const u32 thread = FindSingleton(g, SOUND_THREAD_GET_INSTANCE, SOUND_THREAD_GET_INSTANCE_WORDS,
                                   &s_sound_thread, LooksLikeSoundThread);
  const u32 voices =
      FindSingleton(g, AX_VOICE_MANAGER_GET_INSTANCE, AX_VOICE_MANAGER_GET_INSTANCE_WORDS,
                    &s_ax_voice_manager, LooksLikeAxVoiceManager);
  if (thread == 0)
    return "sound thread not found";
  std::string text = fmt::format("SoundThread {:08x}", thread);
  std::vector<u32> music_vpbs;
  u32 players = 0, seq = 0, wsd = 0, other = 0;
  for (const u32 node : ListNodes(g, thread + ST_PLAYER_CALLBACKS, 64))
  {
    ++players;
    const u32 vtable = g.U32(node + PC_VTABLE).value_or(0);
    const u32 fn = g.U32(vtable + VT_ON_UPDATE_FRAME).value_or(0);
    if (fn == SEQ_PLAYER_THUNK)
    {
      ++seq;
      continue;
    }
    if (fn == WSD_PLAYER_THUNK)
    {
      ++wsd;
      continue;
    }
    if (fn != STRM_PLAYER_THUNK)
    {
      ++other;
      text += fmt::format("; player node {:08x}: vtable {:08x}, frame callback {:08x}", node,
                          vtable, fn);
      continue;
    }
    const u32 player = node - STRM_PLAYER_ADJUST;
    const u8* active = g.Ptr(player + SP_ACTIVE, 2);
    const u32 voice = g.U32(player + SP_VOICE).value_or(0);
    const u32 channels = g.U32(player + SP_CHANNELS).value_or(0);
    text += fmt::format("; stream player {:08x} (active {}, started {}, {} channels, buffer pool "
                        "{:08x}, voice {:08x}):",
                        player, active ? active[0] : 0, active ? active[1] : 0, channels,
                        g.U32(player + SP_BUFFER_POOL).value_or(0), voice);
    if (!IsMemAddr(voice))
      continue;
    for (u32 ch = 0; ch < VO_CHANNELS; ++ch)
    {
      for (u32 out = 0; out < VO_OUTS; ++out)
      {
        const u32 ax = g.U32(voice + VO_AX_VOICES + (ch * VO_OUTS + out) * 4).value_or(0);
        if (!IsMemAddr(ax))
          continue;
        const u32 vpb = g.U32(ax).value_or(0);
        music_vpbs.push_back(vpb);
        text += fmt::format(" [{}][{}] AxVoice {:08x} AXVPB {:08x} index {}", ch, out, ax, vpb,
                            g.U32(vpb + VPB_INDEX).value_or(~0u));
      }
    }
  }
  text += fmt::format("; players {} (sequence {}, wave sound {}, unknown {})", players, seq, wsd,
                      other);
  if (voices == 0)
    return text + "; AxVoiceManager not found";
  u32 music = 0, effects = 0;
  u32 lowest = ~0u, highest = 0;
  std::string effect_indices;
  for (const u32 node : ListNodes(g, voices, AVM_MOST_VOICES))
  {
    const u32 vpb = g.U32(node - AXV_NODE).value_or(0);
    if (std::find(music_vpbs.begin(), music_vpbs.end(), vpb) != music_vpbs.end())
    {
      ++music;
      continue;
    }
    ++effects;
    const u32 index = g.U32(vpb + VPB_INDEX).value_or(~0u);
    lowest = std::min(lowest, vpb);
    highest = std::max(highest, vpb);
    effect_indices += fmt::format("{}{}", effect_indices.empty() ? "" : ",", index);
  }
  text += fmt::format("; AxVoiceManager {:08x}: {} voices, {} active ({} music, {} sound "
                      "effects; effect AXVPBs {:08x}-{:08x}, indices {})",
                      voices, g.U32(voices + AVM_VOICE_COUNT).value_or(0), music + effects, music,
                      effects, effects ? lowest : 0, highest, effect_indices);
  return text;
}

bool MatchEndGuardEnabled()
{
  static const bool on = Orca::GetEnv("ORCA_TEST_NO_MATCH_END_GUARD") != "1";
  return on;
}

GuardSet GuardFor(const GuardPass& pass)
{
  if (!pass.region_mode)
    return pass.enabled && pass.scene_change ? GuardSet::On : GuardSet::Off;
  if (!pass.enabled || !pass.in_match)
    return GuardSet::Leave;
  if (pass.ending)
    return GuardSet::On;
  return pass.live ? GuardSet::Off : GuardSet::Leave;
}

int TestOldFightStart()
{
  static const int bits = [] {
    const int value = std::atoi(Orca::GetEnv("ORCA_TEST_OLD_FIGHT_START").c_str());
    if (value != 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: TEST: ORCA_TEST_OLD_FIGHT_START={}:{}{}", value,
                     (value & 1) != 0 ? " a re-run pass clears the scene-change guard;" : "",
                     (value & 2) != 0 ? " the read hold's schedule is not set up again" : "");
    }
    return value;
  }();
  return bits;
}

int GuardDelayFrames()
{
  static const int frames = [] {
    const std::string value = Orca::GetEnv("ORCA_GUARD_DELAY");
    if (value.empty())
      return GUARD_DELAY_DEFAULT;
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' || parsed <= 0)
      return 0;
    return static_cast<int>(std::min<long>(parsed, Orca::Net::MAX_GUARD_DELAY));
  }();
  return frames;
}

// ---------------------------------------------------------------------------------------------
// RunIoWait

namespace
{
constexpr u32 FILE_IO_MANAGER_PTR = 0x8059FFF4;  // g_gfFileIOManager
constexpr u32 FILE_IO_UPDATE = 0x80022F84;       // gfFileIOManager::update
constexpr u32 VI_WAIT_FOR_RETRACE = 0x801E892C;
constexpr int IO_WAIT_MAX = 600;  // retraces: 10 s of emulated time
constexpr u32 SND_STRM_MANAGER = 0x60;
constexpr u32 SND_PRIORITY_LINK = 0xB8;
constexpr u32 STRM_PLAYER_FLAGS = 0x190;
constexpr u32 STRM_PLAYER_TASK_ERROR = 0x194;

struct IoWait
{
  bool active = false;
  bool update_next = true;
  int retraces = 0;
  bool sound = false;
  bool stream = false;
  bool stream_wait_off = false;
  LoopTop::GuestRegs saved;
  std::chrono::steady_clock::time_point started;
  u64 waits = 0;
  u64 total_retraces = 0;
  u64 timeouts = 0;
  // RunIoWait only: this wait runs unthrottled with the audio DMA held (Rollback::SetLoadWait);
  // `released` once the safety valve has put it back to console speed with the audio running.
  bool unthrottled = false;
  bool released = false;
  u64 live_waits = 0;
  u64 releases = 0;
  double live_ms = 0;
  double live_max_ms = 0;
  double rerun_ms = 0;
};
IoWait s_io;

// Retraces an unthrottled wait holds the audio for: 2 s of emulated time. The longest wait
// measured is 48 (Castle Siege, 2026-12-23).
constexpr int IO_WAIT_HOLD_MAX = 120;

// The wait runs unthrottled (Rollback::SetLoadWait): no game frame runs in it and the loads end
// between the same two frames at any host speed, so only its wall-clock length changes (0.2-0.8 s
// per character or stage change at console speed, 2026-12-23). ORCA_IO_WAIT=throttled keeps console
// speed, for comparisons.
bool LoadWaitUnthrottled()
{
  static const bool s_unthrottled = [] {
    const bool throttled = Orca::GetEnv("ORCA_IO_WAIT") == "throttled";
    if (throttled)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Gameplay-only rollback: file IO waits run at console speed "
                               "(ORCA_IO_WAIT=throttled)");
    }
    return !throttled;
  }();
  return s_unthrottled;
}

u32 Word(const GuestRead& g, u32 address)
{
  return g.U32(address).value_or(0);
}

constexpr u32 REQUEST_FLAGS = 0x17;  // u8: bit 1 = a read held for the replay, bit 0 = released
constexpr u8 REQUEST_HELD = 0x02;
constexpr u8 REQUEST_RELEASED = 0x01;
constexpr u32 REQUEST_CRC16 = 0x1C;
constexpr u32 QUEUE_ELEMENTS = 4;  // utQueue: u16 size, u16 count, then the pointers
constexpr u32 QUEUE_MOST = 128;

constexpr u32 REQUEST_KIND_WORD = 0x18;  // u32: four 1-bit fields, then the kind in 8 bits
constexpr u32 REQUEST_KIND_READ = 0;

// Brawl holds only reads for the replay (setSyncMode and callback test m_kind == Read); other
// kinds carry the hold bit in sync mode without being held.
bool HeldForReplay(const GuestRead& g, u32 request)
{
  const u8* const flags = g.Ptr(request + REQUEST_FLAGS, 1);
  if (!flags || (*flags & REQUEST_HELD) == 0 || (*flags & REQUEST_RELEASED) != 0)
    return false;
  return ((Word(g, request + REQUEST_KIND_WORD) >> 20) & 0xFF) == REQUEST_KIND_READ;
}

// Every request in the manager's two queues.
template <typename F>
void EachFileRequest(const GuestRead& g, F&& f)
{
  const u32 manager = Word(g, FILE_IO_MANAGER_PTR);
  if (!IsMemAddr(manager))
    return;
  for (const u32 offset : {0x8u, 0xCu})
  {
    const u32 queue = Word(g, manager + offset);
    const u32 ut_queue = IsMemAddr(queue) ? Word(g, queue + 0x18) : 0;
    if (!IsMemAddr(ut_queue))
      continue;
    const u32 count = std::min(Word(g, ut_queue) & 0xFFFF, QUEUE_MOST);
    for (u32 i = 0; i < count; ++i)
    {
      const u32 request = Word(g, ut_queue + QUEUE_ELEMENTS + i * 4);
      if (IsMemAddr(request, 0x20))
        f(request);
    }
  }
}

// gfFileIOManager +0x8 / +0xC: the two request queues; each holds its utQueue at +0x18, whose
// count is the low half of the first word.
// FileIoPendingFor is outside the anonymous namespace since 2026-12-24, its body unchanged but for
// `hold_on` in place of Orca::ReadHoldOn(), for the unit tests; FileIoPending below is the caller.
}  // namespace

u32 FileIoPendingFor(const GuestRead& g, bool hold_on)
{
  const u32 manager = Word(g, FILE_IO_MANAGER_PTR);
  if (!IsMemAddr(manager))
    return 0;
  u32 n = 0;
  if (!hold_on)
  {
    for (const u32 offset : {0x8u, 0xCu})
    {
      const u32 queue = Word(g, manager + offset);
      const u32 ut_queue = IsMemAddr(queue) ? Word(g, queue + 0x18) : 0;
      if (IsMemAddr(ut_queue))
        n += Word(g, ut_queue) & 0xFFFF;
    }
    return n;
  }
  // Read hold (Orca::ReadHoldOn): a read that is held, not released and already in the done queue
  // (+0xC) is waiting for its release frame, not for the disc, and must not keep the wait open.
  // Everything in the pending queue (+0x8) counts, held or not: the wait finishes the physical
  // read between two frames (G1.6). The counts are the queues' own, as above; a held read is
  // taken off only if it is among the first QUEUE_MOST pointers.
  for (const u32 offset : {0x8u, 0xCu})
  {
    const u32 queue = Word(g, manager + offset);
    const u32 ut_queue = IsMemAddr(queue) ? Word(g, queue + 0x18) : 0;
    if (!IsMemAddr(ut_queue))
      continue;
    const u32 count = Word(g, ut_queue) & 0xFFFF;
    n += count;
    if (offset != 0xCu)
      continue;
    const u32 look = std::min(count, QUEUE_MOST);
    for (u32 i = 0; i < look; ++i)
    {
      const u32 request = Word(g, ut_queue + QUEUE_ELEMENTS + i * 4);
      if (IsMemAddr(request, 0x20) && HeldForReplay(g, request))
        --n;
    }
  }
  return n;
}

namespace
{
u32 FileIoPending(const GuestRead& g)
{
  // The manager first, as before: the switch is not asked for while there is no manager.
  const u32 manager = Word(g, FILE_IO_MANAGER_PTR);
  if (!IsMemAddr(manager))
    return 0;
  return FileIoPendingFor(g, Orca::ReadHoldOn());
}

// ORCA_PREFIGHT_LOAD=console: a wait that starts between a fight scene's entry and game frame
// COUNTDOWN_LOADS_DONE runs at console speed with the audio running. The latch covers the
// scene's first loop tops, where the counter still holds the menus' count; from the first
// countdown frame on the answer is the game's counter alone. ResetIoWait clears the latch.
bool s_prefight_seen = false;
// Loop tops of this fight at which the countdown had not been seen yet.
int s_prefight_tops = 0;
constexpr int PREFIGHT_TOPS_MOST = 300;  // as the fight-entry hold (Rollback.cpp ENTRY_HOLD_MOST)

// At every RunIoWait call (`new_top`: no wait was open, so once per loop top that runs a frame):
// the latch follows the game's counter whether or not a wait starts during the countdown, and a
// fight whose countdown is never seen (region mode began inside it) stops being "pre-fight" after
// PREFIGHT_TOPS_MOST loop tops instead of running every later wait throttled.
void NotePrefight(const Memory::MemoryManager& memory, bool new_top)
{
  if (!Orca::PrefightConsoleOn() || s_prefight_seen)
    return;
  const MatchEndSignals m = ReadMatchEnd(memory);
  if (m.in_fight_scene && m.game_frame < COUNTDOWN_LOADS_DONE)
  {
    s_prefight_seen = true;
  }
  else if (new_top && ++s_prefight_tops > PREFIGHT_TOPS_MOST)
  {
    s_prefight_seen = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: WARNING: pre-fight load at console speed: no countdown "
                   "seen in {} loop tops of this fight (game frame {}); its waits run unthrottled "
                   "from here",
                   PREFIGHT_TOPS_MOST, m.game_frame);
  }
}

bool PrefightThrottled(const Memory::MemoryManager& memory)
{
  if (!Orca::PrefightConsoleOn())
    return false;
  static bool s_logged = false;
  if (!std::exchange(s_logged, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: pre-fight load at console speed "
                   "(ORCA_PREFIGHT_LOAD=console): file IO waits from a fight scene's entry until "
                   "game frame {} run throttled with the audio not held",
                   COUNTDOWN_LOADS_DONE);
  }
  const MatchEndSignals m = ReadMatchEnd(memory);
  const bool countdown = m.in_fight_scene && m.game_frame < COUNTDOWN_LOADS_DONE;
  if (countdown)
    s_prefight_seen = true;
  return !s_prefight_seen || countdown;
}

// The sound loader (sndSystem +0xB98): +0xCC8 counts queued requests, +0xCCC the one loading.
u32 SoundLoadPending(const GuestRead& g)
{
  const u32 snd = Word(g, SND_SYSTEM_PTR);
  const u32 loader = IsMemAddr(snd) ? Word(g, snd + SND_LOADER) : 0;
  if (!IsMemAddr(loader))
    return 0;
  const u32 queued = Word(g, loader + 0xCC8);
  const u32 loading = Word(g, loader + 0xCCC);
  return queued <= 0x95 && loading <= 0x95 ? queued + loading : 0;
}

// The match's music stream, prepared on nw4r's task thread (sudden death
// music). The stream instances' list at SoundArchivePlayer + 0x60.
u32 StreamPreparePending(const GuestRead& g)
{
  const u32 snd = Word(g, SND_SYSTEM_PTR);
  if (!IsMemAddr(snd))
    return 0;
  const u32 player = snd + SND_ARCHIVE_PLAYER;
  const u32 sentinel = player + SND_STRM_MANAGER + 8;
  u32 node = Word(g, sentinel);
  u32 n = 0;
  for (int k = 0; IsMemAddr(node) && node != sentinel && k < 16; ++k)
  {
    const u32 sound = node - SND_PRIORITY_LINK;
    const u32 flags = Word(g, sound + STRM_PLAYER_FLAGS);
    const bool setup = (flags >> 24) != 0, active = ((flags >> 16) & 0xFF) != 0;
    const bool prepared = (flags & 0xFF) != 0;
    const bool failed = (Word(g, sound + STRM_PLAYER_TASK_ERROR) >> 24) != 0;
    if (setup && active && !prepared && !failed)
      ++n;
    node = Word(g, node);
  }
  return n;
}
}  // namespace

// TEST ONLY caller (the one-copy rollback benchmark): see GameplayRegion.h.
u32 SoundIoPending(const GuestRead& g)
{
  return SoundLoadPending(g) + StreamPreparePending(g);
}

bool RunIoWait(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  const GuestRead g(system.GetMemory());
  auto& ppc = system.GetPPCState();
  // ORCA_PREFIGHT_LOAD=console only (returns at once without it).
  NotePrefight(system.GetMemory(), !s_io.active);
  const u32 file_io = FileIoPending(g);
  const u32 stream = s_io.stream_wait_off ? 0 : StreamPreparePending(g);
  const u32 sound = SoundLoadPending(g) + stream;
  if ((file_io != 0 || sound != 0) && s_io.retraces < IO_WAIT_MAX)
  {
    s_io.sound |= sound != 0;
    s_io.stream = stream != 0;
    if (!s_io.active)
    {
      s_io.saved = LoopTop::SaveGuestRegs(ppc);
      s_io.active = true;
      s_io.update_next = true;
      s_io.retraces = 0;
      s_io.started = std::chrono::steady_clock::now();
      ++s_io.waits;
      s_io.unthrottled = LoadWaitUnthrottled() && !PrefightThrottled(system.GetMemory());
      s_io.released = false;
    }
    if (s_io.unthrottled && !s_io.released)
    {
      if (s_io.retraces < IO_WAIT_HOLD_MAX)
      {
        // Set at every step: the flag goes stale without one (Rollback::IsLoadWait).
        Rollback::SetLoadWait(true);
      }
      else
      {
        // Safety valve: a load that needs audio frames to finish (none is known) would never end
        // with the audio held. From here the wait runs as it did before: console speed, audio
        // running, so the rest of its emulated time is not heard as a burst.
        s_io.released = true;
        ++s_io.releases;
        Rollback::SetLoadWait(false);
        if (!Rollback::IsResimulating())
          system.GetCoreTiming().ResetThrottleToNow();
        NOTICE_LOG_FMT(ROLLBACK,
                       "Gameplay-only rollback: WARNING: file IO wait still busy after {} "
                       "unthrottled retraces ({} file request(s), {} sound load(s), {} music "
                       "stream(s)); audio released, the wait goes on at console speed",
                       s_io.retraces, file_io, sound - stream, stream);
      }
    }
    if (s_io.update_next)
    {
      LoopTop::CallFromLoopTop(ppc, FILE_IO_UPDATE, {Word(g, FILE_IO_MANAGER_PTR)});
    }
    else
    {
      LoopTop::CallFromLoopTop(ppc, VI_WAIT_FOR_RETRACE, {});
      ++s_io.retraces;
      ++s_io.total_retraces;
    }
    s_io.update_next = !s_io.update_next;
    return true;
  }
  if (s_io.active)
  {
    const bool rerun = Rollback::IsResimulating();
    const bool held = s_io.unthrottled && !s_io.released;
    if (held)
    {
      Rollback::SetLoadWait(false);
      // The frames after the wait are paced from now. A re-run's end restores its own reference
      // (RingPort::SetResimulating).
      if (!rerun)
        system.GetCoreTiming().ResetThrottleToNow();
    }
    if (s_io.retraces >= IO_WAIT_MAX)
    {
      ++s_io.timeouts;
      NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: file IO or the sound loader still busy after {} "
                   "retraces, going on{}",
                   s_io.retraces, s_io.stream ? " (a music stream: no more waits for it)" : "");
      s_io.stream_wait_off = s_io.stream_wait_off || s_io.stream;
    }
    LoopTop::RestoreGuestRegs(ppc, s_io.saved);
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - s_io.started)
                          .count();
    if (rerun)
    {
      s_io.rerun_ms += ms;
    }
    else
    {
      ++s_io.live_waits;
      s_io.live_ms += ms;
      s_io.live_max_ms = std::max(s_io.live_max_ms, ms);
    }
    if (s_io.retraces >= 10 || ms >= 50)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Gameplay-only rollback: waited {} retraces ({:.0f} ms, {}{}) for {}",
                     s_io.retraces, ms,
                     held ? "unthrottled, audio held" :
                     s_io.released ? "unthrottled then throttled, audio released" :
                                     "throttled, audio not held",
                     rerun ? ", in a re-run" : "",
                     s_io.sound ? "file IO and sounds" : "file IO");
    }
    s_io.active = false;
    s_io.retraces = 0;
    s_io.sound = false;
    s_io.unthrottled = false;
    s_io.released = false;
  }
  return false;
}

// A wait cut short (the session, the fight or the emulation ended under it) leaves s_io.active and
// the registers it saved: the next fight's first RunIoWait would restore those registers. RunIoWait
// is only reached in region mode, so no wait is legitimately open where region mode starts or has
// just ended. The totals stay (LogIoWaitTotals); the unthrottled flag is the loop top's to clear.
void ResetIoWait(const char* when)
{
  if (s_io.active)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Gameplay-only rollback: WARNING: a file IO wait was still open at {} ({} "
                   "retraces); dropped, its saved registers are not restored",
                   when, s_io.retraces);
  }
  s_io.active = false;
  s_io.update_next = true;
  s_io.retraces = 0;
  s_io.sound = false;
  s_io.stream = false;
  s_io.unthrottled = false;
  s_io.released = false;
  s_prefight_seen = false;
  s_prefight_tops = 0;
}

void LogIoWaitTotals()
{
  NOTICE_LOG_FMT(ROLLBACK,
                 "Gameplay-only rollback: file IO waits this fight ({}{}): {} waits, {} retraces; "
                 "{} live, {:.0f} ms in all, longest {:.0f} ms; {} in re-runs, {:.0f} ms; {} "
                 "timed out, {} with the audio released",
                 LoadWaitUnthrottled() ? "unthrottled, audio held" : "throttled",
                 Orca::PrefightConsoleOn() ? ", pre-fight at console speed" : "",
                 s_io.waits, s_io.total_retraces, s_io.live_waits, s_io.live_ms,
                 s_io.live_max_ms, s_io.waits > s_io.live_waits ? s_io.waits - s_io.live_waits : 0,
                 s_io.rerun_ms, s_io.timeouts,
                 s_io.releases);
  // The next fight's totals start from zero; a wait in progress is left as it is.
  s_io.waits = 0;
  s_io.total_retraces = 0;
  s_io.timeouts = 0;
  s_io.live_waits = 0;
  s_io.releases = 0;
  s_io.live_ms = 0;
  s_io.live_max_ms = 0;
  s_io.rerun_ms = 0;
}

// ---------------------------------------------------------------------------------------------
// The menu load wait (2026-12-26): RunIoWait for stage select and the pass after it, outside
// region mode. See GameplayRegion.h.

namespace
{
// gfCollectionIO (decomp gf_collection_io): the constructor puts every live object in a table of
// ten, the destructor takes it out. +0x58 the request's thread and +0x188 the SD card thread
// (gfThread: OSThread at +8, state at +0x2C8 in it; OSIsThreadTerminated is state 0 or 8); +0x5C
// (u8) is 0 from the request until its thread is done. isDropReady also looks at +0x18C and
// +0x190, the SD card's state: those move only in the game's own steps, so waiting for them here
// would never end.
constexpr u32 COLLECTION_IO_TABLE = 0x80497780;
constexpr u32 COLLECTION_IO_COUNT = 10;
constexpr u32 COLLECTION_IO_THREAD = 0x58;
constexpr u32 COLLECTION_IO_READY = 0x5C;
constexpr u32 COLLECTION_IO_DS_THREAD = 0x188;
constexpr u32 COLLECTION_IO_BYTES = 0x194;
constexpr u32 GF_THREAD_STATE = 0x8 + 0x2C8;

struct MenuWait
{
  IoWait io;
  // The file requests and stage loaders that were busy when a wait gave up (IO_WAIT_MAX), until each
  // is seen done or another visit begins (NoteMenuPass: stage select entered anew, or scMemoryChange
  // not directly after stage select). No wait counts them; every other load is
  // still waited for, or it would end at a different frame on each PC (run 055311-dfix-stuckboth).
  std::vector<u32> stuck;
  int stuck_frame = 0;
  std::string stuck_scene;
  bool stuck_logged = false;
  // The first frame of this visit: stage select, and scMemoryChange right after it.
  int visit_from = -1;
  bool visit_of_stage_select = false;
  // By frame, the scene its newest pass ran in: a re-run finds what came before it.
  struct Pass
  {
    int frame = -1;
    char kind = 0;  // 's' stage select, 'm' scMemoryChange, 0 any other
  };
  std::array<Pass, 64> passes{};
  u64 give_ups = 0;
  bool announced = false;
  std::string scene;       // the last live pass's scene, if one the wait runs in
};
MenuWait s_menu;

// What StagePickHold and MenuRandom logged last.
struct MenuRandomLog
{
  std::string scene;
  bool announced = false;
  bool hold_announced = false;
};
MenuRandomLog s_menu_random;

std::atomic<u32> s_test_slow_nand_us{0};

// ORCA_TEST_SLOW_NAND=<us>[,<seat mask>]: what this copy's reads are slowed by (0: not set).
u32 SlowNandUsForThisCopy()
{
  static const std::pair<u32, unsigned> setting = [] {
    const std::string text = Orca::GetEnv("ORCA_TEST_SLOW_NAND");
    if (text.empty())
      return std::pair<u32, unsigned>{0, 0};
    char* end = nullptr;
    const u32 us = static_cast<u32>(std::clamp(std::strtol(text.c_str(), &end, 10), 0L, 1000000L));
    const unsigned seats =
        *end == ',' ? static_cast<unsigned>(std::strtoul(end + 1, nullptr, 0)) & 0xFu : 0xFu;
    return std::pair<u32, unsigned>{us, seats};
  }();
  const int seat = OnlineMatch::LocalSeat();
  if (setting.first == 0 || seat < 0 || seat > 3 || ((setting.second >> seat) & 1) == 0)
    return 0;
  return setting.first;
}

// ORCA_TEST_STUCK_LOADER (GameplayRegion.h). Its made-up address is no guest pointer.
constexpr u32 TEST_STUCK_LOADER = 1;
bool StuckLoaderForThisCopy()
{
  static const unsigned seats = [] {
    const unsigned value = static_cast<unsigned>(
        std::strtoul(Orca::GetEnv("ORCA_TEST_STUCK_LOADER").c_str(), nullptr, 0));
    if (value != 0)
      NOTICE_LOG_FMT(ROLLBACK, "Menu load wait: TEST: ORCA_TEST_STUCK_LOADER={}", value);
    return value;
  }();
  const int seat = OnlineMatch::LocalSeat();
  return seats != 0 && seat >= 0 && seat <= 3 && ((seats >> seat) & 1) != 0 &&
         (s_menu.visit_of_stage_select || (seats & 16) != 0);
}

// Every pass, live or not. A visit begins where the frame before was not part of one, so a rollback
// into a visit, or to its first frame, does not begin another.
void NoteMenuPass(int frame, std::string_view scene)
{
  MenuWait& w = s_menu;
  const auto slot = [&w](int f) -> MenuWait::Pass& {
    return w.passes[static_cast<u32>(f) % w.passes.size()];
  };
  const char kind = scene == "scSelStage" ? 's' : scene == "scMemoryChange" ? 'm' : '\0';
  slot(frame) = {frame, kind};
  const MenuWait::Pass before = slot(frame - 1);
  const bool goes_on = before.frame == frame - 1 &&
                       (before.kind == kind || (kind == 'm' && before.kind == 's'));
  if (kind == '\0' || goes_on || w.visit_from == frame)
    return;
  w.visit_from = frame;
  w.visit_of_stage_select = kind == 's';
  w.stuck.clear();
}

void LogMenuWaitScene(int frame, bool on)
{
  const IoWait& io = s_menu.io;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Menu load wait: left {} at session frame {} (wait {}): {} waits, {} retraces; "
                 "{:.0f} ms live, {:.0f} ms in re-runs; {} gave up",
                 s_menu.scene, frame, on ? "on" : "off", io.waits, io.total_retraces, io.live_ms,
                 io.rerun_ms, s_menu.give_ups);
  s_menu.io.waits = 0;
  s_menu.io.total_retraces = 0;
  s_menu.io.live_ms = 0;
  s_menu.io.rerun_ms = 0;
  s_menu.give_ups = 0;
}

// Ends an open wait: the main thread's registers back, the throttle as it was.
void FinishMenuWait(Core::System& system, const char* why)
{
  IoWait& io = s_menu.io;
  const bool rerun = Rollback::IsResimulating();
  const bool held = io.unthrottled && !io.released;
  if (held)
  {
    Rollback::SetLoadWait(false);
    if (!rerun)
      system.GetCoreTiming().ResetThrottleToNow();
  }
  LoopTop::RestoreGuestRegs(system.GetPPCState(), io.saved);
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - io.started)
          .count();
  (rerun ? io.rerun_ms : io.live_ms) += ms;
  if (io.retraces >= 10 || ms >= 50 || *why != '\0')
  {
    NOTICE_LOG_FMT(ROLLBACK, "Menu load wait: waited {} retraces ({:.0f} ms, {}{}) for file IO{}{}",
                   io.retraces, ms,
                   held        ? "unthrottled, audio held" :
                   io.released ? "unthrottled then throttled, audio released" :
                                 "throttled, audio not held",
                   rerun ? ", in a re-run" : "", *why != '\0' ? "; ended: " : "", why);
  }
  io.active = false;
  io.retraces = 0;
  io.unthrottled = false;
  io.released = false;
}
}  // namespace

bool MenuIoWaitScene(std::string_view scene)
{
  return scene == "scSelStage" || scene == "scMemoryChange";
}

bool MenuIoWaitRuns(const MenuIoPass& pass, std::string_view scene)
{
  return pass.on && pass.drives_loop && pass.after_fight && !pass.region_mode && !pass.in_match &&
         MenuIoWaitScene(scene);
}

// Every stage loader with a request not done or a thread still running.
template <typename F>
static void EachBusyStageLoader(const GuestRead& g, F&& f)
{
  const auto thread_runs = [&g](u32 thread) {
    if (!IsMemAddr(thread, GF_THREAD_STATE + 2))
      return false;
    const u32 state = Word(g, thread + GF_THREAD_STATE) >> 16;
    return state != 0 && state != 8;
  };
  for (u32 i = 0; i < COLLECTION_IO_COUNT; ++i)
  {
    const u32 io = Word(g, COLLECTION_IO_TABLE + i * 4);
    if (!IsMemAddr(io, COLLECTION_IO_BYTES))
      continue;
    const u8* const ready = g.Ptr(io + COLLECTION_IO_READY, 1);
    if ((ready && *ready == 0) || thread_runs(Word(g, io + COLLECTION_IO_THREAD)) ||
        thread_runs(Word(g, io + COLLECTION_IO_DS_THREAD)))
    {
      f(io);
    }
  }
}

u32 CollectionIoPendingFor(const GuestRead& g)
{
  u32 n = 0;
  EachBusyStageLoader(g, [&n](u32) { ++n; });
  return n;
}

u32 MenuIoPendingFor(const GuestRead& g)
{
  // The read hold holds nothing outside a fight.
  return FileIoPendingFor(g, false) + CollectionIoPendingFor(g);
}

bool RunMenuIoWait(const Core::CPUThreadGuard& guard, const MenuIoPass& pass)
{
  MenuWait& w = s_menu;
  IoWait& io = w.io;
  if (pass.local_menus)
    return false;
  auto& system = guard.GetSystem();
  const std::string scene = pass.drives_loop && !pass.region_mode && !pass.in_match ?
                                ReadSceneState(system.GetMemory()).name :
                                std::string();
  const bool wait_scene = MenuIoWaitScene(scene);
  if (pass.drives_loop && !std::exchange(w.announced, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Menu load wait: {}",
                   pass.on ? "on: after a fight, stage select's file loads finish between two frames" :
                             "off (ORCA_MENU_IO_WAIT=0)");
  }
  s_test_slow_nand_us = pass.after_fight && scene == "scSelStage" ? SlowNandUsForThisCopy() : 0;
  if (pass.live && !io.active && scene != w.scene)
  {
    if (!w.scene.empty())
      LogMenuWaitScene(pass.frame, pass.on);
    w.scene = wait_scene ? scene : std::string();
  }
  NoteMenuPass(pass.frame, scene);
  const bool wanted = MenuIoWaitRuns(pass, scene);
  if (!wanted && !io.active)
    return false;
  const GuestRead g(system.GetMemory());
  u32 files = FileIoPendingFor(g, false);
  std::vector<u32> requests, loaders;
  EachFileRequest(g, [&requests](u32 request) { requests.push_back(request); });
  EachBusyStageLoader(g, [&loaders](u32 loader) { loaders.push_back(loader); });
  if (StuckLoaderForThisCopy())
    loaders.push_back(TEST_STUCK_LOADER);
  u32 stages = static_cast<u32>(loaders.size());
  if (!w.stuck.empty())
  {
    // Seen done: waited for again from now on. The rest does not count, and while a stuck file
    // request is queued no other one does: they share its queue, and each would cost a wait.
    std::erase_if(w.stuck, [&](u32 at) {
      return std::ranges::count(requests, at) + std::ranges::count(loaders, at) == 0;
    });
    const auto is_stuck = [&w](u32 at) { return std::ranges::count(w.stuck, at) != 0; };
    if (std::ranges::any_of(requests, is_stuck))
      files = 0;
    stages -= static_cast<u32>(std::ranges::count_if(loaders, is_stuck));
    if (!w.stuck.empty() && scene != w.stuck_scene && !std::exchange(w.stuck_logged, true))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Menu load wait: on {} at session frame {}: {} load(s) given up on at frame {} "
                     "still busy, not waited for in this visit",
                     scene, pass.frame, w.stuck.size(), w.stuck_frame);
    }
  }
  if (wanted && files + stages != 0)
  {
    auto& ppc = system.GetPPCState();
    if (!io.active)
    {
      io.saved = LoopTop::SaveGuestRegs(ppc);
      io.active = true;
      io.update_next = true;
      io.retraces = 0;
      io.started = std::chrono::steady_clock::now();
      ++io.waits;
      io.unthrottled = LoadWaitUnthrottled();
      io.released = false;
    }
    if (io.retraces < IO_WAIT_MAX)
    {
      if (io.unthrottled && !io.released)
      {
        // As RunIoWait: the flag again at every step, and the safety valve.
        if (io.retraces < IO_WAIT_HOLD_MAX)
        {
          Rollback::SetLoadWait(true);
        }
        else
        {
          io.released = true;
          Rollback::SetLoadWait(false);
          if (!Rollback::IsResimulating())
            system.GetCoreTiming().ResetThrottleToNow();
          NOTICE_LOG_FMT(ROLLBACK,
                         "Menu load wait: WARNING: still busy after {} unthrottled retraces ({} "
                         "file request(s), {} stage loader(s)); audio released, the wait goes on "
                         "at console speed",
                         io.retraces, files, stages);
        }
      }
      if (io.update_next)
      {
        LoopTop::CallFromLoopTop(ppc, FILE_IO_UPDATE, {Word(g, FILE_IO_MANAGER_PTR)});
      }
      else
      {
        LoopTop::CallFromLoopTop(ppc, VI_WAIT_FOR_RETRACE, {});
        ++io.retraces;
        ++io.total_retraces;
      }
      io.update_next = !io.update_next;
      return true;
    }
    w.stuck = requests;
    w.stuck.insert(w.stuck.end(), loaders.begin(), loaders.end());
    w.stuck_frame = pass.frame;
    w.stuck_scene = scene;
    w.stuck_logged = false;
    ++w.give_ups;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Menu load wait: WARNING: gave up after {} retraces on {} at session frame {} "
                   "({} file request(s), {} stage loader(s) still busy): the PCs may enter the "
                   "fight at different frames",
                   io.retraces, scene, pass.frame, files, stages);
  }
  if (io.active)
    FinishMenuWait(system, wanted ? "" : "the scene or the session changed under it");
  return false;
}

void EndMenuIoWait(const Core::CPUThreadGuard& guard, const char* when)
{
  s_test_slow_nand_us = 0;
  if (s_menu.io.active)
    FinishMenuWait(guard.GetSystem(), when);
  s_menu.scene.clear();
  s_menu.stuck.clear();
  s_menu.visit_from = -1;
  s_menu.passes = {};
}

void ResetMenuIoWait()
{
  s_test_slow_nand_us = 0;
  s_menu = {};
  s_menu_random = {};
}

u32 TestSlowNandUs()
{
  return s_test_slow_nand_us.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------------------------
// The stage pick hold and the shared random numbers (2026-12-26). See GameplayRegion.h.

StagePickStep StagePickStepFor(const StagePick& pick, u32 frame, u32 hold)
{
  constexpr u32 TAKEN = 2, LEAVING = 10, LEFT = 11, DECISION_STAGE = 1;
  constexpr u32 FRAME_BITS = 0x00FFFFFF;
  StagePickStep out;
  out.count = pick.count;
  out.picked = pick.mode == 0 &&
               (pick.step == TAKEN || ((pick.step == LEAVING || pick.step == LEFT) &&
                                       pick.decision == DECISION_STAGE));
  if (!out.picked)
    return out;
  const u32 now = frame & FRAME_BITS;
  if (hold != 0)
  {
    if ((pick.count & ~FRAME_BITS) != STAGE_PICK_MARK)
    {
      out.began = true;
      out.count = STAGE_PICK_MARK | now;
    }
    out.elapsed = (now - (out.count & FRAME_BITS)) & FRAME_BITS;
    out.held = pick.step == LEAVING && out.elapsed < hold;
  }
  out.leaving = pick.step != TAKEN && !out.held;
  return out;
}

namespace
{
constexpr u32 STAGE_SCENE_TASK = 0x3AC;
constexpr u32 STAGE_TASK_MODE = 0x40;
constexpr u32 STAGE_TASK_STEP = 0x224;
constexpr u32 STAGE_TASK_DECISION = 0x274;
constexpr u32 STAGE_TASK_COUNT = 0x6140;

std::string RandomWordsText(const GuestRead& g)
{
  return fmt::format("{:08x} {:08x} {:08x}", g.U32(RNG_WORDS[0]).value_or(0),
                     g.U32(RNG_WORDS[1]).value_or(0), g.U32(RNG_WORDS[2]).value_or(0));
}

// TEST ONLY, off unless set: ORCA_TEST_RNG_SKEW=<seat mask>: the copies in those seats draw one more
// number every 64 frames of the results screen after a fight. In the pairing key as test=.
bool RandomSkewForThisCopy()
{
  static const unsigned seats = static_cast<unsigned>(
      std::strtoul(Orca::GetEnv("ORCA_TEST_RNG_SKEW").c_str(), nullptr, 0));
  const int seat = OnlineMatch::LocalSeat();
  return seats != 0 && seat >= 0 && seat <= 3 && ((seats >> seat) & 1) != 0;
}
}  // namespace

bool StagePickHold(const Core::CPUThreadGuard& guard, const MenuIoPass& pass, u32 hold)
{
  if (!pass.drives_loop || pass.region_mode || pass.in_match)
    return false;
  auto& memory = guard.GetSystem().GetMemory();
  if (!std::exchange(s_menu_random.hold_announced, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Stage pick hold: {}",
                   hold != 0 ? fmt::format("on: a picked stage stays on screen for {} frames", hold) :
                               std::string("off (ORCA_STAGE_PICK_HOLD=0)"));
  }
  const SceneState scene = ReadSceneState(memory);
  if (scene.name != "scSelStage")
    return false;
  const GuestRead g(memory);
  const auto task = g.Ptr32(scene.current + STAGE_SCENE_TASK);
  if (!task || !IsMemAddr(*task, STAGE_TASK_COUNT + 4))
    return false;
  StagePick pick;
  pick.mode = Word(g, *task + STAGE_TASK_MODE);
  pick.step = Word(g, *task + STAGE_TASK_STEP);
  pick.decision = Word(g, *task + STAGE_TASK_DECISION);
  pick.count = Word(g, *task + STAGE_TASK_COUNT);
  const StagePickStep now = StagePickStepFor(pick, static_cast<u32>(pass.frame), hold);
  if (now.count != pick.count)
    PowerPC::MMU::HostWrite<u32>(guard, now.count, *task + STAGE_TASK_COUNT);
  if (now.held)
    PowerPC::MMU::HostWrite<u32>(guard, 2, *task + STAGE_TASK_STEP);
  if (now.began || now.leaving)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Stage pick hold: {} at session frame {}{} (step {}, {} of {} frames; {} file "
                   "request(s), {} stage loader(s) busy; rng {}){}",
                   now.began && !now.leaving ? "a stage is picked" : "stage select is let go",
                   pass.frame, pass.after_fight ? "" : ", before the first fight", pick.step,
                   now.elapsed, hold, FileIoPendingFor(g, false), CollectionIoPendingFor(g),
                   RandomWordsText(g), pass.live ? "" : " (re-run)");
  }
  return now.leaving;
}

bool FightReseedDue(const MenuIoPass& pass, std::string_view scene, bool leaving_stage_select)
{
  return pass.drives_loop && pass.after_fight && !pass.region_mode && !pass.in_match &&
         (scene == "scMemoryChange" || (scene == "scSelStage" && leaving_stage_select));
}

void MenuRandom(const Core::CPUThreadGuard& guard, const MenuIoPass& pass, bool leaving_stage_select,
                bool reseed, u32 history_seed)
{
  if (!pass.drives_loop)
    return;
  auto& memory = guard.GetSystem().GetMemory();
  const GuestRead g(memory);
  const std::string scene = pass.in_match ? std::string("scMelee") : ReadSceneState(memory).name;
  if (!std::exchange(s_menu_random.announced, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Random numbers: shared start before each fight after the first: {} "
                             "(the room's number {:08x})",
                   !reseed           ? "off (ORCA_FIGHT_RESEED=0)" :
                   history_seed == 0 ? "off: this history has no number" :
                                       "on",
                   history_seed);
  }
  const bool results = scene == "scVsResult";
  if (scene != s_menu_random.scene || (results && pass.frame % 60 == 0))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Random numbers: {}{} at the loop top after session frame {}: rng {}{}",
                   scene == s_menu_random.scene ? "" : "now ", scene, pass.frame, RandomWordsText(g),
                   pass.live ? "" : " (re-run)");
    s_menu_random.scene = scene;
  }
  if (results && pass.after_fight && pass.frame % 64 == 0 && RandomSkewForThisCopy())
  {
    const u32 was = Word(g, RNG_WORDS[0]);
    PowerPC::MMU::HostWrite<u32>(guard, (was * 0x5D588B65u + 0x269EC3u) & 0x7FFFFFFFu, RNG_WORDS[0]);
    NOTICE_LOG_FMT(ROLLBACK, "Random numbers: TEST: one more number drawn after session frame {}",
                   pass.frame);
  }
  if (!reseed || history_seed == 0 || !FightReseedDue(pass, scene, leaving_stage_select))
    return;
  const std::string before = RandomWordsText(g);
  const auto seeds = MatchSync::MatchSeeds(history_seed, static_cast<u32>(pass.frame));
  for (std::size_t i = 0; i < RNG_WORDS.size(); ++i)
    PowerPC::MMU::HostWrite<u32>(guard, seeds[i], RNG_WORDS[i]);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Random numbers: {} at the loop top after session frame {}: rng {} -> {} (room's "
                 "number {:08x}){}",
                 scene, pass.frame, before, RandomWordsText(g), history_seed,
                 pass.live ? "" : " (re-run)");
}

// ---------------------------------------------------------------------------------------------
// Read hold (2026-12-23). Nothing here runs with ORCA_READ_HOLD=0 (Orca::ReadHoldOn).
//
// A mid-fight disc read that leaves a replay note (request +0x18 bit 0x20 and not 0x80: fighter
// changes, stage parts) is physically finished by RunIoWait between two frames, as before, but
// the game is shown it N frames later: the request's own hold bit (+0x17 bit 0x02) is set at
// first sight and cleared in the logic-step hook of the release frame, and the game's own
// gfFileIOManager::update in that step delivers it and writes the replay note. Nothing is called.
//
// The schedule is guest memory (FreeSpace::kReadHoldTable, dead code of sora_scene) inside the
// rollback set, so a snapshot load restores it with the requests it describes; every decision
// is made from guest memory and the frame number. The host keeps counters and what it logged.
//   +0x00 u32 magic "RDH1"; +0x04 u8 phase (0: fight entered, countdown not seen; 1: seen)
//   +0x10 24 entries of 16 bytes: u32 request (0 = free), u16 crc16, u8 state, u8 N (log only),
//         u32 request frame (session frame), u32 release frame (moved on by one in every step
//         that follows a step with no record: a pause)

namespace
{
constexpr u8 REQUEST_DONE = 0x20;         // +0x17: physically read
constexpr u8 REQUEST_CANCEL_BITS = 0x18;  // +0x17: cancel requested, cancelled
constexpr u32 REQUEST_SIZE = 0x08;
constexpr u32 REQUEST_BUFFER = 0x0C;
constexpr u32 REQUEST_PATH = 0x24;
constexpr u32 REQUEST_BYTES = 0xA4;  // one pool slot
constexpr u32 REQUEST_NOTE_BIT = 0x20000000;     // +0x18: leaves a replay note at delivery
constexpr u32 REQUEST_NO_SYNC_BIT = 0x80000000;  // +0x18: readRequestNoSync
constexpr u32 HOLD_IP_SWITCH_PTR = 0x805A00D0;   // g_ipSwitch
constexpr u32 SWITCH_SOURCE = 0x00;
constexpr u32 SWITCH_RECORDER = 0x18;
constexpr u32 SWITCH_BYTES = 0x28;
constexpr u32 REC_MODE = 0x00;  // ipKeyRecorder: 1 Playing, 2 Recording
constexpr u32 REC_PLAYING = 1;
constexpr u32 REC_RECORDING = 2;
// int m_pauseStatus: 1 while the game is paused (sync command 3): no record is written, notes
// are kept.
constexpr u32 REC_PAUSE_STATUS = 0x3C;
// int m_suppressFileSync: sync command 4 only (the fight being stopped); log only.
constexpr u32 REC_SUPPRESS = 0x40;
constexpr u32 REC_PAUSE_KIND = 0x49;     // u8: the command a pause sends (3 in every dump)
constexpr u32 REC_COMMAND_COUNT = 0x7A;  // u8: notes waiting for the next record (7 at most)
constexpr u32 REC_BYTES = 0x80;
constexpr u32 MANAGER_FLAGS = 0x98;
constexpr u8 MANAGER_SYNC_MODE = 0x80;  // the game's own sync mode (replay playback, Wi-Fi)

constexpr u32 HOLD_TABLE = Orca::UX::FreeSpace::kReadHoldTable.begin;
constexpr u32 HOLD_TABLE_BYTES = Orca::UX::FreeSpace::kReadHoldTable.Size();
constexpr u32 HOLD_MAGIC = 0x52444831;  // "RDH1"
constexpr u32 HOLD_PHASE = 0x04;
constexpr u32 HOLD_HEADER_BYTES = 0x10;
constexpr u32 HOLD_ENTRY_BYTES = 0x10;
constexpr u32 HOLD_ENTRY_COUNT = 24;
constexpr u32 HOLD_NO_RELEASE = 0xFFFFFFFF;
constexpr u32 HOLD_RELEASES_MOST = 7;  // Brawl's record holds 7 notes
constexpr u32 HOLD_LINES_MOST = 50;    // per fight, per kind of line
// Live event and live release lines, each: a fight's proof (run F1 lost 6 live release lines to
// re-run lines under the shared 50).
constexpr u32 HOLD_LIVE_LINES_MOST = 600;
static_assert(HOLD_HEADER_BYTES + HOLD_ENTRY_COUNT * HOLD_ENTRY_BYTES <= HOLD_TABLE_BYTES);

// Entry states.
constexpr u8 HOLD_PENDING = 1;    // held, the event's size not known yet
constexpr u8 HOLD_SCHEDULED = 2;  // held until the release frame
constexpr u8 HOLD_DUE = 3;        // to be released at the next logic step
constexpr u8 HOLD_LET_GO = 4;     // hold bit cleared; the game's update has yet to deliver it
constexpr u8 HOLD_DUE_END = 5;    // as 3, because the game showed game set or a quit

struct HoldEntry
{
  u32 request = 0;
  u16 crc = 0;
  u8 state = 0;
  u8 n = 0;
  u32 frame = 0;
  u32 release = 0;
  bool operator==(const HoldEntry&) const = default;
};

struct HoldTable
{
  bool readable = false;
  bool valid = false;
  u32 first_word = 0;
  u8 phase = 0;
  std::array<HoldEntry, HOLD_ENTRY_COUNT> entries{};
};

struct HoldQueued
{
  u32 request = 0;
  bool in_done = false;
  u8 flags = 0;
  u32 word = 0;
  u16 crc = 0;
  u32 size = 0;
  u32 buffer = 0;
};

struct HoldGuards
{
  bool source_known = false;
  u32 source = 0;
  u32 recorder_mode = 0;
  u32 pause_status = 0;
  u32 suppress = 0;
  u8 pause_kind = 0;
  u32 notes = 0;
  u8 manager = 0;
};

enum HoldLineKind : std::size_t
{
  HOLD_LINE_EVENT,
  HOLD_LINE_RELEASE,
  HOLD_LINE_END,
  HOLD_LINE_PAUSE,
  HOLD_LINE_ORPHAN,
  HOLD_LINE_FULL,
  HOLD_LINE_NO_READ,
  HOLD_LINE_CANCELLED,
  HOLD_LINE_UNHELD,
  HOLD_LINE_TIMEOUT,
  HOLD_LINE_RERUN_DIFFERS,
  HOLD_LINE_STEP_SIGHT,
  HOLD_LINE_EVENT_RERUN,
  HOLD_LINE_RELEASE_RERUN,
  HOLD_LINE_SAME_FILE,
  HOLD_LINE_KINDS,
};

struct ReadHold
{
  bool open = false;  // between ReadHoldBegin and ReadHoldEnd
  bool off = false;   // this fight: the table's memory is not ours to use
  bool guards_logged = false;
  bool armed_logged = false;
  std::array<u32, HOLD_LINE_KINDS> lines{};
  // What was logged for an event's read: (request, crc16, request frame) -> (N, release frame).
  std::map<std::tuple<u32, u16, u32>, std::pair<u32, u32>> logged;
  std::set<std::tuple<u32, u16, u32>> full_logged;
  u64 events = 0, reads = 0, bytes = 0;
  u32 n_least = 0, n_most = 0;
  u64 n_sum = 0;
  u64 events_again = 0;
  u64 released_live = 0, released_rerun = 0, released_end = 0, released_at_once = 0;
  // Pauses as the live passes saw them (the recorder's pause status at the logic step).
  u64 pauses = 0, pause_steps = 0, pause_longest = 0;
  bool pause_open = false;
  u64 pause_now = 0;
  u64 pause_moved = 0;  // most scheduled reads waiting in the open pause
  u64 same_file_waits = 0, below_size = 0;
  bool below_logged = false;
  // Diagnostic: live steps in which the game frame stood still with reads scheduled and no
  // pause status (logged once, at 10).
  u32 still_frame = 0xFFFFFFFF, still_steps = 0;
  bool still_logged = false;
  u32 most_in_use = 0;
  u64 orphans = 0, full = 0, no_read = 0, cancelled = 0, unheld = 0, bits_again = 0, timeouts = 0,
      at_end = 0, rerun_differs = 0, step_sights = 0, skipped_guards = 0;
  // Calls that found the schedule's magic gone (logged once a fight).
  u64 table_lost = 0;
  bool lost_logged = false;
  // Times the schedule was set up again after a rollback past the fight's start (ReadHoldRestore).
  u64 set_up_again = 0;
  // Logic steps in play with the countdown never seen (logged once, at HOLD_UNARMED_STEPS).
  u32 unarmed_steps = 0;
};
ReadHold s_hold;
constexpr u32 HOLD_UNARMED_STEPS = 300;  // as the fight-entry hold (Rollback.cpp ENTRY_HOLD_MOST)

// The schedule's magic is not there in a fight that began with it: only a load of a snapshot
// from before the fight's start does that (the scene-change guard keeps rollbacks from reaching
// back there; ORCA_TEST_NO_MATCH_END_GUARD=1 removes it), and ReadHoldRestore sets the schedule up
// again where the re-run enters the fight. Nothing is held or released while it is gone; a later
// load may bring it back.
void HoldTableLost(u32 first_word, int frame)
{
  ++s_hold.table_lost;
  if (!std::exchange(s_hold.lost_logged, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read hold: FAIL-SAFE: the schedule is gone at frame {} (its memory holds "
                   "{:08x}): no read is held or released until a load brings it back",
                   frame, first_word);
  }
}

// One log line of a kind, at most `most` a fight; the rest only count in the totals.
void HoldLine(HoldLineKind kind, const std::string& text, u32 most = HOLD_LINES_MOST)
{
  // Step 5 measurement logging (log only; returns at once outside an S5 fight): the shown frame
  // of a hold event or release is kept out of the clean frame-time numbers. Before the line cap.
  if (kind == HOLD_LINE_EVENT || kind == HOLD_LINE_EVENT_RERUN || kind == HOLD_LINE_RELEASE ||
      kind == HOLD_LINE_RELEASE_RERUN)
  {
    Rollback::Step5::Tag(Rollback::Step5::TAG_HOLD);
  }
  u32& count = s_hold.lines[kind];
  if (count < most)
  {
    NOTICE_LOG_FMT(ROLLBACK, "{}", text);
  }
  else if (count == most)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "{} [{} lines of this kind logged this fight; later ones are only counted in "
                   "the fight's totals]",
                   text, most + 1);
  }
  ++count;
}

HoldTable LoadHoldTable(const GuestRead& g)
{
  HoldTable t;
  const u8* const raw = g.Ptr(HOLD_TABLE, HOLD_TABLE_BYTES);
  if (!raw)
    return t;
  t.readable = true;
  t.first_word = Common::swap32(raw);
  t.valid = t.first_word == HOLD_MAGIC;
  if (!t.valid)
    return t;
  t.phase = raw[HOLD_PHASE];
  for (u32 i = 0; i < HOLD_ENTRY_COUNT; ++i)
  {
    const u8* const at = raw + HOLD_HEADER_BYTES + i * HOLD_ENTRY_BYTES;
    HoldEntry& e = t.entries[i];
    e.request = Common::swap32(at);
    e.crc = Common::swap16(at + 4);
    e.state = at[6];
    e.n = at[7];
    e.frame = Common::swap32(at + 8);
    e.release = Common::swap32(at + 12);
  }
  return t;
}

// The schedule as a fight starts with it: the magic, phase 0, no entries.
void WriteEmptyHoldTable(const Core::CPUThreadGuard& guard)
{
  for (u32 at = 0; at < HOLD_TABLE_BYTES; at += 4)
    PowerPC::MMU::HostWrite<u32>(guard, at == 0 ? HOLD_MAGIC : 0, HOLD_TABLE + at);
}

void WriteHoldEntry(const Core::CPUThreadGuard& guard, u32 index, const HoldEntry& e)
{
  const u32 at = HOLD_TABLE + HOLD_HEADER_BYTES + index * HOLD_ENTRY_BYTES;
  PowerPC::MMU::HostWrite<u32>(guard, e.request, at);
  PowerPC::MMU::HostWrite<u32>(guard, u32{e.crc} << 16 | u32{e.state} << 8 | u32{e.n}, at + 4);
  PowerPC::MMU::HostWrite<u32>(guard, e.frame, at + 8);
  PowerPC::MMU::HostWrite<u32>(guard, e.release, at + 12);
}

// Writes what changed, a whole entry at a time.
void StoreHoldTable(const Core::CPUThreadGuard& guard, const HoldTable& before,
                    const HoldTable& now)
{
  if (now.phase != before.phase)
    PowerPC::MMU::HostWrite<u8>(guard, now.phase, HOLD_TABLE + HOLD_PHASE);
  u32 in_use = 0;
  for (u32 i = 0; i < HOLD_ENTRY_COUNT; ++i)
  {
    if (!(now.entries[i] == before.entries[i]))
      WriteHoldEntry(guard, i, now.entries[i]);
    in_use += now.entries[i].request != 0 ? 1 : 0;
  }
  s_hold.most_in_use = std::max(s_hold.most_in_use, in_use);
}

HoldEntry* FindHoldEntry(HoldTable& t, u32 request)
{
  for (HoldEntry& e : t.entries)
  {
    if (e.request == request)
      return &e;
  }
  return nullptr;
}

HoldEntry* FreeHoldEntry(HoldTable& t)
{
  return FindHoldEntry(t, 0);
}

void SetRequestFlags(const Core::CPUThreadGuard& guard, HoldQueued& q, u8 flags)
{
  PowerPC::MMU::HostWrite<u8>(guard, flags, q.request + REQUEST_FLAGS);
  q.flags = flags;
}

// Every Read in the manager's two queues, pending (+0x8) first, then done (+0xC). A request seen
// in both at one look (the loader between its two steps) is taken as pending.
std::vector<HoldQueued> CollectHoldReads(const GuestRead& g)
{
  std::vector<HoldQueued> out;
  const u32 manager = Word(g, FILE_IO_MANAGER_PTR);
  if (!IsMemAddr(manager, 0xA0))
    return out;
  for (const bool done : {false, true})
  {
    const u32 queue = Word(g, manager + (done ? 0xCu : 0x8u));
    const u32 ut_queue = IsMemAddr(queue, 0x1C) ? Word(g, queue + 0x18) : 0;
    if (!IsMemAddr(ut_queue, 4))
      continue;
    const u32 count = std::min(Word(g, ut_queue) & 0xFFFF, QUEUE_MOST);
    for (u32 i = 0; i < count; ++i)
    {
      const u32 request = Word(g, ut_queue + QUEUE_ELEMENTS + i * 4);
      const u8* const raw = g.Ptr(request, REQUEST_BYTES);
      if (!raw)
        continue;
      const u32 word = Common::swap32(raw + REQUEST_KIND_WORD);
      if (((word >> 20) & 0xFF) != REQUEST_KIND_READ)
        continue;
      if (std::any_of(out.begin(), out.end(),
                      [request](const HoldQueued& q) { return q.request == request; }))
      {
        continue;
      }
      HoldQueued q;
      q.request = request;
      q.in_done = done;
      q.flags = raw[REQUEST_FLAGS];
      q.word = word;
      q.crc = Common::swap16(raw + REQUEST_CRC16);
      q.size = Common::swap32(raw + REQUEST_SIZE);
      q.buffer = Common::swap32(raw + REQUEST_BUFFER);
      out.push_back(q);
    }
  }
  return out;
}

HoldQueued* FindHoldRead(std::vector<HoldQueued>& reads, u32 request)
{
  for (HoldQueued& q : reads)
  {
    if (q.request == request)
      return &q;
  }
  return nullptr;
}

HoldGuards ReadHoldGuards(const GuestRead& g)
{
  HoldGuards c;
  const u32 manager = Word(g, FILE_IO_MANAGER_PTR);
  if (const u8* const p = IsMemAddr(manager, 0xA0) ? g.Ptr(manager + MANAGER_FLAGS, 1) : nullptr)
    c.manager = *p;
  const u32 ip_switch = Word(g, HOLD_IP_SWITCH_PTR);
  if (!IsMemAddr(ip_switch, SWITCH_BYTES))
    return c;
  if (const auto source = g.U32(ip_switch + SWITCH_SOURCE))
  {
    c.source = *source;
    c.source_known = true;
  }
  const u32 recorder = Word(g, ip_switch + SWITCH_RECORDER);
  if (!IsMemAddr(recorder, REC_BYTES))
    return c;
  c.recorder_mode = Word(g, recorder + REC_MODE);
  c.pause_status = Word(g, recorder + REC_PAUSE_STATUS);
  c.suppress = Word(g, recorder + REC_SUPPRESS);
  if (const u8* const p = g.Ptr(recorder + REC_PAUSE_KIND, 1))
    c.pause_kind = *p;
  if (const u8* const p = g.Ptr(recorder + REC_COMMAND_COUNT, 1))
    c.notes = *p;
  return c;
}

// The three guards of the plan's rule 1 that are not the fight's own state.
bool HoldGuardsPass(const HoldGuards& c)
{
  return c.source_known && c.source == 0 && c.recorder_mode != REC_PLAYING &&
         (c.manager & MANAGER_SYNC_MODE) == 0;
}

std::string HoldGuardsText(const HoldGuards& c)
{
  return fmt::format("ipSwitch source {}, recorder mode {}, manager +0x98 {:02x}",
                     c.source_known ? fmt::format("{:08x}", c.source) : std::string("not readable"),
                     c.recorder_mode, c.manager);
}

std::string HoldPath(const GuestRead& g, u32 request)
{
  std::string path;
  const u8* const raw = g.Ptr(request, REQUEST_BYTES);
  if (!raw)
    return path;
  for (u32 i = REQUEST_PATH; i < REQUEST_BYTES && raw[i] != 0; ++i)
  {
    if (raw[i] < 0x20 || raw[i] > 0x7E)
      return std::string();
    path.push_back(static_cast<char>(raw[i]));
  }
  return path;
}

// Whether the bytes the game-set release reads are restored by a rollback.
std::string HoldCoverText(const GuestRead& g, const Mask* mask)
{
  if (!mask)
    return "game set flag, quit flag, game frame counter: no rollback set to check against";
  constexpr u32 SCENE_MANAGER_PTR = 0x805A0060, CURRENT_SCENE = 0x4;
  constexpr u32 SCM_STATE_FLAGS = 0xD8, SCM_OPERATOR_INFO = 0x68, OPI_FLAGS = 0x11B;
  const auto in_set = [mask](std::optional<u32> address) -> const char* {
    if (!address || !IsMemAddr(*address))
      return "not found yet";
    return mask->AnyInSet(*address & 0x1FFFFFFF, 1) ? "inside" : "OUTSIDE";
  };
  std::optional<u32> game_set, quit;
  if (const auto manager = g.Ptr32(SCENE_MANAGER_PTR))
  {
    if (const auto scene = g.Ptr32(*manager + CURRENT_SCENE))
    {
      game_set = *scene + SCM_STATE_FLAGS;
      if (const auto info = g.Ptr32(*scene + SCM_OPERATOR_INFO))
        quit = *info + OPI_FLAGS;
    }
  }
  return fmt::format("game set flag {}, quit flag {}, game frame counter {} the rollback set",
                     in_set(game_set), in_set(quit), in_set(GAME_FRAME_COUNTER));
}

bool HoldRunning()
{
  return s_hold.open && !s_hold.off;
}

// The scan (plan 6.1): gives every new note-bit read its hold bit and an entry while the fight
// is in play, and keeps the table and the requests' bits in step. Run before every update call
// (the loop top, RunIoWait's steps included, and the logic-step hook).
void HoldScan(const Core::CPUThreadGuard& guard, HoldTable& t, std::vector<HoldQueued>& reads,
              const HoldGuards& c, bool armed, int frame, bool at_step)
{
  ReadHold& h = s_hold;
  const u32 now = static_cast<u32>(frame);
  for (HoldQueued& q : reads)
  {
    HoldEntry* e = FindHoldEntry(t, q.request);
    const auto drop = [&](const char* why) {
      // A let-go entry's read was delivered by the game; its slot holding another request by the
      // next look is the ordinary reuse of the slot, not a fault.
      if (e->state != HOLD_LET_GO)
      {
        ++h.no_read;
        HoldLine(HOLD_LINE_NO_READ,
                 fmt::format("Read hold: FAIL-SAFE: entry for request {:08x} crc16 {:04x} (frame "
                             "{}) has no such held read any more ({}): dropped",
                             e->request, e->crc, e->frame, why));
      }
      *e = {};
      e = nullptr;
    };
    if ((q.word & REQUEST_NOTE_BIT) == 0 || (q.word & REQUEST_NO_SYNC_BIT) != 0)
    {
      // Portraits, the home menu: as before. An entry here is for a request this slot held.
      if (e)
        drop("its slot holds a read without the note bit");
      continue;
    }
    const u32 ready = (q.word >> 12) & 0xFF;
    const bool read_done = q.in_done && (q.flags & REQUEST_DONE) != 0;
    if (e && e->crc != q.crc)
      drop("other crc16");
    // These two states are written only once the read was physically done: a request that is
    // not is a new one in the same pool slot (the same file asked for again).
    if (e && (e->state == HOLD_SCHEDULED || e->state == HOLD_LET_GO) && !read_done)
    {
      if (e->state == HOLD_LET_GO)
      {
        *e = {};
        e = nullptr;
      }
      else
      {
        drop("its slot holds a new request");
      }
    }
    if ((q.flags & REQUEST_CANCEL_BITS) != 0 || ready != 0)
    {
      // The game cancelled it (or made it ready itself): its own update removes it.
      if (e)
      {
        if (e->state != HOLD_LET_GO)
        {
          ++h.cancelled;
          HoldLine(HOLD_LINE_CANCELLED,
                   fmt::format("Read hold: FAIL-SAFE: request {:08x} crc16 {:04x} was cancelled "
                               "while held (+0x17 {:02x}, ready {}): entry dropped, the game "
                               "removes it",
                               q.request, q.crc, q.flags, ready));
        }
        *e = {};
      }
      continue;
    }
    const bool held = (q.flags & REQUEST_HELD) != 0;
    if (held && (q.flags & REQUEST_RELEASED) != 0)
    {
      // Released by the game's own replay player: not ours.
      if (e)
        drop("released by the game");
      continue;
    }
    if (held)
    {
      if (e)
      {
        if (e->state == HOLD_LET_GO)
          e->state = HOLD_DUE;  // held again by something else: let it go again
        continue;
      }
      // Held with no entry. The game's own sync mode and replay playback hold reads themselves.
      if ((c.manager & MANAGER_SYNC_MODE) != 0 || c.recorder_mode == REC_PLAYING)
      {
        ++h.skipped_guards;
        continue;
      }
      if (HoldEntry* const free_entry = FreeHoldEntry(t))
      {
        ++h.orphans;
        *free_entry = {q.request, q.crc, HOLD_DUE, 0, now, now};
        HoldLine(HOLD_LINE_ORPHAN,
                 fmt::format("Read hold: FAIL-SAFE: request {:08x} crc16 {:04x} is held with no "
                             "schedule entry at frame {}: released at once",
                             q.request, q.crc, frame));
      }
      else if (at_step)
      {
        ++h.orphans;
        ++h.released_at_once;
        SetRequestFlags(guard, q, static_cast<u8>(q.flags & ~REQUEST_HELD));
        HoldLine(HOLD_LINE_ORPHAN,
                 fmt::format("Read hold: FAIL-SAFE: request {:08x} crc16 {:04x} is held with no "
                             "schedule entry at frame {}: released at once (schedule full, hold "
                             "bit cleared here)",
                             q.request, q.crc, frame));
      }
      continue;
    }
    // Not held.
    if (e)
    {
      if (e->state == HOLD_LET_GO)
        continue;  // let go by the hold; the game's update has not taken it yet
      if (!HoldGuardsPass(c))
      {
        // The hold bit is only ever set under the three guards (rule 1): with one of them gone
        // the read is the game's again.
        ++h.unheld;
        HoldLine(HOLD_LINE_UNHELD,
                 fmt::format("Read hold: FAIL-SAFE: request {:08x} crc16 {:04x} lost its hold "
                             "bit and the guards no longer pass ({}): entry dropped, the read is "
                             "left to the game",
                             q.request, q.crc, HoldGuardsText(c)));
        *e = {};
        continue;
      }
      SetRequestFlags(guard, q, static_cast<u8>(q.flags | REQUEST_HELD));
      if (e->state == HOLD_PENDING)
      {
        ++h.bits_again;
      }
      else
      {
        ++h.unheld;
        if (e->state == HOLD_SCHEDULED)
          e->state = HOLD_DUE;
        HoldLine(HOLD_LINE_UNHELD,
                 fmt::format("Read hold: FAIL-SAFE: request {:08x} crc16 {:04x} lost its hold "
                             "bit (un-held by the game, or the slot was reused): released at "
                             "once",
                             q.request, q.crc));
      }
      continue;
    }
    if (!armed)
      continue;
    if (HoldEntry* const free_entry = FreeHoldEntry(t))
    {
      SetRequestFlags(guard, q, static_cast<u8>(q.flags | REQUEST_HELD));
      *free_entry = {q.request, q.crc, HOLD_PENDING, 0, now, HOLD_NO_RELEASE};
      if (at_step)
      {
        ++h.step_sights;
        HoldLine(HOLD_LINE_STEP_SIGHT,
                 fmt::format("Read hold: request {:08x} crc16 {:04x} first seen at the logic "
                             "step of frame {} ({} queue): held from here",
                             q.request, q.crc, frame, q.in_done ? "done" : "pending"));
      }
    }
    else if (h.full_logged.size() < 4096 &&
             h.full_logged.insert(std::make_tuple(q.request, q.crc, now)).second)
    {
      ++h.full;
      HoldLine(HOLD_LINE_FULL,
               fmt::format("Read hold: FAIL-SAFE: schedule full ({}): request {:08x} crc16 "
                           "{:04x} not held",
                           HOLD_ENTRY_COUNT, q.request, q.crc));
    }
  }
  // An entry whose request is in neither queue any more.
  for (HoldEntry& e : t.entries)
  {
    if (e.request == 0 || FindHoldRead(reads, e.request))
      continue;
    if (e.state != HOLD_LET_GO)
    {
      ++h.no_read;
      HoldLine(HOLD_LINE_NO_READ,
               fmt::format("Read hold: FAIL-SAFE: entry for request {:08x} crc16 {:04x} (frame "
                           "{}) has no such held read any more (gone): dropped",
                           e.request, e.crc, e.frame));
    }
    e = {};
  }
}

// In play: after the countdown's loads, before game set or a quit, with the three guards.
bool HoldArmed(const HoldTable& t, const MatchEndSignals& m, const HoldGuards& c)
{
  return t.phase == 1 && m.in_fight_scene && m.game_frame >= COUNTDOWN_LOADS_DONE &&
         !m.game_set && !m.quit && HoldGuardsPass(c);
}
}  // namespace

// The size rule alone, also when a set value replaces it (for the notice about a set value below
// it). Outside the anonymous namespace since 2026-12-24, unchanged, for the unit tests.
int ReadHoldSizeFrames(u64 total_bytes)
{
  // The line through the disc-only events measured 2026-12-23 (Lylat ASTEROID 1.875 MiB in 26
  // retraces, Castle Siege 4.4 MiB in 49), rounded up: 10 + 9 per MiB.
  const u64 n = 10 + (9 * total_bytes + 1048575) / 1048576;
  return static_cast<int>(std::clamp<u64>(n, 1, 600));
}

int ReadHoldFramesFor(int fixed_frames, u64 total_bytes)
{
  if (fixed_frames > 0)
    return fixed_frames;
  return ReadHoldSizeFrames(total_bytes);
}

int ReadHoldFramesForBytes(u64 total_bytes)
{
  return ReadHoldFramesFor(Orca::ReadHoldFrames(), total_bytes);
}

void ReadHoldBegin(const Core::CPUThreadGuard& guard, const Mask* mask)
{
  static bool s_announced = false;
  if (!std::exchange(s_announced, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read hold: on (ORCA_READ_HOLD=0 turns it off): N = {}; schedule at "
                   "{:08x} ({} bytes, {} entries) in the rollback set",
                   Orca::ReadHoldFrames() > 0 ?
                       fmt::format("{} frames (fixed; {} unless ORCA_READ_HOLD_FRAMES sets it)",
                                   Orca::ReadHoldFrames(), Orca::READ_HOLD_FRAMES_DEFAULT) :
                       std::string("10 + 9 per MiB of the event's files, rounded up"),
                   HOLD_TABLE, HOLD_TABLE_BYTES, HOLD_ENTRY_COUNT);
  }
  s_hold = {};
  s_hold.open = true;
  const GuestRead g(guard.GetSystem().GetMemory());
  const HoldTable old = LoadHoldTable(g);
  if (!old.readable || (!old.valid &&
                        old.first_word != Orca::UX::FreeSpace::kReadHoldTableOriginalWord))
  {
    s_hold.off = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read hold: FAIL-SAFE: off for this fight: the schedule's memory holds {:08x}, "
                   "neither game code ({:08x}) nor a schedule",
                   old.first_word, Orca::UX::FreeSpace::kReadHoldTableOriginalWord);
    return;
  }
  // A fight's end leaves the schedule empty in phase 0 (ReadHoldEnd). One that is running here
  // came with a state taken inside a fight (a player joining it from a keyframe): the hold is
  // not built for that. It is cleared as always, so what was held is released at once and this
  // PC does not arm until it sees a countdown, while a PC that played the fight from its start
  // goes on holding.
  if (old.valid)
  {
    u32 in_use = 0;
    for (const HoldEntry& e : old.entries)
      in_use += e.request != 0 ? 1 : 0;
    if (old.phase != 0 || in_use != 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Read hold: FAIL-SAFE: region mode began with a schedule already running "
                     "(phase {}, {} entries in use): this PC entered a fight in progress; the "
                     "hold is NOT in step with a PC that played it from its start",
                     old.phase, in_use);
    }
  }
  WriteEmptyHoldTable(guard);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Read hold: fight start: schedule cleared (memory held {}); {}; {}",
                 old.valid ? "an old schedule" : "game code", HoldGuardsText(ReadHoldGuards(g)),
                 HoldCoverText(g, mask));
}

bool HoldTableNeedsSetup(const HoldSetupLook& look)
{
  return look.running && look.readable && !look.valid &&
         look.first_word == Orca::UX::FreeSpace::kReadHoldTableOriginalWord && look.in_fight &&
         look.before_arming;
}

bool ReadHoldRestore(const Core::CPUThreadGuard& guard, int frame, bool live, bool before_arming)
{
  if (!HoldRunning() || !before_arming || (TestOldFightStart() & 2) != 0)
    return false;
  const GuestRead g(guard.GetSystem().GetMemory());
  const HoldTable t = LoadHoldTable(g);
  if (t.valid)
    return false;
  HoldSetupLook look;
  look.running = true;
  look.readable = t.readable;
  look.valid = t.valid;
  look.first_word = t.first_word;
  look.in_fight = ReadMatchEnd(guard.GetSystem().GetMemory()).in_fight_scene;
  look.before_arming = before_arming;
  if (!HoldTableNeedsSetup(look))
    return false;
  WriteEmptyHoldTable(guard);
  if (s_hold.set_up_again++ < HOLD_LINES_MOST)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read hold: schedule set up again at the loop top after frame {} ({} pass): a "
                   "rollback went back past the fight's start",
                   frame, live ? "live" : "re-run");
  }
  return true;
}

void ReadHoldLoopTop(const Core::CPUThreadGuard& guard, int frame, u32 game_frame, bool live,
                     const Mask* mask)
{
  if (!HoldRunning())
    return;
  const GuestRead g(guard.GetSystem().GetMemory());
  HoldTable t = LoadHoldTable(g);
  if (!t.valid)
  {
    HoldTableLost(t.first_word, frame);
    return;
  }
  const HoldTable before = t;
  const MatchEndSignals m = ReadMatchEnd(guard.GetSystem().GetMemory());
  if (t.phase == 0 && m.in_fight_scene && m.game_frame < COUNTDOWN_LOADS_DONE)
    t.phase = 1;
  const HoldGuards c = ReadHoldGuards(g);
  const bool armed = HoldArmed(t, m, c);
  const bool in_play = t.phase == 1 && m.in_fight_scene &&
                       m.game_frame >= COUNTDOWN_LOADS_DONE && !m.game_set && !m.quit;
  if (in_play && !armed && !std::exchange(s_hold.guards_logged, true))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Read hold: FAIL-SAFE: not holding: {} (frame {}, game frame {})",
                   HoldGuardsText(c), frame, game_frame);
  }
  if (armed && live && !std::exchange(s_hold.armed_logged, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read hold: armed at frame {} (game frame {}): {}; {}", frame, game_frame,
                   HoldGuardsText(c), HoldCoverText(g, mask));
  }
  std::vector<HoldQueued> reads = CollectHoldReads(g);
  HoldScan(guard, t, reads, c, armed, frame, false);
  StoreHoldTable(guard, before, t);
}

void ReadHoldAfterWait(const Core::CPUThreadGuard& guard, int frame, u32 game_frame, bool live)
{
  if (!HoldRunning())
    return;
  const GuestRead g(guard.GetSystem().GetMemory());
  HoldTable t = LoadHoldTable(g);
  if (!t.valid)
  {
    HoldTableLost(t.first_word, frame);
    return;
  }
  // The reads of one request frame are one event.
  std::map<u32, std::vector<u32>> events;
  for (u32 i = 0; i < HOLD_ENTRY_COUNT; ++i)
  {
    if (t.entries[i].request != 0 && t.entries[i].state == HOLD_PENDING)
      events[t.entries[i].frame].push_back(i);
  }
  if (events.empty())
    return;
  ReadHold& h = s_hold;
  const HoldTable before = t;
  std::vector<HoldQueued> reads = CollectHoldReads(g);
  for (const auto& [request_frame, members] : events)
  {
    u64 total = 0;
    const HoldEntry* waiting = nullptr;
    for (const u32 i : members)
    {
      const HoldQueued* const q = FindHoldRead(reads, t.entries[i].request);
      if (!q || !q->in_done || (q->flags & REQUEST_DONE) == 0)
        waiting = waiting ? waiting : &t.entries[i];
      else
        total += q->size;
    }
    if (waiting)
    {
      // RunIoWait gave up (600 retraces): the read stays pending for it, and held.
      ++h.timeouts;
      HoldLine(HOLD_LINE_TIMEOUT,
               fmt::format("Read hold: FAIL-SAFE: request {:08x} crc16 {:04x} still not read "
                           "when the wait gave up at frame {}: held on, no release frame yet",
                           waiting->request, waiting->crc, frame));
      continue;
    }
    const u32 n = static_cast<u32>(ReadHoldFramesForBytes(total));
    const u32 n_size = static_cast<u32>(ReadHoldSizeFrames(total));
    const u32 by_size = request_frame + n;
    // Never before an older event's release: two reads of one file are then released in the
    // order they were asked for, which is the order Brawl's playback lets them go in.
    u32 release = by_size;
    for (const HoldEntry& other : t.entries)
    {
      if (other.request != 0 && other.state == HOLD_SCHEDULED)
        release = std::max(release, other.release);
    }
    bool known = true, same = true;
    std::string files;
    for (const u32 i : members)
    {
      HoldEntry& e = t.entries[i];
      e.state = HOLD_SCHEDULED;
      e.n = static_cast<u8>(std::min<u32>(n, 255));
      e.release = release;
      const auto key = std::make_tuple(e.request, e.crc, e.frame);
      const auto was = h.logged.find(key);
      if (was == h.logged.end())
      {
        known = false;
        if (h.logged.size() < 4096)
          h.logged[key] = {n, release};
      }
      else if (was->second != std::make_pair(n, release))
      {
        same = false;
        ++h.rerun_differs;
        HoldLine(HOLD_LINE_RERUN_DIFFERS,
                 fmt::format("Read hold: re-run of frame {} computed N {} / release {} for "
                             "request {:08x}, an earlier pass {} / {} (a rollback that changed "
                             "which reads were waiting does this; a fault only if the PCs' "
                             "\"released in\" lines differ)",
                             e.frame, n, release, e.request, was->second.first,
                             was->second.second));
        was->second = {n, release};
      }
      const HoldQueued* const q = FindHoldRead(reads, e.request);
      files += fmt::format("{}\"{}\" {} bytes (request {:08x}, crc16 {:04x}, buffer {:08x})",
                           files.empty() ? "" : ", ", HoldPath(g, e.request), q ? q->size : 0,
                           e.request, e.crc, q ? q->buffer : 0);
    }
    if (known && same)
    {
      // The same event computed again by a rollback's re-run, with the same result.
      ++h.events_again;
      continue;
    }
    if (!known)
    {
      ++h.events;
      Rollback::Step5::HoldEvent();  // log only: the count "S5 shared" prints
      h.reads += members.size();
      h.bytes += total;
      h.n_least = h.n_sum == 0 ? n : std::min(h.n_least, n);
      h.n_most = std::max(h.n_most, n);
      h.n_sum += n;
      // A set value below the size rule's: the note may reach a playing game before it has read
      // the file. Live play does not depend on it; the recording does.
      if (n < n_size)
      {
        ++h.below_size;
        if (!std::exchange(h.below_logged, true))
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Read hold: the set value N {} is below the size rule's {} for the event "
                         "at frame {}: its replay note comes before a playing game has read the "
                         "file; this build's playback reads the file to the end first, older "
                         "builds play such a recording one frame early there",
                         n, n_size, request_frame);
        }
      }
    }
    // Re-runs repeat events already logged: their own kind, so they never take a live line's
    // place under the cap.
    HoldLine(live ? HOLD_LINE_EVENT : HOLD_LINE_EVENT_RERUN,
             fmt::format("Read hold: event at frame {} (game frame {}, {} pass): {} file(s) "
                         "held: {}; {} bytes in all; N {} ({}{}); release in frame {}",
                         request_frame, game_frame, live ? "live" : "re-run", members.size(),
                         files, total, n,
                         Orca::ReadHoldFrames() > 0 ? "fixed" : "from the size",
                         release != by_size ?
                             fmt::format(", moved back from {} to keep request order", by_size) :
                             std::string(),
                         release),
             live ? HOLD_LIVE_LINES_MOST : HOLD_LINES_MOST);
  }
  StoreHoldTable(guard, before, t);
}

void ReadHoldLogicStep(const Core::CPUThreadGuard& guard, int frame, bool live)
{
  if (!HoldRunning())
    return;
  const GuestRead g(guard.GetSystem().GetMemory());
  HoldTable t = LoadHoldTable(g);
  if (!t.valid)
  {
    // A re-run of the frames before the fight's start: the schedule is not due yet.
    if (ReadMatchEnd(guard.GetSystem().GetMemory()).in_fight_scene)
      HoldTableLost(t.first_word, frame);
    return;
  }
  ReadHold& h = s_hold;
  const HoldTable before = t;
  const MatchEndSignals m = ReadMatchEnd(guard.GetSystem().GetMemory());
  const HoldGuards c = ReadHoldGuards(g);
  // Log only: a fight in play whose countdown this PC never saw (region mode began inside the
  // fight, as for a player who joined it from a keyframe) never arms, while a PC that played it
  // from its start holds.
  if (t.phase == 0 && m.in_fight_scene && m.game_frame >= COUNTDOWN_LOADS_DONE && !m.game_set &&
      !m.quit && ++h.unarmed_steps == HOLD_UNARMED_STEPS)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Read hold: FAIL-SAFE: no countdown seen in {} logic steps of this fight "
                   "(frame {}, game frame {}): not holding; region mode began inside the fight?",
                   HOLD_UNARMED_STEPS, frame, m.game_frame);
  }
  std::vector<HoldQueued> reads = CollectHoldReads(g);
  // A request made in this pass before its update call (never seen) is held from here.
  HoldScan(guard, t, reads, c, HoldArmed(t, m, c), frame, true);
  const u32 now = static_cast<u32>(frame);
  // Game set or a quit, read from the game's own state so every PC and every re-run does it in
  // the same pass: everything held is let go.
  if (m.game_set || m.quit)
  {
    u32 ended = 0;
    for (HoldEntry& e : t.entries)
    {
      if (e.request != 0 && (e.state == HOLD_PENDING || e.state == HOLD_SCHEDULED))
      {
        e.state = HOLD_DUE_END;
        ++ended;
      }
    }
    if (ended != 0)
    {
      HoldLine(HOLD_LINE_END,
               fmt::format("Read hold: game set or quit at frame {}: {} held read(s) released now",
                           frame, ended));
    }
  }
  // A pause. The step before this one wrote no record when the recorder's pause status is 1 here
  // (the game sets it in a step before its record call, and this hook runs before both), while
  // the session frame went on by one. A read's note has to land N + 1 records after its request,
  // pause or no pause, so every scheduled release moves on by one frame per such step and none
  // is let go in it. Read from the recorder and the game's own flags, which a rollback restores
  // with the schedule: the same on every PC and in every re-run. Not at game set or a quit:
  // everything held is let go there (rule 7), so Brawl's teardown never meets a held read.
  const bool recording = c.recorder_mode == REC_RECORDING;
  const bool paused = recording && c.pause_status == 1 && !m.game_set && !m.quit;
  u32 scheduled = 0;
  for (HoldEntry& e : t.entries)
  {
    if (e.request == 0 || e.state != HOLD_SCHEDULED)
      continue;
    ++scheduled;
    if (paused && e.release < HOLD_NO_RELEASE - 1)
      ++e.release;
  }
  // Log state only, from live passes (a re-run sees the same pause again).
  if (live)
  {
    if (paused)
    {
      if (!std::exchange(h.pause_open, true))
      {
        ++h.pauses;
        h.pause_now = 0;
        h.pause_moved = 0;
        HoldLine(HOLD_LINE_PAUSE,
                 fmt::format("Read hold: paused at frame {} (game frame {}): the last step wrote "
                             "no record (recorder +0x3C {}, +0x40 {}, pause kind {}); {} "
                             "scheduled read(s) wait, their release frames move on by one each "
                             "paused step",
                             frame, m.game_frame, c.pause_status, c.suppress, c.pause_kind,
                             scheduled));
      }
      ++h.pause_now;
      ++h.pause_steps;
      h.pause_longest = std::max(h.pause_longest, h.pause_now);
      h.pause_moved = std::max<u64>(h.pause_moved, scheduled);
    }
    else if (std::exchange(h.pause_open, false))
    {
      HoldLine(HOLD_LINE_PAUSE,
               fmt::format("Read hold: pause over at frame {} (game frame {}): {} paused step(s) "
                           "seen in live passes; {} scheduled read(s) moved on",
                           frame, m.game_frame, h.pause_now, h.pause_moved));
    }
    // Diagnostic: the game frame standing still with reads scheduled and no pause status would
    // mean a pause this rule does not see.
    if (recording && !paused && !m.game_set && !m.quit && scheduled != 0)
    {
      if (m.game_frame != h.still_frame)
      {
        h.still_frame = m.game_frame;
        h.still_steps = 0;
      }
      else if (++h.still_steps == 10 && !std::exchange(h.still_logged, true))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Read hold: the game frame has stood at {} for 10 live steps with {} "
                       "read(s) scheduled while the recorder's pause status (+0x3C) is {} (+0x40 "
                       "{}, pause kind {}): not counted as a pause",
                       m.game_frame, scheduled, c.pause_status, c.suppress, c.pause_kind);
      }
    }
  }
  // Due now, in the order they were asked for.
  std::vector<u32> due;
  for (u32 i = 0; i < HOLD_ENTRY_COUNT; ++i)
  {
    const HoldEntry& e = t.entries[i];
    if (e.request == 0)
      continue;
    if (e.state == HOLD_DUE || e.state == HOLD_DUE_END ||
        (e.state == HOLD_SCHEDULED && !paused && e.release <= now))
    {
      due.push_back(i);
    }
  }
  if (due.empty())
  {
    StoreHoldTable(guard, before, t);
    return;
  }
  std::sort(due.begin(), due.end(), [&t](u32 a, u32 b) {
    const HoldEntry& x = t.entries[a];
    const HoldEntry& y = t.entries[b];
    return std::tie(x.frame, x.release, a) < std::tie(y.frame, y.release, b);
  });
  // Notes already waiting for the next record leave less room (the safe side: the game's record
  // call empties the list before its update runs).
  const u32 room = recording ? HOLD_RELEASES_MOST - std::min(c.notes, HOLD_RELEASES_MOST) :
                               HOLD_RELEASES_MOST;
  u32 let_go = 0;
  std::string text;
  // Never two reads of one file in one step: their notes would share a record, and Brawl's
  // playback gives every note of a crc16 to the first held read of it (it does not test the
  // released bit), so the second read would stay held for good.
  std::vector<u16> let_go_crcs;
  for (const u32 i : due)
  {
    if (let_go >= room)
      break;
    HoldEntry& e = t.entries[i];
    HoldQueued* const q = FindHoldRead(reads, e.request);
    // The scan above left only entries whose request is queued, a note-bit Read with this crc16,
    // not cancelled, not ready, held and not released by the game.
    if (!q || (q->flags & REQUEST_HELD) == 0)
      continue;
    if (!q->in_done || (q->flags & REQUEST_DONE) == 0)
      continue;  // not physically read yet (a wait that gave up): the next pass
    if (std::find(let_go_crcs.begin(), let_go_crcs.end(), e.crc) != let_go_crcs.end())
    {
      // The entry keeps its state: due again in the next step.
      if (live)
        ++h.same_file_waits;
      HoldLine(HOLD_LINE_SAME_FILE,
               fmt::format("Read hold: request {:08x} crc16 {:04x} waits one step: a read of the "
                           "same file was let go in this step (frame {})",
                           e.request, e.crc, frame));
      continue;
    }
    SetRequestFlags(guard, *q, static_cast<u8>(q->flags & ~REQUEST_HELD));
    let_go_crcs.push_back(e.crc);
    if (e.state == HOLD_DUE_END)
      ++h.released_end;
    else if (e.state == HOLD_DUE)
      ++h.released_at_once;
    else if (live)
      ++h.released_live;
    else
      ++h.released_rerun;
    // "moved": frames the release went on after request + N (paused steps; an older event's
    // release kept first).
    const bool moved = e.n < 255 && e.release != e.frame + e.n;
    text += fmt::format("{}request {:08x} crc16 {:04x} held since frame {} ({})",
                        text.empty() ? "" : ", ", e.request, e.crc, e.frame,
                        e.state == HOLD_SCHEDULED ?
                            fmt::format("due {}{}", e.release,
                                        moved ? fmt::format(" = request {} + N {} + {} moved",
                                                            e.frame, e.n,
                                                            e.release - e.frame - e.n) :
                                                std::string()) :
                        e.state == HOLD_DUE_END ? std::string("game set or quit") :
                                                  std::string("due at once"));
    e.state = HOLD_LET_GO;
    ++let_go;
  }
  StoreHoldTable(guard, before, t);
  if (let_go == 0)
    return;
  // Re-runs repeat releases already logged: their own kind, so they never take a live line's
  // place under the cap.
  HoldLine(live ? HOLD_LINE_RELEASE : HOLD_LINE_RELEASE_RERUN,
           fmt::format("Read hold: released in frame {} (game frame {}, {} pass): {} read(s): {}",
                       frame, m.game_frame, live ? "live" : "re-run", let_go, text),
           live ? HOLD_LIVE_LINES_MOST : HOLD_LINES_MOST);
}

void ReadHoldEnd(const Core::CPUThreadGuard& guard, const char* when)
{
  if (!s_hold.open)
    return;
  ReadHold& h = s_hold;
  if (!h.off)
  {
    const GuestRead g(guard.GetSystem().GetMemory());
    const HoldGuards c = ReadHoldGuards(g);
    // Backstop: nothing should be held here (game set or a quit let everything go). The game's
    // own holds (its sync mode, replay playback) are left alone.
    u32 still = 0;
    if ((c.manager & MANAGER_SYNC_MODE) == 0 && c.recorder_mode != REC_PLAYING)
    {
      std::vector<HoldQueued> reads = CollectHoldReads(g);
      for (HoldQueued& q : reads)
      {
        if ((q.word & REQUEST_NOTE_BIT) == 0 || (q.word & REQUEST_NO_SYNC_BIT) != 0 ||
            (q.flags & REQUEST_HELD) == 0 || (q.flags & REQUEST_RELEASED) != 0)
        {
          continue;
        }
        SetRequestFlags(guard, q, static_cast<u8>(q.flags & ~REQUEST_HELD));
        ++still;
      }
    }
    const HoldTable t = LoadHoldTable(g);
    if (t.valid)
    {
      HoldTable cleared = t;
      // Phase 0 too: a schedule found running at a fight's start is then a fault to report.
      cleared.phase = 0;
      for (HoldEntry& e : cleared.entries)
        e = {};
      StoreHoldTable(guard, t, cleared);
    }
    if (still != 0)
    {
      h.at_end += still;
      NOTICE_LOG_FMT(ROLLBACK, "Read hold: FAIL-SAFE: {} read(s) still held at {}: released",
                     still, when);
    }
  }
  NOTICE_LOG_FMT(
      ROLLBACK,
      "Read hold: this fight{}: {} events, {} reads held ({} bytes); N {}-{} (average {:.1f}); "
      "released {} on schedule in live passes, {} again in re-runs, {} at game set or quit, {} "
      "at once; {} pause(s) seen in live passes (longest {} steps, {} in all); {} same-file "
      "release(s) moved to the next step; {} event(s) with a set N below the size rule; most "
      "entries in use {} of {}; {} events computed again in re-runs with the same result; "
      "fail-safes: {} orphan, {} table full, {} entry without a read, {} cancelled, {} un-held by the game, {} bits set "
      "again, {} wait timeouts, {} at the fight's end, {} re-run differences, {} first seen at "
      "a logic step, {} left to the game's own hold, {} looks without the schedule; schedule set up again {} time(s)",
      h.off ? " (OFF: schedule memory not usable)" : "", h.events, h.reads, h.bytes, h.n_least,
      h.n_most, h.events != 0 ? static_cast<double>(h.n_sum) / static_cast<double>(h.events) : 0.0,
      h.released_live, h.released_rerun, h.released_end, h.released_at_once, h.pauses,
      h.pause_longest, h.pause_steps, h.same_file_waits, h.below_size, h.most_in_use,
      HOLD_ENTRY_COUNT, h.events_again, h.orphans,
      h.full, h.no_read, h.cancelled, h.unheld, h.bits_again, h.timeouts, h.at_end,
      h.rerun_differs, h.step_sights, h.skipped_guards, h.table_lost, h.set_up_again);
  s_hold = {};
}

// ---------------------------------------------------------------------------------------------
// HOME-menu ban for a fight (2026-12-24; rep1223 pc-x-final.md section 5, "Fix 2"). gfHomeMenu is
// *0x805A0090 (0x80495510 in the dumps); its word at +0xB0 holds the load state in the top 4 bits
// and seven ban bits at bits 12-18 (ban n = 1 << (12 + n)). The game's pause uses ban 1 (0x2000);
// ban 6 has no caller in fight code. With any ban bit set the game's load (0x800377D4) returns at
// once and a HOME press does not load on demand. The object is outside the rollback set, so a
// rollback load never takes the bit away and writing it again is harmless.
// Pairing key: no part of its own. The RSBE01.patches line of this pack (80961940 -> nop, "Fix 1")
// is hashed into the key already, so builds with and without the ban never pair.
namespace
{
constexpr u32 HOME_MENU_PTR = 0x805A0090;
constexpr u32 HOME_MENU_WORD = 0xB0;
constexpr u32 HOME_MENU_BAN_6 = 0x00040000;

struct HomeBan
{
  bool on = false;        // this code holds the ban
  bool ours = false;      // the bit was clear when the ban went on: the lift clears it
  u32 set_again = 0;      // loop tops that found the bit cleared by the game while the ban was on
};
HomeBan s_home_ban;
}  // namespace

void BanHomeMenu(const Core::CPUThreadGuard& guard, bool on)
{
  if (!on && !s_home_ban.on)
    return;
  const GuestRead g(guard.GetSystem().GetMemory());
  const u32 menu = g.U32(HOME_MENU_PTR).value_or(0);
  const std::optional<u32> word =
      menu != 0 && IsMemAddr(menu, HOME_MENU_WORD + 4) ? g.U32(menu + HOME_MENU_WORD) :
                                                         std::nullopt;
  if (!word)
  {
    // No HOME-menu object (yet): nothing to set; an open ban cannot be cleared and is dropped.
    if (!on)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "HOME menu: ban lifted: the menu object is gone (pointer {:08x}); nothing "
                     "written",
                     menu);
      s_home_ban = {};
    }
    return;
  }
  const u32 at = menu + HOME_MENU_WORD;
  if (on)
  {
    const bool set = (*word & HOME_MENU_BAN_6) != 0;
    if (!s_home_ban.on)
    {
      s_home_ban.on = true;
      s_home_ban.ours = !set;
      s_home_ban.set_again = 0;
      if (!set)
        PowerPC::MMU::HostWrite<u32>(guard, *word | HOME_MENU_BAN_6, at);
      NOTICE_LOG_FMT(ROLLBACK,
                     "HOME menu: banned for the fight (ban bit 6, {:08x}): word at {:08x} was "
                     "{:08x}, now {:08x}{}",
                     HOME_MENU_BAN_6, at, *word, *word | HOME_MENU_BAN_6,
                     set ? " (the bit was set already: it will be left set)" : "");
    }
    else if (!set)
    {
      ++s_home_ban.set_again;
      PowerPC::MMU::HostWrite<u32>(guard, *word | HOME_MENU_BAN_6, at);
    }
    return;
  }
  const u32 lifted = s_home_ban.ours ? *word & ~HOME_MENU_BAN_6 : *word;
  if (lifted != *word)
    PowerPC::MMU::HostWrite<u32>(guard, lifted, at);
  NOTICE_LOG_FMT(ROLLBACK,
                 "HOME menu: ban lifted: word at {:08x} was {:08x}, now {:08x}{}; the bit was set "
                 "again at {} loop top(s) while the ban was on",
                 at, *word, lifted,
                 s_home_ban.ours ? "" : " (the bit was set before the ban: left as it was)",
                 s_home_ban.set_again);
  s_home_ban = {};
}

// ---------------------------------------------------------------------------------------------
// IO probe (2026-12-23): log only. Reads guest memory through GuestRead and keeps host-side
// bookkeeping; it writes nothing to the game and calls nothing in it. Field meanings are from the
// reviews in scratchpad rep1223 (x1-x3): request +0x17 flags, +0x18 word (four flag bits, kind in
// 8 bits, ready in 8 bits), +0x1C crc16 of the path; +0x08 size, +0x0C buffer, +0x20 notify object
// and the path at +0x24 are believed, not proven.

namespace
{
constexpr u32 PROBE_IP_SWITCH_PTR = 0x805A00D0;
constexpr u32 PROBE_REQUEST_BYTES = 0xA4;  // one pool slot
constexpr u32 PROBE_PATH = 0x24;
constexpr u32 PROBE_QUEUE_MOST = 128;
constexpr u32 PROBE_LINES_MOST = 400;  // per fight, per kind of line
constexpr std::size_t PROBE_READS_MOST = 20000;
constexpr std::size_t PROBE_SOURCES_MOST = 16;  // distinct ipSwitch source values kept

enum class ProbeCover : u8
{
  Unknown,
  Inside,
  Partly,
  Outside,
};

struct ProbeRead
{
  u32 id = 0;
  u32 address = 0;
  u16 crc = 0;
  int first_frame = 0;
  u64 first_top = 0;
  bool first_live = true;
  // As last seen in a queue.
  u8 flags = 0;
  u32 word = 0;
  u32 size = 0;
  u32 buffer = 0;
  u32 notify = 0;
  bool in_done = false;
  ProbeCover cover = ProbeCover::Unknown;
  u64 cover_bytes = 0;
  bool cover_checked = false;
  u64 scan = 0;
  // This sighting (from entering a queue to leaving both): what tells a reused pool slot apart.
  u8 life_flags = 0;
  bool life_done = false;
  bool life_ready = false;
  // Over all sightings, for the fight's summary.
  u8 ever_flags = 0;
  u8 ever_bits = 0;
  u32 done_not_ready_scans = 0;
  bool both_queues = false;
  bool active = false;
  bool undone = false;  // a rollback went back past its request
  bool shadow = false;  // seen again in a re-run: followed without lines
  bool end_logged = false;
  bool reseen_logged = false;
};

struct ProbeQueued
{
  u32 request = 0;
  bool done = false;
  u32 index = 0;
  u16 crc = 0;
};

struct IoProbe
{
  std::vector<ProbeRead> reads;
  std::unordered_map<u32, std::size_t> active;                 // request address -> reads index
  std::map<std::tuple<u32, u16, int>, std::size_t> by_key;     // address, crc16, first-seen frame
  std::vector<ProbeQueued> queued;
  u64 tops = 0;
  u64 scan = 0;
  u64 loads = 0;
  bool loads_known = false;
  // Logic steps (OrcaLogicStep) since the last loop top that went on into a pass.
  u32 steps = 0;
  bool pass_open = false;
  std::array<std::array<u64, 3>, 2> passes{};  // [live, re-run][0, 1, 2+ steps]
  bool several_logged = false;
  // The IO wait at this loop top, as the probe saw it before each of its steps.
  bool wait_seen = false;
  u64 wait_id = 0;
  int wait_retraces = 0;
  u32 first_lines = 0, end_lines = 0, again_lines = 0;
  bool first_capped = false, end_capped = false, again_capped = false;
  u64 dropped_lines = 0;
  u64 same_crc = 0;
  u64 reseen = 0;
  u64 undone = 0;
  u64 untracked = 0;
  u64 other_kind_sightings = 0;
  std::set<u32> other_kinds;
  std::set<u32> sources;
  bool source_unreadable = false;
  bool sources_more = false;
  std::set<u32> manager_bytes;
};
IoProbe s_probe;

void ProbeLine(u32& count, bool& capped, const char* kind, const std::string& text)
{
  if (count < PROBE_LINES_MOST)
  {
    ++count;
    NOTICE_LOG_FMT(ROLLBACK, "{}", text);
    return;
  }
  ++s_probe.dropped_lines;
  if (!std::exchange(capped, true))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "IO probe: cap hit: {} \"{}\" lines logged this fight; later ones are only "
                   "counted in the fight's summary",
                   PROBE_LINES_MOST, kind);
  }
}

// How much of [buffer, buffer + size) the rollback set keeps, by the mask's own rule (a whole
// granule, or a partly kept granule's keep bits).
ProbeCover ProbeBufferCover(const Mask* mask, u32 buffer, u32 size, u64* bytes_in)
{
  *bytes_in = 0;
  if (!mask || size == 0 || size > 0x04000000u || !IsMemAddr(buffer, size))
    return ProbeCover::Unknown;
  const u64 start = buffer & 0x1FFFFFFF;
  const u64 end = start + size;
  u64 in = 0;
  for (u64 at = start & ~u64{Mask::GRANULE - 1}; at < end; at += Mask::GRANULE)
  {
    const u8 kind = mask->Granule(static_cast<u32>(at));
    if (kind == 0)
      continue;
    const u64 keep = kind == 1 ? ~u64{0} : mask->Keep(static_cast<u32>(at));
    const u64 lo = std::max(start, at) - at;
    const u64 hi = std::min(end, at + Mask::GRANULE) - at;
    const u64 range = hi - lo == 64 ? ~u64{0} : ((u64{1} << (hi - lo)) - 1) << lo;
    in += static_cast<u64>(std::popcount(keep & range));
  }
  *bytes_in = in;
  return in == size ? ProbeCover::Inside : in == 0 ? ProbeCover::Outside : ProbeCover::Partly;
}

std::string ProbeCoverText(const ProbeRead& e)
{
  switch (e.cover)
  {
  case ProbeCover::Inside:
    return fmt::format("fully inside the rollback set ({} bytes)", e.cover_bytes);
  case ProbeCover::Partly:
    return fmt::format("partly inside the rollback set ({} of {} bytes)", e.cover_bytes, e.size);
  case ProbeCover::Outside:
    return "outside the rollback set";
  default:
    return "not checked (size and buffer are not a valid guest range, or no set)";
  }
}

std::string ProbeFlagsText(u8 flags)
{
  std::string text;
  const auto add = [&](u8 bit, const char* name) {
    if ((flags & bit) == 0)
      return;
    text += text.empty() ? "" : ", ";
    text += name;
  };
  add(0x80, "0x80");
  add(0x40, "0x40");
  add(0x20, "physically done");
  add(0x10, "cancel requested");
  add(0x08, "cancelled");
  add(0x04, "0x04");
  add(0x02, "held");
  add(0x01, "released");
  return text.empty() ? "none" : text;
}

std::string ProbeWordText(u32 word)
{
  std::string text;
  const auto add = [&](u32 bit, const char* name) {
    if ((word & bit) == 0)
      return;
    text += text.empty() ? "" : ", ";
    text += name;
  };
  add(0x80000000u, "0x80");
  add(0x40000000u, "0x40");
  add(0x20000000u, "0x20 leaves a replay note");
  add(0x10000000u, "0x10");
  const u32 kind = (word >> 20) & 0xFF;
  return fmt::format("{}; kind {}{}; ready {}; low bits {:03x}", text.empty() ? "no flag" : text,
                     kind, kind == 0 ? " (Read)" : "", (word >> 12) & 0xFF, word & 0xFFF);
}

const char* ProbePhase(bool after_wait)
{
  return after_wait ? "after the wait" : s_io.active ? "inside the wait" : "before the wait";
}

// To match a probe line with the wait's own "waited N retraces" line.
std::string ProbeWaitText()
{
  if (s_io.active)
    return fmt::format("IO wait {} of the fight open, {} retraces so far", s_io.waits,
                       s_io.retraces);
  if (s_probe.wait_seen)
  {
    return fmt::format("IO wait {} of the fight ended at this loop top after {} retraces",
                       s_probe.wait_id, s_probe.wait_retraces);
  }
  return "no IO wait open";
}

void ProbeEnd(ProbeRead& e, const IoProbeTop& top, bool after_wait, const char* what)
{
  if (e.end_logged || e.shadow)
    return;
  e.end_logged = true;
  IoProbe& p = s_probe;
  ProbeLine(
      p.end_lines, p.end_capped, "delivered or gone",
      fmt::format(
          "IO probe: read #{} {} at the loop top after frame {} (game frame {}, {} pass, {}): {} "
          "frames and {} loop tops after first sight; in the done queue while not ready: {}; "
          "last seen queued: {} queue, +0x17 {:02x} [{}], +0x18 {:08x} [{}], believed size +0x08 "
          "{:08x}, believed buffer +0x0C {:08x}, buffer {}; request {:08x}, crc16 {:04x}; {}",
          e.id, what, top.frame, top.game_frame, top.live ? "live" : "re-run",
          ProbePhase(after_wait), top.frame - e.first_frame, p.tops - e.first_top,
          e.done_not_ready_scans != 0 ?
              fmt::format("yes (at {} of the probe's looks)", e.done_not_ready_scans) :
              std::string("no"),
          e.in_done ? "done" : "pending", e.flags, ProbeFlagsText(e.flags), e.word,
          ProbeWordText(e.word), e.size, e.buffer, ProbeCoverText(e), e.address, e.crc,
          ProbeWaitText()));
}

void ProbeScan(const GuestRead& g, const IoProbeTop& top, bool after_wait)
{
  IoProbe& p = s_probe;
  const u32 manager = Word(g, FILE_IO_MANAGER_PTR);
  if (!IsMemAddr(manager, 0xA0))
    return;
  const u8* const manager_byte_at = g.Ptr(manager + 0x98, 1);
  const u8 manager_byte = manager_byte_at ? *manager_byte_at : 0;
  const u32 ip_switch = Word(g, PROBE_IP_SWITCH_PTR);
  const std::optional<u32> source = IsMemAddr(ip_switch, 4) ? g.U32(ip_switch) : std::nullopt;
  p.manager_bytes.insert(manager_byte);
  if (!source)
    p.source_unreadable = true;
  else if (p.sources.size() < PROBE_SOURCES_MOST || p.sources.contains(*source))
    p.sources.insert(*source);
  else
    p.sources_more = true;  // not the small word it is believed to be: keep the summary short

  // Every Read in the two queues: pending (manager +0x8) first, then done (+0xC).
  p.queued.clear();
  for (const bool done : {false, true})
  {
    const u32 queue = Word(g, manager + (done ? 0xCu : 0x8u));
    const u32 ut_queue = IsMemAddr(queue, 0x1C) ? Word(g, queue + 0x18) : 0;
    if (!IsMemAddr(ut_queue, 4))
      continue;
    const u32 count = std::min(Word(g, ut_queue) & 0xFFFF, PROBE_QUEUE_MOST);
    for (u32 i = 0; i < count; ++i)
    {
      const u32 request = Word(g, ut_queue + 4 + i * 4);
      const u8* const raw = g.Ptr(request, PROBE_REQUEST_BYTES);
      if (!raw)
        continue;
      const u32 kind = (Common::swap32(raw + 0x18) >> 20) & 0xFF;
      if (kind != 0)
      {
        ++p.other_kind_sightings;
        p.other_kinds.insert(kind);
        continue;
      }
      p.queued.push_back({request, done, i, Common::swap16(raw + 0x1C)});
    }
  }

  ++p.scan;
  for (const ProbeQueued& q : p.queued)
  {
    const u8* const raw = g.Ptr(q.request, PROBE_REQUEST_BYTES);
    if (!raw)
      continue;
    const u8 flags = raw[0x17];
    const u32 word = Common::swap32(raw + 0x18);
    const u32 ready = (word >> 12) & 0xFF;
    const u32 size = Common::swap32(raw + 0x08);
    const u32 buffer = Common::swap32(raw + 0x0C);
    const u32 notify = Common::swap32(raw + 0x20);

    std::optional<std::size_t> at;
    if (const auto it = p.active.find(q.request); it != p.active.end())
    {
      ProbeRead& old = p.reads[it->second];
      if (old.scan == p.scan)
      {
        // The same request in both queues at this look (the loader was between its two steps).
        old.both_queues = true;
        continue;
      }
      // Pool slots are reused: another crc, or a state that went backwards, is a new request.
      const bool undone_read = (old.life_flags & 0x20) != 0 && (flags & 0x20) == 0;
      const bool reused = old.crc != q.crc || undone_read || (old.life_done && !q.done) ||
                          (old.life_ready && ready != 1);
      if (!reused)
      {
        at = it->second;
      }
      else
      {
        ProbeEnd(old, top, after_wait, "GONE (its pool slot holds another request now)");
        old.active = false;
        p.active.erase(it);
      }
    }

    bool created = false;
    if (!at)
    {
      const auto key = std::make_tuple(q.request, q.crc, top.frame);
      const auto known = p.by_key.find(key);
      if (known != p.by_key.end() && !p.reads[known->second].active &&
          (!top.live || p.reads[known->second].undone))
      {
        // The same request at the same frame again: a rollback's re-run asked for it again.
        ProbeRead& e = p.reads[known->second];
        const bool was_undone = e.undone;
        e.active = true;
        e.undone = false;
        // Its delivered-or-gone line is still owed if the rollback came while it was queued.
        e.shadow = e.end_logged;
        e.life_flags = 0;
        e.life_done = false;
        e.life_ready = false;
        p.active[q.request] = known->second;
        at = known->second;
        if (!std::exchange(e.reseen_logged, true))
        {
          ++p.reseen;
          ProbeLine(p.again_lines, p.again_capped, "seen again in a re-run",
                    fmt::format("IO probe: read #{} seen again in a re-run at the loop top after "
                                "frame {} (game frame {}, {} pass, {}): request {:08x}, crc16 "
                                "{:04x}, {} queue; first seen in a {} pass{}; {}",
                                e.id, top.frame, top.game_frame, top.live ? "live" : "re-run",
                                ProbePhase(after_wait), e.address, e.crc,
                                q.done ? "done" : "pending", e.first_live ? "live" : "re-run",
                                was_undone ? "; a rollback had gone back past its request while "
                                             "it was queued" :
                                             "",
                                e.shadow ? "followed without more lines" :
                                           "its delivered-or-gone line is still to come"));
        }
      }
      else if (p.reads.size() >= PROBE_READS_MOST)
      {
        ++p.untracked;
        continue;
      }
      else
      {
        ProbeRead e;
        e.id = static_cast<u32>(p.reads.size() + 1);
        e.address = q.request;
        e.crc = q.crc;
        e.first_frame = top.frame;
        e.first_top = p.tops;
        e.first_live = top.live;
        e.active = true;
        p.reads.push_back(e);
        at = p.reads.size() - 1;
        p.active[q.request] = *at;
        p.by_key[key] = *at;
        created = true;
      }
    }

    ProbeRead& e = p.reads[*at];
    e.scan = p.scan;
    e.flags = flags;
    e.word = word;
    e.in_done = q.done;
    e.notify = notify;
    e.life_flags = static_cast<u8>(e.life_flags | flags);
    e.ever_flags = static_cast<u8>(e.ever_flags | flags);
    e.ever_bits = static_cast<u8>(e.ever_bits | ((word >> 24) & 0xF0));
    if (!e.cover_checked || size != e.size || buffer != e.buffer)
    {
      e.size = size;
      e.buffer = buffer;
      e.cover = ProbeBufferCover(top.mask, buffer, size, &e.cover_bytes);
      e.cover_checked = true;
    }
    if (q.done)
    {
      e.life_done = true;
      if (ready != 1 && !e.shadow)
        ++e.done_not_ready_scans;
    }
    if (ready == 1)
      e.life_ready = true;

    if (created)
    {
      // Another Read with the same crc16 queued now (Brawl's release goes by crc16 alone).
      u32 twin = 0;
      for (const ProbeQueued& other : p.queued)
      {
        if (other.request != q.request && other.crc == q.crc)
        {
          twin = other.request;
          if (p.active.contains(other.request))
            break;
        }
      }
      if (twin != 0 && p.active.contains(twin))
        ++p.same_crc;
      // The path, if the bytes at +0x24 read as one.
      std::string path;
      for (u32 i = PROBE_PATH; i < PROBE_REQUEST_BYTES && raw[i] != 0; ++i)
      {
        if (raw[i] < 0x20 || raw[i] > 0x7E)
        {
          path.clear();
          break;
        }
        path.push_back(static_cast<char>(raw[i]));
      }
      ProbeLine(
          p.first_lines, p.first_capped, "first seen",
          fmt::format(
              "IO probe: read #{} first seen at the loop top after frame {} (game frame {}, {} "
              "pass, {}): request {:08x} in the {} queue at index {}; +0x17 {:02x} [{}]; +0x18 "
              "{:08x} [{}]; crc16 {:04x}; believed size +0x08 {:08x}, believed buffer +0x0C "
              "{:08x}, believed notify object +0x20 {:08x}; buffer {}; ipSwitch source {}; "
              "manager +0x98 {:02x}; {}{}{}",
              e.id, top.frame, top.game_frame, top.live ? "live" : "re-run",
              ProbePhase(after_wait), e.address, q.done ? "done" : "pending", q.index, flags,
              ProbeFlagsText(flags), word, ProbeWordText(word), e.crc, size, buffer, notify,
              ProbeCoverText(e),
              source ? fmt::format("{:08x}", *source) : std::string("not readable"), manager_byte,
              ProbeWaitText(),
              path.empty() ? std::string() :
                             fmt::format("; path (believed, from +0x24) \"{}\"", path),
              twin != 0 ? fmt::format("; same crc16 as request {:08x} queued now", twin) :
                          std::string()));
    }
    if (ready == 1)
      ProbeEnd(e, top, after_wait, "DELIVERED (ready is 1, still queued)");
  }

  for (auto it = p.active.begin(); it != p.active.end();)
  {
    ProbeRead& e = p.reads[it->second];
    if (e.scan == p.scan)
    {
      ++it;
      continue;
    }
    ProbeEnd(e, top, after_wait, "GONE (left both queues)");
    e.active = false;
    it = p.active.erase(it);
  }
}
}  // namespace

void NoteIoProbeLogicStep()
{
  ++s_probe.steps;
}

void ProbeIoReads(const Core::CPUThreadGuard& guard, const IoProbeTop& top, bool after_wait)
{
  static const bool s_on = Orca::GetEnv("ORCA_IO_PROBE") != "0";
  if (!s_on)
    return;
  IoProbe& p = s_probe;
  if (!after_wait)
  {
    if (p.tops == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "IO probe: on for this fight (log only; ORCA_IO_PROBE=0 turns it "
                               "off); at most {} lines of each kind",
                     PROBE_LINES_MOST);
    }
    ++p.tops;
    // The pass that ended here: the last loop top went on into it (no wait step returned early).
    if (p.pass_open)
    {
      ++p.passes[top.live ? 0 : 1][std::min<u32>(p.steps, 2)];
      if (p.steps >= 2 && !std::exchange(p.several_logged, true))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "IO probe: a {} pass ran {} logic steps (the pass that ended at the loop "
                       "top after frame {}, game frame {}); the first such pass this fight",
                       top.live ? "live" : "re-run", p.steps, top.frame, top.game_frame);
      }
    }
    p.pass_open = false;
    p.steps = 0;
    if (s_io.active)
    {
      p.wait_seen = true;
      p.wait_id = s_io.waits;
      p.wait_retraces = s_io.retraces;
    }
    // A rollback's load since the last loop top: the frame just run is the one it loaded, and
    // requests first seen at or after it were made by frames that have been undone.
    if (p.loads_known && top.loads != p.loads)
    {
      for (auto it = p.active.begin(); it != p.active.end();)
      {
        ProbeRead& e = p.reads[it->second];
        if (e.first_frame < top.frame)
        {
          ++it;
          continue;
        }
        e.active = false;
        e.undone = true;
        ++p.undone;
        it = p.active.erase(it);
      }
    }
    p.loads = top.loads;
    p.loads_known = true;
  }
  ProbeScan(GuestRead(guard.GetSystem().GetMemory()), top, after_wait);
  if (after_wait)
  {
    p.pass_open = true;
    p.steps = 0;
    p.wait_seen = false;
  }
}

void EndIoProbe(const char* when)
{
  IoProbe& p = s_probe;
  if (p.tops != 0)
  {
    u64 note = 0, bit80 = 0, cancelled = 0, held = 0, done_not_ready = 0, rerun_first = 0;
    u64 queued_now = 0, both = 0, never_ended = 0;
    std::array<u64, 4> cover{};
    u32 smallest = 0xFFFFFFFFu, largest = 0;
    for (const ProbeRead& e : p.reads)
    {
      note += (e.ever_bits & 0x20) != 0;
      bit80 += (e.ever_bits & 0x80) != 0;
      cancelled += (e.ever_flags & 0x18) != 0;
      held += (e.ever_flags & 0x02) != 0;
      done_not_ready += e.done_not_ready_scans != 0;
      rerun_first += !e.first_live;
      queued_now += e.active;
      both += e.both_queues;
      never_ended += !e.end_logged;
      ++cover[static_cast<std::size_t>(e.cover)];
      smallest = std::min(smallest, e.size);
      largest = std::max(largest, e.size);
    }
    const auto values = [](const std::set<u32>& set, int width) {
      std::string text;
      for (const u32 value : set)
      {
        text += text.empty() ? "" : ", ";
        text += fmt::format("{:0{}x}", value, width);
      }
      return text.empty() ? std::string("none") : text;
    };
    NOTICE_LOG_FMT(
        ROLLBACK,
        "IO probe: this fight ({}): passes with 0/1/2+ logic steps: live {}/{}/{}, re-run "
        "{}/{}/{}; {} loop tops; reads seen {} ({} first seen in a re-run pass); {} with the note "
        "bit (+0x18 0x20), {} with +0x18 0x80; buffers: {} inside the rollback set, {} partly, "
        "{} outside, {} not checked; {} seen cancelled or with cancel requested; {} seen held "
        "(+0x17 0x02); {} seen in the done queue while not ready; {} seen in both queues at once; "
        "{} times two requests with the same crc16 were queued at once; believed size +0x08 "
        "smallest {:08x}, largest {:08x}; {} seen again in re-runs; {} undone by a rollback "
        "while queued; {} still queued now; {} never seen delivered or gone; requests of other "
        "kinds: {} sightings (kinds, hex: {}); ipSwitch source values seen: {}{}; manager "
        "+0x98 values seen: {}; {} lines dropped by the cap; {} reads not tracked (over {})",
        when, p.passes[0][0], p.passes[0][1], p.passes[0][2], p.passes[1][0], p.passes[1][1],
        p.passes[1][2], p.tops, p.reads.size(), rerun_first, note, bit80,
        cover[static_cast<std::size_t>(ProbeCover::Inside)],
        cover[static_cast<std::size_t>(ProbeCover::Partly)],
        cover[static_cast<std::size_t>(ProbeCover::Outside)],
        cover[static_cast<std::size_t>(ProbeCover::Unknown)], cancelled, held, done_not_ready,
        both, p.same_crc, p.reads.empty() ? 0 : smallest, largest, p.reseen, p.undone, queued_now,
        never_ended, p.other_kind_sightings, values(p.other_kinds, 1), values(p.sources, 8),
        fmt::format("{}{}", p.sources_more ? " (and more: only the first 16 are kept)" : "",
                    p.source_unreadable ? " (and not readable at times)" : ""),
        values(p.manager_bytes, 2),
        p.dropped_lines, p.untracked, PROBE_READS_MOST);
  }
  p = IoProbe{};
}

// ---------------------------------------------------------------------------------------------
// RunReplayIoWait (humboldt123 decomp: gf/gf_file_io_manager.cpp setSyncMode / callback,
// gf_file_io_request.h, ut_queue.h, ip/ip_replay.cpp)

namespace
{
// The request constants, HeldForReplay and EachFileRequest moved up, unchanged, to the RunIoWait
// section (2026-12-23): the read hold uses them too.
IoWait s_replay_io;
u32 s_replay_released_now = 0;
ReplayIoWaitStats s_replay_stats;
bool s_replay_gave_up = false;
// The wait in progress is the loop-top wait of before (update and retrace in turn), not only the
// retrace-only wait for a held read. With no such read it is true whenever s_replay_io.active is.
bool s_replay_old_wait = false;

// gfFileIOManager's list of notes the replay player played before their read was asked for
// (0x80022E10 stores them; update lets the read go when it comes and removes the note).
constexpr u32 MANAGER_STORED_COUNT = 0x16;  // u16
constexpr u32 MANAGER_STORED_CRC = 0x1A;    // u16 of entry 0; entries are 4 bytes
constexpr u32 MANAGER_STORED_MOST = 32;
constexpr std::size_t REPLAY_MET_MOST = 32;
constexpr u32 REPLAY_FINISH_LINES_MOST = 20;
constexpr u32 REPLAY_WARNING_LINES_MOST = 10;
constexpr std::size_t REPLAY_ASKED_MOST = 64;
// A record is 45 bytes at most and a pass plays two at most: a longer step of the cursor is a
// seek that loaded a state.
constexpr u32 REPLAY_KEY_JUMP = 512;

// A held read that the note of a record met while it was queued (no stored note of its crc16).
struct ReplayMet
{
  u32 request = 0;
  u16 crc = 0;
  int record = 0;
  // The file was made under the loop-top wait and the read was asked for in play with no note
  // stored for it: the recording's game got this read inside a step (the read hold).
  bool hold_style = false;
};

// A queued held read, as it was at the first loop top that saw it (the one after the step that
// asked for it).
struct ReplayAsked
{
  u32 request = 0;
  u16 crc = 0;
  // Seen first in play (where the live hold is armed), held, not released, with no stored note
  // of its crc16: the shape of a read the live hold took. Such a read stays the hold's after
  // game set or a quit (the hold lets it go inside the next step, HOLD_DUE_END).
  bool hold_shape = false;
};

// A note in the game's stored list, with the record key of the loop top that first saw it there
// (0: it was there at a look that could not tell, the first one or the one after a seek).
struct ReplayStored
{
  u16 crc = 0;
  u32 key = 0;
};

// What the file being played has shown. Host state for the choice between two ways to wait at
// the loop top; everything it is built from is read from guest memory and the record at the
// cursor.
struct ReplayNotes
{
  bool wait_style = false;
  int wait_style_record = 0;
  u32 wait_style_game_frame = 0;
  std::vector<ReplayMet> met;
  std::vector<ReplayAsked> asked;
  std::vector<ReplayStored> stored_seen;
  bool stored_valid = false;  // stored_seen is the list of the loop top before this one
  bool in_play = false;       // at the last look
  u32 last_key = 0, counted_key = 0, gave_up_key = 0;
  u32 wait_finish_steps = 0, wait_finish_reads = 0;
  int wait_finish_record = 0;
  bool wait_counted = false;
  u32 early_lines = 0, unheld_lines = 0, finish_lines = 0;
};
ReplayNotes s_replay_notes;

bool ReplayReadDone(const HoldQueued& q)
{
  return q.in_done && (q.flags & REQUEST_DONE) != 0;
}

// Cancelled or made ready by the game: its own update removes it, no note is needed.
bool ReplayReadLeaving(const HoldQueued& q)
{
  return (q.flags & REQUEST_CANCEL_BITS) != 0 || ((q.word >> 12) & 0xFF) != 0;
}

const ReplayMet* FindReplayMet(u32 request)
{
  for (const ReplayMet& met : s_replay_notes.met)
  {
    if (met.request == request)
      return &met;
  }
  return nullptr;
}

const ReplayAsked* FindReplayAsked(u32 request)
{
  for (const ReplayAsked& asked : s_replay_notes.asked)
  {
    if (asked.request == request)
      return &asked;
  }
  return nullptr;
}

// Looks at the notes of the record at the cursor against the queued reads. Returns how many held
// reads have to be physically read before that record is played (0: wait as before). Writes
// nothing to the game.
u32 LookAtReplayNotes(const Memory::MemoryManager& memory, const GuestRead& g,
                      const std::vector<HoldQueued>& reads, const std::vector<u16>& releases,
                      u32 record_key, int record, bool read_first)
{
  ReplayNotes& rn = s_replay_notes;
  std::vector<u16> stored;
  if (const u32 manager = Word(g, FILE_IO_MANAGER_PTR); IsMemAddr(manager, 0xA0))
  {
    const u8* const count_at = g.Ptr(manager + MANAGER_STORED_COUNT, 2);
    const u32 count = count_at ? std::min<u32>(Common::swap16(count_at), MANAGER_STORED_MOST) : 0;
    for (u32 i = 0; i < count; ++i)
    {
      if (const u8* const at = g.Ptr(manager + MANAGER_STORED_CRC + 4 * i, 2))
        stored.push_back(Common::swap16(at));
    }
  }
  const auto is_stored = [&stored](u16 crc) {
    return std::find(stored.begin(), stored.end(), crc) != stored.end();
  };
  // A seek back plays earlier records again: what was noted for later ones no longer holds.
  if (record_key != 0)
  {
    if (record_key < rn.last_key)
    {
      rn.met.clear();
      rn.gave_up_key = 0;
      rn.counted_key = 0;
      rn.asked.clear();
      rn.stored_valid = false;
    }
    else if (rn.last_key != 0 && record_key - rn.last_key > REPLAY_KEY_JUMP)
    {
      // A seek ahead that loaded a state: the queue and the stored notes are another moment's.
      rn.asked.clear();
      rn.stored_valid = false;
    }
    rn.last_key = record_key;
  }
  const MatchEndSignals m = ReadMatchEnd(memory);
  // Where the live hold is armed (HoldArmed): a recording's reads asked for outside it were given
  // to its game by the game itself or at the loop top, never by the hold.
  const bool in_play = m.in_fight_scene && m.game_frame >= COUNTDOWN_LOADS_DONE && !m.game_set &&
                       !m.quit;
  rn.in_play = in_play;
  // The stored notes that are new since the loop top before this one. A note that has lain in
  // the list longer (its read was cancelled and taken away before the note was played, say) is
  // not the sign looked for below.
  std::vector<u16> fresh;
  {
    std::vector<ReplayStored> seen;
    for (const u16 crc : stored)
    {
      if (std::any_of(seen.begin(), seen.end(),
                      [crc](const ReplayStored& s) { return s.crc == crc; }))
      {
        continue;
      }
      const auto old = std::find_if(rn.stored_seen.begin(), rn.stored_seen.end(),
                                    [crc](const ReplayStored& s) { return s.crc == crc; });
      if (old != rn.stored_seen.end())
      {
        seen.push_back(*old);
      }
      else
      {
        seen.push_back({crc, rn.stored_valid ? record_key : 0});
        if (rn.stored_valid)
          fresh.push_back(crc);
      }
    }
    rn.stored_seen = std::move(seen);
    rn.stored_valid = true;
  }
  // New at this loop top, or first seen at an earlier loop top before the same record (the step
  // that played the note stalled before its logic ran, and the step after it asked for the read).
  const auto is_fresh = [&rn, &fresh, record_key](u16 crc) {
    if (std::find(fresh.begin(), fresh.end(), crc) != fresh.end())
      return true;
    for (const ReplayStored& s : rn.stored_seen)
    {
      if (s.crc == crc)
        return record_key != 0 && s.key == record_key;
    }
    return false;
  };
  // A held read whose note the game has just stored was asked for after its note was played, in
  // the same pass: only a recording made under the loop-top wait has that (the live game was
  // given the file before the step after the request, so its note is on the record of the
  // request's own step). Brawl's own recordings write a note at least one step after the request.
  if (!rn.wait_style)
  {
    for (const HoldQueued& q : reads)
    {
      if ((q.flags & REQUEST_HELD) == 0 || (q.flags & REQUEST_RELEASED) != 0 ||
          !is_stored(q.crc) || !is_fresh(q.crc))
      {
        continue;
      }
      rn.wait_style = true;
      rn.wait_style_record = record;
      rn.wait_style_game_frame = m.game_frame;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay playback: disc read wait: this recording was made under the "
                     "loop-top wait (read crc16 {:04x} was asked for after its note, before "
                     "record {}, game frame {}): a held read is read to the end before the "
                     "record that carries its note",
                     q.crc, record, m.game_frame);
      break;
    }
  }
  // A mark lasts while its request is queued as the same held read.
  std::erase_if(rn.met, [&reads](const ReplayMet& met) {
    for (const HoldQueued& q : reads)
    {
      if (q.request == met.request)
      {
        return q.crc != met.crc || (q.flags & REQUEST_HELD) == 0 || ReplayReadLeaving(q);
      }
    }
    return true;
  });
  // How each queued held read stood when it was first seen. Decided there and not when its note
  // comes: the live hold takes a read by where it was asked for, and lets it go inside a step
  // also after game set or a quit.
  std::erase_if(rn.asked, [&reads](const ReplayAsked& asked) {
    for (const HoldQueued& q : reads)
    {
      if (q.request == asked.request)
        return q.crc != asked.crc || (q.flags & REQUEST_HELD) == 0;
    }
    return true;
  });
  for (const HoldQueued& q : reads)
  {
    if ((q.flags & REQUEST_HELD) == 0 || FindReplayAsked(q.request))
      continue;
    if (rn.asked.size() >= REPLAY_ASKED_MOST)
      break;  // not listed: taken as not the hold's, the wait of before
    rn.asked.push_back({q.request, q.crc,
                        in_play && (q.flags & REQUEST_RELEASED) == 0 && !ReplayReadLeaving(q) &&
                            !is_stored(q.crc)});
  }
  if (record_key == 0)
    return 0;
  const bool first_look = record_key != rn.counted_key;
  std::vector<u32> finish;
  for (const u16 crc : releases)
  {
    // The game's own search (0x80022E10): the first held read of this crc16, pending queue then
    // done queue.
    const HoldQueued* x = nullptr;
    for (const HoldQueued& q : reads)
    {
      if ((q.flags & REQUEST_HELD) != 0 && q.crc == crc)
      {
        x = &q;
        break;
      }
    }
    if (!x)
    {
      // The game will store the note for a read asked for later.
      s_replay_stats.notes_early += first_look ? 1 : 0;
      continue;
    }
    if ((x->flags & REQUEST_RELEASED) != 0 || ReplayReadLeaving(*x))
      continue;
    if (is_stored(crc))
    {
      // The read waits for its own stored note, which the step's update takes first.
      s_replay_stats.notes_stored_first += first_look ? 1 : 0;
      continue;
    }
    if ((x->word & REQUEST_NOTE_BIT) == 0 || (x->word & REQUEST_NO_SYNC_BIT) != 0)
      continue;
    // This record's note lets this read go.
    const bool done = ReplayReadDone(*x);
    const ReplayAsked* const asked = FindReplayAsked(x->request);
    const bool hold_style = rn.wait_style && asked && asked->hold_shape;
    if (!FindReplayMet(x->request))
    {
      const bool room = rn.met.size() < REPLAY_MET_MOST;
      if (room)
        rn.met.push_back({x->request, x->crc, record, hold_style});
      if (room || first_look)
      {
        ++s_replay_stats.notes_met;
        s_replay_stats.met_not_read += done ? 0 : 1;
      }
    }
    if (!done && hold_style && read_first && record_key != rn.gave_up_key &&
        std::find(finish.begin(), finish.end(), x->request) == finish.end())
    {
      finish.push_back(x->request);
    }
  }
  rn.counted_key = record_key;
  return static_cast<u32>(finish.size());
}

// Once per loop-top wait of the old kind: the note-bit reads its update calls are about to give
// to the game, by how their note came. Counts and log lines only.
void CountLoopTopReads(const std::vector<HoldQueued>& reads, int record)
{
  ReplayNotes& rn = s_replay_notes;
  for (const HoldQueued& q : reads)
  {
    if ((q.word & REQUEST_NOTE_BIT) == 0 || (q.word & REQUEST_NO_SYNC_BIT) != 0 ||
        ReplayReadLeaving(q))
    {
      continue;
    }
    if ((q.flags & REQUEST_HELD) == 0)
    {
      // Outside play (before game frame 120, after game set or a quit, outside the fight) a read
      // asked for while the game was not holding reads is nothing new: counted, no warning.
      if (!rn.in_play)
      {
        ++s_replay_stats.top_unheld_out;
        continue;
      }
      ++s_replay_stats.top_unheld;
      if (rn.unheld_lines++ < REPLAY_WARNING_LINES_MOST)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay playback: disc read wait: WARNING: read crc16 {:04x} (request "
                       "{:08x}) that leaves a note is given to the game at the loop top with no "
                       "note played (before record {})",
                       q.crc, q.request, record);
      }
      continue;
    }
    if ((q.flags & REQUEST_RELEASED) == 0)
      continue;  // still held: this wait does not give it
    const ReplayMet* const met = FindReplayMet(q.request);
    if (!met)
    {
      ++s_replay_stats.top_after_stored;
    }
    else if (!met->hold_style)
    {
      ++s_replay_stats.top_after_met;
    }
    else
    {
      ++s_replay_stats.top_one_early;
      if (rn.early_lines++ < REPLAY_WARNING_LINES_MOST)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay playback: disc read wait: WARNING: read crc16 {:04x} (request "
                       "{:08x}) is given to the game at the loop top before record {}, but its "
                       "note (record {}) met it while it was queued and not read: the "
                       "recording's game got it inside a step, playback is one step early from "
                       "here",
                       q.crc, q.request, record, met->record);
      }
    }
  }
}
}  // namespace

bool RunReplayIoWait(const Core::CPUThreadGuard& guard, bool playing,
                     const std::vector<u16>& releases, u32 record_key, int record)
{
  auto& system = guard.GetSystem();
  const GuestRead g(system.GetMemory());
  auto& ppc = system.GetPPCState();
  IoWait& io = s_replay_io;
  // Letting a held read go before its record is OFF by default: run 2159 (2026-12-21) showed it
  // makes replays recorded without the wait drift (4 of 5), and replays recorded with the wait
  // do not need it (Brawl keeps a note that arrives before its read and lets the read go itself).
  static const bool s_release = Orca::GetEnv("ORCA_REPLAY_IO_RELEASE") == "1";
  if (s_release && playing && !io.active && !releases.empty())
  {
    std::vector<bool> found(releases.size(), false);
    EachFileRequest(g, [&](u32 request) {
      const u8* const flags = g.Ptr(request + REQUEST_FLAGS, 1);
      const u8* const crc = g.Ptr(request + REQUEST_CRC16, 2);
      if (!flags || !crc || !HeldForReplay(g, request))
        return;
      const u16 value = static_cast<u16>(crc[0] << 8 | crc[1]);
      for (std::size_t i = 0; i < releases.size(); ++i)
      {
        if (releases[i] == value && !found[i])
        {
          found[i] = true;
          // What gfFileIOManager::setSyncMode(false) does to a held read.
          *const_cast<u8*>(flags) = static_cast<u8>(*flags & ~REQUEST_HELD);
          ++s_replay_released_now;
          ++s_replay_stats.released;
          break;
        }
      }
    });
    for (const bool hit : found)
      s_replay_stats.notes_without_read += hit ? 0 : 1;
  }
  // A recording made with the read hold (2026-12-23): held reads the coming record's note will
  // let go, still to be physically read (GameplayRegion.h). Test switch: ORCA_REPLAY_READ_FIRST=0
  // leaves them to the pass, as before, and keeps the counting.
  static const bool s_read_first = Orca::GetEnv("ORCA_REPLAY_READ_FIRST") != "0";
  ReplayNotes& rn = s_replay_notes;
  std::vector<HoldQueued> reads;
  u32 finish = 0;
  if (playing)
  {
    static bool s_off_logged = false;
    if (!s_read_first && !std::exchange(s_off_logged, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay playback: disc read wait: reading a held read to the end "
                               "before its note is OFF (ORCA_REPLAY_READ_FIRST=0): counters only");
    }
    reads = CollectHoldReads(g);
    finish = LookAtReplayNotes(system.GetMemory(), g, reads, releases, record_key, record,
                               s_read_first);
  }
  else
  {
    // No look at this loop top: the next one cannot tell which stored notes are new.
    rn.stored_valid = false;
  }
  u32 pending = 0;
  if (playing)
  {
    EachFileRequest(g, [&](u32 request) {
      if (!HeldForReplay(g, request))
        ++pending;
    });
  }
  // After a timed-out wait, no new wait until the queue has been seen empty once.
  bool& s_gave_up = s_replay_gave_up;
  if (pending == 0)
    s_gave_up = false;
  const bool old_wait = pending != 0 && (s_replay_old_wait || !s_gave_up);
  if ((old_wait || finish != 0) && io.retraces < IO_WAIT_MAX)
  {
    if (!io.active)
    {
      io.saved = LoopTop::SaveGuestRegs(ppc);
      io.active = true;
      io.update_next = true;
      io.retraces = 0;
      io.started = std::chrono::steady_clock::now();
      ++s_replay_stats.waits;
      rn.wait_finish_steps = 0;
      rn.wait_finish_reads = 0;
      rn.wait_counted = false;
    }
    if (old_wait)
    {
      s_replay_old_wait = true;
      if (!std::exchange(rn.wait_counted, true))
        CountLoopTopReads(reads, record);
      if (io.update_next)
      {
        LoopTop::CallFromLoopTop(ppc, FILE_IO_UPDATE, {Word(g, FILE_IO_MANAGER_PTR)});
      }
      else
      {
        LoopTop::CallFromLoopTop(ppc, VI_WAIT_FOR_RETRACE, {});
        ++io.retraces;
        ++s_replay_stats.retraces;
      }
      io.update_next = !io.update_next;
    }
    else
    {
      // Only held reads to finish: time for the loader thread, and no update call. Update skips
      // a held, unreleased read, and at a loop top where nothing was called before it could let
      // go a read that has a stored note.
      LoopTop::CallFromLoopTop(ppc, VI_WAIT_FOR_RETRACE, {});
      ++io.retraces;
      ++s_replay_stats.retraces;
      ++s_replay_stats.finish_retraces;
      ++rn.wait_finish_steps;
      rn.wait_finish_reads = std::max(rn.wait_finish_reads, finish);
      rn.wait_finish_record = record;
    }
    return true;
  }
  if (io.active)
  {
    // A wait for held reads only that ran out is not the old wait's timeout: the read is let go
    // by the coming record and the old wait must be free to take it at the next loop top. The
    // same when the wait began as the old wait, that part ended (nothing pending any more) and
    // only the held reads used up the rest. A wait with no retrace for held reads is judged as
    // before, by the retraces alone.
    const bool timed_out = s_replay_old_wait && io.retraces >= IO_WAIT_MAX &&
                           (rn.wait_finish_steps == 0 || pending != 0);
    if (s_replay_old_wait)
    {
      s_replay_stats.timeouts += timed_out ? 1 : 0;
      s_gave_up = timed_out;
    }
    LoopTop::RestoreGuestRegs(ppc, io.saved);
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - io.started)
                          .count();
    if (rn.wait_finish_steps != 0)
    {
      if (finish != 0)
      {
        ++s_replay_stats.finish_timeouts;
        rn.gave_up_key = record_key;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay playback: disc read wait: WARNING: {} read(s) still not read "
                       "after {} retraces before record {} that lets them go; going on, they "
                       "will be given at the loop top",
                       finish, io.retraces, record);
      }
      else if (playing)
      {
        ++s_replay_stats.finish_waits;
        s_replay_stats.finish_reads += rn.wait_finish_reads;
        if (rn.finish_lines++ < REPLAY_FINISH_LINES_MOST)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Replay playback: disc read wait: {} read(s) read to the end before "
                         "record {} that carries their note; waited {} retraces ({:.0f} ms)",
                         rn.wait_finish_reads, rn.wait_finish_record, rn.wait_finish_steps, ms);
        }
      }
    }
    if (s_replay_released_now != 0 || io.retraces >= 10 || timed_out)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay playback: disc read wait: {} held read(s) let go for the coming "
                     "record; waited {} retraces ({:.0f} ms){}",
                     s_replay_released_now, io.retraces, ms,
                     timed_out ? "; WARNING: still busy, going on" : "");
    }
    io.active = false;
    io.retraces = 0;
    s_replay_old_wait = false;
  }
  else if (s_replay_released_now != 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay playback: disc read wait: {} held read(s) let go for the coming record; "
                   "nothing left to wait for",
                   s_replay_released_now);
  }
  s_replay_released_now = 0;
  return false;
}

// Spectating: hold the game at the loop top while the live source has no record to play.
IoWait s_replay_hold;

bool ReplayIoWaitActive()
{
  return s_replay_io.active;
}

bool RunReplayHold(const Core::CPUThreadGuard& guard, bool hold)
{
  auto& ppc = guard.GetSystem().GetPPCState();
  IoWait& h = s_replay_hold;
  if (hold)
  {
    if (!h.active)
    {
      h.saved = LoopTop::SaveGuestRegs(ppc);
      h.active = true;
    }
    LoopTop::CallFromLoopTop(ppc, VI_WAIT_FOR_RETRACE, {});
    return true;
  }
  if (h.active)
  {
    LoopTop::RestoreGuestRegs(ppc, h.saved);
    h.active = false;
  }
  return false;
}

void ResetReplayIoWait()
{
  s_replay_hold = IoWait{};
  s_replay_io = IoWait{};
  s_replay_released_now = 0;
  s_replay_gave_up = false;
  s_replay_old_wait = false;
  s_replay_stats = {};
  s_replay_notes = {};
}

void ResetReplayIoNotes()
{
  s_replay_notes = {};
}

ReplayIoWaitStats TakeReplayIoWaitStats()
{
  ReplayIoWaitStats stats = std::exchange(s_replay_stats, {});
  // What the file showed stays (playback may go on after a report); only the counts start again.
  stats.wait_style = s_replay_notes.wait_style;
  stats.wait_style_record = s_replay_notes.wait_style_record;
  stats.wait_style_game_frame = s_replay_notes.wait_style_game_frame;
  return stats;
}

// ---------------------------------------------------------------------------------------------
// Sound rollback (port guide, "Sound: rolling back the sound engine")

namespace
{
// The sound engine's static data, from the humboldt123 decomp's splits and symbols (RSBE01_02).
constexpr StaticRange SOUND_ADD[] = {
    // sndSystem's .bss: AX's voice memory, 32 voices (the DSP's PB copies, then the AXVPBs from
    // 0x8049AF00: the voice map's AXVPB indices 25-31 sit at 0x8049D228-0x8049DA98).
    {0x80497F00, 0x5D00, "AX voice memory"},
    // nw4r snd .bss: AxManager, AxVoiceManager, ChannelManager, the SoundSystem's pools and its
    // task thread, the SoundThread, TaskManager, VoiceManager (0x804C1A80's zero buffer left out).
    {0x804C1B80, 0x804DD120 - 0x804C1B80, "nw4r snd"},
    {0x804E4850, 0x110, "AX voice stacks (AXAlloc)"},
    {0x804E8A80, 0x2A00 + 0x1980, "MIX channels and remote channels"},
    {0x805A0560, 0xD0, "nw4r snd .sbss"},
    {0x805A0A28, 0x8, "AXAlloc .sbss"},
    {0x805A0B60, 0x18, "MIX .sbss"},
};

// Inside those ranges' granules but not sound state a rollback may rewind: hardware hand-offs
// (AI, the DSP task, the AX output, command list and aux buffers stay out: the DSP and the audio
// DMA go on in real time), the Wii Remote speakers (asynchronous WPAD), the music stream's load
// buffer, and neighbours of the .sbss ranges.
constexpr StaticRange SOUND_EXCLUDE[] = {
    {0x804C1D00, 0x2D8, "nw4r RemoteSpeakerManager"},
    {0x804D9060, 0x4020, "nw4r StrmPlayer load buffer"},
    {0x805A0540, 0x20, "g3d .sbss beside nw4r snd's"},
    {0x805A0630, 0x10, "OS .sbss beside nw4r snd's"},
    {0x805A0A00, 0x28, "AI and AX .sbss"},
    {0x805A0A30, 0x10, "AXAux .sbss"},
    {0x805A0B40, 0x20, "AXProf .sbss"},
    {0x805A0B78, 0x8, "DSP .sbss"},
};

constexpr u32 SS_STRM_BUFFER = 0x6F8, STRM_BUFFER_SIZE = 0xE6000;  // sndSystem (snd_system.h)
constexpr u32 SS_REMOTE_STATE = 0xB9C, REMOTE_STATE_SIZE = 0x10;
// m_reverb[2] (FxReverbHi, 0x190 each) and m_delay[2] (FxDelay, 0x88 each), then
// m_reverbBuffer[2] and m_delayBuffer[2] (snd_system.h).
constexpr u32 SS_EFFECTS = 0x728, SS_EFFECTS_SIZE = 0xB58 - 0x728;
constexpr u32 SS_EFFECT_BUFFERS = 0xB58;
constexpr u32 FRM_HEAP_SIGNATURE = 0x46524D48;  // 'FRMH'
constexpr u32 FRM_HEAP_END = 0x1C;              // MEMiHeapHead heapEnd
constexpr u32 MOST_EFFECT_BUFFER = 0x100000;
constexpr u32 OS_THREAD_SIZE = 0x318, TH_STACK_BASE = 0x304, TH_STACK_END = 0x308;
constexpr u32 TH_ACTIVE_NEXT = 0x2FC;
constexpr u32 ST_THREAD_QUEUE = 0x318, ST_QUEUES_END = 0x350;  // SoundThread: queues and messages

void SortMerge(Resolved& r)
{
  std::sort(r.ranges.begin(), r.ranges.end(),
            [](const Range& a, const Range& b) { return a.address < b.address; });
  std::vector<Range> merged;
  for (Range& range : r.ranges)
  {
    if (range.size == 0)
      continue;
    if (!merged.empty() && u64{merged.back().address} + merged.back().size >= range.address)
    {
      const u64 end = std::max<u64>(u64{merged.back().address} + merged.back().size,
                                    u64{range.address} + range.size);
      merged.back().size = static_cast<u32>(end - merged.back().address);
      continue;
    }
    merged.push_back(std::move(range));
  }
  r.ranges = std::move(merged);
  r.bytes = 0;
  for (const Range& range : r.ranges)
    r.bytes += range.size;
}
}  // namespace

namespace
{
u32 Physical(u32 address)
{
  return address & 0x1FFFFFFF;
}

// Every byte of [address, address + size) in the set (a partly kept granule by its keep bits).
bool FullyInSet(const Mask& mask, u32 address, u32 size)
{
  for (u32 i = 0; i < size; ++i)
  {
    const u32 p = Physical(address + i);
    if (!((mask.Keep(p) >> (p & (Mask::GRANULE - 1))) & 1))
      return false;
  }
  return true;
}

bool AnyByteInSet(const Mask& mask, u32 address, u32 size)
{
  for (u32 i = 0; i < size; ++i)
  {
    const u32 p = Physical(address + i);
    if ((mask.Keep(p) >> (p & (Mask::GRANULE - 1))) & 1)
      return true;
  }
  return false;
}
}  // namespace

u64 BytesInSet(const Mask& mask, u32 address, u32 size)
{
  u64 bytes = 0;
  for (u32 i = 0; i < size; ++i)
  {
    const u32 p = Physical(address + i);
    bytes += (mask.Keep(p) >> (p & (Mask::GRANULE - 1))) & 1;
  }
  return bytes;
}

namespace
{

constexpr u32 TH_MUTEX = 0x2F0, TH_OWNED_MUTEXES = 0x2F4;  // OSThread
constexpr u32 MX_THREAD = 0x8, MX_COUNT = 0xC, MX_NEXT = 0x10, MX_SIZE = 0x18;  // OSMutex
constexpr u32 ST_MUTEX = 0x354;  // SoundThread mMutex
}  // namespace

std::vector<ThreadWait> ReadThreadWaits(const Memory::MemoryManager& memory)
{
  constexpr u32 OS_ACTIVE_THREADS_HEAD = 0x800000DC;
  const GuestRead g(memory);
  std::vector<ThreadWait> out;
  for (auto t = g.Ptr32(OS_ACTIVE_THREADS_HEAD); t && out.size() < 64;
       t = g.Ptr32(*t + TH_ACTIVE_NEXT))
  {
    ThreadWait w;
    w.thread = *t;
    if (const u8* s = g.Ptr(*t + TH_STATE, 2))
      w.state = static_cast<u16>((s[0] << 8) | s[1]);
    w.queue = g.U32(*t + TH_QUEUE).value_or(0);
    w.pc = g.U32(*t + TH_SRR0).value_or(0);
    out.push_back(w);
  }
  return out;
}

std::string CheckLocks(const Memory::MemoryManager& memory, const Mask& mask)
{
  constexpr u32 OS_ACTIVE_THREADS_HEAD = 0x800000DC;
  const GuestRead g(memory);
  std::string out;
  const auto add = [&out](std::string text) {
    out += (out.empty() ? "" : "; ") + text;
  };
  u32 threads = 0;
  for (auto t = g.Ptr32(OS_ACTIVE_THREADS_HEAD); t && ++threads <= 64;
       t = g.Ptr32(*t + TH_ACTIVE_NEXT))
  {
    // A mutex the thread holds, or waits for, whose bytes a load rewinds.
    u32 held = 0;
    for (auto m = g.Ptr32(*t + TH_OWNED_MUTEXES); m && held < 16; m = g.Ptr32(*m + MX_NEXT))
    {
      ++held;
      if (AnyByteInSet(mask, *m, MX_SIZE))
        add(fmt::format("thread {:08x} holds mutex {:08x} in the set", *t, *m));
    }
    if (const auto waits = g.Ptr32(*t + TH_MUTEX); waits && AnyByteInSet(mask, *waits, MX_SIZE))
      add(fmt::format("thread {:08x} waits for mutex {:08x} in the set", *t, *waits));
  }
  if (s_sound_thread != 0)
  {
    const u32 owner = g.U32(s_sound_thread + ST_MUTEX + MX_THREAD).value_or(0);
    const u32 count = g.U32(s_sound_thread + ST_MUTEX + MX_COUNT).value_or(0);
    if (owner != 0 || count != 0)
      add(fmt::format("SoundThread mutex held after the load (owner {:08x}, count {})", owner,
                      count));
  }
  return out;
}

Coverage CheckSoundCoverage(const Memory::MemoryManager& memory, const Mask& mask)
{
  const GuestRead g(memory);
  u32 voices = 0, voice_out = 0, vpb_out = 0, players = 0, player_out = 0;
  std::vector<std::string> outside;
  const auto note = [&outside](std::string text) {
    if (outside.size() < 8)
      outside.push_back(std::move(text));
  };
  if (const u32 avm = FindSingleton(g, AX_VOICE_MANAGER_GET_INSTANCE,
                                    AX_VOICE_MANAGER_GET_INSTANCE_WORDS, &s_ax_voice_manager,
                                    LooksLikeAxVoiceManager))
  {
    for (const u32 node : ListNodes(g, avm, AVM_MOST_VOICES))
    {
      ++voices;
      const u32 voice = node - AXV_NODE;
      if (!FullyInSet(mask, voice, AXV_NODE + 0xC))
      {
        ++voice_out;
        note(fmt::format("AxVoice {:08x}", voice));
      }
      if (const auto vpb = g.Ptr32(voice); vpb && !FullyInSet(mask, *vpb, 0x168))
      {
        ++vpb_out;
        note(fmt::format("AXVPB {:08x}", *vpb));
      }
    }
  }
  else
  {
    note("AxVoiceManager not found");
  }
  std::string queue = "SoundThread not found";
  if (const u32 st = FindSingleton(g, SOUND_THREAD_GET_INSTANCE, SOUND_THREAD_GET_INSTANCE_WORDS,
                                   &s_sound_thread, LooksLikeSoundThread))
  {
    for (const u32 node : ListNodes(g, st + ST_PLAYER_CALLBACKS, 64))
    {
      ++players;
      if (!FullyInSet(mask, node, 0xC))
      {
        ++player_out;
        note(fmt::format("player callback {:08x}", node));
      }
    }
    queue = AnyByteInSet(mask, st + ST_MSG_QUEUE, ST_MSG_BUFFER + ST_MSG_CAPACITY * 4 -
                                                     ST_MSG_QUEUE) ?
                "IN the set (wrong)" :
                "left out";
  }
  Coverage out;
  out.voices = voices;
  out.outside = voice_out + vpb_out + player_out + (queue == "left out" ? 0 : 1);
  out.text = fmt::format(
      "{} active voices ({} AxVoice and {} AXVPB outside the set), {} players ({} outside), "
      "SoundThread message queue {}{}",
      voices, voice_out, vpb_out, players, player_out, queue,
      outside.empty() ? "" : fmt::format("; outside: {}", fmt::join(outside, ", ")));
  return out;
}

std::string AddSoundEngine(const Memory::MemoryManager& memory, Resolved& resolved,
                           std::vector<Range>* sound_ranges, std::vector<Range>* effect_ranges)
{
  const GuestRead g(memory);
  std::vector<Range> sound;
  std::vector<std::string> missing;
  for (const StaticRange& r : SOUND_ADD)
    sound.push_back({r.address, r.size, r.label});
  const std::vector<HeapInfo> heaps = ReadHeapTable(g);
  const auto heap = std::find_if(heaps.begin(), heaps.end(),
                                 [](const HeapInfo& h) { return h.name == "Sound"; });
  if (heap != heaps.end())
    sound.push_back({heap->start, heap->end - heap->start, "Sound heap"});
  else
    missing.push_back("Sound heap");

  // Byte-exact excludes, kept only where they meet the sound ranges (the rest of the set keeps its
  // own rules).
  std::vector<Range> holes;
  u64 effect_bytes = 0;
  u32 effect_buffers = 0;
  for (const StaticRange& r : SOUND_EXCLUDE)
    holes.push_back({r.address, r.size, r.label});
  const auto sys = g.Ptr32(SND_SYSTEM_PTR);
  if (sys)
  {
    if (const auto strm = g.Ptr32(*sys + SS_STRM_BUFFER))
      holes.push_back({*strm, STRM_BUFFER_SIZE, "sndSystem stream buffer"});
    else
      missing.push_back("stream buffer");
    holes.push_back({*sys + SS_REMOTE_STATE, REMOTE_STATE_SIZE, "sndSystem remote speaker state"});
    // The effects (run 215035: with the voices aligned, most clicks left came with neither an
    // audio-frame mismatch nor a changed sound). The game runs reverb and delay on the CPU once
    // per audio frame, apart from the voice passes the alignment skips or adds, so a rewound
    // effect tail comes back out of step. Left out, the tail keeps flowing: m_reverb[2] and
    // m_delay[2] (their AXFX state) and the four work buffers, each a frame heap made by
    // AssignWorkBuffer (MEMiHeapHead 'FRMH' at its start, heapEnd at +0x1C).
    holes.push_back({*sys + SS_EFFECTS, SS_EFFECTS_SIZE, "sndSystem reverb and delay state"});
    if (effect_ranges)
      effect_ranges->push_back(holes.back());
    for (u32 i = 0; i < 4; ++i)
    {
      const auto buffer = g.Ptr32(*sys + SS_EFFECT_BUFFERS + 4 * i);
      const u32 signature = buffer ? g.U32(*buffer).value_or(0) : 0;
      const u32 heap_end = buffer ? g.U32(*buffer + FRM_HEAP_END).value_or(0) : 0;
      if (buffer && signature == FRM_HEAP_SIGNATURE && heap_end > *buffer &&
          heap_end - *buffer <= MOST_EFFECT_BUFFER && IsMemAddr(*buffer, heap_end - *buffer))
      {
        holes.push_back({*buffer, heap_end - *buffer,
                         fmt::format("{} work buffer {}", i < 2 ? "reverb" : "delay", i % 2)});
        effect_bytes += heap_end - *buffer;
        ++effect_buffers;
        if (effect_ranges)
          effect_ranges->push_back(holes.back());
      }
      else
      {
        missing.push_back(fmt::format("{} work buffer {} (pointer {:08x}, signature {:08x})",
                                      i < 2 ? "reverb" : "delay", i % 2, buffer.value_or(0),
                                      signature));
      }
    }
  }
  else
  {
    missing.push_back("g_sndSystem");
  }
  // Every thread but the running one is blocked at the loop top (CheckThreadsAtLoopTop): its
  // OSThread, its stack and the queue it waits on hold where it waits, not sound state. Rewinding
  // them under a thread that waits there now would corrupt it.
  constexpr u32 OS_ACTIVE_THREADS_HEAD = 0x800000DC, OS_CURRENT_THREAD = 0x800000E4;
  const u32 current = g.U32(OS_CURRENT_THREAD).value_or(0);
  u32 threads = 0;
  for (auto t = g.Ptr32(OS_ACTIVE_THREADS_HEAD); t && threads < 64;
       t = g.Ptr32(*t + TH_ACTIVE_NEXT))
  {
    ++threads;
    if (*t == current)
      continue;
    holes.push_back({*t, OS_THREAD_SIZE, fmt::format("OSThread {:08x}", *t)});
    const u32 base = g.U32(*t + TH_STACK_BASE).value_or(0);
    const u32 end = g.U32(*t + TH_STACK_END).value_or(0);
    if (base > end && base - end <= 0x100000 && IsMemAddr(end, base - end))
      holes.push_back({end, base - end, fmt::format("stack of {:08x}", *t)});
    if (const auto queue = g.Ptr32(*t + TH_QUEUE))
      holes.push_back({*queue, 8, fmt::format("queue {:08x} waits on", *t)});
  }
  if (const u32 st = FindSingleton(g, SOUND_THREAD_GET_INSTANCE, SOUND_THREAD_GET_INSTANCE_WORDS,
                                   &s_sound_thread, LooksLikeSoundThread))
  {
    holes.push_back({st + ST_THREAD_QUEUE, ST_QUEUES_END - ST_THREAD_QUEUE,
                     "SoundThread queues and messages"});
  }
  else
  {
    missing.push_back("SoundThread");
  }

  u64 excluded = 0;
  u32 exclude_count = 0;
  for (const Range& hole : holes)
  {
    const u64 hole_end = u64{hole.address} + hole.size;
    for (const Range& r : sound)
    {
      // Against the range as the mask takes it: rounded out to whole granules. Run 011403: the
      // holes beside the small .sbss ranges (AXAux's ring counters next to AXAlloc's 8 bytes, AI
      // and AX, AXProf and DSP next to MIX's, g3d and OS next to nw4r's) met only the rounded
      // granule, not the range, so they were dropped and every load turned AX's hand-off ring
      // back a step (the same buffers used twice, one break per rollback).
      constexpr u64 G = Mask::GRANULE;
      const u64 r_lo = u64{r.address} / G * G;
      const u64 r_hi = (u64{r.address} + r.size + G - 1) / G * G;
      const u64 lo = std::max<u64>(hole.address, r_lo);
      const u64 hi = std::min<u64>(hole_end, r_hi);
      if (lo >= hi)
        continue;
      resolved.exclude.push_back({static_cast<u32>(lo), static_cast<u32>(hi - lo), hole.label});
      excluded += hi - lo;
      ++exclude_count;
      // The ring-break fix's check: small pieces kept only because the range was rounded out.
      if (hole.address < u64{r.address} + r.size && hole_end > r.address)
        continue;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Sound engine: carve-out {:08x}+{:x} ({}) kept beside {:08x}+{:x} ({}): "
                     "same 64-byte block",
                     static_cast<u32>(lo), static_cast<u32>(hi - lo), hole.label, r.address, r.size,
                     r.label);
    }
  }
  u64 added = 0;
  for (const Range& r : sound)
    added += r.size;
  if (sound_ranges)
    *sound_ranges = sound;
  for (Range& r : sound)
    resolved.ranges.push_back(std::move(r));
  SortMerge(resolved);
  resolved.name += "+sound";
  for (const std::string& m : missing)
    resolved.notes.push_back(fmt::format("sound rollback: {} not found", m));
  return fmt::format("sound engine added: {:.2f} MiB in {} ranges ({}), {} excluded pieces "
                     "({:.2f} MiB: {} threads' OSThreads, stacks and wait queues, the stream "
                     "buffer, hardware hand-offs, the effects: state and {} of 4 work buffers, "
                     "{:.1f} KiB){}",
                     added / 1048576.0, std::size(SOUND_ADD) + (heap != heaps.end() ? 1 : 0),
                     heap != heaps.end() ?
                         fmt::format("Sound heap {:08x}-{:08x}", heap->start, heap->end) :
                         std::string("no Sound heap"),
                     exclude_count, excluded / 1048576.0, threads - 1, effect_buffers,
                     effect_bytes / 1024.0,
                     missing.empty() ? "" : fmt::format("; MISSING: {}", fmt::join(missing, ", ")));
}
}  // namespace Rollback::Region
