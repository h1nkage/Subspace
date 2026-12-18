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
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/HitboxView.h"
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
#include "Core/Orca/UX/Rumble.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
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
std::atomic<bool> s_scene_hidden{false};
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

bool SceneHidden()
{
  return s_scene_hidden.load(std::memory_order_relaxed);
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

namespace
{
struct LoadDrainStats
{
  u64 loads = 0;
  double total_ms = 0.0;
  double max_ms = 0.0;
  u64 aborted = 0;
  double memory_ms = 0.0;
  double code_ms = 0.0;
  double state_ms = 0.0;
  double graphics_ms = 0.0;
  double rest_ms = 0.0;
};
LoadDrainStats s_load_drain;

struct KeptRange
{
  u32 address;
  u32 size;
};

const std::vector<KeptRange>& KeptRanges()
{
  static const std::vector<KeptRange> ranges = [] {
    std::vector<KeptRange> out;
    const std::string text = Orca::GetEnv("ORCA_TEST_KEEP_RANGES");
    std::size_t at = 0;
    while (at < text.size())
    {
      std::size_t comma = text.find(',', at);
      if (comma == std::string::npos)
        comma = text.size();
      const std::string part = text.substr(at, comma - at);
      at = comma + 1;
      const std::size_t dash = part.find('-');
      if (dash == std::string::npos)
        continue;
      const u32 start = static_cast<u32>(std::strtoul(part.substr(0, dash).c_str(), nullptr, 16));
      const u32 end = static_cast<u32>(std::strtoul(part.substr(dash + 1).c_str(), nullptr, 16));
      if (end > start)
        out.push_back(KeptRange{start, end - start});
    }
    for (const KeptRange& range : out)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Test: snapshot loads keep {:08x}-{:08x} as it is",
                     range.address, range.address + range.size);
    }
    return out;
  }();
  return ranges;
}

u8* KeptHost(Memory::MemoryManager& memory, const KeptRange& range)
{
  const u32 physical = range.address & 0x1FFFFFFF;
  if (physical + u64{range.size} <= memory.GetRamSize())
    return memory.GetRAM() + physical;
  constexpr u32 EXRAM_PHYSICAL = 0x10000000;
  if (memory.GetEXRAM() && physical >= EXRAM_PHYSICAL &&
      physical - EXRAM_PHYSICAL + u64{range.size} <= memory.GetExRamSize())
  {
    return memory.GetEXRAM() + (physical - EXRAM_PHYSICAL);
  }
  return nullptr;
}
}  // namespace

bool SnapshotRing::LoadSlot(Core::System& system, s64 frame, bool redisplay)
{
  Slot* slot = Find(frame);
  if (!slot || slot->state_size == 0)
  {
    ERROR_LOG_FMT(CORE, "Rollback: no snapshot for frame {}", frame);
    return false;
  }
  const auto drain_start = std::chrono::steady_clock::now();
  const bool target_captured =
      slot->video_capture && slot->video_capture->state.load(std::memory_order_acquire) ==
                                 RollbackVideoCapture::READY;
  const bool aborted = VideoCommon_DrainForLoad(target_captured);

  const auto start = std::chrono::steady_clock::now();
  if (Orca::Online::Enabled())
  {
    const double drain_ms = std::chrono::duration<double, std::milli>(start - drain_start).count();
    ++s_load_drain.loads;
    if (aborted)
      ++s_load_drain.aborted;
    s_load_drain.total_ms += drain_ms;
    s_load_drain.max_ms = std::max(s_load_drain.max_ms, drain_ms);
  }
  auto& memory = system.GetMemory();
  std::vector<std::vector<u8>> kept;
  for (const KeptRange& range : KeptRanges())
  {
    const u8* const host = KeptHost(memory, range);
    kept.emplace_back(host ? std::vector<u8>(host, host + range.size) : std::vector<u8>());
  }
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
  for (std::size_t i = 0; i < kept.size(); ++i)
  {
    u8* const host = KeptHost(memory, KeptRanges()[i]);
    if (!host || kept[i].empty())
      continue;
    Cow::PrepareHostWrite(host, kept[i].size());
    std::memcpy(host, kept[i].data(), kept[i].size());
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
  const double graphics_restore_ms = VideoCommon_TakeQueuedLoadMs();
  if (Orca::Online::Enabled())
  {
    const auto part_ms = [](auto from, auto to) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    };
    s_load_drain.memory_ms += part_ms(start, memory_done);
    s_load_drain.code_ms += part_ms(memory_done, jit_done);
    s_load_drain.state_ms += part_ms(jit_done, state_done) - graphics_restore_ms;
    s_load_drain.graphics_ms += graphics_restore_ms;
    s_load_drain.rest_ms += part_ms(state_done, std::chrono::steady_clock::now());
  }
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
struct IdleCounts
{
  u64 started = 0;
  u64 finished = 0;
  u64 in_time = 0;
  std::array<u64, 3> finished_by_depth{};
  std::array<u64, 3> in_time_by_depth{};
  std::array<double, 3> margin_ms_by_depth{};
  u64 missed_late_start = 0;
  double late_start_room_ms = 0.0;
  double late_start_needed_ms = 0.0;
  u64 missed_slow = 0;
  double slow_predicted_ms = 0.0;
  double slow_took_ms = 0.0;
};
IdleCounts s_idle;
double s_idle_room_ms = 0.0;
double s_idle_predicted_ms = 0.0;
bool s_idle_step = false;
TimePoint s_idle_deadline{};
TimePoint s_idle_started_at{};
int s_idle_depth = 0;
double s_idle_load_now_ms = 0;
double s_idle_load_ms = 3.0;
double s_idle_rerun_ms = 5.0;
constexpr double IDLE_AVERAGE_WEIGHT = 0.25;
constexpr double IDLE_MARGIN_MS = 1.0;
std::chrono::steady_clock::time_point s_work_start{};
u64 s_work_rerun_stops_at_start = 0;
std::chrono::nanoseconds s_boundary_waited{};
std::chrono::nanoseconds s_work_waited_at_start{};
double s_work_slept_at_start = 0.0;
bool s_boundary_in_fight = false;
struct LogicStepCounts
{
  u64 one = 0;
  u64 none = 0;
  u64 several = 0;
};
LogicStepCounts s_logic_steps_in_fights;
u32 s_logic_steps_this_field = 0;
bool s_logic_field_counted = false;
bool s_logic_field_in_match = false;
u64 s_fight_frames = 0;

void TallyLogicSteps()
{
  if (!s_logic_field_in_match)
  {
    s_fight_frames = 0;
    return;
  }
  if (!s_logic_field_counted)
    return;
  ++s_fight_frames;
  if (s_logic_steps_this_field == 1)
  {
    ++s_logic_steps_in_fights.one;
    return;
  }
  ++(s_logic_steps_this_field == 0 ? s_logic_steps_in_fights.none :
                                     s_logic_steps_in_fights.several);
  static u64 s_uneven_fields = 0;
  if (++s_uneven_fields <= 20 || s_uneven_fields % 100 == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Logic steps: a fight frame ran {} logic steps ({} frames into the "
                             "fight; so far {} with none, {} with two or more)",
                   s_logic_steps_this_field, s_fight_frames, s_logic_steps_in_fights.none,
                   s_logic_steps_in_fights.several);
  }
}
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
  if (s_load_drain.loads == 0)
  {
    text += "; rollback loads: none";
  }
  else
  {
    text += fmt::format("; rollback loads: {} ({} dropped the queued drawing), waited for the "
                        "graphics thread {:.2f} ms avg, {:.2f} max",
                        s_load_drain.loads, s_load_drain.aborted,
                        s_load_drain.total_ms / s_load_drain.loads, s_load_drain.max_ms);
    text += fmt::format("; inside a load after that wait: memory {:.2f} ms, code cache {:.2f}, "
                        "graphics state {:.2f}, other state {:.2f}, rest {:.2f} (averages)",
                        s_load_drain.memory_ms / s_load_drain.loads,
                        s_load_drain.code_ms / s_load_drain.loads,
                        s_load_drain.graphics_ms / s_load_drain.loads,
                        s_load_drain.state_ms / s_load_drain.loads,
                        s_load_drain.rest_ms / s_load_drain.loads);
    if (s_load_drain.aborted != 0)
    {
      text += fmt::format("; graphics thread when the drop was asked: {}",
                          VideoCommon_DescribeAbortWaits());
    }
  }
  text += fmt::format("; fight frames by logic steps: one {}, none {}, two or more {}",
                      s_logic_steps_in_fights.one, s_logic_steps_in_fights.none,
                      s_logic_steps_in_fights.several);
  if (s_idle.started != 0)
  {
    text += fmt::format("; idle rollbacks: {} started, {} finished, {} of them before the deadline",
                        s_idle.started, s_idle.finished, s_idle.in_time);
    static constexpr std::array<const char*, 3> depth_names = {"1 frame", "2 frames",
                                                               "3 or more"};
    for (std::size_t bucket = 0; bucket < depth_names.size(); ++bucket)
    {
      const u64 finished = s_idle.finished_by_depth[bucket];
      if (finished == 0)
        continue;
      const double margin = s_idle.margin_ms_by_depth[bucket] / finished;
      text += fmt::format(", {}: {} of {} in time, ended {:.1f} ms {} the deadline on average",
                          depth_names[bucket], s_idle.in_time_by_depth[bucket], finished,
                          std::abs(margin), margin >= 0.0 ? "before" : "after");
    }
  }
  if (s_idle.missed_late_start != 0)
  {
    text += fmt::format("; idle rollbacks that missed because they started with too little time: "
                        "{} ({:.1f} ms left, {:.1f} needed, averages)",
                        s_idle.missed_late_start,
                        s_idle.late_start_room_ms / s_idle.missed_late_start,
                        s_idle.late_start_needed_ms / s_idle.missed_late_start);
  }
  if (s_idle.missed_slow != 0)
  {
    text += fmt::format("; idle rollbacks that missed because they took longer than predicted: "
                        "{} ({:.1f} ms predicted, {:.1f} taken, averages)",
                        s_idle.missed_slow, s_idle.slow_predicted_ms / s_idle.missed_slow,
                        s_idle.slow_took_ms / s_idle.missed_slow);
  }
  text += fmt::format("; pictures: {}", VideoCommon_DescribePictures());
  return text;
}

bool TakeIdleStep()
{
  return std::exchange(s_idle_step, false);
}

void FinishIdleWait()
{
  auto& timing = Core::System::GetInstance().GetCoreTiming();
  if (s_idle_deadline != TimePoint{})
  {
    const TimePoint now = Clock::now();
    ++s_idle.finished;
    if (now <= s_idle_deadline)
      ++s_idle.in_time;
    const std::size_t depth_bucket = static_cast<std::size_t>(std::clamp(s_idle_depth, 1, 3) - 1);
    ++s_idle.finished_by_depth[depth_bucket];
    if (now <= s_idle_deadline)
      ++s_idle.in_time_by_depth[depth_bucket];
    s_idle.margin_ms_by_depth[depth_bucket] +=
        std::chrono::duration<double, std::milli>(s_idle_deadline - now).count();
    const double total_ms =
        std::chrono::duration<double, std::milli>(now - s_idle_started_at).count();
    if (now > s_idle_deadline)
    {
      if (s_idle_room_ms < s_idle_predicted_ms)
      {
        ++s_idle.missed_late_start;
        s_idle.late_start_room_ms += s_idle_room_ms;
        s_idle.late_start_needed_ms += s_idle_predicted_ms;
      }
      else
      {
        ++s_idle.missed_slow;
        s_idle.slow_predicted_ms += s_idle_predicted_ms;
        s_idle.slow_took_ms += total_ms;
      }
    }
    const double rerun_ms = (total_ms - s_idle_load_now_ms) / std::max(s_idle_depth, 1);
    s_idle_rerun_ms += (rerun_ms - s_idle_rerun_ms) * IDLE_AVERAGE_WEIGHT;
    if (s_idle.finished <= 10 || s_idle.finished % 200 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Idle rollback {}: {} frames back took {:.1f} ms (load {:.1f}), ended "
                     "{:.1f} ms {} the deadline; averages: load {:.1f} ms, {:.1f} ms a frame",
                     s_idle.finished, s_idle_depth, total_ms, s_idle_load_now_ms,
                     std::abs(std::chrono::duration<double, std::milli>(now - s_idle_deadline)
                                  .count()),
                     now <= s_idle_deadline ? "before" : "after", s_idle_load_ms,
                     s_idle_rerun_ms);
    }
    s_idle_deadline = TimePoint{};
  }
  if (!EnvOff("ORCA_VI_THROTTLE"))
    timing.ThrottleForBoundary(static_cast<s64>(timing.GetTicks()));
}

bool BoundaryInFight()
{
  return s_boundary_in_fight;
}

bool DrawingSkipped()
{
  return s_drawing_skipped;
}

void NoteLogicStep()
{
  ++s_logic_steps_this_field;
}

void ResetFrameWork()
{
  s_idle = IdleCounts{};
  s_frame_work = FrameWork{};
  s_work_start = std::chrono::steady_clock::time_point{};
  s_load_drain = LoadDrainStats{};
  VideoCommon_ResetAbortWaits();
  VideoCommon_ResetPictures();
  s_logic_steps_in_fights = LogicStepCounts{};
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

namespace
{
bool WaitForIdleRollback(Core::System& system, u64 ticks)
{
  static const bool wanted = Orca::GetEnv("ORCA_TEST_IDLE_ROLLBACK") == "1";
  if (!wanted)
    return false;
  constexpr auto SLICE = std::chrono::milliseconds(1);
  constexpr auto STOP_BEFORE_DEADLINE = std::chrono::milliseconds(3);
  static bool s_logged = false;
  if (!s_logged)
  {
    s_logged = true;
    NOTICE_LOG_FMT(ROLLBACK, "Idle rollbacks: on (test switch)");
  }
  HostFloatScope host_float(system.GetPPCState());
  const TimePoint deadline = system.GetCoreTiming().GetTargetHostTime(static_cast<s64>(ticks));
  const TimePoint start = Clock::now();
  bool start_now = false;
  int depth = 0;
  double predicted_ms = 0.0;
  while (true)
  {
    depth = OnlineMatch::IdleDepth();
    const TimePoint now = Clock::now();
    if (depth > 0)
    {
      const double cost_ms = depth * s_idle_rerun_ms + s_idle_load_ms + IDLE_MARGIN_MS;
      predicted_ms = cost_ms - IDLE_MARGIN_MS;
      const TimePoint start_at =
          deadline - std::chrono::duration_cast<Clock::duration>(
                         std::chrono::duration<double, std::milli>(cost_ms));
      if (now + SLICE > start_at)
      {
        start_now = true;
        break;
      }
    }
    else if (deadline - now <= STOP_BEFORE_DEADLINE)
    {
      break;
    }
    std::this_thread::sleep_for(SLICE);
  }
  NoteBoundaryWait(Clock::now() - start);
  if (start_now)
  {
    ++s_idle.started;
    s_idle_deadline = deadline;
    s_idle_started_at = Clock::now();
    s_idle_depth = depth;
    s_idle_load_now_ms = 0;
    s_idle_predicted_ms = predicted_ms;
    s_idle_room_ms =
        std::chrono::duration<double, std::milli>(deadline - s_idle_started_at).count();
  }
  return start_now;
}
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
  const bool trace = !resimulating && Diag::FrameTraceOn();
  if (trace)
    Diag::TraceEvent('S', ticks, static_cast<u32>(field));
  if (!resimulating)
    EarlyReadBeforeBoundary(!throttle_off);
  s_idle_step = !resimulating && !throttle_off && WaitForIdleRollback(system, ticks);
  if (!resimulating && !throttle_off && !s_idle_step)
    system.GetCoreTiming().ThrottleForBoundary(static_cast<s64>(ticks));
  if (trace)
    Diag::TraceEvent('W', ticks, static_cast<u32>(field));
  const auto step_start = std::chrono::steady_clock::now();
  {
    const Core::CPUThreadGuard guard(system);
    ProcessBoundary(guard, true);
    if (Diag::CatchUpProfile())
    {
      const RingPort* const port = RingPort::Active();
      const bool catching = port && port->CatchingUp();
      const bool fight = catching && Orca::JitWarm::SceneIsMatch(guard).value_or(false);
      const auto boundary = std::chrono::steady_clock::now() - step_start;
      Diag::CatchUpBoundary(system, catching, fight,
                            std::chrono::duration<double, std::milli>(boundary).count());
    }
  }
  if (trace)
    Diag::TraceEvent('B', ticks, static_cast<u32>(field));
  if (s_idle_deadline != TimePoint{} && !resimulating && s_idle_load_now_ms == 0)
  {
    s_idle_load_now_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - s_idle_started_at).count();
    s_idle_load_ms += (s_idle_load_now_ms - s_idle_load_ms) * IDLE_AVERAGE_WEIGHT;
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
  if (Diag::FrameTraceOn() && !IsResimulating())
    Diag::TraceEvent('H', guard.GetSystem().GetCoreTiming().GetTicks(), 0);
  const auto boundary_start = std::chrono::steady_clock::now();
  ProcessBoundary(guard, false);
  if (Diag::CatchUpProfile())
  {
    const RingPort* const port = RingPort::Active();
    const bool catching = port && port->CatchingUp();
    const bool fight = catching && Orca::JitWarm::SceneIsMatch(guard).value_or(false);
    const auto boundary = std::chrono::steady_clock::now() - boundary_start;
    Diag::CatchUpBoundary(guard.GetSystem(), catching, fight,
                          std::chrono::duration<double, std::milli>(boundary).count());
  }
  InputAge::Resumed();
  if (IsResimulating())
    s_early_armed = false;
  else
    ArmEarlyRead();
}

namespace
{
constexpr u32 PAD_SYSTEM_POINTER = 0x805A0040;
constexpr u32 PAD_ALARM_HANDLER = 0x80028B20;
constexpr u32 ALARM_FIRE = 0x08;
constexpr u32 ALARM_PERIOD = 0x18;
constexpr u32 ALARM_START = 0x20;
constexpr u32 OS_SYSTEM_TIME_ADJUST = 0x800030D8;
constexpr u64 MICROSECONDS_PER_SECOND = 1000000;
constexpr u64 PAD_SAMPLE_TOLERANCE_US = 50;

u64 GuestU64(const Core::CPUThreadGuard& guard, u32 address)
{
  return (u64{PowerPC::MMU::HostRead<u32>(guard, address)} << 32) |
         PowerPC::MMU::HostRead<u32>(guard, address + 4);
}

void AlignPadSample(const Core::CPUThreadGuard& guard)
{
  static u64 s_alignments = 0;
  if (!Orca::SessionActive())
    return;
  const int after_poll_us = Orca::PadSampleAfterPollUs();
  if (after_poll_us <= 0)
    return;
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, pad_system) ||
      PowerPC::MMU::HostRead<u32>(guard, pad_system) != PAD_ALARM_HANDLER ||
      GuestU64(guard, pad_system + ALARM_PERIOD) == 0)
  {
    return;
  }
  auto& timers = guard.GetSystem().GetSystemTimers();
  const u64 time_base_per_second = timers.GetTicksPerSecond() / SystemTimers::TIMER_RATIO;
  const u64 start = timers.GetFakeTimeBase() + GuestU64(guard, OS_SYSTEM_TIME_ADJUST) +
                    time_base_per_second * static_cast<u64>(after_poll_us) / MICROSECONDS_PER_SECOND;
  const u64 tolerance = time_base_per_second * PAD_SAMPLE_TOLERANCE_US / MICROSECONDS_PER_SECOND;
  const u64 queued_fire = GuestU64(guard, pad_system + ALARM_FIRE);
  if (queued_fire + tolerance >= start && queued_fire <= start + tolerance)
    return;
  PowerPC::MMU::HostWrite<u32>(guard, static_cast<u32>(start >> 32), pad_system + ALARM_START);
  PowerPC::MMU::HostWrite<u32>(guard, static_cast<u32>(start), pad_system + ALARM_START + 4);
  if (s_alignments++ == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Pad sample: the pad thread's alarm moved to {} us after each field's first "
                   "controller poll ({})",
                   after_poll_us,
                   Orca::TestPadSampleAfterPoll() ? "set by a test switch" : "the default");
  }
  else if (!IsResimulating())
  {
    static u64 s_moved_again = 0;
    if (++s_moved_again <= 20 || s_moved_again % 100 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Pad sample: the pad thread's alarm moved again ({} times so far): this "
                     "field may get two controller samples or none",
                     s_moved_again);
    }
  }
}

constexpr u32 PAD_SLOTS = 0x40;
constexpr u32 PAD_SLOT_SIZE = 0x40;
constexpr u32 PAD_SLOT_ERROR = 0x38;
constexpr u32 PAD_SLOT_KIND = 0x3C;
constexpr u32 PAD_FLAGS = 0x34;
constexpr u8 PAD_USE_QUEUE = 0x08;
constexpr u32 PAD_ORIGINS = 0x804F6760;
constexpr u32 PAD_ORIGIN_SIZE = 0xC;
constexpr u32 PAD_ANALOG_MODE = 0x8059ECEC;
constexpr u32 PAD_ANALOG_MODE_MASK = 0x700;
constexpr u32 PAD_ANALOG_MODE_3 = 0x300;
constexpr u32 PAD_MAKE_STATUS = 0x8059ECF4;
constexpr u32 PAD_MAKE_STATUS_STANDARD = 0x8021658C;
constexpr int GAMECUBE_PORTS = 4;
constexpr u32 SI_ERROR_STATUS = 0x80000000;
constexpr u16 PAD_STATUS_BITS = 0x3FFF;
constexpr u16 PAD_USE_ORIGIN = 0x0080;
constexpr u16 PAD_GET_ORIGIN = 0x2000;
using PadSlot = std::array<u8, PAD_SLOT_SIZE>;

u8 ClampStick(u8 raw, u8 origin_byte)
{
  s8 value = static_cast<s8>(raw - 0x80);
  const s8 origin = static_cast<s8>(origin_byte);
  if (origin > 0)
  {
    const s8 lowest = static_cast<s8>(origin - 0x80);
    if (value < lowest)
      value = lowest;
  }
  else if (origin < 0)
  {
    const s8 highest = static_cast<s8>(origin + 0x7F);
    if (value > highest)
      value = highest;
  }
  return static_cast<u8>(value - origin);
}

u8 ClampTrigger(u8 value, u8 origin)
{
  return static_cast<u8>(std::max(value, origin) - origin);
}

std::optional<u32> PadSystemForAnchor(const Core::CPUThreadGuard& guard)
{
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, pad_system) ||
      PowerPC::MMU::HostRead<u32>(guard, pad_system) != PAD_ALARM_HANDLER)
  {
    return std::nullopt;
  }
  const bool standard_reads =
      PowerPC::MMU::HostRead<u32>(guard, PAD_MAKE_STATUS) == PAD_MAKE_STATUS_STANDARD &&
      (PowerPC::MMU::HostRead<u32>(guard, PAD_ANALOG_MODE) & PAD_ANALOG_MODE_MASK) ==
          PAD_ANALOG_MODE_3;
  if (!standard_reads)
  {
    static bool s_reported = false;
    if (!s_reported)
    {
      s_reported = true;
      NOTICE_LOG_FMT(ROLLBACK, "Pads: the game reads its controllers in an unexpected mode; "
                               "inputs are not written at the top of the frame");
    }
    return std::nullopt;
  }
  return pad_system;
}

std::optional<PadSlot> DecodeGameCubePad(const Core::CPUThreadGuard& guard, int port)
{
  auto& serial_interface = guard.GetSystem().GetSerialInterface();
  const u32 high = serial_interface.GetChannelInHi(port);
  const u32 low = serial_interface.GetChannelInLo(port);
  if (high & SI_ERROR_STATUS)
    return std::nullopt;
  const u16 status_buttons = static_cast<u16>(high >> 16) & PAD_STATUS_BITS;
  if (!(status_buttons & PAD_USE_ORIGIN) || (status_buttons & PAD_GET_ORIGIN))
    return std::nullopt;
  const u32 origin = PAD_ORIGINS + PAD_ORIGIN_SIZE * static_cast<u32>(port);
  const auto origin_byte = [&](u32 offset) {
    return PowerPC::MMU::HostRead<u8>(guard, origin + offset);
  };
  const u16 buttons = static_cast<u16>(status_buttons & ~PAD_USE_ORIGIN);
  PadSlot slot{};
  slot[2] = static_cast<u8>(buttons >> 8);
  slot[3] = static_cast<u8>(buttons);
  slot[6] = slot[2];
  slot[7] = slot[3];
  slot[0x30] = ClampStick(static_cast<u8>(high >> 8), origin_byte(2));
  slot[0x31] = ClampStick(static_cast<u8>(high), origin_byte(3));
  slot[0x32] = ClampStick(static_cast<u8>(low >> 24), origin_byte(4));
  slot[0x33] = ClampStick(static_cast<u8>(low >> 16), origin_byte(5));
  slot[0x34] = ClampTrigger(static_cast<u8>(low >> 8), origin_byte(6));
  slot[0x35] = ClampTrigger(static_cast<u8>(low), origin_byte(7));
  return slot;
}

u32 PadSlotAddress(u32 pad_system, int port)
{
  return pad_system + PAD_SLOTS + PAD_SLOT_SIZE * static_cast<u32>(port);
}

bool ResultsScreen(const Core::CPUThreadGuard& guard)
{
  static Orca::JitWarm::Scene s_scene{};
  static bool s_results = false;
  const std::optional<Orca::JitWarm::Scene> scene = Orca::JitWarm::CurrentScene(guard);
  if (!scene)
    return false;
  if (*scene != s_scene)
  {
    s_scene = *scene;
    s_results = Orca::JitWarm::SceneName(guard, scene->name) == "scVsResult";
  }
  return s_results;
}

void NoteTranslationOff(const Core::CPUThreadGuard& guard)
{
  static u64 s_translation_off = 0;
  auto& system = guard.GetSystem();
  const PowerPC::PowerPCState& ppc = system.GetPPCState();
  if (ppc.msr.DR)
    return;
  ++s_translation_off;
  if (s_translation_off > 10 && s_translation_off % 100 != 0)
    return;
  const RingPort* const port = RingPort::Active();
  const bool rerun = port ? port->Resimulating() : IsResimulating();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Frame boundary with address translation off at tick {} (pc {:08x}{}); {} so far",
                 system.GetCoreTiming().GetTicks(), ppc.pc, rerun ? ", re-run" : "",
                 s_translation_off);
}

void ProcessBoundary(const Core::CPUThreadGuard& guard, bool at_vi)
{
  const Diag::CrumbScope crumb("in the frame boundary code",
                               "running the game (after a frame boundary)");
  HostFloatScope host_float(guard.GetSystem().GetPPCState());
  NoteTranslationOff(guard);
  TallyLogicSteps();
  s_logic_field_counted = false;
  s_logic_field_in_match = false;
  s_logic_steps_this_field = 0;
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

  {
    const Orca::UX::GuardMemory hitbox_memory(guard);
    const bool rerun = port ? port->Resimulating() : IsResimulating();
    const bool watched_training =
        Orca::Online::Watching() && Orca::Brawl::HitboxView::InTraining(hitbox_memory);
    Orca::Brawl::HitboxView::Capture(hitbox_memory, !rerun || watched_training);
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

  if (at_vi)
    AlignPadSample(guard);

  if (Orca::SessionActive())
    Orca::UX::Rumble::Boundary(guard);

  const bool rerunning = IsResimulating();
  static const u64 skip_draw_to = [] {
    const char* env = std::getenv("ORCA_TEST_SKIP_DRAW_TO");
    return env && *env ? static_cast<u64>(std::strtoull(env, nullptr, 10)) : u64{0};
  }();
  const bool test_skip = Orca::TestSkipRender() || s_live_boundaries < skip_draw_to;
  static const bool results_redraw_off = Orca::GetEnv("ORCA_TEST_NO_RESULTS_REDRAW") == "1";
  const bool results_drawn = rerunning && !test_skip && !results_redraw_off &&
                             Orca::SessionActive() && ResultsScreen(guard);
  if (results_drawn)
  {
    static u64 s_results_drawn = 0;
    if (++s_results_drawn == 1 || s_results_drawn % 600 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Results screen: re-run frames are drawn ({} so far)",
                     s_results_drawn);
    }
  }
  const bool skip_drawing = (rerunning && !results_drawn) || test_skip;
  s_drawing_skipped = skip_drawing;
  const bool final_rerun = rerunning && s_final_resim_frame.load(std::memory_order_relaxed);
  const bool hide_scene = rerunning && !final_rerun && !test_skip &&
                          !(port && port->CatchingUp()) && Orca::TestResimHide();
  s_scene_hidden.store(hide_scene, std::memory_order_relaxed);
  if (hide_scene)
    Diag::NoteHiddenFrame();
  ++(rerunning && !final_rerun ? s_rerun_boundaries : s_live_boundaries);
  VideoCommon_RequestSkipRender(skip_drawing);
  if (final_rerun && !test_skip && !results_drawn)
    VideoCommon_ResumeAtNextFrame();
  VideoCommon_SetPresentSuppressed(rerunning || test_skip);
  s_frame_shown = !IsResimulating();
  if (Orca::Online::Enabled() && !IsResimulating())
    s_boundary_in_fight = Orca::JitWarm::SceneIsMatch(guard).value_or(false);
  if (Orca::SessionActive())
    Orca::Activity::OnBoundary(!IsResimulating());
  s_logic_field_in_match =
      Orca::SessionActive() && Orca::JitWarm::SceneIsMatch(guard).value_or(false);
  s_logic_field_counted = s_logic_field_in_match && !IsResimulating();
  s_frame_start_ticks = guard.GetSystem().GetCoreTiming().GetTicks();
  s_frame_start_wall = std::chrono::steady_clock::now();
}
}

void AnchorPads(const Core::CPUThreadGuard& guard)
{
  if (!Orca::PadAnchorOn())
    return;
  const std::optional<u32> pad_system = PadSystemForAnchor(guard);
  if (!pad_system)
    return;
  int anchored = 0;
  for (int port = 0; port < GAMECUBE_PORTS; ++port)
  {
    const u32 slot_address = PadSlotAddress(*pad_system, port);
    if (PowerPC::MMU::HostRead<u8>(guard, slot_address + PAD_SLOT_ERROR) != 0)
      continue;
    const std::optional<PadSlot> slot = DecodeGameCubePad(guard, port);
    if (!slot)
      continue;
    for (u32 offset = 0; offset < PAD_SLOT_SIZE; offset += 4)
    {
      const u32 word = (u32{(*slot)[offset]} << 24) | (u32{(*slot)[offset + 1]} << 16) |
                       (u32{(*slot)[offset + 2]} << 8) | (*slot)[offset + 3];
      PowerPC::MMU::HostWrite<u32>(guard, word, slot_address + offset);
    }
    ++anchored;
  }
  if (anchored == 0)
    return;
  if (Diag::FrameTraceOn() && !IsResimulating())
    Diag::TraceEvent('A', guard.GetSystem().GetCoreTiming().GetTicks(), anchored);
  const u8 flags = PowerPC::MMU::HostRead<u8>(guard, *pad_system + PAD_FLAGS);
  if (flags & PAD_USE_QUEUE)
    PowerPC::MMU::HostWrite<u8>(guard, static_cast<u8>(flags & ~PAD_USE_QUEUE),
                                *pad_system + PAD_FLAGS);
  static bool s_reported = false;
  if (!s_reported)
  {
    s_reported = true;
    NOTICE_LOG_FMT(ROLLBACK, "Pads: each frame's controller input is written at the top of the "
                             "game's frame ({} ports)",
                   anchored);
  }
}

void CheckAnchoredPads(const Core::CPUThreadGuard& guard)
{
  if (!Orca::PadAnchorOn() || IsResimulating())
    return;
  const std::optional<u32> pad_system = PadSystemForAnchor(guard);
  if (!pad_system)
    return;
  static u64 s_checks = 0;
  static u64 s_differed = 0;
  for (int port = 0; port < GAMECUBE_PORTS; ++port)
  {
    const u32 slot_address = PadSlotAddress(*pad_system, port);
    if (PowerPC::MMU::HostRead<u8>(guard, slot_address + PAD_SLOT_ERROR) != 0)
      continue;
    const std::optional<PadSlot> slot = DecodeGameCubePad(guard, port);
    if (!slot)
      continue;
    ++s_checks;
    std::string differences;
    for (u32 offset = 0; offset < PAD_SLOT_SIZE; ++offset)
    {
      if (offset > PAD_SLOT_ERROR && offset < PAD_SLOT_KIND)
        continue;
      const u8 game_byte = PowerPC::MMU::HostRead<u8>(guard, slot_address + offset);
      if (game_byte != (*slot)[offset])
        differences += fmt::format(" +{:02x}: {:02x}/{:02x}", offset, game_byte, (*slot)[offset]);
    }
    if (!differences.empty() && (++s_differed <= 20 || s_differed % 100 == 0))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Pads: the game's own reading of port {} differs from the "
                               "anchored one (game/anchored):{} ({} so far)",
                     port + 1, differences, s_differed);
    }
    if (s_checks == 1 || s_checks % 18000 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Pads: the game's own reading checked against the anchored one "
                               "{} times, {} differed",
                     s_checks, s_differed);
    }
  }
}
}
