// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Common/Buffer.h"
#include "Common/CommonTypes.h"
#include "Core/Rollback/Cow.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/TextureDecoder.h"

struct RollbackVideoCapture;

namespace Core
{
class CPUThreadGuard;
class System;
}
namespace Memory
{
class MemoryManager;
}

namespace Rollback
{
namespace LoopTop
{
struct GuestRegs;
}
namespace Region
{
class Mask;
struct Resolved;
}

bool InSnapshotDoState();

bool IsResimulating();
void SetResimulating(bool resimulating);
// Gameplay-only rollback's wait for file and sound loads (Region::RunIoWait) while it runs
// unthrottled: the speed limiter is off (CoreTimingManager::IsSpeedUnlimited) and the audio DMA
// holds (SystemTimersManager::AudioDMACallback), so the wait's emulated time is not heard as a
// burst. The wait sets it again at each of its steps; left on with no step for
// LOAD_WAIT_STALE_MS of host time, it reads as off and clears itself.
bool IsLoadWait();
void SetLoadWait(bool load_wait);
// Sound rollback: the effects (reverb, delay) are left out of the set but still run during a
// re-run's audio frames. AXWii calls this at each live audio frame; after a re-run it writes the
// effect memory back as the first (not nested) load found it, so the tail carries on from where
// live play left it.
void RestoreEffectsAfterRerun(Memory::MemoryManager& memory);
void SetFinalResimFrame(bool final_frame);
bool SceneHidden();
void NoteStateSection(const char* name);

class SnapshotScope
{
public:
  SnapshotScope();
  ~SnapshotScope();
  SnapshotScope(const SnapshotScope&) = delete;
  SnapshotScope& operator=(const SnapshotScope&) = delete;
};

struct MachineImage
{
  std::vector<u8> state;
  std::vector<u8> mem1;
  std::vector<u8> mem2;
  std::vector<u8> l1_cache;
};

class SnapshotRing
{
public:
  explicit SnapshotRing(std::size_t slots);
  ~SnapshotRing();
  SnapshotRing(const SnapshotRing&) = delete;
  SnapshotRing& operator=(const SnapshotRing&) = delete;

  bool Save(Core::System& system, s64 frame);
  bool Load(Core::System& system, s64 frame);
  bool Has(s64 frame) const;
  void Reset(Core::System& system);
  std::optional<u64> RamChecksum(s64 frame) const;
  // The session's first fight (region mode) began before this frame: from there on the frames
  // outside a fight are checked by a constant (RamChecksum), not by their memory.
  bool AfterFirstMatchFrame(s64 frame) const
  {
    return m_first_match_frame && frame > *m_first_match_frame;
  }

  std::span<const u8> LastState() const;

  static bool Capture(Core::System& system, MachineImage* image, bool stop_journal);
  bool LoadMachineImage(Core::System& system, MachineImage image, s64 frame);

  // Gameplay-only rollback (port guide G2.5). In region mode a save keeps the guest's memory by
  // copy-on-write, its CPU registers at the main loop's top, and the gameplay checksum, and nothing
  // else: no device state, no locked cache, no NAND mark, no graphics sync. A load of such a slot
  // writes back only the set's granules and the registers; emulated time runs on. Slots of both
  // kinds can sit in the ring: each loads the way it was saved. Begin fails (and the ring stays
  // whole-machine) without copy-on-write or with the test engine.
  bool BeginRegionMode(Core::System& system);
  void EndRegionMode();
  bool RegionMode() const { return m_region; }
  // While in region mode: when Brawl's heap table or module list changed, resolve the set again
  // and add it to the one in use (the set only grows during a match).
  void RefreshRegion(Core::System& system);
  // The last load was of a region slot: emulated time was not rewound.
  bool LastLoadWasRegion() const { return m_last_load_region; }
  // The rollback set's mask while in region mode (the IO probe's buffer check; read only).
  const Region::Mask* RegionMask() const { return m_region_mask.get(); }

private:
  bool LoadSlot(Core::System& system, s64 frame, bool redisplay);

  struct Slot
  {
    s64 frame = -1;
    std::vector<u8> mem1;
    std::vector<u8> mem2;
    std::vector<u8> l1_cache;
    Common::UniqueBuffer<u8> state;
    std::size_t state_size = 0;
    u64 nand_journal_mark = 0;
    u64 cow_id = 0;
    RollbackTmemSnapshot tmem;
    bool tmem_in_state = false;
    std::shared_ptr<RollbackVideoCapture> video_capture;
    // Gameplay mode: region slot, its registers, and the gameplay checksum of an in-match frame.
    bool region = false;
    std::shared_ptr<LoopTop::GuestRegs> cpu;
    std::optional<u64> gameplay_sum;
    // Diagnostic: the scene at the save, to log a region load across a scene change.
    u32 scene = 0;
    bool next_scene_queued = false;
  };

  bool LoadRegionSlot(Core::System& system, Slot* slot, s64 frame);
  Slot* Find(s64 frame);
  const Slot* Find(s64 frame) const;
  void Forget(Slot* slot);
  bool UseCow(Core::System& system, bool* armed_now);

  std::vector<Slot> m_slots;
  std::size_t m_next = 0;
  std::size_t m_last = 0;
  std::optional<bool> m_cow;
  bool m_region = false;
  bool m_last_load_region = false;
  std::shared_ptr<Region::Mask> m_region_mask;
  std::shared_ptr<Region::Resolved> m_region_set;  // the union so far
  u64 m_layout_signature = 0;
  // Sound rollback (Orca::SoundRollbackOn): loads this match, and those that found the DSP busy.
  u64 m_sound_loads = 0;
  u64 m_sound_busy_loads = 0;
  // Sound rollback checks 3-5: the sound ranges (physical, sorted), what loads restored inside and
  // outside them, the coverage check's frame count, and thread or lock findings after loads.
  std::vector<std::pair<u32, u32>> m_sound_physical;
  u64 m_sound_restored_bytes = 0, m_other_restored_bytes = 0;
  u64 m_sound_restored_pages = 0, m_other_restored_pages = 0;
  u64 m_region_frames = 0;
  u64 m_wait_changes = 0, m_lock_findings = 0;
  u64 m_coverage_checks = 0, m_coverage_outside = 0, m_coverage_most_voices = 0;
  Cow::Counters m_counters_at_begin;
  // Effects left out of the set (reverb and delay state and work buffers, effective addresses):
  // the latest ranges, bytes the set still keeps in them, and loads that changed them anyway.
  std::vector<std::pair<u32, u32>> m_effect_ranges;
  u64 m_effect_bytes = 0, m_effect_bytes_in_set = 0;
  u64 m_effect_loads_checked = 0, m_effect_loads_changed = 0, m_effect_bytes_changed = 0;
  std::vector<u8> m_effect_copy;
  // Gameplay mode: the first frame saved in a match (the same game frame on every peer). Frames
  // outside a match after it are checked by a constant (RamChecksum).
  std::optional<s64> m_first_match_frame;
  void NoteMatchFrame(const Slot& slot);
  bool BuildRegionMask(Core::System& system, bool first);
};

// Gameplay mode: true once a region-mode match ran since boot. The peers' memory outside the set
// differs from then on, so whole-RAM checksums are off (port guide G4.1; Phase 1 runs region mode
// for the first match after boot only).
bool RegionMatchPlayed();

// Set blocks (two-PC tests): in a fight, every ORCA_SET_HASH_EVERY frames (60; 0 = off), a hash
// of the rollback set's bytes inside each 64 KiB block of MEM1 and MEM2 (0 for a block the set
// does not touch), kept for the last 10 such frames. A re-run records over its frame. The whole
// set's hash is logged every 600 frames ("Set hash:"). SetBlocksText gives the kept frames in
// the desync blocks file's own "frame N mem1 ..." lines.
std::string SetBlocksText();
int SetBlockFrames();

u64 RamChecksum(std::span<const u8> mem1, std::span<const u8> mem2);

std::optional<GCPadStatus> InputOverride(int port);
std::optional<GCPadStatus> RawInputOverride(int port);

void OnFrameBoundary(const Core::CPUThreadGuard& guard);
// Gameplay mode's frame boundary (Rollback/LoopTop.h): called by the loop-top Replace hook.
void OnGameplayLoopTop(const Core::CPUThreadGuard& guard);
void OnScreenRefresh();
void EarlyReadCheck();
void SlowFrameShare(u64* frames, u64* over_budget);
bool ViBoundaryActive();
// Gameplay-only rollback's loop-top hook is the frame boundary (installed for this game).
bool GameplayLoopTop();
bool ViBoundaryRunning();
void SignalViBoundary();
bool IsViBoundaryPending();
void RunPendingViBoundary(Core::System& system);
void UpdatePreciseViTailArm(bool next_is_begin_field);
bool ConsumePreciseViGuardRequest();
void ArmPreciseViTailFromGuard();
bool IsPreciseViTailArmed();
void NoteViTailSteps(u64 steps);
u64 HostFloatControlForTests();
double LastFrameHeldMs();
int LastFrameHeldFrames();
void NoteBoundaryWait(std::chrono::nanoseconds waited);

// Read-gap accounting (2026-12-22, log only): where the wall time between two live reads of this
// player's controller in an online fight went. Each place the game thread waits adds its time
// under a cause; the read that ends a gap of 34 ms or more splits the gap by cause (Rollback.cpp,
// NoteControllerButtons). Game thread only. Off (no clock read, nothing counted) outside an
// online fight.
enum class GapCause : u8
{
  PeerInput,      // held because the other player's input had not arrived (the session's stall)
  TimeSync,       // held a frame because this game ran ahead of the other (frame advantage wait)
  FightBarrier,   // local menus: held at the fight's entry, barrier or start barrier
  RollbackLoad,   // a rollback's load of the saved frame
  RollbackRerun,  // a rollback's re-run frames
  SnapshotSave,   // saving a frame for a later rollback
  IoWait,         // gameplay-only rollback's wait for file and sound loads between frames
  OtherWait,      // the early read's wait, the idle rollback's wait (test switch)
  TestHitch,      // a hitch forced by ORCA_TEST_HITCH
  // Worked out at the read, not added by a wait:
  Throttle,       // the speed limiter's sleep
  BoundaryWork,   // the rest of the time spent in the frame boundary code
  Unexplained,    // the remainder: running the game itself (emulation, graphics, disc)
  Count,
};
constexpr std::size_t GAP_CAUSES = static_cast<std::size_t>(GapCause::Count);
const char* GapCauseName(GapCause cause);
bool GapTimeOn();
void GapAddMs(GapCause cause, double ms);
inline void GapAdd(GapCause cause, std::chrono::steady_clock::duration time)
{
  if (GapTimeOn())
    GapAddMs(cause, std::chrono::duration<double, std::milli>(time).count());
}
// One wait: two clock reads while the accounting is on, none otherwise.
class GapTime
{
public:
  explicit GapTime(GapCause cause) : m_cause(cause), m_on(GapTimeOn())
  {
    if (m_on)
      m_start = std::chrono::steady_clock::now();
  }
  ~GapTime()
  {
    if (m_on)
      GapAdd(m_cause, std::chrono::steady_clock::now() - m_start);
  }
  GapTime(const GapTime&) = delete;
  GapTime& operator=(const GapTime&) = delete;

private:
  GapCause m_cause;
  bool m_on;
  std::chrono::steady_clock::time_point m_start{};
};
struct ReadGapInfo
{
  bool known = false;  // false outside an online fight and before a fight's first read
  double gap_ms = 0;
  bool in_play = false;  // the fight was being played (after GO, before GAME) at both ends
  GapCause dominant = GapCause::Unexplained;
  std::array<double, GAP_CAUSES> ms{};
  // The known causes' sum less the gap's length, when above zero: time counted under two causes.
  // (Below zero the difference is the Unexplained share.)
  double over_ms = 0;
};
// The gap from the newest live controller read to `at`, split by cause; nothing is reset. For a
// caller that runs before NoteControllerButtons at the same read (the harness's HitchTestRead).
ReadGapInfo ReadGapAt(std::chrono::steady_clock::time_point at);
// The gap the newest live controller read ended.
const ReadGapInfo& LastReadGapInfo();
// "throttle sleep 12.1 ms, running the game 40.2 ms": the causes with 0.5 ms or more.
std::string DescribeReadGap(const ReadGapInfo& gap);
// The fight is being played: its clock has started (GO) and the game is not set or quit.
bool FightInPlay();
// The fight was in play at both ends of the read gap now running (at the newest live controller
// read and at the newest live frame boundary): the rule a read's gap and presses are filed by.
bool ReadGapInPlay();
bool TakeIdleStep();
void FinishIdleWait();
std::string DescribeFrameWork();
void ResetFrameWork();
bool BoundaryInFight();
bool DrawingSkipped();
void NoteLogicStep();
void NoteLogicStepPads(const Core::CPUThreadGuard& guard);
// Read hold (on unless ORCA_READ_HOLD=0; Region::ReadHoldLogicStep): at each logic step of
// a region-mode fight, before the game's own record and file IO update calls. Returns at once
// when the switch is off.
void ReadHoldLogicStep(const Core::CPUThreadGuard& guard);
void AnchorPads(const Core::CPUThreadGuard& guard);
void CheckAnchoredPads(const Core::CPUThreadGuard& guard);
}
