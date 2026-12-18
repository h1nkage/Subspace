// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Common/Buffer.h"
#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/TextureDecoder.h"

struct RollbackVideoCapture;

namespace Core
{
class CPUThreadGuard;
class System;
}

namespace Rollback
{
bool InSnapshotDoState();

bool IsResimulating();
void SetResimulating(bool resimulating);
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

  std::span<const u8> LastState() const;

  static bool Capture(Core::System& system, MachineImage* image, bool stop_journal);
  bool LoadMachineImage(Core::System& system, MachineImage image, s64 frame);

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
  };

  Slot* Find(s64 frame);
  const Slot* Find(s64 frame) const;
  void Forget(Slot* slot);
  bool UseCow(Core::System& system, bool* armed_now);

  std::vector<Slot> m_slots;
  std::size_t m_next = 0;
  std::size_t m_last = 0;
  std::optional<bool> m_cow;
};

u64 RamChecksum(std::span<const u8> mem1, std::span<const u8> mem2);

std::optional<GCPadStatus> InputOverride(int port);
std::optional<GCPadStatus> RawInputOverride(int port);

void OnFrameBoundary(const Core::CPUThreadGuard& guard);
void OnScreenRefresh();
void EarlyReadCheck();
void SlowFrameShare(u64* frames, u64* over_budget);
bool ViBoundaryActive();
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
bool TakeIdleStep();
void FinishIdleWait();
std::string DescribeFrameWork();
void ResetFrameWork();
bool BoundaryInFight();
bool DrawingSkipped();
void NoteLogicStep();
void AnchorPads(const Core::CPUThreadGuard& guard);
void CheckAnchoredPads(const Core::CPUThreadGuard& guard);
}
