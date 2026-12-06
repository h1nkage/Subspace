// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Rollback.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
#include "Core/State.h"
#include "Core/System.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/LocalInput.h"
#include "VideoCommon/VideoState.h"

namespace Rollback
{
namespace
{
std::atomic<bool> s_in_snapshot{false};
std::atomic<bool> s_resimulating{false};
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
  XXH3_state_t* const state = XXH3_createState();
  XXH3_64bits_reset(state);
  XXH3_64bits_update(state, mem1.data(), mem1.size());
  XXH3_64bits_update(state, mem2.data(), mem2.size());
  const u64 hash = XXH3_64bits_digest(state);
  XXH3_freeState(state);
  return hash;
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
  {
    SnapshotScope scope;
    slot->state_size = State::SaveToBufferForRollback(system, slot->state);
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
  slot->l1_cache.assign(memory.GetL1Cache(), memory.GetL1Cache() + memory.GetL1CacheSize());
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

  const auto start = std::chrono::steady_clock::now();
  auto& memory = system.GetMemory();
  std::unordered_set<u32> changed_pages;
  if (slot->cow_id != 0)
  {
    std::vector<u32> changed_blocks;
    if (!Cow::Restore(slot->cow_id, [&changed_blocks](u32 physical, u32 length) {
          for (u32 offset = 0; offset < length; offset += static_cast<u32>(RESTORE_PAGE))
            changed_blocks.push_back(physical + offset);
        }))
    {
      ERROR_LOG_FMT(CORE, "Rollback: the copy-on-write snapshot for frame {} is gone", frame);
      return false;
    }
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

  bool ok;
  {
    SnapshotScope scope;
    VideoCommon_SetSnapshotRedisplays(redisplay);
    ok = State::LoadFromBufferForRollback(
        system, std::span<u8>(slot->state.data(), slot->state_size));
    VideoCommon_SetSnapshotRedisplays(false);
  }
  if (!ok)
  {
    ERROR_LOG_FMT(CORE, "Rollback: snapshot for frame {} did not load", frame);
    return false;
  }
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
    Diag::AddRingLoad(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
        changed_pages.size());
  }
  return true;
}

bool SnapshotRing::Capture(Core::System& system, MachineImage* image, bool stop_journal)
{
  Common::UniqueBuffer<u8> state;
  std::size_t state_size;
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
  return LoadSlot(system, frame, true);
}

std::optional<u64> SnapshotRing::RamChecksum(s64 frame) const
{
  const Slot* slot = Find(frame);
  if (!slot || slot->state_size == 0)
    return std::nullopt;
  if (slot->cow_id != 0)
    return Cow::Checksum(slot->cow_id);
  return Rollback::RamChecksum(slot->mem1, slot->mem2);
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
bool s_hook_since_boundary = false;
bool s_skip_render_on = false;
bool s_skip_off_at_hook = false;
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
  return on && Orca::Online::Enabled();
}
void ProcessBoundary(const Core::CPUThreadGuard& guard, bool at_vi);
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
                     "{} write faults, {} pages copied{}",
                     field, scene.empty() ? "?" : scene, emulate_ms + boundary_ms, emulate_ms,
                     boundary_ms, save_ms, saves, resim_stops - p.resim_stops,
                     cow.faults - p.cow.faults, cow.pages_copied - p.cow.pages_copied,
                     StageDiscReal() ? ", real disc speed" : "");
    }
  }
  p.last_end = step_end;
  p.resim_stops = resim_stops;
  p.cow = cow;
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
  if (!resimulating && !throttle_off)
    system.GetCoreTiming().ThrottleForBoundary(static_cast<s64>(ticks));
  const auto step_start = std::chrono::steady_clock::now();
  {
    const Core::CPUThreadGuard guard(system);
    ProcessBoundary(guard, true);
  }
  if (resimulating)
    return;
  const auto step_end = std::chrono::steady_clock::now();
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
    s_hook_since_boundary = true;
    if (s_skip_off_at_hook)
    {
      VideoCommon_SetSkipRender(false);
      s_skip_render_on = false;
      s_skip_off_at_hook = false;
    }
    if (!IsResimulating())
      ++s_hook_hits;
    return;
  }
  ProcessBoundary(guard, false);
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

  const bool skip_render = IsResimulating() || Orca::TestSkipRender();
  if (at_vi && !skip_render && s_skip_render_on && !s_hook_since_boundary)
  {
    s_skip_off_at_hook = true;
  }
  else
  {
    VideoCommon_SetSkipRender(skip_render);
    s_skip_render_on = skip_render;
    s_skip_off_at_hook = false;
  }
  if (at_vi)
    s_hook_since_boundary = false;
  s_frame_shown = !IsResimulating();
  if (Orca::SessionActive())
    Orca::Activity::OnBoundary(!IsResimulating());
  s_frame_start_ticks = guard.GetSystem().GetCoreTiming().GetTicks();
  s_frame_start_wall = std::chrono::steady_clock::now();
}
}
}
