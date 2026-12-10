// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Rollback.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>

#include <xxh3.h>

#if defined(_M_X86_64) || defined(__x86_64__)
#include <xmmintrin.h>
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
#include <intrin.h>
#endif

#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/IOS/IOS.h"
#include "Core/Orca/Activity.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/JitWarm.h"
#include "Core/Orca/Perf.h"
#include "Core/Rollback/ChunkChecksum.h"
#include "Core/Rollback/InputAge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/OverlayKey.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/InputGate.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/Rollback/WriteMarks.h"
#include "Core/State.h"
#include "Core/System.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/LocalInput.h"
#include "VideoCommon/GpuWorkProbe.h"
#include "VideoCommon/VideoState.h"

namespace Rollback
{
namespace
{
std::atomic<bool> s_in_snapshot{false};
std::atomic<bool> s_resimulating{false};
std::atomic<bool> s_final_resim_frame{false};
u64 s_rerun_boundaries = 0;
u64 s_live_boundaries = 0;
std::atomic<int> s_section_mode{0};
thread_local bool t_section_thread = false;
std::chrono::steady_clock::time_point s_section_last;
std::map<std::string, double> s_save_section_ms;
std::map<std::string, double> s_load_section_ms;
u64 s_section_saves = 0;
u64 s_section_loads = 0;
double s_save_wait_ms = 0;
double s_save_setup_ms = 0;
double s_save_state_ms = 0;
double s_save_memory_ms = 0;
double s_save_cache_ms = 0;
double s_save_finish_ms = 0;
u64 s_timed_saves = 0;
double s_kind_wait_ms[2] = {};
double s_kind_state_ms[2] = {};
double s_kind_memory_ms[2] = {};
double s_kind_total_ms[2] = {};
u64 s_kind_saves[2] = {};

void BeginStateSections(int mode)
{
  s_section_last = std::chrono::steady_clock::now();
  t_section_thread = true;
  s_section_mode.store(mode, std::memory_order_release);
}

void EndStateSections()
{
  s_section_mode.store(0, std::memory_order_release);
  t_section_thread = false;
}

std::string DescribeStateSections(const std::map<std::string, double>& sections, u64 count)
{
  std::vector<std::pair<double, std::string>> sorted;
  for (const auto& [name, total] : sections)
    sorted.emplace_back(total / static_cast<double>(std::max<u64>(count, 1)), name);
  std::sort(sorted.rbegin(), sorted.rend());
  std::string out;
  for (const auto& [each, name] : sorted)
  {
    if (each < 0.005)
      break;
    out += fmt::format("{}{} {:.3f}", out.empty() ? "" : ", ", name, each);
  }
  return out.empty() ? "none over 0.005" : out;
}
bool s_frame_shown = true;
u64 s_frame_start_ticks = 0;
std::chrono::steady_clock::time_point s_frame_start_wall{};
double s_frame_held_ms = 0;
int s_frame_held_frames = 0;
double s_frame_held_carry = 0;

void TimeEndedFrame(Core::System& system)
{
  s_frame_held_ms = 0;
  s_frame_held_frames = 0;
  const u64 ticks = system.GetCoreTiming().GetTicks();
  if (!s_frame_shown || s_frame_start_ticks == 0 || ticks <= s_frame_start_ticks)
    return;
  const double rate = system.GetVideoInterface().GetTargetRefreshRate();
  const double frame_ms = 1000 / (rate > 0 ? rate : 59.94);
  const double emulated_ms = static_cast<double>(ticks - s_frame_start_ticks) * 1000 /
                             system.GetSystemTimers().GetTicksPerSecond();
  const double wall_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - s_frame_start_wall)
                             .count();
  s_frame_held_ms = Orca::Events::GameHeldMs(emulated_ms, wall_ms, frame_ms);
  s_frame_held_frames = Orca::Events::GameHeldFrames(s_frame_held_ms, frame_ms, s_frame_held_carry);
}

constexpr std::size_t RESTORE_PAGE = 4096;
constexpr u32 MEM1_VIRTUAL = 0x80000000u;
constexpr u32 MEM2_VIRTUAL = 0x90000000u;
constexpr u32 PHYSICAL_MASK = 0x1FFFFFFFu;

void RestoreRam(Core::System& system, u8* live, const std::vector<u8>& saved, u32 virtual_base,
                std::unordered_set<u32>* changed_pages)
{
  auto& jit = system.GetJitInterface();
  const std::size_t size = saved.size();
  for (std::size_t offset = 0; offset < size; offset += RESTORE_PAGE)
  {
    const std::size_t length = std::min(RESTORE_PAGE, size - offset);
    if (std::memcmp(live + offset, saved.data() + offset, length) == 0)
      continue;
    std::memcpy(live + offset, saved.data() + offset, length);
    const u32 address = virtual_base + static_cast<u32>(offset);
    WriteMarks::MarkRange(address & PHYSICAL_MASK, length);
    jit.InvalidateICache(address, static_cast<u32>(length), true);
    changed_pages->insert(address & PHYSICAL_MASK);
  }
}

void ForgetLearnedJitAddresses(Core::System& system, const std::unordered_set<u32>& changed_pages)
{
  auto* jit = static_cast<JitBase*>(system.GetJitInterface().GetCore());
  if (!jit || changed_pages.empty())
    return;
  const auto in_changed_page = [&changed_pages](u32 address) {
    return changed_pages.contains(address & PHYSICAL_MASK & ~static_cast<u32>(RESTORE_PAGE - 1));
  };
  std::erase_if(jit->js.fifoWriteAddresses, in_changed_page);
  std::erase_if(jit->js.pairedQuantizeAddresses, in_changed_page);
  std::erase_if(jit->js.noSpeculativeConstantsAddresses, in_changed_page);
}

IOS::HLE::FS::HostFileSystem* HostNand(Core::System& system)
{
  IOS::HLE::EmulationKernel* ios = system.GetIOS();
  return ios ? static_cast<IOS::HLE::FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
}
}

u64 RamChecksum(std::span<const u8> mem1, std::span<const u8> mem2)
{
  constexpr u32 mem2_physical = 0x10000000u;
  return ChunkSum(0, mem1.data(), mem1.size()) + ChunkSum(mem2_physical, mem2.data(), mem2.size());
}

bool InSnapshotDoState()
{
  return s_in_snapshot.load(std::memory_order_relaxed);
}

bool IsResimulating()
{
  return s_resimulating.load(std::memory_order_relaxed);
}

void SetResimulating(bool resimulating)
{
  s_resimulating.store(resimulating, std::memory_order_relaxed);
}

void NoteStateSection(const char* name)
{
  if (!t_section_thread)
    return;
  const int mode = s_section_mode.load(std::memory_order_acquire);
  if (mode == 0)
    return;
  const auto now = std::chrono::steady_clock::now();
  const double elapsed = std::chrono::duration<double, std::milli>(now - s_section_last).count();
  s_section_last = now;
  (mode == 1 ? s_save_section_ms : s_load_section_ms)[name] += elapsed;
}

void SetFinalResimFrame(bool final_frame)
{
  s_final_resim_frame.store(final_frame, std::memory_order_relaxed);
}

SnapshotScope::SnapshotScope()
{
  s_in_snapshot.store(true, std::memory_order_relaxed);
  VideoCommon_SetRollbackSnapshot(true);
}

SnapshotScope::~SnapshotScope()
{
  VideoCommon_SetRollbackSnapshot(false);
  s_in_snapshot.store(false, std::memory_order_relaxed);
}

SnapshotRing::SnapshotRing(std::size_t slots) : m_slots(std::max<std::size_t>(slots, 2))
{
}

SnapshotRing::~SnapshotRing()
{
  Cow::Disarm(this);
}

void SnapshotRing::Forget(Slot* slot)
{
  if (slot->cow_id != 0)
    Cow::Drop(slot->cow_id);
  slot->cow_id = 0;
  slot->frame = -1;
  slot->video_capture.reset();
}

bool SnapshotRing::UseCow(Core::System& system, bool* armed_now)
{
  *armed_now = false;
  if (m_cow.value_or(false) && !Cow::IsArmedFor(this))
  {
    for (Slot& slot : m_slots)
    {
      if (slot.cow_id != 0)
      {
        slot.cow_id = 0;
        slot.frame = -1;
      }
    }
    m_cow.reset();
  }
  if (!m_cow)
  {
    m_cow = Orca::SessionActive() && !Orca::TestFullSnapshots() && Cow::ArmForSystem(system, this);
    *armed_now = *m_cow;
  }
  return *m_cow;
}

SnapshotRing::Slot* SnapshotRing::Find(s64 frame)
{
  for (Slot& slot : m_slots)
  {
    if (slot.frame == frame)
      return &slot;
  }
  return nullptr;
}

const SnapshotRing::Slot* SnapshotRing::Find(s64 frame) const
{
  for (const Slot& slot : m_slots)
  {
    if (slot.frame == frame)
      return &slot;
  }
  return nullptr;
}

bool SnapshotRing::Has(s64 frame) const
{
  const Slot* slot = Find(frame);
  return slot && (slot->cow_id == 0 || Cow::Has(slot->cow_id));
}

void SnapshotRing::Reset(Core::System& system)
{
  for (Slot& slot : m_slots)
  {
    slot.frame = -1;
    slot.cow_id = 0;
  }
  Cow::Disarm(this);
  m_cow.reset();
  m_next = 0;
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
    nand->JournalStop();
}

namespace
{
double s_probe_save_ms = 0;
u64 s_probe_saves = 0;
}

bool SnapshotRing::Save(Core::System& system, s64 frame)
{
  const auto save_entry = std::chrono::steady_clock::now();
  VideoCommon_SyncForSave();
  const auto probe_start = std::chrono::steady_clock::now();
  struct ProbeTimer
  {
    std::chrono::steady_clock::time_point start;
    ~ProbeTimer()
    {
      s_probe_save_ms +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      ++s_probe_saves;
    }
  } probe_timer{probe_start};
  Slot* slot = Find(frame);
  if (!slot)
  {
    slot = &m_slots[m_next];
    m_next = (m_next + 1) % m_slots.size();
  }
  m_last = static_cast<std::size_t>(slot - m_slots.data());
  Forget(slot);
  bool armed_now;
  const bool cow = UseCow(system, &armed_now);
  const auto buffers = [slot] {
    return std::tuple{slot->state.data(), slot->mem1.capacity(), slot->mem2.capacity()};
  };
  const auto buffers_before = buffers();

  const auto t0 = std::chrono::steady_clock::now();
  const bool timed = Diag::SnapTime();
  {
    SnapshotScope scope;
    if (timed)
      BeginStateSections(1);
    if (VideoCommon_UsesQueuedCapture())
    {
      slot->video_capture = std::make_shared<RollbackVideoCapture>();
      VideoCommon_SetSaveCapture(slot->video_capture);
    }
    else
    {
      VideoCommon_SetRollbackTmem(&slot->tmem);
    }
    slot->state_size = State::SaveToBufferForRollback(system, slot->state);
    VideoCommon_SetRollbackTmem(nullptr);
    VideoCommon_SetSaveCapture(nullptr);
    slot->tmem_in_state = false;
    if (timed)
    {
      EndStateSections();
      ++s_section_saves;
    }
  }
  const auto t1 = std::chrono::steady_clock::now();
  const auto ms = [](auto from, auto to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
  };

  auto& memory = system.GetMemory();
  if (cow)
    slot->cow_id = Cow::Snapshot();
  if (slot->cow_id != 0)
  {
    if (Diag::SnapTime())
      Diag::AddCowSave(ms(t0, t1), ms(t1, std::chrono::steady_clock::now()));
  }
  else
  {
    Diag::CopyRam(&slot->mem1, memory.GetRAM(), memory.GetRamSize());
    const auto t2 = std::chrono::steady_clock::now();
    if (memory.GetEXRAM())
      Diag::CopyRam(&slot->mem2, memory.GetEXRAM(), memory.GetExRamSize());
    else
      slot->mem2.clear();
    if (Diag::SnapTime())
      Diag::AddSnapshotSave(ms(t0, t1), ms(t1, t2), ms(t2, std::chrono::steady_clock::now()));
  }
  const auto memory_end = std::chrono::steady_clock::now();
  slot->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
  const auto cache_end = std::chrono::steady_clock::now();
  slot->frame = frame;

  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
  {
    slot->nand_journal_mark = nand->LastJournalMark();
    u64 oldest = slot->nand_journal_mark;
    for (const Slot& other : m_slots)
    {
      if (other.frame >= 0)
        oldest = std::min(oldest, other.nand_journal_mark);
    }
    nand->JournalTrim(oldest);
  }
  if (timed)
  {
    s_save_wait_ms += ms(save_entry, probe_start);
    s_save_setup_ms += ms(probe_start, t0);
    s_save_state_ms += ms(t0, t1);
    s_save_memory_ms += ms(t1, memory_end);
    s_save_cache_ms += ms(memory_end, cache_end);
    const auto save_end = std::chrono::steady_clock::now();
    s_save_finish_ms += ms(cache_end, save_end);
    ++s_timed_saves;
    const int kind = IsResimulating() ? 1 : 0;
    s_kind_wait_ms[kind] += ms(save_entry, probe_start);
    s_kind_state_ms[kind] += ms(t0, t1);
    s_kind_memory_ms[kind] += ms(t1, memory_end);
    s_kind_total_ms[kind] += ms(save_entry, save_end);
    ++s_kind_saves[kind];
  }
  return armed_now || buffers() != buffers_before;
}

bool SnapshotRing::Load(Core::System& system, s64 frame)
{
  return LoadSlot(system, frame, false);
}

bool SnapshotRing::LoadSlot(Core::System& system, s64 frame, bool redisplay)
{
  Slot* slot = Find(frame);
  if (!slot || slot->state_size == 0)
  {
    ERROR_LOG_FMT(CORE, "Rollback: no snapshot for frame {}", frame);
    return false;
  }
  const auto drain_start = std::chrono::steady_clock::now();
  VideoCommon_DrainForLoad();

  const auto start = std::chrono::steady_clock::now();
  auto& memory = system.GetMemory();
  std::unordered_set<u32> changed_pages;
  auto memory_done = start;
  if (slot->cow_id != 0)
  {
    std::vector<u32> changed_blocks;
    if (!Cow::Restore(slot->cow_id, [&changed_blocks](u32 physical, u32 length) {
          const u32 first = physical & ~static_cast<u32>(RESTORE_PAGE - 1);
          const u32 step = static_cast<u32>(RESTORE_PAGE);
          for (u32 block = first; block < physical + length; block += step)
          {
            if (changed_blocks.empty() || changed_blocks.back() != block)
              changed_blocks.push_back(block);
          }
        }))
    {
      ERROR_LOG_FMT(CORE, "Rollback: the copy-on-write snapshot for frame {} is gone", frame);
      return false;
    }
    memory_done = std::chrono::steady_clock::now();
    std::sort(changed_blocks.begin(), changed_blocks.end());
    changed_blocks.erase(std::unique(changed_blocks.begin(), changed_blocks.end()),
                         changed_blocks.end());
    auto& jit = system.GetJitInterface();
    for (const u32 physical : changed_blocks)
    {
      jit.InvalidateICache(physical | MEM1_VIRTUAL, static_cast<u32>(RESTORE_PAGE), true);
      changed_pages.insert(physical);
    }
  }
  else
  {
    RestoreRam(system, memory.GetRAM(), slot->mem1, MEM1_VIRTUAL, &changed_pages);
    if (memory.GetEXRAM() && !slot->mem2.empty())
      RestoreRam(system, memory.GetEXRAM(), slot->mem2, MEM2_VIRTUAL, &changed_pages);
  }
  std::memcpy(memory.GetL1Cache(), slot->l1_cache.data(), slot->l1_cache.size());
  ForgetLearnedJitAddresses(system, changed_pages);
  const auto jit_done = std::chrono::steady_clock::now();

  bool ok;
  {
    SnapshotScope scope;
    VideoCommon_SetSnapshotRedisplays(redisplay);
    const bool timed_load = Diag::SnapTime();
    if (timed_load)
      BeginStateSections(2);
    if (slot->video_capture)
      VideoCommon_SetLoadCapture(slot->video_capture);
    else
      VideoCommon_SetRollbackTmem(slot->tmem_in_state ? nullptr : &slot->tmem);
    ok = State::LoadFromBufferForRollback(
        system, std::span<u8>(slot->state.data(), slot->state_size));
    VideoCommon_SetRollbackTmem(nullptr);
    VideoCommon_SetLoadCapture(nullptr);
    if (timed_load)
    {
      EndStateSections();
      ++s_section_loads;
    }
    VideoCommon_SetSnapshotRedisplays(false);
  }
  const auto state_done = std::chrono::steady_clock::now();
  if (!ok)
  {
    ERROR_LOG_FMT(CORE, "Rollback: snapshot for frame {} did not load", frame);
    return false;
  }
  VideoCommon_ResetSkipForLoad();
  if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system); nand && nand->TakeJournalError())
  {
    ERROR_LOG_FMT(CORE, "Rollback: the NAND could not be restored to frame {}", frame);
    return false;
  }

  for (Slot& other : m_slots)
  {
    if (other.frame > frame || (other.cow_id != 0 && !Cow::Has(other.cow_id)))
      Forget(&other);
  }
  m_next = (static_cast<std::size_t>(slot - m_slots.data()) + 1) % m_slots.size();
  if (Diag::SnapTime())
  {
    const auto load_done = std::chrono::steady_clock::now();
    const auto elapsed_ms = [](auto from, auto to) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    };
    Diag::AddRingLoad(elapsed_ms(start, load_done), changed_pages.size());

    static double s_drain_ms = 0, s_memory_ms = 0, s_jit_ms = 0, s_state_ms = 0, s_finish_ms = 0;
    static u64 s_timed_loads = 0;
    static Cow::Counters s_logged_counters;
    s_drain_ms += elapsed_ms(drain_start, start);
    s_memory_ms += elapsed_ms(start, memory_done);
    s_jit_ms += elapsed_ms(memory_done, jit_done);
    s_state_ms += elapsed_ms(jit_done, state_done);
    s_finish_ms += elapsed_ms(state_done, load_done);
    if (++s_timed_loads % 20 == 0)
    {
      const Cow::Counters now = Cow::GetCounters();
      const Cow::Counters& before = s_logged_counters;
      const double saves = static_cast<double>(std::max<u64>(now.saves - before.saves, 1));
      const double loads = static_cast<double>(std::max<u64>(now.loads - before.loads, 1));
      NOTICE_LOG_FMT(ROLLBACK,
                     "Load parts over 20 loads, ms each: graphics drain {:.3f}, memory {:.3f} "
                     "(restore {:.3f}, settle {:.3f}, hot page copy {:.3f}, {:.0f} hot pages "
                     "kept instead of copied), compiled code {:.3f}, device state {:.3f}, "
                     "finish {:.3f}",
                     s_drain_ms / 20, s_memory_ms / 20,
                     (now.load_restore_ns - before.load_restore_ns) / loads / 1e6,
                     (now.load_settle_ns - before.load_settle_ns) / loads / 1e6,
                     (now.load_copy_ns - before.load_copy_ns) / loads / 1e6,
                     (now.pages_shared_on_load - before.pages_shared_on_load) / loads,
                     s_jit_ms / 20, s_state_ms / 20, s_finish_ms / 20);
      NOTICE_LOG_FMT(ROLLBACK,
                     "Save parts over {:.0f} saves, each: compare pass {:.3f} ms, copy pass "
                     "{:.3f} ms, {:.0f} hot pages, {:.0f} compared, {:.0f} changed, {:.0f} "
                     "skipped by write marks, {:.0f} spot-checked; {} changes without a mark "
                     "in total",
                     saves, (now.save_settle_ns - before.save_settle_ns) / saves / 1e6,
                     (now.save_copy_ns - before.save_copy_ns) / saves / 1e6,
                     (now.hot_pages_at_save - before.hot_pages_at_save) / saves,
                     (now.hot_pages_compared - before.hot_pages_compared) / saves,
                     (now.hot_pages_changed - before.hot_pages_changed) / saves,
                     (now.hot_pages_skipped - before.hot_pages_skipped) / saves,
                     (now.hot_pages_spot_checked - before.hot_pages_spot_checked) / saves,
                     now.changes_without_mark);
      static u64 s_logged_rerun_boundaries = 0, s_logged_live_boundaries = 0;
      u64 skipping_ns = 0, drawing_ns = 0;
      VideoCommon_TakeMainThreadCommandTime(&skipping_ns, &drawing_ns);
      const u64 rerun_frames = s_rerun_boundaries - s_logged_rerun_boundaries;
      const u64 live_frames = s_live_boundaries - s_logged_live_boundaries;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Command reading on the main thread: {:.3f} ms per frame while not drawing "
                     "({} frames), {:.3f} ms per frame while drawing ({} frames)",
                     skipping_ns / 1e6 / static_cast<double>(std::max<u64>(rerun_frames, 1)),
                     rerun_frames,
                     drawing_ns / 1e6 / static_cast<double>(std::max<u64>(live_frames, 1)),
                     live_frames);
      const RollbackTmemCounts tmem = TexDecoder_TakeTmemCounts();
      const double frames = static_cast<double>(std::max<u64>(rerun_frames + live_frames, 1));
      NOTICE_LOG_FMT(ROLLBACK,
                     "Texture memory: {:.2f} palette loads and {:.2f} preloads per frame, {:.2f} "
                     "pages copied per save, {:.2f} pages put back per load",
                     tmem.palette_loads / frames, tmem.preloads / frames,
                     tmem.pages_copied_on_save / saves, tmem.pages_put_back_on_load / 20.0);
      const double saves_timed = static_cast<double>(std::max<u64>(s_timed_saves, 1));
      NOTICE_LOG_FMT(ROLLBACK,
                     "Save whole over {} saves, ms each: graphics wait {:.3f}, setup {:.3f}, "
                     "device state {:.3f}, memory {:.3f}, cache copy {:.3f}, finish {:.3f}, "
                     "{:.0f} pages shared instead of copied",
                     s_timed_saves, s_save_wait_ms / saves_timed, s_save_setup_ms / saves_timed,
                     s_save_state_ms / saves_timed, s_save_memory_ms / saves_timed,
                     s_save_cache_ms / saves_timed, s_save_finish_ms / saves_timed,
                     (now.pages_shared - before.pages_shared) / saves);
      const auto kind_each = [](const double* totals, int kind) {
        return totals[kind] / static_cast<double>(std::max<u64>(s_kind_saves[kind], 1));
      };
      NOTICE_LOG_FMT(ROLLBACK,
                     "Saves by kind, ms each: normal frames ({}) total {:.3f}, graphics wait "
                     "{:.3f}, device state {:.3f}, memory {:.3f}; re-run frames ({}) total {:.3f}, "
                     "graphics wait {:.3f}, device state {:.3f}, memory {:.3f}",
                     s_kind_saves[0], kind_each(s_kind_total_ms, 0), kind_each(s_kind_wait_ms, 0),
                     kind_each(s_kind_state_ms, 0), kind_each(s_kind_memory_ms, 0),
                     s_kind_saves[1], kind_each(s_kind_total_ms, 1), kind_each(s_kind_wait_ms, 1),
                     kind_each(s_kind_state_ms, 1), kind_each(s_kind_memory_ms, 1));
      for (int kind = 0; kind < 2; ++kind)
      {
        s_kind_wait_ms[kind] = s_kind_state_ms[kind] = s_kind_memory_ms[kind] =
            s_kind_total_ms[kind] = 0;
        s_kind_saves[kind] = 0;
      }
      NOTICE_LOG_FMT(ROLLBACK, "Save device-state sections, ms each: {}",
                     DescribeStateSections(s_save_section_ms, s_section_saves));
      NOTICE_LOG_FMT(ROLLBACK, "Load device-state sections, ms each: {}",
                     DescribeStateSections(s_load_section_ms, s_section_loads));
      s_save_wait_ms = s_save_setup_ms = s_save_state_ms = s_save_memory_ms = s_save_cache_ms =
          s_save_finish_ms = 0;
      s_timed_saves = 0;
      s_save_section_ms.clear();
      s_load_section_ms.clear();
      s_section_saves = s_section_loads = 0;
      s_logged_rerun_boundaries = s_rerun_boundaries;
      s_logged_live_boundaries = s_live_boundaries;
      s_logged_counters = now;
      s_drain_ms = s_memory_ms = s_jit_ms = s_state_ms = s_finish_ms = 0;
    }
  }
  return true;
}

bool SnapshotRing::Capture(Core::System& system, MachineImage* image, bool stop_journal)
{
  Common::UniqueBuffer<u8> state;
  std::size_t state_size;
  VideoCommon_SyncGpu();
  {
    SnapshotScope scope;
    state_size = State::SaveToBufferForRollback(system, state);
  }
  if (state_size == 0)
    return false;
  image->state.assign(state.data(), state.data() + state_size);
  auto& memory = system.GetMemory();
  image->mem1.assign(memory.GetRAM(), memory.GetRAM() + memory.GetRamSize());
  if (memory.GetEXRAM())
    image->mem2.assign(memory.GetEXRAM(), memory.GetEXRAM() + memory.GetExRamSize());
  else
    image->mem2.clear();
  image->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
  if (stop_journal)
  {
    if (IOS::HLE::FS::HostFileSystem* nand = HostNand(system))
      nand->JournalStop();
  }
  return true;
}

bool SnapshotRing::LoadMachineImage(Core::System& system, MachineImage image, s64 frame)
{
  auto& memory = system.GetMemory();
  if (image.state.empty() || image.mem1.size() != memory.GetRamSize() ||
      image.mem2.size() != (memory.GetEXRAM() ? memory.GetExRamSize() : 0) ||
      image.l1_cache.size() != memory.GetL1CacheSize())
  {
    ERROR_LOG_FMT(CORE, "Rollback: a keyframe for frame {} doesn't fit this machine", frame);
    return false;
  }
  Slot* slot = Find(frame);
  if (!slot)
  {
    slot = &m_slots[m_next];
    m_next = (m_next + 1) % m_slots.size();
  }
  Forget(slot);
  slot->state.reset(image.state.size());
  std::memcpy(slot->state.data(), image.state.data(), image.state.size());
  slot->state_size = image.state.size();
  slot->mem1 = std::move(image.mem1);
  slot->mem2 = std::move(image.mem2);
  slot->l1_cache = std::move(image.l1_cache);
  slot->frame = frame;
  slot->nand_journal_mark = 0;
  slot->tmem_in_state = true;
  return LoadSlot(system, frame, true);
}

std::optional<u64> SnapshotRing::RamChecksum(s64 frame) const
{
  const Slot* slot = Find(frame);
  if (!slot || slot->state_size == 0)
    return std::nullopt;
  if (slot->cow_id != 0)
    return Cow::Checksum(slot->cow_id);
  constexpr u32 mem2_physical = 0x10000000u;
  return ChunkSum(0, slot->mem1.data(), slot->mem1.size()) +
         ChunkSum(mem2_physical, slot->mem2.data(), slot->mem2.size());
}

std::span<const u8> SnapshotRing::LastState() const
{
  const Slot& slot = m_slots[m_last];
  return {slot.state.data(), slot.state_size};
}

std::optional<GCPadStatus> InputOverride(int port)
{
  if (const auto pad = RawInputOverride(port))
    return InputGate::GatePad(port, *pad);
  return std::nullopt;
}

std::optional<GCPadStatus> RawInputOverride(int port)
{
  if (const RingPort* session_port = RingPort::Active())
    return session_port->Pad(port);
  if (auto pad = Harness::InputOverride(port))
    return pad;
  if (auto pad = Orca::UX::ReplayPlayback::PadOverride(port))
    return pad;
  if (Orca::SessionActive())
    return Orca::Net::DecodePad(Orca::Net::Pad{});
  return std::nullopt;
}

namespace
{
u64 HostFloatControl()
{
#if defined(_M_X86_64) || defined(__x86_64__)
  return _mm_getcsr();
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM64EC))
  return _ReadStatusReg(ARM64_FPCR);
#elif defined(__aarch64__)
  u64 fpcr;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
  return fpcr;
#else
  return 0;
#endif
}

class HostFloatScope
{
public:
  explicit HostFloatScope(PowerPC::PowerPCState& ppc_state) : m_ppc_state(ppc_state)
  {
    const u64 guest = HostFloatControl();
    Common::FPU::LoadDefaultSIMDState();
    static bool s_logged = false;
    if (!s_logged && guest != HostFloatControl())
    {
      s_logged = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Frame hook: the CPU thread arrived in the guest's floating-point mode "
                     "({:#x}); the hook runs in the host's ({:#x})",
                     guest, HostFloatControl());
    }
  }
  ~HostFloatScope() { PowerPC::RoundingModeUpdated(m_ppc_state); }
  HostFloatScope(const HostFloatScope&) = delete;
  HostFloatScope& operator=(const HostFloatScope&) = delete;

private:
  PowerPC::PowerPCState& m_ppc_state;
};
}

namespace
{
Orca::Net::Pad ReadLocalPad(int local_seat)
{
  const bool lead = local_seat == OnlineMatch::LocalSeat();
  int ordinal = lead ? 0 : Orca::Online::LocalIndex(local_seat);
  if (!lead && ordinal < 0 && !Orca::Online::InRoom())
    ordinal = OnlineMatch::LocalOrdinal(local_seat);
  if (ordinal < 0)
    return Orca::Net::EncodePad(Orca::UX::NeutralPad());
  static std::array<Orca::UX::OrbCombo, Orca::UX::MAX_LOCAL> co_combos{};
  const auto filter = [&](GCPadStatus pad, bool first, bool live) {
    return lead ? Orca::UX::FilterLocalPad(pad, first, live) :
        Orca::UX::FilterCoSeatPad(pad, co_combos[std::min(ordinal, Orca::UX::MAX_LOCAL - 1)],
                                first, live);
  };
  const RingPort* const ring = RingPort::Active();
  const bool first_run = ring ? !ring->Resimulating() : !IsResimulating();
  if (const auto scripted = Harness::InputOverride(local_seat))
  {
    if (!IsResimulating())
      Orca::Activity::NoteLocalPad(
          Orca::Activity::PAD_SCRIPT | static_cast<u32>(local_seat), *scripted);
    return Orca::Net::EncodePad(filter(*scripted, first_run, true));
  }
  const bool live = ControlReference::GetInputGate();
  if (const auto from_app = Orca::Events::LocalPad(ordinal, !IsResimulating()))
    return Orca::Net::EncodePad(filter(
        *from_app, first_run, live || InputCommon::VirtualPadOnly()));
  if (!lead)
    return Orca::Net::EncodePad(Orca::UX::NeutralPad());
  if (const auto adapter = Orca::UX::OwnAdapterPad())
  {
    if (!IsResimulating())
      Orca::Activity::NoteLocalPad(Orca::Activity::PAD_DOLPHIN, *adapter);
    return Orca::Net::EncodePad(filter(*adapter, first_run, true));
  }
  g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
  g_controller_interface.UpdateInput();
  const GCPadStatus pad = Pad::GetStatus(0);
  if (!IsResimulating())
    Orca::Activity::NoteLocalPad(Orca::Activity::PAD_DOLPHIN, pad);
  return Orca::Net::EncodePad(filter(pad, first_run, live));
}
}

u64 HostFloatControlForTests()
{
  return HostFloatControl();
}

double LastFrameHeldMs()
{
  return s_frame_held_ms;
}

int LastFrameHeldFrames()
{
  return s_frame_held_frames;
}

namespace
{
std::atomic<bool> s_vi_pending{false};
std::atomic<bool> s_vi_tail{false};
std::atomic<bool> s_vi_guard_requested{false};
bool s_hook_seen = false;
u64 s_hook_hits = 0;
u64 s_tail_steps = 0;

struct ViWindow
{
  u64 fields = 0;
  u64 hooks = 0;
  u64 tail_steps = 0;
  double throttle_ms = 0;
  double step_ms = 0;
  double max_step_ms = 0;
  double slept_ms = 0;
  std::chrono::steady_clock::time_point start{};
};
ViWindow s_vi_window;

constexpr double FRAME_BUDGET_MS = 1000.0 / 59.94;
constexpr std::size_t FRAME_WORK_DEPTHS = 5;

struct FrameWorkByDepth
{
  u64 frames = 0;
  u64 over_budget = 0;
  double total_ms = 0;
  double max_ms = 0;
};

struct FrameWork
{
  std::array<FrameWorkByDepth, FRAME_WORK_DEPTHS> in_fights{};
  FrameWorkByDepth outside_fights{};
};

FrameWork s_frame_work;
std::chrono::steady_clock::time_point s_work_start{};
u64 s_work_rerun_stops_at_start = 0;
std::chrono::nanoseconds s_boundary_waited{};
std::chrono::nanoseconds s_work_waited_at_start{};
double s_work_slept_at_start = 0.0;
bool s_boundary_in_fight = false;
bool s_drawing_skipped = false;
bool s_work_in_fight = false;

void AddFrameWork(FrameWorkByDepth& bucket, double work_ms)
{
  ++bucket.frames;
  if (work_ms > FRAME_BUDGET_MS)
    ++bucket.over_budget;
  bucket.total_ms += work_ms;
  bucket.max_ms = std::max(bucket.max_ms, work_ms);
}

void NoteFrameWork(std::chrono::steady_clock::time_point work_end, u64 rerun_stops,
                   double slept_ms)
{
  if (s_work_start != std::chrono::steady_clock::time_point{} && Orca::Online::Enabled())
  {
    const double waited_ms =
        std::chrono::duration<double, std::milli>(s_boundary_waited - s_work_waited_at_start)
            .count();
    const double throttled_ms = std::max(0.0, slept_ms - s_work_slept_at_start);
    const double work_ms =
        std::chrono::duration<double, std::milli>(work_end - s_work_start).count() - waited_ms -
        throttled_ms;
    const u64 depth = rerun_stops - s_work_rerun_stops_at_start;
    if (s_work_in_fight)
    {
      AddFrameWork(s_frame_work.in_fights[std::min<u64>(depth, FRAME_WORK_DEPTHS - 1)],
                   work_ms);
    }
    else
    {
      AddFrameWork(s_frame_work.outside_fights, work_ms);
    }
  }
}

std::string DescribeFrameWorkBucket(const FrameWorkByDepth& bucket)
{
  if (bucket.frames == 0)
    return "none";
  return fmt::format("{} frames, {:.2f} ms avg, {:.2f} max, {} over {:.1f} ms ({:.2f}%)",
                     bucket.frames, bucket.total_ms / bucket.frames, bucket.max_ms,
                     bucket.over_budget, FRAME_BUDGET_MS,
                     100.0 * bucket.over_budget / bucket.frames);
}

bool EnvOff(const char* name)
{
  const char* env = std::getenv(name);
  return env && *env == '0';
}

bool ViBoundaryEnabled()
{
  static const bool on = [] {
    const char* env = std::getenv("ORCA_VI_BOUNDARY");
    return !(env && *env == '0');
  }();
  static const bool test_offline = [] {
    const char* env = std::getenv("ORCA_TEST_VI_BOUNDARY");
    return env && *env == '1' && Orca::SessionActive();
  }();
  return on && (Orca::Online::Enabled() || test_offline);
}
void ProcessBoundary(const Core::CPUThreadGuard& guard, bool at_vi);
}

void NoteBoundaryWait(std::chrono::nanoseconds waited)
{
  s_boundary_waited += waited;
}

void SlowFrameShare(u64* frames, u64* over_budget)
{
  *frames = s_frame_work.in_fights[1].frames + s_frame_work.in_fights[2].frames;
  *over_budget = s_frame_work.in_fights[1].over_budget + s_frame_work.in_fights[2].over_budget;
}

std::string DescribeFrameWork()
{
  static constexpr std::array<const char*, FRAME_WORK_DEPTHS> names = {
      "no rollback", "1-frame rollbacks", "2-frame rollbacks", "3-frame rollbacks",
      "4 or more frames"};
  std::string text = "frame work in fights:";
  for (std::size_t depth = 0; depth < FRAME_WORK_DEPTHS; ++depth)
  {
    text += fmt::format(" {}: {};", names[depth],
                        DescribeFrameWorkBucket(s_frame_work.in_fights[depth]));
  }
  text += fmt::format(" outside fights: {}", DescribeFrameWorkBucket(s_frame_work.outside_fights));
  return text;
}

bool BoundaryInFight()
{
  return s_boundary_in_fight;
}

bool DrawingSkipped()
{
  return s_drawing_skipped;
}

void ResetFrameWork()
{
  s_frame_work = FrameWork{};
  s_work_start = std::chrono::steady_clock::time_point{};
}

bool ViBoundaryActive()
{
  return ViBoundaryEnabled();
}

bool ViBoundaryRunning()
{
  return s_hook_seen && ViBoundaryEnabled();
}

void NoteViTailSteps(u64 steps)
{
  s_tail_steps += steps;
}

void SignalViBoundary()
{
  if (!ViBoundaryEnabled() || !s_hook_seen)
    return;
  s_vi_tail.store(false, std::memory_order_release);
  s_vi_pending.store(true, std::memory_order_release);
}

bool IsViBoundaryPending()
{
  return s_vi_pending.load(std::memory_order_acquire);
}

void UpdatePreciseViTailArm(bool next_is_boundary)
{
  s_vi_tail.store(false, std::memory_order_release);
  s_vi_guard_requested.store(next_is_boundary && ViBoundaryRunning(),
                             std::memory_order_release);
}

bool ConsumePreciseViGuardRequest()
{
  return s_vi_guard_requested.exchange(false, std::memory_order_acq_rel);
}

void ArmPreciseViTailFromGuard()
{
  if (ViBoundaryEnabled())
    s_vi_tail.store(true, std::memory_order_release);
}

bool IsPreciseViTailArmed()
{
  return s_vi_tail.load(std::memory_order_acquire);
}

namespace
{
bool StageDiscReal()
{
  static const bool on = [] {
    const char* value = std::getenv("ORCA_STAGE_DISC");
    return !value || std::string_view(value) != "fast";
  }();
  if (!on || !Orca::Online::Enabled() || !Core::IsCPUThread())
    return false;
  const Core::CPUThreadGuard guard(Core::System::GetInstance());
  const std::optional<Orca::JitWarm::Scene> scene = Orca::JitWarm::CurrentScene(guard);
  return scene && Orca::JitWarm::SceneName(guard, scene->name) == "scMelee";
}

struct LoadProbe
{
  std::chrono::steady_clock::time_point last_end{};
  u64 resim_stops = 0;
  Cow::Counters cow{};
  GpuWorkProbe::Totals gpu{};
  int lines = 0;
};
LoadProbe s_load_probe;
constexpr double LOAD_PROBE_SLOW_MS = 20;
constexpr int LOAD_PROBE_MAX_LINES = 400;

void ProbeField(Core::System& system, std::chrono::steady_clock::time_point throttle_start,
                std::chrono::steady_clock::time_point step_start,
                std::chrono::steady_clock::time_point step_end, u64 resim_stops, u64 field)
{
  LoadProbe& p = s_load_probe;
  const Cow::Counters cow = Cow::GetCounters();
  const GpuWorkProbe::Totals gpu = GpuWorkProbe::Read();
  const double save_ms = std::exchange(s_probe_save_ms, 0.0);
  const u64 saves = std::exchange(s_probe_saves, 0);
  if (p.last_end != std::chrono::steady_clock::time_point{} && p.lines < LOAD_PROBE_MAX_LINES)
  {
    const auto ms = [](auto from, auto to) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    };
    const double emulate_ms = ms(p.last_end, throttle_start);
    const double boundary_ms = ms(step_start, step_end);
    if (emulate_ms + boundary_ms > LOAD_PROBE_SLOW_MS)
    {
      std::string scene = "?";
      {
        const Core::CPUThreadGuard guard(system);
        if (const auto now = Orca::JitWarm::CurrentScene(guard))
          scene = Orca::JitWarm::SceneName(guard, now->name);
      }
      ++p.lines;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Load probe: field {} in {}: {:.1f} ms total, emulation {:.1f} ms, boundary "
                     "{:.1f} ms, snapshot saves {:.1f} ms ({} saves), {} frames resimulated, "
                     "{} write faults, {} pages copied{}; {}",
                     field, scene.empty() ? "?" : scene, emulate_ms + boundary_ms, emulate_ms,
                     boundary_ms, save_ms, saves, resim_stops - p.resim_stops,
                     cow.faults - p.cow.faults, cow.pages_copied - p.cow.pages_copied,
                     StageDiscReal() ? ", real disc speed" : "",
                     GpuWorkProbe::Describe(p.gpu, gpu));
    }
  }
  p.last_end = step_end;
  p.resim_stops = resim_stops;
  p.cow = cow;
  p.gpu = gpu;
}
}

namespace
{
bool s_early_armed = false;
std::chrono::steady_clock::time_point s_early_frame_start{};
std::chrono::steady_clock::time_point s_early_due{};

std::chrono::microseconds EarlyReadOffset()
{
  static const std::chrono::microseconds offset = [] {
    const char* env = std::getenv("ORCA_EARLY_READ_MS");
    const double ms = env && *env ? std::clamp(std::atof(env), 0.0, 15.0) : 5.0;
    return std::chrono::microseconds(static_cast<s64>(ms * 1000));
  }();
  return offset;
}

void ArmEarlyRead()
{
  s_early_armed = OnlineMatch::EarlyReadWanted();
  if (!s_early_armed)
    return;
  s_early_frame_start = std::chrono::steady_clock::now();
  s_early_due = s_early_frame_start + EarlyReadOffset();
}

void FireEarlyRead(std::chrono::steady_clock::time_point now)
{
  s_early_armed = false;
  if (IsResimulating())
    return;
  HostFloatScope host_float(Core::System::GetInstance().GetPPCState());
  OnlineMatch::OnEarlyRead(ReadLocalPad,
                           std::chrono::duration<double, std::milli>(now - s_early_frame_start)
                               .count());
}

void EarlyReadBeforeBoundary(bool wait_until_due)
{
  if (!s_early_armed)
    return;
  if (wait_until_due)
  {
    const auto now = std::chrono::steady_clock::now();
    if (now < s_early_due)
      std::this_thread::sleep_until(s_early_due);
  }
  FireEarlyRead(std::chrono::steady_clock::now());
}
}

void EarlyReadCheck()
{
  if (!s_early_armed)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (now >= s_early_due)
    FireEarlyRead(now);
}

void RunPendingViBoundary(Core::System& system)
{
  static const bool s_disc_hook = [] {
    DVD::SetRealSpeedHook(StageDiscReal);
    return true;
  }();
  (void)s_disc_hook;
  if (!s_vi_pending.exchange(false, std::memory_order_acq_rel))
    return;
  const auto& ppc = system.GetPPCState();
  if (ppc.npc == 0)
    return;
  static u64 s_stops = 0;
  static u64 s_resim_stops = 0;
  const bool resimulating = IsResimulating();
  if (resimulating)
    ++s_resim_stops;
  else
    ++s_stops;
  const u64 ticks = system.GetCoreTiming().GetTicks();
  const u64 field_ticks = std::max<u64>(system.GetVideoInterface().GetTicksPerField(), 1);
  const u64 field = ticks / field_ticks;
  if (!resimulating && (s_stops <= 8 || field % 600 == 0))
  {
    const u64 regs = XXH3_64bits(ppc.gpr, sizeof(ppc.gpr));
    NOTICE_LOG_FMT(ROLLBACK,
                   "VI stop: field {} ticks {} pc {:08x} npc {:08x} regs {:016x} ({} stops, {} "
                   "while resimulating)",
                   field, ticks, ppc.pc, ppc.npc, regs, s_stops, s_resim_stops);
  }
  static const bool throttle_off = EnvOff("ORCA_VI_THROTTLE");
  const auto throttle_start = std::chrono::steady_clock::now();
  const double slept_before_throttle = system.GetCoreTiming().ThrottleSleptMs();
  if (!resimulating)
    EarlyReadBeforeBoundary(!throttle_off);
  if (!resimulating && !throttle_off)
    system.GetCoreTiming().ThrottleForBoundary(static_cast<s64>(ticks));
  const auto step_start = std::chrono::steady_clock::now();
  {
    const Core::CPUThreadGuard guard(system);
    ProcessBoundary(guard, true);
  }
  InputAge::Resumed();
  if (IsResimulating())
    s_early_armed = false;
  else
    ArmEarlyRead();
  if (resimulating)
    return;
  const auto step_end = std::chrono::steady_clock::now();
  NoteFrameWork(throttle_start, s_resim_stops, slept_before_throttle);
  s_work_start = step_start;
  s_work_slept_at_start = system.GetCoreTiming().ThrottleSleptMs();
  s_work_rerun_stops_at_start = s_resim_stops;
  s_work_waited_at_start = s_boundary_waited;
  s_work_in_fight = s_boundary_in_fight;
  ProbeField(system, throttle_start, step_start, step_end, s_resim_stops, field);
  ViWindow& w = s_vi_window;
  if (w.fields == 0)
  {
    w = ViWindow{};
    w.start = throttle_start;
    w.hooks = s_hook_hits;
    w.tail_steps = s_tail_steps;
    w.slept_ms = system.GetCoreTiming().ThrottleSleptMs();
  }
  ++w.fields;
  w.throttle_ms += std::chrono::duration<double, std::milli>(step_start - throttle_start).count();
  const double step_ms = std::chrono::duration<double, std::milli>(step_end - step_start).count();
  w.step_ms += step_ms;
  w.max_step_ms = std::max(w.max_step_ms, step_ms);
  if (w.fields >= 601)
  {
    const double seconds = std::chrono::duration<double>(step_end - w.start).count();
    const u64 n = w.fields - 1;
    NOTICE_LOG_FMT(ROLLBACK,
                   "VI pace: {} fields in {:.2f} s ({:.1f}/s), Brawl loops {} ({:.2f} per field), "
                   "throttle sleep {:.2f} ms avg ({:.2f} ms in all throttles), boundary work "
                   "{:.2f} ms avg ({:.2f} max), interpreted {:.0f} instructions per field",
                   n, seconds, n / std::max(seconds, 0.001), s_hook_hits - w.hooks,
                   static_cast<double>(s_hook_hits - w.hooks) / n, w.throttle_ms / n,
                   (system.GetCoreTiming().ThrottleSleptMs() - w.slept_ms) / n,
                   w.step_ms / n, w.max_step_ms,
                   static_cast<double>(s_tail_steps - w.tail_steps) / n);
    w.fields = 0;
  }
}

void OnScreenRefresh()
{
  if (!Orca::Online::Enabled() || IsResimulating() || ViBoundaryEnabled() ||
      s_frame_start_wall == std::chrono::steady_clock::time_point{})
  {
    return;
  }
  HostFloatScope host_float(Core::System::GetInstance().GetPPCState());
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                              s_frame_start_wall)
                        .count();
  OnlineMatch::OnScreenRefresh(ReadLocalPad, ms);
}

void OnFrameBoundary(const Core::CPUThreadGuard& guard)
{
  if (ViBoundaryEnabled())
  {
    if (!s_hook_seen)
      NOTICE_LOG_FMT(ROLLBACK, "Frame boundary: at the screen refresh from the next field");
    s_hook_seen = true;
    if (!IsResimulating())
      ++s_hook_hits;
    return;
  }
  EarlyReadBeforeBoundary(false);
  ProcessBoundary(guard, false);
  InputAge::Resumed();
  if (IsResimulating())
    s_early_armed = false;
  else
    ArmEarlyRead();
}

namespace
{
void ProcessBoundary(const Core::CPUThreadGuard& guard, bool at_vi)
{
  HostFloatScope host_float(guard.GetSystem().GetPPCState());
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      profile && !Orca::FrameHookLive(guard, *profile))
  {
    InputGate::Clear();
    s_frame_start_ticks = 0;
    s_frame_held_carry = 0;
    return;
  }
  Orca::Status::GameStarted();
  const RingPort* const port = RingPort::Active();
  if (!(port ? port->Resimulating() : IsResimulating()) && Orca::JitClearDue())
  {
    if (Diag::g_jit_code_log)
      Diag::JitCodeNote("the profile's JitClearFrame");
    guard.GetSystem().GetJitInterface().ClearSafe();
    NOTICE_LOG_FMT(ROLLBACK, "JIT cleared once: the loader's codes have landed");
  }
  TimeEndedFrame(guard.GetSystem());
  Orca::Events::NotifyBoundary(s_frame_shown, s_frame_held_ms, s_frame_held_frames);
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      !at_vi && profile && profile->frame_hook)
  {
    auto& ppc_state = guard.GetSystem().GetPPCState();
    ppc_state.pc = *profile->frame_hook;
    ppc_state.npc = *profile->frame_hook;
  }

  if (Orca::Online::Enabled())
  {
    const auto local_pad = [](int local_seat) { return ReadLocalPad(local_seat); };
    const auto local_pad_waiting = [](int local_seat) {
      if (!Orca::UX::OverlayKey::Pad().IsDown())
        return;
      if (Harness::InputOverride(local_seat))
        return;
      if (const auto from_app = Orca::Events::LocalPad(false))
      {
        Orca::UX::LocalPadWaiting(from_app->button);
        return;
      }
      if (const auto adapter = Orca::UX::OwnAdapterPad())
      {
        Orca::UX::LocalPadWaiting(adapter->button);
        return;
      }
      g_controller_interface.SetCurrentInputChannel(ciface::InputChannel::SerialInterface);
      g_controller_interface.UpdateInput();
      Orca::UX::LocalPadWaiting(Pad::GetStatus(0).button);
    };
    const auto on_frame = [&guard](int frame, bool resimulating,
                                   const std::vector<Orca::Events::PortInfo>& ports, bool alone) {
      Orca::Events::NotifyFrame(guard, frame, resimulating, ports, alone);
    };
    if (const auto rewound_to =
            OnlineMatch::OnBoundary(guard.GetSystem(), local_pad, on_frame, local_pad_waiting))
      Harness::RewindTo(*rewound_to);
  }
  else if (Orca::UX::ReplayPlayback::Pending())
  {
    Orca::UX::ApplyGamePatches(guard);
    Orca::UX::ReplayPlayback::Frame(guard, Orca::UX::ReplayPlayback::Clock());
    Orca::UX::RankedSet::HudFrame(guard, false);
    Orca::UX::ApplyToggledGamePatches(guard);
    Orca::UX::ReplayPlayback::Hold(guard);
  }

  Harness::OnFrameBoundary(guard);

  InputGate::OnBoundary(guard);

  if (Orca::SessionActive())
    guard.GetSystem().GetSerialInterface().RelatchInputs();

  if (Orca::SessionActive() && Orca::Perf::Measuring() && !IsResimulating())
    Orca::Perf::NotePaceScene(guard);

  if (Orca::SessionActive() && Orca::JitWarm::ScenesReadable() && !IsResimulating() &&
      !(RingPort::Active() && RingPort::Active()->CatchingUp()))
  {
    Orca::JitWarm::OnBoundary(guard);
    if (Orca::Perf::Measuring())
      Orca::Perf::NoteScene(Orca::JitWarm::SceneIsMatch(guard));
  }

  const bool rerunning = IsResimulating();
  static const u64 skip_draw_to = [] {
    const char* env = std::getenv("ORCA_TEST_SKIP_DRAW_TO");
    return env && *env ? static_cast<u64>(std::strtoull(env, nullptr, 10)) : u64{0};
  }();
  const bool test_skip = Orca::TestSkipRender() || s_live_boundaries < skip_draw_to;
  s_drawing_skipped = rerunning || test_skip;
  const bool final_rerun = rerunning && s_final_resim_frame.load(std::memory_order_relaxed);
  ++(rerunning && !final_rerun ? s_rerun_boundaries : s_live_boundaries);
  VideoCommon_RequestSkipRender(rerunning || test_skip);
  if (final_rerun && !test_skip)
    VideoCommon_ResumeAtNextFrame();
  VideoCommon_SetPresentSuppressed(rerunning || test_skip);
  s_frame_shown = !IsResimulating();
  if (Orca::Online::Enabled() && !IsResimulating())
    s_boundary_in_fight = Orca::JitWarm::SceneIsMatch(guard).value_or(false);
  if (Orca::SessionActive())
    Orca::Activity::OnBoundary(!IsResimulating());
  s_frame_start_ticks = guard.GetSystem().GetCoreTiming().GetTicks();
  s_frame_start_wall = std::chrono::steady_clock::now();
}
}
}
