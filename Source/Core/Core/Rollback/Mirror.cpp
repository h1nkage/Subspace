// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Mirror.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <xxh3.h>

#include "Common/Logging/Log.h"
#include "Core/HW/Memmap.h"
#include "Core/Rollback/ChunkChecksum.h"
#include "Core/Rollback/UndoLog.h"
#include "Core/Rollback/WriteMarks.h"
#include "Core/System.h"

namespace Rollback::Mirror
{
namespace
{
constexpr std::size_t UNIT = WriteMarks::PAGE_SIZE;
constexpr u32 MEM2_PHYSICAL = 0x10000000u;
constexpr std::size_t RESERVE_UNITS = 4096;
constexpr std::size_t SPOT_CHECK_SHARE = 256;
constexpr u64 LOGGED_CHANGES_WITHOUT_MARK = 5;

struct Area
{
  u8* alias = nullptr;
  u8* live = nullptr;
  u32 physical_address = 0;
  std::size_t size = 0;
  std::size_t first_unit = 0;
  std::unique_ptr<u8[]> mirror;
};

struct Tracker
{
  std::mutex lock;
  const void* owner = nullptr;
  std::vector<Area> areas;
  std::size_t units = 0;
  std::unique_ptr<UndoLog> log;
  std::vector<u32> candidates;
  std::vector<u8> candidate_marked;
  std::vector<u8> differs;
  std::vector<u32> changed;
  std::vector<u8*> undo;
  std::vector<u32> seen;
  u32 seen_mark = 0;
  std::size_t spot_cursor = 0;
  Cow::Counters counters;
  u64 next_id = 1;
};

Tracker& T()
{
  static Tracker* const tracker = new Tracker;
  return *tracker;
}

std::atomic<bool> s_armed{false};

bool Audit()
{
  static const bool audit = [] {
    const char* env = std::getenv("ORCA_TEST_WRITE_MARK_AUDIT");
    return env && *env == '1';
  }();
  return audit;
}

u64 NanosecondsSince(std::chrono::steady_clock::time_point start)
{
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count());
}

const Area& AreaOf(const Tracker& t, std::size_t unit)
{
  for (std::size_t a = t.areas.size(); a-- > 0;)
  {
    if (unit >= t.areas[a].first_unit)
      return t.areas[a];
  }
  return t.areas.front();
}

u8* AliasOf(const Tracker& t, std::size_t unit)
{
  const Area& area = AreaOf(t, unit);
  return area.alias + (unit - area.first_unit) * UNIT;
}

u8* MirrorOf(const Tracker& t, std::size_t unit)
{
  const Area& area = AreaOf(t, unit);
  return area.mirror.get() + (unit - area.first_unit) * UNIT;
}

u32 PhysicalOf(const Tracker& t, std::size_t unit)
{
  const Area& area = AreaOf(t, unit);
  return area.physical_address + static_cast<u32>((unit - area.first_unit) * UNIT);
}

u32 NextSeen(Tracker& t)
{
  if (++t.seen_mark == 0)
  {
    std::fill(t.seen.begin(), t.seen.end(), 0);
    t.seen_mark = 1;
  }
  return t.seen_mark;
}

template <typename F>
void ForEachMarkedUnit(const Tracker& t, bool clear, F&& f)
{
  u8* const marks = WriteMarks::Table();
  for (const Area& area : t.areas)
  {
    u8* const base = marks + (area.physical_address >> WriteMarks::PAGE_SHIFT);
    const std::size_t count = area.size / UNIT;
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8)
    {
      u64 word;
      std::memcpy(&word, base + i, sizeof(word));
      if (word == 0)
        continue;
      for (std::size_t j = 0; j < 8; ++j)
      {
        if (base[i + j] == 0)
          continue;
        if (clear)
          base[i + j] = 0;
        f(area.first_unit + i + j);
      }
    }
    for (; i < count; ++i)
    {
      if (base[i] == 0)
        continue;
      if (clear)
        base[i] = 0;
      f(area.first_unit + i);
    }
  }
}

void ClearMarks(const Tracker& t)
{
  u8* const marks = WriteMarks::Table();
  for (const Area& area : t.areas)
    std::memset(marks + (area.physical_address >> WriteMarks::PAGE_SHIFT), 0, area.size / UNIT);
}

void ResetLocked(Tracker& t)
{
  s_armed.store(false, std::memory_order_release);
  if (t.log)
    t.next_id = t.log->NextId();
  t.owner = nullptr;
  t.areas.clear();
  t.units = 0;
  t.log.reset();
  t.candidates.clear();
  t.candidate_marked.clear();
  t.differs.clear();
  t.seen.clear();
  t.seen_mark = 0;
  t.spot_cursor = 0;
}
}

bool Requested()
{
#if defined(_M_X86_64)
  static const bool requested = [] {
    const char* env = std::getenv("ORCA_TEST_MIRROR");
    return env && *env == '1';
  }();
  return requested;
#else
  return false;
#endif
}

bool Arm(Core::System& system, const void* owner)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.owner)
    return t.owner == owner;
  auto& memory = system.GetMemory();
  if (!WriteMarks::Table() || memory.HasPageTableMappings() || !memory.LogicalRamMirrorsPhysical())
    return false;
  if (WriteMarks::Shift() != WriteMarks::PAGE_SHIFT)  // TEST unit size: UNIT here is fixed
    return false;
  u8* const mem1 = memory.GetRollbackAlias(false);
  if (!mem1)
    return false;
  t.areas.clear();
  t.areas.push_back(Area{mem1, memory.GetRAM(), 0, memory.GetRamSize(), 0, nullptr});
  if (memory.GetEXRAM())
  {
    u8* const mem2 = memory.GetRollbackAlias(true);
    if (!mem2)
    {
      ResetLocked(t);
      return false;
    }
    t.areas.push_back(Area{mem2, memory.GetEXRAM(), MEM2_PHYSICAL, memory.GetExRamSize(), 0,
                           nullptr});
  }
  t.units = 0;
  for (Area& area : t.areas)
  {
    area.first_unit = t.units;
    t.units += area.size / UNIT;
    area.mirror = std::make_unique<u8[]>(area.size);
    std::memcpy(area.mirror.get(), area.alias, area.size);
  }
  t.log = std::make_unique<UndoLog>(UNIT, t.units, t.next_id);
  t.log->Reserve(RESERVE_UNITS);
  t.seen.assign(t.units, 0);
  t.seen_mark = 0;
  t.spot_cursor = 0;
  t.candidates.reserve(t.units / 8);
  ClearMarks(t);
  t.owner = owner;
  s_armed.store(true, std::memory_order_release);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Rollback: mirror snapshots over {} MB in {}-byte pieces, page compare on {} "
                 "threads{}",
                 t.units * UNIT / (1024 * 1024), UNIT, Cow::HelperThreads() + 1,
                 Audit() ? ", every piece checked" : "");
  return true;
}

void Disarm(const void* owner)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.owner && t.owner == owner)
    ResetLocked(t);
}

bool IsArmed()
{
  return s_armed.load(std::memory_order_acquire);
}

bool IsArmedFor(const void* owner)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.owner && t.owner == owner;
}

u64 Snapshot()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return 0;
  t.log->Reserve(RESERVE_UNITS);
  const auto scan_start = std::chrono::steady_clock::now();
  const bool audit = Audit();
  const u32 mark = NextSeen(t);
  t.candidates.clear();
  t.candidate_marked.clear();
  ForEachMarkedUnit(t, true, [&](std::size_t unit) {
    t.seen[unit] = mark;
    t.candidates.push_back(static_cast<u32>(unit));
    t.candidate_marked.push_back(1);
  });
  const std::size_t marked = t.candidates.size();
  const auto add_unmarked = [&](std::size_t unit) {
    if (t.seen[unit] == mark)
      return;
    t.seen[unit] = mark;
    t.candidates.push_back(static_cast<u32>(unit));
    t.candidate_marked.push_back(0);
  };
  if (audit)
  {
    for (std::size_t unit = 0; unit < t.units; ++unit)
      add_unmarked(unit);
  }
  else
  {
    const std::size_t slice = std::max<std::size_t>(t.units / SPOT_CHECK_SHARE, 1);
    for (std::size_t n = 0; n < slice; ++n)
    {
      add_unmarked(t.spot_cursor);
      t.spot_cursor = (t.spot_cursor + 1) % t.units;
    }
  }
  t.differs.assign(t.candidates.size(), 0);
  const std::function<void(std::size_t, std::size_t)> compare = [&t](std::size_t begin,
                                                                     std::size_t end) {
    for (std::size_t k = begin; k < end; ++k)
    {
      const u32 unit = t.candidates[k];
      t.differs[k] = std::memcmp(AliasOf(t, unit), MirrorOf(t, unit), UNIT) != 0;
    }
  };
  Cow::RunOnHelpers(t.candidates.size(), compare);
  t.counters.save_settle_ns += NanosecondsSince(scan_start);

  const auto copy_start = std::chrono::steady_clock::now();
  t.changed.clear();
  t.undo.clear();
  for (std::size_t k = 0; k < t.candidates.size(); ++k)
  {
    if (!t.candidate_marked[k])
      ++t.counters.hot_pages_spot_checked;
    if (!t.differs[k])
      continue;
    const u32 unit = t.candidates[k];
    if (!t.candidate_marked[k] &&
        ++t.counters.changes_without_mark <= LOGGED_CHANGES_WITHOUT_MARK)
    {
      ERROR_LOG_FMT(ROLLBACK, "Mirror snapshots: guest memory {:08x} changed without a mark",
                    0x80000000u | PhysicalOf(t, unit));
    }
    u8* const undo = t.log->PrepareRecord(unit);
    if (undo)
      ++t.counters.pages_copied;
    t.changed.push_back(unit);
    t.undo.push_back(undo);
    ++t.counters.hot_pages_changed;
  }
  const std::function<void(std::size_t, std::size_t)> copy = [&t](std::size_t begin,
                                                                  std::size_t end) {
    for (std::size_t k = begin; k < end; ++k)
    {
      const u32 unit = t.changed[k];
      u8* const mirror = MirrorOf(t, unit);
      if (u8* const undo = t.undo[k])
        std::memcpy(undo, mirror, UNIT);
      std::memcpy(mirror, AliasOf(t, unit), UNIT);
    }
  };
  Cow::RunOnHelpers(t.changed.size(), copy);
  t.counters.save_copy_ns += NanosecondsSince(copy_start);
  t.counters.hot_pages_at_save += marked;
  t.counters.hot_pages_compared += t.candidates.size();
  ++t.counters.saves;
  return t.log->Open();
}

bool Has(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.log && t.log->Has(id);
}

bool Restore(u64 id, const std::function<void(u32 physical_address, u32 length)>& changed)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log || !t.log->Has(id))
    return false;
  const auto restore_start = std::chrono::steady_clock::now();
  const u32 mark = NextSeen(t);
  t.log->ForEachPreImage(id, [&](std::size_t unit, const u8* pre_image) {
    t.seen[unit] = mark;
    u8* const live = AliasOf(t, unit);
    if (std::memcmp(live, pre_image, UNIT) != 0)
    {
      std::memcpy(live, pre_image, UNIT);
      changed(PhysicalOf(t, unit), static_cast<u32>(UNIT));
    }
    std::memcpy(MirrorOf(t, unit), pre_image, UNIT);
  });
  t.counters.load_restore_ns += NanosecondsSince(restore_start);
  const auto settle_start = std::chrono::steady_clock::now();
  ForEachMarkedUnit(t, true, [&](std::size_t unit) {
    if (t.seen[unit] == mark)
      return;
    u8* const live = AliasOf(t, unit);
    const u8* const mirror = MirrorOf(t, unit);
    if (std::memcmp(live, mirror, UNIT) != 0)
    {
      std::memcpy(live, mirror, UNIT);
      changed(PhysicalOf(t, unit), static_cast<u32>(UNIT));
    }
  });
  t.counters.load_settle_ns += NanosecondsSince(settle_start);
  const auto rewind_start = std::chrono::steady_clock::now();
  t.log->RewindTo(id);
  t.counters.load_copy_ns += NanosecondsSince(rewind_start);
  ++t.counters.loads;
  return true;
}

void Drop(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.log)
    t.log->Drop(id);
}

std::optional<u64> Checksum(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log || !t.log->Has(id))
    return std::nullopt;
  std::vector<const u8*> pre_images(t.units, nullptr);
  t.log->ForEachPreImage(id, [&](std::size_t unit, const u8* data) { pre_images[unit] = data; });
  u64 sum = 0;
  std::array<u8, CHECKSUM_CHUNK> chunk{};
  constexpr std::size_t units_per_chunk = CHECKSUM_CHUNK / UNIT;
  for (const Area& area : t.areas)
  {
    const std::size_t count = area.size / UNIT;
    for (std::size_t i = 0; i + units_per_chunk <= count; i += units_per_chunk)
    {
      for (std::size_t u = 0; u < units_per_chunk; ++u)
      {
        const u8* const pre_image = pre_images[area.first_unit + i + u];
        std::memcpy(chunk.data() + u * UNIT,
                    pre_image ? pre_image : area.mirror.get() + (i + u) * UNIT, UNIT);
      }
      sum += ChunkTerm(area.physical_address + static_cast<u32>(i * UNIT), chunk.data());
    }
  }
  return sum;
}

void PrepareHostWrite(const void* ptr, std::size_t size)
{
  if (!IsArmed() || size == 0)
    return;
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  const u8* const start = static_cast<const u8*>(ptr);
  for (const Area& area : t.areas)
  {
    if (start >= area.live && start < area.live + area.size)
    {
      WriteMarks::MarkRange(area.physical_address + static_cast<u32>(start - area.live),
                            std::min<std::size_t>(size, area.live + area.size - start));
      return;
    }
    if (start >= area.alias && start < area.alias + area.size)
    {
      WriteMarks::MarkRange(area.physical_address + static_cast<u32>(start - area.alias),
                            std::min<std::size_t>(size, area.alias + area.size - start));
      return;
    }
  }
}

void OnMappingsChanged(Core::System& system)
{
  if (!IsArmed())
    return;
  auto& memory = system.GetMemory();
  if (!memory.HasPageTableMappings() && memory.LogicalRamMirrorsPhysical())
    return;
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  ERROR_LOG_FMT(ROLLBACK, "Mirror snapshots: guest RAM is now mapped at other addresses, so write "
                          "marks can't follow it; every snapshot is dropped");
  ResetLocked(t);
}

void StopTracking()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  ResetLocked(t);
}

Cow::Counters GetCounters()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.counters;
}
}
