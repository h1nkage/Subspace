// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Cow.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <xxh3.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "Common/Logging/Log.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/Orca/Profile.h"
#include "Core/Rollback/ChunkChecksum.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/Mirror.h"
#include "Core/Rollback/UndoLog.h"
#include "Core/Rollback/WriteMarks.h"
#include "Core/System.h"

namespace Rollback::WriteMarks
{
namespace
{
std::atomic<u8*> s_marks{nullptr};
}

void Bind(u8* marks)
{
  s_marks.store(marks, std::memory_order_release);
}

u8* Table()
{
  return s_marks.load(std::memory_order_relaxed);
}

void MarkRange(u32 physical_address, std::size_t size)
{
  u8* const marks = s_marks.load(std::memory_order_relaxed);
  if (!marks || size == 0)
    return;
  const u32 shift = Shift();
  const std::size_t first = (physical_address & ADDRESS_MASK) >> shift;
  const u64 end = u64{physical_address & ADDRESS_MASK} + size - 1;
  const std::size_t last = std::min<std::size_t>(static_cast<std::size_t>(end >> shift),
                                                 (std::size_t{ADDRESS_MASK + 1} >> shift) - 1);
  std::memset(marks + first, 1, last - first + 1);
}

// TEST ONLY: see WriteMarks.h. Not set: PAGE_SHIFT, no line.
u32 Shift()
{
  static const u32 shift = [] {
    const char* env = std::getenv("ORCA_TEST_MARK_SHIFT");
    const int value = env ? std::atoi(env) : 0;
    if (value < static_cast<int>(MIN_SHIFT) || value >= static_cast<int>(PAGE_SHIFT))
      return PAGE_SHIFT;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Rollback: write mark unit {} bytes (shift {}), marks not trusted (TEST ONLY, "
                   "ORCA_TEST_MARK_SHIFT)",
                   1u << value, value);
    return static_cast<u32>(value);
  }();
  return shift;
}
}

namespace Rollback::Cow
{
namespace
{
constexpr std::size_t RESTORE_BLOCK = 4096;
constexpr u32 MEM2_PHYSICAL = 0x10000000u;
constexpr std::size_t MAX_VIEWS = 64;
constexpr std::size_t MAX_ACCESS = 64;
constexpr std::size_t RESERVE_PAGES = 512;
constexpr u64 SPOT_CHECK_EVERY = 8;
constexpr u64 LOGGED_CHANGES_WITHOUT_MARK = 5;
constexpr u64 BUSY_MAP_SAVES = 600;
constexpr std::size_t BUSY_MAP_RANGES_LOGGED = 30;

int EnvHeat(const char* name, int fallback)
{
  const char* value = std::getenv(name);
  return value && *value ? std::clamp(std::atoi(value), 0, 255) : fallback;
}
const u8 HEAT_AFTER_FAULT = static_cast<u8>(EnvHeat("ORCA_COW_FAULT_HEAT", 64));
const u8 HEAT_WHILE_CHANGING = static_cast<u8>(EnvHeat("ORCA_COW_HEAT", 32));

struct ViewInfo
{
  u8* base;
  u8* end;
  std::size_t first_page;
};

struct Tracker
{
  std::mutex lock;
  const void* owner = nullptr;
  std::size_t page_size = 0;
  std::vector<Area> areas;
  std::vector<std::size_t> area_first_page;
  std::vector<ViewInfo> views;
  std::unique_ptr<UndoLog> log;
  std::vector<u64> open_in;
  std::vector<u32> open_pages;
  std::vector<u8> heat;
  std::vector<u8> fault_recorded;
  std::vector<u8> unchanged;
  bool marks_trusted = false;
  std::vector<u8> settle_marked;
  std::vector<u8> settle_changed;
  std::vector<const u8*> settle_pre_image;
  std::vector<u32> settle_to_compare;
  std::vector<const u8*> kept_on_load;
  std::vector<u32> kept_pages;
  std::vector<u32> busy_open;
  std::vector<u32> busy_written;
  u64 busy_saves = 0;
  Counters counters;
  u64 next_id = 1;
  bool terms_ready = false;
  u64 term_total = 0;
  std::vector<u64> page_term;
  std::vector<u64> term_recorded_in;
  std::vector<u32> term_pages;
  std::vector<u64> term_new;
  std::vector<u32> term_mark;
  u32 term_mark_turn = 0;
  std::map<u64, u64> term_totals;
  std::map<u64, std::vector<std::pair<u32, u64>>> old_terms;
  const Region::Mask* region = nullptr;
  bool region_ever = false;
  // Step 5 measurement (log only; nothing below is read by a save or a load).
  std::vector<u8> s5_outside;  // per page: 1 = the newest sample save found no byte of the set in it
  bool s5_pending = false;     // probed saves or loads since the last "S5 cowsave" line
  Counters s5_printed;         // the counters as they stood at that line
};

Tracker& T()
{
  static Tracker* const tracker = new Tracker;
  return *tracker;
}

std::atomic<bool> s_armed{false};
std::atomic<bool> s_code_without_write_marks{false};

std::size_t HostPageSize()
{
#ifdef _WIN32
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwPageSize;
#else
  return static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
}

bool Protect(u8* address, std::size_t size, bool writable)
{
#ifdef _WIN32
  DWORD old_protect;
  if (VirtualProtect(address, size, writable ? PAGE_READWRITE : PAGE_READONLY, &old_protect))
    return true;
#else
  if (mprotect(address, size, writable ? (PROT_READ | PROT_WRITE) : PROT_READ) == 0)
    return true;
#endif
  ERROR_LOG_FMT(MEMMAP, "Rollback COW: could not make {} bytes at {} {}", size, fmt::ptr(address),
                writable ? "writable" : "read-only");
  return false;
}

u8* AliasOf(const Tracker& t, std::size_t page)
{
  const std::size_t area = static_cast<std::size_t>(
      std::upper_bound(t.area_first_page.begin(), t.area_first_page.end(), page) -
      t.area_first_page.begin() - 1);
  return t.areas[area].alias + (page - t.area_first_page[area]) * t.page_size;
}

u32 PhysicalOf(const Tracker& t, std::size_t page)
{
  const std::size_t area = static_cast<std::size_t>(
      std::upper_bound(t.area_first_page.begin(), t.area_first_page.end(), page) -
      t.area_first_page.begin() - 1);
  return t.areas[area].physical_address +
         static_cast<u32>((page - t.area_first_page[area]) * t.page_size);
}

// Diagnostic tally (sound rollback cost, SetTallyRanges): physical ranges whose pages are counted
// apart when faulted or copied at a save. Written on the CPU thread between frames; a reader sees
// the count after its ranges.
constexpr std::size_t MOST_TALLY_RANGES = 64;
std::array<std::pair<u32, u32>, MOST_TALLY_RANGES> s_tally_ranges{};
std::atomic<std::size_t> s_tally_count{0};

bool InTally(u32 physical, std::size_t size)
{
  const std::size_t n = s_tally_count.load(std::memory_order_acquire);
  for (std::size_t i = 0; i < n; ++i)
  {
    const auto& [address, length] = s_tally_ranges[i];
    if (u64{physical} < u64{address} + length && u64{physical} + size > address)
      return true;
  }
  return false;
}

bool BuildViews(const Tracker& t, const std::vector<View>& views, std::vector<ViewInfo>* out)
{
  out->clear();
  for (const View& view : views)
  {
    if (!view.writeable || !view.base)
      continue;
    for (std::size_t a = 0; a < t.areas.size(); ++a)
    {
      const Area& area = t.areas[a];
      const u64 start = std::max<u64>(view.physical_address, area.physical_address);
      const u64 end = std::min<u64>(u64{view.physical_address} + view.size,
                                    u64{area.physical_address} + area.size);
      if (start >= end)
        continue;
      u8* const base = view.base + (start - view.physical_address);
      if ((start - area.physical_address) % t.page_size != 0 ||
          (end - start) % t.page_size != 0 || reinterpret_cast<uintptr_t>(base) % t.page_size != 0)
      {
        ERROR_LOG_FMT(MEMMAP, "Rollback COW: a view of {:08x}..{:08x} is not page-aligned", start,
                      end);
        return false;
      }
      out->push_back(ViewInfo{base, base + (end - start),
                              t.area_first_page[a] + (start - area.physical_address) / t.page_size});
    }
  }
  if (out->size() > MAX_VIEWS)
  {
    ERROR_LOG_FMT(MEMMAP, "Rollback COW: {} views of guest RAM, at most {} supported", out->size(),
                  MAX_VIEWS);
    return false;
  }
  return true;
}

bool ProtectAll(Tracker& t)
{
  bool ok = true;
  for (const ViewInfo& view : t.views)
    ok &= Protect(view.base, static_cast<std::size_t>(view.end - view.base), false);
  std::fill(t.open_in.begin(), t.open_in.end(), 0);
  t.open_pages.clear();
  return ok;
}

void Reprotect(Tracker& t, const std::vector<u32>& pages)
{
  for (std::size_t v = 0; v < t.views.size(); ++v)
  {
    const u64 bit = u64{1} << v;
    const ViewInfo& view = t.views[v];
    std::size_t i = 0;
    while (i < pages.size())
    {
      if (!(t.open_in[pages[i]] & bit))
      {
        ++i;
        continue;
      }
      const std::size_t first = pages[i];
      std::size_t last = first;
      ++i;
      while (i < pages.size() && pages[i] == last + 1 && (t.open_in[pages[i]] & bit))
      {
        last = pages[i];
        ++i;
      }
      Protect(view.base + (first - view.first_page) * t.page_size,
              (last - first + 1) * t.page_size, false);
    }
  }
  for (const u32 page : pages)
    t.open_in[page] = 0;
  t.counters.pages_reprotected += pages.size();
}

bool WriteMarkAudit()
{
  static const bool audit = [] {
    const char* env = std::getenv("ORCA_TEST_WRITE_MARK_AUDIT");
    return env && *env == '1';
  }();
  return audit;
}

bool TakeMarks(const Tracker& t, std::size_t page)
{
  u8* const marks = WriteMarks::s_marks.load(std::memory_order_relaxed);
  if (!marks)
    return true;
  const std::size_t first =
      (PhysicalOf(t, page) & WriteMarks::ADDRESS_MASK) >> WriteMarks::Shift();
  const std::size_t count = std::max<std::size_t>(t.page_size >> WriteMarks::Shift(), 1);
  bool marked = false;
  for (std::size_t i = 0; i < count; ++i)
  {
    marked |= marks[first + i] != 0;
    marks[first + i] = 0;
  }
  return marked;
}

bool BusyMapOn()
{
  static const bool on = [] {
    const char* env = std::getenv("ORCA_BUSY_PAGE_MAP");
    return env && *env == '1';
  }();
  return on;
}

void LogBusyPages(Tracker& t)
{
  struct Range
  {
    std::size_t first_page;
    std::size_t pages;
    u64 open;
    u64 written;
  };
  std::vector<Range> ranges;
  u64 total_open = 0, total_written = 0;
  for (std::size_t page = 0; page < t.busy_open.size(); ++page)
  {
    if (t.busy_open[page] == 0)
      continue;
    total_open += t.busy_open[page];
    total_written += t.busy_written[page];
    const bool extends = !ranges.empty() &&
                         ranges.back().first_page + ranges.back().pages == page &&
                         PhysicalOf(t, page) == PhysicalOf(t, page - 1) + t.page_size;
    if (!extends)
      ranges.push_back(Range{page, 0, 0, 0});
    Range& range = ranges.back();
    ++range.pages;
    range.open += t.busy_open[page];
    range.written += t.busy_written[page];
  }
  std::sort(ranges.begin(), ranges.end(),
            [](const Range& a, const Range& b) { return a.open > b.open; });
  const double saves = static_cast<double>(std::max<u64>(t.busy_saves, 1));
  NOTICE_LOG_FMT(ROLLBACK,
                 "Busy pages over {} saves: {:.1f} pages open and {:.1f} written per save, in {} "
                 "ranges; largest first (addresses as the game sees them):",
                 t.busy_saves, total_open / saves, total_written / saves, ranges.size());
  u64 rest_open = 0, rest_written = 0;
  std::size_t rest_pages = 0;
  for (std::size_t i = 0; i < ranges.size(); ++i)
  {
    const Range& range = ranges[i];
    if (i >= BUSY_MAP_RANGES_LOGGED)
    {
      rest_open += range.open;
      rest_written += range.written;
      rest_pages += range.pages;
      continue;
    }
    const u32 start = 0x80000000u | PhysicalOf(t, range.first_page);
    const u32 end = start + static_cast<u32>(range.pages * t.page_size) - 1;
    NOTICE_LOG_FMT(ROLLBACK, "Busy pages {:08x}-{:08x}: {} pages, {:.1f} open and {:.1f} written "
                             "per save",
                   start, end, range.pages, range.open / saves, range.written / saves);
  }
  if (rest_pages > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Busy pages in the other {} ranges: {} pages, {:.1f} open and {:.1f} "
                             "written per save",
                   ranges.size() - BUSY_MAP_RANGES_LOGGED, rest_pages, rest_open / saves,
                   rest_written / saves);
  }
  std::fill(t.busy_open.begin(), t.busy_open.end(), 0);
  std::fill(t.busy_written.begin(), t.busy_written.end(), 0);
  t.busy_saves = 0;
}

bool MarksTrustedFor(Core::System& system)
{
  return WriteMarksEnabled() && WriteMarks::Shift() == WriteMarks::PAGE_SHIFT &&
         !s_code_without_write_marks.load(std::memory_order_acquire) &&
         system.GetMemory().LogicalRamMirrorsPhysical();
}

u64 NanosecondsSince(std::chrono::steady_clock::time_point start)
{
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count());
}

// Step 5 measurement (log only): no clock read.
u64 NanosecondsBetween(std::chrono::steady_clock::time_point from,
                       std::chrono::steady_clock::time_point to)
{
  if (to <= from)
    return 0;
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
}

bool ParallelCompareOff()
{
  static const bool off = [] {
    const char* env = std::getenv("ORCA_TEST_NO_PARALLEL_COMPARE");
    return env && *env == '1';
  }();
  return off;
}

class CompareHelpers
{
public:
  static CompareHelpers& Get()
  {
    static CompareHelpers* const helpers = new CompareHelpers;
    return *helpers;
  }

  void Run(std::size_t total, const std::function<void(std::size_t, std::size_t)>& work)
  {
    Start();
    if (m_threads.empty() || total < MIN_PAGES_TO_SPLIT)
    {
      work(0, total);
      return;
    }
    const std::size_t parts = m_threads.size() + 1;
    m_chunk = (total + parts - 1) / parts;
    m_total = total;
    m_work = &work;
    m_remaining.store(static_cast<u32>(m_threads.size()), std::memory_order_relaxed);
    m_generation.fetch_add(1, std::memory_order_release);
    m_generation.notify_all();
    work(0, std::min(m_chunk, total));
    for (u32 spins = 0; m_remaining.load(std::memory_order_acquire) != 0; ++spins)
    {
      if (spins >= 4096)
        std::this_thread::yield();
    }
    m_work = nullptr;
  }

  std::size_t Helpers()
  {
    Start();
    return m_threads.size();
  }

  // Step 5 measurement (log only): the helper threads a Run over `total` items hands work to.
  std::size_t UsedFor(std::size_t total)
  {
    Start();
    return total < MIN_PAGES_TO_SPLIT ? std::size_t{0} : m_threads.size();
  }

private:
  static constexpr std::size_t MAX_HELPERS = 3;
  static constexpr std::size_t MIN_PAGES_TO_SPLIT = 64;

  void Start()
  {
    if (m_started)
      return;
    m_started = true;
    if (ParallelCompareOff())
      return;
    const unsigned int cores = std::thread::hardware_concurrency();
    const std::size_t helpers =
        cores > 2 ? std::min<std::size_t>(cores - 2, MAX_HELPERS) : std::size_t{0};
    for (std::size_t i = 0; i < helpers; ++i)
      m_threads.emplace_back([this, i] { Loop(i + 1); });
  }

  void Loop(std::size_t part)
  {
    u64 seen = 0;
    while (true)
    {
      m_generation.wait(seen, std::memory_order_acquire);
      seen = m_generation.load(std::memory_order_acquire);
      const std::size_t begin = part * m_chunk;
      const std::size_t end = std::min(m_total, begin + m_chunk);
      if (begin < end)
        (*m_work)(begin, end);
      m_remaining.fetch_sub(1, std::memory_order_release);
    }
  }

  bool m_started = false;
  std::vector<std::thread> m_threads;
  std::atomic<u64> m_generation{0};
  std::atomic<u32> m_remaining{0};
  std::size_t m_chunk = 0;
  std::size_t m_total = 0;
  const std::function<void(std::size_t, std::size_t)>* m_work = nullptr;
};

void SettleOpenPages(Tracker& t, bool measure, SaveProbe* probe = nullptr)
{
  // Step 5 measurement (log only): clock reads only for a timed probe; counts only for a probe.
  const bool s5_timed = probe && probe->timed;
  const auto s5_now = [s5_timed] {
    return s5_timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  };
  const auto s5_start = s5_now();
  const u64 s5_compared_before = t.counters.hot_pages_compared;
  const u64 s5_skipped_before = t.counters.hot_pages_skipped;
  const u64 s5_changed_before = t.counters.hot_pages_changed;
  t.term_pages.clear();
  const bool use_marks = measure && t.marks_trusted;
  const bool audit = use_marks && WriteMarkAudit();
  const u64 turn = t.counters.saves;
  const std::size_t open = t.open_pages.size();
  t.settle_marked.assign(open, 0);
  t.settle_changed.assign(open, 0);
  t.settle_pre_image.assign(open, nullptr);
  t.settle_to_compare.clear();

  for (std::size_t i = 0; i < open; ++i)
  {
    const u32 page = t.open_pages[i];
    t.unchanged[page] = 0;
    t.settle_marked[i] = !t.marks_trusted || TakeMarks(t, page);
    if (!measure || t.fault_recorded[page])
      continue;
    t.settle_pre_image[i] = t.log->NewestPreImage(page);
    const bool spot_check = (page + turn) % SPOT_CHECK_EVERY == 0;
    if (use_marks && !t.settle_marked[i] && !audit && !spot_check)
    {
      ++t.counters.hot_pages_skipped;
      continue;
    }
    ++t.counters.hot_pages_compared;
    if (t.settle_pre_image[i])
      t.settle_to_compare.push_back(static_cast<u32>(i));
  }

  const std::function<void(std::size_t, std::size_t)> compare = [&t](std::size_t begin,
                                                                     std::size_t end) {
    for (std::size_t k = begin; k < end; ++k)
    {
      const u32 i = t.settle_to_compare[k];
      t.settle_changed[i] =
          std::memcmp(t.settle_pre_image[i], AliasOf(t, t.open_pages[i]), t.page_size) != 0;
    }
  };
  const auto s5_walked = s5_now();
  CompareHelpers::Get().Run(t.settle_to_compare.size(), compare);
  const auto s5_compared = s5_now();

  std::vector<u32> hot, cold;
  for (std::size_t i = 0; i < open; ++i)
  {
    const u32 page = t.open_pages[i];
    bool written = t.fault_recorded[page] != 0;
    if (measure && !t.fault_recorded[page])
    {
      const u8* const pre_image = t.settle_pre_image[i];
      const bool changed = t.settle_changed[i] != 0;
      const bool spot_check = (page + turn) % SPOT_CHECK_EVERY == 0;
      const bool compared = !(use_marks && !t.settle_marked[i] && !audit && !spot_check);
      if (compared && use_marks && !t.settle_marked[i])
      {
        ++t.counters.hot_pages_spot_checked;
        if (changed)
        {
          if (++t.counters.changes_without_mark <= LOGGED_CHANGES_WITHOUT_MARK)
          {
            ERROR_LOG_FMT(ROLLBACK, "Write marks: guest page {:08x} changed without a mark",
                          PhysicalOf(t, page));
          }
          if (!audit && t.marks_trusted)
          {
            t.marks_trusted = false;
            ERROR_LOG_FMT(ROLLBACK, "Write marks: turned off for this session; every hot page "
                                    "is compared again");
          }
        }
      }
      if (changed)
        ++t.counters.hot_pages_changed;
      written = changed;
      t.unchanged[page] = pre_image && !changed;
      t.heat[page] =
          changed ? HEAT_WHILE_CHANGING : static_cast<u8>(t.heat[page] > 0 ? t.heat[page] - 1 : 0);
    }
    if (measure && !t.busy_open.empty())
    {
      ++t.busy_open[page];
      if (written)
        ++t.busy_written[page];
    }
    if (measure && (t.fault_recorded[page] != 0 || !t.unchanged[page]))
      t.term_pages.push_back(page);
    t.fault_recorded[page] = 0;
    (t.heat[page] > 0 ? hot : cold).push_back(page);
  }
  const auto s5_classified = s5_now();
  std::sort(cold.begin(), cold.end());
  Reprotect(t, cold);
  if (probe)
  {
    // Step 5 measurement (log only). A walked page is recorded by a fault, or skipped by its
    // write mark, or counted in hot_pages_compared: the faulted ones are the rest.
    Counters& c = t.counters;
    const u64 walked = open;
    const u64 not_faulted = (c.hot_pages_compared - s5_compared_before) +
                            (c.hot_pages_skipped - s5_skipped_before);
    c.s5_save_pages_walked += walked;
    c.s5_save_pages_faulted += walked > not_faulted ? walked - not_faulted : 0;
    c.s5_save_pages_compared += t.settle_to_compare.size();
    c.s5_save_pages_changed += c.hot_pages_changed - s5_changed_before;
    c.s5_save_pages_cold += cold.size();
    const std::size_t helpers = CompareHelpers::Get().UsedFor(t.settle_to_compare.size());
    if (helpers != 0)
    {
      ++c.s5_save_helper_runs;
      c.s5_save_helper_threads += helpers;
    }
    if (s5_timed)
    {
      const u64 walk_ns = NanosecondsBetween(s5_start, s5_walked);
      const u64 memcmp_ns = NanosecondsBetween(s5_walked, s5_compared);
      const u64 classify_ns = NanosecondsBetween(s5_compared, s5_classified);
      c.s5_save_walk_ns += walk_ns;
      c.s5_save_memcmp_ns += memcmp_ns;
      c.s5_save_classify_ns += classify_ns;
      probe->compare_ns += walk_ns + memcmp_ns + classify_ns;
      probe->protect_ns += NanosecondsBetween(s5_classified, s5_now());
    }
  }
  t.open_pages = std::move(hot);
}

bool TermsUsable(const Tracker& t)
{
  return t.page_size % CHECKSUM_CHUNK == 0 && !t.region_ever;
}

u64 PageTerm(const Tracker& t, std::size_t page, const u8* data)
{
  return ChunkSum(PhysicalOf(t, page), data, t.page_size);
}

void ClearTerms(Tracker& t)
{
  t.terms_ready = false;
  t.term_total = 0;
  t.page_term.clear();
  t.term_recorded_in.clear();
  t.term_pages.clear();
  t.term_new.clear();
  t.term_mark.clear();
  t.term_totals.clear();
  t.old_terms.clear();
}

void PrepareTerms(Tracker& t)
{
  const std::size_t pages = t.open_in.size();
  t.page_term.assign(pages, 0);
  t.term_recorded_in.assign(pages, 0);
  t.term_mark.assign(pages, 0);
  CompareHelpers::Get().Run(pages, [&t](std::size_t begin, std::size_t end) {
    for (std::size_t page = begin; page < end; ++page)
      t.page_term[page] = PageTerm(t, page, AliasOf(t, page));
  });
  t.term_total = 0;
  for (const u64 term : t.page_term)
    t.term_total += term;
  t.terms_ready = true;
}

void UpdateTerms(Tracker& t, u64 previous)
{
  const std::size_t count = t.term_pages.size();
  t.term_new.resize(count);
  CompareHelpers::Get().Run(count, [&t](std::size_t begin, std::size_t end) {
    for (std::size_t k = begin; k < end; ++k)
      t.term_new[k] = PageTerm(t, t.term_pages[k], AliasOf(t, t.term_pages[k]));
  });
  for (std::size_t k = 0; k < count; ++k)
  {
    const u32 page = t.term_pages[k];
    const u64 term = t.term_new[k];
    const u64 old = t.page_term[page];
    if (term == old)
      continue;
    if (previous != 0 && t.term_recorded_in[page] != previous)
    {
      t.old_terms[previous].emplace_back(page, old);
      t.term_recorded_in[page] = previous;
    }
    t.term_total += term - old;
    t.page_term[page] = term;
  }
}

void RewindTerms(Tracker& t, u64 id)
{
  for (auto list = t.old_terms.rbegin(); list != t.old_terms.rend() && list->first >= id; ++list)
  {
    for (const auto& [page, term] : list->second)
      t.page_term[page] = term;
  }
  for (auto list = t.old_terms.lower_bound(id); list != t.old_terms.end();)
  {
    for (const auto& entry : list->second)
    {
      if (t.term_recorded_in[entry.first] == list->first)
        t.term_recorded_in[entry.first] = 0;
    }
    list = t.old_terms.erase(list);
  }
  t.term_totals.erase(t.term_totals.upper_bound(id), t.term_totals.end());
  const auto total = t.term_totals.find(id);
  if (total == t.term_totals.end())
  {
    ClearTerms(t);
    return;
  }
  t.term_total = total->second;
}

void DropTerms(Tracker& t, u64 id)
{
  const auto total = t.term_totals.find(id);
  if (total == t.term_totals.end())
    return;
  const auto list = t.old_terms.find(id);
  if (total != t.term_totals.begin() && list != t.old_terms.end())
  {
    const u64 older = std::prev(total)->first;
    std::vector<std::pair<u32, u64>>& into = t.old_terms[older];
    if (++t.term_mark_turn == 0)
    {
      std::fill(t.term_mark.begin(), t.term_mark.end(), 0);
      t.term_mark_turn = 1;
    }
    for (const auto& entry : into)
      t.term_mark[entry.first] = t.term_mark_turn;
    for (const auto& entry : list->second)
    {
      if (t.term_mark[entry.first] != t.term_mark_turn)
        into.push_back(entry);
      if (t.term_recorded_in[entry.first] == id)
        t.term_recorded_in[entry.first] = older;
    }
  }
  else if (list != t.old_terms.end())
  {
    for (const auto& entry : list->second)
    {
      if (t.term_recorded_in[entry.first] == id)
        t.term_recorded_in[entry.first] = 0;
    }
  }
  if (list != t.old_terms.end())
    t.old_terms.erase(list);
  t.term_totals.erase(total);
}

bool ChecksumAudit()
{
  static const bool on = [] {
    const char* env = std::getenv("ORCA_TEST_CHECKSUM_AUDIT");
    return env && *env == '1';
  }();
  return on;
}

bool LoadSharingOff()
{
  static const bool off = [] {
    const char* env = std::getenv("ORCA_TEST_NO_LOAD_SHARE");
    return env && *env == '1';
  }();
  return off;
}

bool PageSharingOff()
{
  static const bool off = [] {
    const char* env = std::getenv("ORCA_TEST_NO_PAGE_SHARE");
    return env && *env == '1';
  }();
  return off;
}

void KeepHotPagesAfterLoad(Tracker& t)
{
  for (const u32 page : t.open_pages)
  {
    t.unchanged[page] = 0;
    const u8* const kept = std::exchange(t.kept_on_load[page], nullptr);
    if (kept && t.log->Adopt(page, kept))
    {
      ++t.counters.pages_shared_on_load;
      continue;
    }
    if (kept)
      t.log->Let(kept);
    if (t.log->Record(page, AliasOf(t, page)))
      ++t.counters.pages_copied;
  }
  for (const u32 page : t.kept_pages)
  {
    if (const u8* const kept = std::exchange(t.kept_on_load[page], nullptr))
      t.log->Let(kept);
  }
  t.kept_pages.clear();
}

// `s5_sample` (Step 5 measurement, log only): count the copied pages, and those of them the
// sample walk of this save marked as outside the gameplay set.
void CopyHotPages(Tracker& t, bool share_unchanged, bool s5_sample = false)
{
  const bool share = share_unchanged && !PageSharingOff();
  for (const u32 page : t.open_pages)
  {
    const bool unchanged = std::exchange(t.unchanged[page], u8{0}) != 0;
    if (share && unchanged && t.log->RecordUnchanged(page))
    {
      ++t.counters.pages_shared;
      continue;
    }
    if (t.log->Record(page, AliasOf(t, page)))
    {
      ++t.counters.pages_copied;
      if (InTally(PhysicalOf(t, page), t.page_size))
        ++t.counters.tally_pages_copied;
      if (s5_sample)
      {
        ++t.counters.s5_sample_pages_copied;
        if (t.s5_outside[page] != 0)
          ++t.counters.s5_sample_pages_copied_outside;
      }
    }
  }
}

// Step 5 measurement (log only): the probed saves and loads since the line before, printed at
// the first save without a probe (the fight is over) or when the tracker is reset. Called with
// the tracker's lock held; the only text formatting of the S5 additions in this file.
void LogStep5Counts(Tracker& t, const char* printed_at)
{
  const Counters& c = t.counters;
  const Counters& b = t.s5_printed;
  const auto ms = [](u64 ns) { return static_cast<double>(ns) / 1e6; };
  NOTICE_LOG_FMT(
      ROLLBACK,
      "S5 cowsave v1: printed_at={} | the saves of the fight that ended before this line, inside "
      "Cow::Snapshot; counts are sums over those saves; walk + memcmp + classify = save_compare of "
      "\"S5 parts\"; sample_* are from every {}th save only | saves={} timed_saves={} "
      "page_bytes={} pages_walked={} pages_faulted={} pages_compared={} pages_changed={} "
      "pages_cold={} pages_copied={} pages_shared={} bytes_copied={} helper_threads={} "
      "helper_runs={} helper_threads_sum={} walk_ms={:.3f} memcmp_ms={:.3f} classify_ms={:.3f} "
      "count_ms={:.3f} sample_saves={} sample_pages_walked={} sample_pages_outside={} "
      "sample_pages_copied={} sample_pages_copied_outside={}",
      printed_at, S5_SAMPLE_EVERY, c.s5_saves - b.s5_saves, c.s5_save_timed - b.s5_save_timed,
      t.page_size, c.s5_save_pages_walked - b.s5_save_pages_walked,
      c.s5_save_pages_faulted - b.s5_save_pages_faulted,
      c.s5_save_pages_compared - b.s5_save_pages_compared,
      c.s5_save_pages_changed - b.s5_save_pages_changed,
      c.s5_save_pages_cold - b.s5_save_pages_cold,
      c.s5_save_pages_copied - b.s5_save_pages_copied,
      c.s5_save_pages_shared - b.s5_save_pages_shared,
      c.s5_save_bytes_copied - b.s5_save_bytes_copied, CompareHelpers::Get().Helpers(),
      c.s5_save_helper_runs - b.s5_save_helper_runs,
      c.s5_save_helper_threads - b.s5_save_helper_threads,
      ms(c.s5_save_walk_ns - b.s5_save_walk_ns), ms(c.s5_save_memcmp_ns - b.s5_save_memcmp_ns),
      ms(c.s5_save_classify_ns - b.s5_save_classify_ns),
      ms(c.s5_save_count_ns - b.s5_save_count_ns), c.s5_sample_saves - b.s5_sample_saves,
      c.s5_sample_pages_walked - b.s5_sample_pages_walked,
      c.s5_sample_pages_outside - b.s5_sample_pages_outside,
      c.s5_sample_pages_copied - b.s5_sample_pages_copied,
      c.s5_sample_pages_copied_outside - b.s5_sample_pages_copied_outside);
  NOTICE_LOG_FMT(
      ROLLBACK,
      "S5 cowload v1: printed_at={} | the loads of the same fight, inside Cow::Restore; walk + "
      "settle = load_restore of \"S5 parts\" less the calls around it, hot_copy = load_hot_copy | "
      "loads={} pages_walked={} granules_restored={} granule_bytes={} blocks_skipped={} "
      "hot_pages={} hot_pages_copied={} bytes_copied={} walk_ms={:.3f} settle_ms={:.3f} "
      "hot_copy_ms={:.3f}",
      printed_at, c.s5_loads - b.s5_loads, c.s5_load_pages_walked - b.s5_load_pages_walked,
      c.s5_load_granules - b.s5_load_granules, Region::Mask::GRANULE,
      c.s5_load_blocks_skipped - b.s5_load_blocks_skipped,
      c.s5_load_hot_pages - b.s5_load_hot_pages,
      c.s5_load_hot_pages_copied - b.s5_load_hot_pages_copied,
      c.s5_load_bytes_copied - b.s5_load_bytes_copied, ms(c.s5_load_walk_ns - b.s5_load_walk_ns),
      ms(c.s5_load_settle_ns - b.s5_load_settle_ns),
      ms(c.s5_load_hot_copy_ns - b.s5_load_hot_copy_ns));
  t.s5_printed = c;
  t.s5_pending = false;
}

bool OpenPage(Tracker& t, std::size_t v, std::size_t page)
{
  const u64 bit = u64{1} << v;
  if (t.open_in[page] & bit)
    return false;
  if (t.log->Record(page, AliasOf(t, page)))
  {
    ++t.counters.pages_recorded;
    if (InTally(PhysicalOf(t, page), t.page_size))
      ++t.counters.tally_pages_recorded;
    t.fault_recorded[page] = 1;
    t.heat[page] = std::max(t.heat[page], HEAT_AFTER_FAULT);
  }
  const ViewInfo& view = t.views[v];
  if (!Protect(view.base + (page - view.first_page) * t.page_size, t.page_size, true))
    return false;
  if (t.open_in[page] == 0)
    t.open_pages.push_back(static_cast<u32>(page));
  t.open_in[page] |= bit;
  return true;
}

void UnprotectAll(Tracker& t)
{
  for (const ViewInfo& view : t.views)
    Protect(view.base, static_cast<std::size_t>(view.end - view.base), true);
}

void ResetLocked(Tracker& t)
{
  // Step 5 measurement (log only): a fight's counts not printed yet (no save came after it).
  if (t.s5_pending)
    LogStep5Counts(t, "reset");
  s_armed.store(false, std::memory_order_release);
  if (t.log)
    t.next_id = t.log->NextId();
  t.owner = nullptr;
  t.views.clear();
  t.areas.clear();
  t.area_first_page.clear();
  t.open_in.clear();
  t.open_pages.clear();
  t.heat.clear();
  t.fault_recorded.clear();
  t.log.reset();
  t.region = nullptr;
  t.region_ever = false;
  ClearTerms(t);
}
}

bool WriteMarksEnabled()
{
#if defined(_M_X86_64)
  static const bool allowed = [] {
    const char* env = std::getenv("ORCA_TEST_WRITE_MARKS");
    return (env && *env == '1') || Mirror::Requested();
  }();
  return allowed && Orca::SessionActive() && !Orca::TestFullSnapshots();
#else
  return false;
#endif
}

bool ShouldEmitWriteMarks()
{
  const bool enabled = WriteMarksEnabled();
  if (!enabled)
    s_code_without_write_marks.store(true, std::memory_order_release);
  return enabled;
}

void ForgetCodeWithoutWriteMarks()
{
  s_code_without_write_marks.store(false, std::memory_order_release);
}

void RunOnHelpers(std::size_t total, const std::function<void(std::size_t, std::size_t)>& work)
{
  CompareHelpers::Get().Run(total, work);
}

std::size_t HelperThreads()
{
  return CompareHelpers::Get().Helpers();
}

std::size_t PageSize()
{
  static const std::size_t page_size = HostPageSize();
  return page_size;
}

bool Arm(const void* owner, const std::vector<Area>& areas, const std::vector<View>& views)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.owner)
    return t.owner == owner;
  if (!EMM::IsExceptionHandlerSupported() || areas.empty())
    return false;

  t.page_size = PageSize();
  std::size_t pages = 0;
  for (const Area& area : areas)
  {
    if (!area.alias || area.size % t.page_size != 0 || area.physical_address % t.page_size != 0)
    {
      ResetLocked(t);
      return false;
    }
    t.area_first_page.push_back(pages);
    pages += area.size / t.page_size;
  }
  t.areas = areas;
  if (!BuildViews(t, views, &t.views))
  {
    ResetLocked(t);
    return false;
  }
  t.log = std::make_unique<UndoLog>(t.page_size, pages, t.next_id);
  t.log->Reserve(RESERVE_PAGES);
  t.open_in.assign(pages, 0);
  t.open_pages.reserve(pages);
  t.heat.assign(pages, 0);
  t.fault_recorded.assign(pages, 0);
  t.unchanged.assign(pages, 0);
  t.kept_on_load.assign(pages, nullptr);
  t.kept_pages.clear();
  t.s5_outside.assign(pages, 0);
  t.busy_open.assign(BusyMapOn() ? pages : 0, 0);
  t.busy_written.assign(BusyMapOn() ? pages : 0, 0);
  t.busy_saves = 0;
  t.marks_trusted = false;
  t.owner = owner;
  EMM::InstallCowFallbackHandler();
  s_armed.store(true, std::memory_order_release);
  if (!ProtectAll(t))
  {
    UnprotectAll(t);
    ResetLocked(t);
    return false;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Rollback: copy-on-write snapshots over {} KB pages, {} views",
                 t.page_size / 1024, t.views.size());
  return true;
}

bool ArmForSystem(Core::System& system, const void* owner)
{
  if (Mirror::Requested() && MarksTrustedFor(system))
  {
    if (Mirror::Arm(system, owner))
      return true;
    NOTICE_LOG_FMT(ROLLBACK, "Rollback: mirror snapshots unavailable, using copy-on-write");
  }
  auto& memory = system.GetMemory();
  std::vector<Area> areas;
  if (u8* alias = memory.GetRollbackAlias(false))
    areas.push_back(Area{alias, 0, memory.GetRamSize()});
  else
    return false;
  if (memory.HasPageTableMappings())
    return false;
  if (memory.GetEXRAM())
  {
    u8* alias = memory.GetRollbackAlias(true);
    if (!alias)
      return false;
    areas.push_back(Area{alias, MEM2_PHYSICAL, memory.GetExRamSize()});
  }
  std::vector<View> views;
  for (const auto& view : memory.GetGuestRamViews())
    views.push_back(View{view.base, view.physical_address, view.size, view.writeable});
  if (!Arm(owner, areas, views))
    return false;
  const bool trusted = MarksTrustedFor(system);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.owner == owner && t.log)
  {
    t.marks_trusted = trusted;
    NOTICE_LOG_FMT(ROLLBACK, "Rollback: write marks {}, page compare on {} threads",
                   trusted ? "on" : "off", CompareHelpers::Get().Helpers() + 1);
  }
  return true;
}

void Disarm(const void* owner)
{
  Mirror::Disarm(owner);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.owner || t.owner != owner)
    return;
  UnprotectAll(t);
  ResetLocked(t);
}

bool IsArmedFor(const void* owner)
{
  if (Mirror::IsArmedFor(owner))
    return true;
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.owner && t.owner == owner;
}

u64 Snapshot(SaveProbe* probe)
{
  if (Mirror::IsArmed())
    return Mirror::Snapshot();
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return 0;
  // Step 5 measurement (log only). A save without a probe after probed ones: the fight is over.
  if (!probe && t.s5_pending)
    LogStep5Counts(t, "next_save");
  const bool s5_timed = probe && probe->timed;
  const auto s5_now = [s5_timed] {
    return s5_timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  };
  const auto s5_start = s5_now();
  const u64 s5_copied_before = t.counters.pages_copied;
  const u64 s5_shared_before = t.counters.pages_shared;
  const bool s5_sample =
      probe && probe->mask && t.counters.s5_saves % S5_SAMPLE_EVERY == 0 && !t.s5_outside.empty();
  if (s5_sample)
  {
    // Which of the pages this save walks hold no byte of the gameplay set (read only).
    const auto count_start = s5_now();
    u64 outside = 0;
    for (const u32 page : t.open_pages)
    {
      const bool out =
          !probe->mask->AnyInSet(PhysicalOf(t, page), static_cast<u32>(t.page_size));
      t.s5_outside[page] = out ? 1 : 0;
      if (out)
        ++outside;
    }
    ++t.counters.s5_sample_saves;
    t.counters.s5_sample_pages_walked += t.open_pages.size();
    t.counters.s5_sample_pages_outside += outside;
    if (s5_timed)
      t.counters.s5_save_count_ns += NanosecondsBetween(count_start, s5_now());
  }
  t.log->Reserve(t.open_pages.size() + RESERVE_PAGES);
  const auto settle_start = std::chrono::steady_clock::now();
  SettleOpenPages(t, true, probe);
  t.counters.save_settle_ns += NanosecondsSince(settle_start);
  const u64 previous = t.log->Newest();
  const u64 id = t.log->Open();
  if (TermsUsable(t))
  {
    const auto s5_hash_start = s5_now();
    if (t.terms_ready)
      UpdateTerms(t, previous);
    else
      PrepareTerms(t);
    t.term_totals[id] = t.term_total;
    if (s5_timed)
      probe->hash_ns += NanosecondsBetween(s5_hash_start, s5_now());
  }
  const auto copy_start = std::chrono::steady_clock::now();
  CopyHotPages(t, true, s5_sample);
  const u64 copy_ns = NanosecondsSince(copy_start);
  t.counters.save_copy_ns += copy_ns;
  t.counters.hot_pages_at_save += t.open_pages.size();
  ++t.counters.saves;
  if (!t.busy_open.empty() && ++t.busy_saves == BUSY_MAP_SAVES)
    LogBusyPages(t);
  if (probe)
  {
    Counters& c = t.counters;
    const u64 copied = c.pages_copied - s5_copied_before;
    ++c.s5_saves;
    c.s5_save_pages_copied += copied;
    c.s5_save_pages_shared += c.pages_shared - s5_shared_before;
    c.s5_save_bytes_copied += copied * t.page_size;
    t.s5_pending = true;
    if (s5_timed)
    {
      ++c.s5_save_timed;
      probe->copy_ns += copy_ns;
      probe->total_ns += NanosecondsBetween(s5_start, s5_now());
    }
  }
  return id;
}

bool Has(u64 id)
{
  if (Mirror::IsArmed())
    return Mirror::Has(id);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.log && t.log->Has(id);
}

bool Restore(u64 id, const std::function<void(u32 physical_address, u32 length)>& changed,
             LoadProbe* probe)
{
  if (Mirror::IsArmed())
    return Mirror::Restore(id, changed);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log || !t.log->Has(id))
    return false;
  const auto restore_start = std::chrono::steady_clock::now();
  const Region::Mask* const region = t.region;
  const bool keep = !LoadSharingOff() && !region;
  // Step 5 measurement (log only): plain counts; no clock read is added in this function.
  const u64 s5_granules_before = t.counters.region_granules_restored;
  const u64 s5_skipped_before = t.counters.region_blocks_skipped;
  u64 s5_pages_walked = 0;
  t.kept_pages.clear();
  t.log->ForEachPreImage(id, [&](std::size_t page, const u8* pre_image) {
    ++s5_pages_walked;
    if (keep && t.open_in[page] != 0)
    {
      t.log->Hold(pre_image);
      t.kept_on_load[page] = pre_image;
      t.kept_pages.push_back(static_cast<u32>(page));
    }
    u8* const live = AliasOf(t, page);
    const u32 physical = PhysicalOf(t, page);
    for (std::size_t offset = 0; offset < t.page_size; offset += RESTORE_BLOCK)
    {
      const u32 block = physical + static_cast<u32>(offset);
      if (region)
      {
        // Port guide G2.3: only the set's granules, and of a partly kept granule only its bytes.
        if (!region->AnyInSet(block, static_cast<u32>(RESTORE_BLOCK)))
        {
          ++t.counters.region_blocks_skipped;
          continue;
        }
        bool block_changed = false;
        constexpr u32 G = Region::Mask::GRANULE;
        for (u32 at = 0; at < RESTORE_BLOCK; at += G)
        {
          const u8 kind = region->Granule(block + at);
          if (kind == 0)
            continue;
          u8* const dst = live + offset + at;
          const u8* const src = pre_image + offset + at;
          if (std::memcmp(dst, src, G) == 0)
            continue;
          if (kind == 1)
          {
            std::memcpy(dst, src, G);
          }
          else
          {
            const u64 kept = region->Keep(block + at);
            for (u32 b = 0; b < G; ++b)
            {
              if ((kept >> b) & 1)
                dst[b] = src[b];
            }
          }
          ++t.counters.region_granules_restored;
          block_changed = true;
        }
        if (block_changed)
          changed(block, static_cast<u32>(RESTORE_BLOCK));
        continue;
      }
      if (std::memcmp(live + offset, pre_image + offset, RESTORE_BLOCK) == 0)
        continue;
      std::memcpy(live + offset, pre_image + offset, RESTORE_BLOCK);
      changed(block, static_cast<u32>(RESTORE_BLOCK));
    }
  });
  const u64 walk_ns = NanosecondsSince(restore_start);
  t.counters.load_restore_ns += walk_ns;
  const auto settle_start = std::chrono::steady_clock::now();
  if (t.terms_ready)
    RewindTerms(t, id);
  t.log->RewindTo(id);
  SettleOpenPages(t, false);
  const u64 settle_ns = NanosecondsSince(settle_start);
  t.counters.load_settle_ns += settle_ns;
  const u64 s5_hot_pages = t.open_pages.size();
  const u64 s5_copied_before = t.counters.pages_copied;
  const auto copy_start = std::chrono::steady_clock::now();
  KeepHotPagesAfterLoad(t);
  const u64 copy_ns = NanosecondsSince(copy_start);
  t.counters.load_copy_ns += copy_ns;
  ++t.counters.loads;
  if (probe)
  {
    // Step 5 measurement (log only).
    Counters& c = t.counters;
    const u64 copied = c.pages_copied - s5_copied_before;
    probe->walk_ns += walk_ns;
    probe->settle_ns += settle_ns;
    probe->hot_copy_ns += copy_ns;
    ++c.s5_loads;
    c.s5_load_pages_walked += s5_pages_walked;
    c.s5_load_granules += c.region_granules_restored - s5_granules_before;
    c.s5_load_blocks_skipped += c.region_blocks_skipped - s5_skipped_before;
    c.s5_load_hot_pages += s5_hot_pages;
    c.s5_load_hot_pages_copied += copied;
    c.s5_load_bytes_copied += copied * t.page_size;
    c.s5_load_walk_ns += walk_ns;
    c.s5_load_settle_ns += settle_ns;
    c.s5_load_hot_copy_ns += copy_ns;
    t.s5_pending = true;
  }
  return true;
}

bool SetRegion(const Region::Mask* mask)
{
  if (mask && Mirror::IsArmed())
    return false;
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (mask && !t.log)
    return false;
  t.region = mask;
  // Terms describe whole snapshots; a masked load leaves them wrong for good, so they stay off
  // until the tracker is disarmed. Kept-on-load pages are released by the next load's
  // KeepHotPagesAfterLoad.
  if (mask && !t.region_ever)
  {
    t.region_ever = true;
    ClearTerms(t);
  }
  return true;
}

bool RegionActive()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.region != nullptr;
}

void Drop(u64 id)
{
  if (Mirror::IsArmed())
  {
    Mirror::Drop(id);
    return;
  }
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.terms_ready)
    DropTerms(t, id);
  if (t.log)
    t.log->Drop(id);
}

std::optional<u64> Checksum(u64 id)
{
  if (Mirror::IsArmed())
    return Mirror::Checksum(id);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log || !t.log->Has(id))
    return std::nullopt;
  std::optional<u64> kept;
  if (t.terms_ready)
  {
    if (const auto total = t.term_totals.find(id); total != t.term_totals.end())
      kept = total->second;
  }
  if (kept && !ChecksumAudit())
    return kept;
  std::vector<const u8*> pre_images(t.log->PageCount(), nullptr);
  t.log->ForEachPreImage(id, [&](std::size_t page, const u8* data) { pre_images[page] = data; });
  std::vector<u64> terms(pre_images.size(), 0);
  CompareHelpers::Get().Run(terms.size(), [&](std::size_t begin, std::size_t end) {
    for (std::size_t page = begin; page < end; ++page)
      terms[page] = PageTerm(t, page, pre_images[page] ? pre_images[page] : AliasOf(t, page));
  });
  u64 sum = 0;
  for (const u64 term : terms)
    sum += term;
  if (kept)
  {
    static u64 s_audited = 0;
    static u64 s_wrong = 0;
    ++s_audited;
    if (*kept != sum)
    {
      ++s_wrong;
      ERROR_LOG_FMT(ROLLBACK, "Checksum audit: snapshot {} kept {:016x}, full {:016x} ({} of {} wrong)",
                    id, *kept, sum, s_wrong, s_audited);
    }
    else if (s_audited % 60 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Checksum audit: {} checked, {} wrong", s_audited, s_wrong);
    }
  }
  return sum;
}

bool HandleFault(uintptr_t address)
{
  if (!s_armed.load(std::memory_order_acquire))
    return false;
  // Times the handler only; the OS's own cost of raising the exception is not included.
  const Diag::CostTimer cost_timer(Diag::CostPart::CowFault);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return true;
  u8* const at = reinterpret_cast<u8*>(address);
  for (std::size_t v = 0; v < t.views.size(); ++v)
  {
    const ViewInfo& view = t.views[v];
    if (at < view.base || at >= view.end)
      continue;
    const std::size_t offset = static_cast<std::size_t>(at - view.base);
    const std::size_t index = offset / t.page_size;
    const std::size_t in_page = offset % t.page_size;
    const std::size_t last = static_cast<std::size_t>(view.end - view.base) / t.page_size - 1;
    if (OpenPage(t, v, view.first_page + index) ||
        (in_page >= t.page_size - MAX_ACCESS && index < last &&
         OpenPage(t, v, view.first_page + index + 1)) ||
        (in_page < MAX_ACCESS && index > 0 && OpenPage(t, v, view.first_page + index - 1)))
    {
      ++t.counters.faults;
      return true;
    }
    return (t.open_in[view.first_page + index] & (u64{1} << v)) &&
           offset >= MAX_ACCESS &&
           offset + MAX_ACCESS <= static_cast<std::size_t>(view.end - view.base);
  }
  return false;
}

void PrepareHostWrite(const void* ptr, std::size_t size)
{
  if (Mirror::IsArmed())
  {
    Mirror::PrepareHostWrite(ptr, size);
    return;
  }
  if (!s_armed.load(std::memory_order_acquire) || size == 0)
    return;
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return;
  const u8* const start = static_cast<const u8*>(ptr);
  for (std::size_t v = 0; v < t.views.size(); ++v)
  {
    const ViewInfo& view = t.views[v];
    if (start < view.base || start >= view.end)
      continue;
    const u8* const end = std::min<const u8*>(start + size, view.end);
    const std::size_t first = static_cast<std::size_t>(start - view.base) / t.page_size;
    const std::size_t last = static_cast<std::size_t>(end - 1 - view.base) / t.page_size;
    for (std::size_t page = first; page <= last; ++page)
    {
      OpenPage(t, v, view.first_page + page);
      WriteMarks::MarkRange(PhysicalOf(t, view.first_page + page), static_cast<u32>(t.page_size));
    }
    return;
  }
}

void OnMappingsChanged(Core::System& system)
{
  Mirror::OnMappingsChanged(system);
  if (!s_armed.load(std::memory_order_acquire))
    return;
  std::vector<View> views;
  for (const auto& view : system.GetMemory().GetGuestRamViews())
    views.push_back(View{view.base, view.physical_address, view.size, view.writeable});
  const bool marks_still_trusted = MarksTrustedFor(system);
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return;
  if (t.marks_trusted && !marks_still_trusted)
  {
    t.marks_trusted = false;
    NOTICE_LOG_FMT(ROLLBACK, "Rollback: write marks off, guest RAM is mapped at other addresses");
  }
  std::vector<ViewInfo> rebuilt;
  const bool built = BuildViews(t, views, &rebuilt);
  const auto same = [](const ViewInfo& a, const ViewInfo& b) {
    return a.base == b.base && a.end == b.end && a.first_page == b.first_page;
  };
  if (built && std::equal(rebuilt.begin(), rebuilt.end(), t.views.begin(), t.views.end(), same))
    return;
  ++t.counters.remaps;
  t.views = std::move(rebuilt);
  if (!built || !ProtectAll(t))
  {
    ERROR_LOG_FMT(ROLLBACK, "Rollback: guest RAM mappings changed beyond what copy-on-write "
                            "snapshots track; every snapshot is dropped");
    for (const View& view : views)
    {
      if (view.writeable && view.base)
        Protect(view.base, view.size, true);
    }
    ResetLocked(t);
  }
}

void StopTracking()
{
  Mirror::StopTracking();
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  UnprotectAll(t);
  ResetLocked(t);
}

void SetTallyRanges(const std::vector<std::pair<u32, u32>>& ranges)
{
  s_tally_count.store(0, std::memory_order_release);
  const std::size_t n = std::min(ranges.size(), MOST_TALLY_RANGES);
  for (std::size_t i = 0; i < n; ++i)
    s_tally_ranges[i] = ranges[i];
  s_tally_count.store(n, std::memory_order_release);
}

Counters GetCounters()
{
  if (Mirror::IsArmed())
    return Mirror::GetCounters();
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.counters;
}
}
