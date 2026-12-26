// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}

namespace Rollback::Diag
{
bool KeepThrottle();
bool SnapTime();

constexpr u32 FRAME_SPLIT_BOUNDARY = 0x80017504;
constexpr u32 FRAME_SPLIT_BOUNDARY_DONE = 0;
bool FrameSplit();
const std::vector<u32>& FrameSplitMarks();
void FrameMark(u32 address);

constexpr u32 LOGIC_PHASE_START = 0x8002E5AC;
constexpr u32 LOGIC_PHASE_START_WORD = 0x80190008;
constexpr u32 LOGIC_PHASES_DONE = 0x8002E68C;
constexpr u32 LOGIC_PHASES_DONE_WORD = 0xA3D90140;
constexpr int LOGIC_PHASES = 16;
constexpr int LOGIC_PHASE_REGISTER = 29;
bool PhaseTimes();
void PhaseMark(int phase);

constexpr u32 SHADOW_PASS_START = 0x8000E2A8;
constexpr u32 SHADOW_PASS_START_WORD = 0x48001249;
constexpr u32 SHADOW_PASS_DONE = 0x8000E2AC;
constexpr u32 SHADOW_PASS_DONE_WORD = 0x387C0468;
void ShadowMark(bool start);

constexpr u32 PAD_QUEUE_READ = 0x8002A4F8;
constexpr u32 PAD_QUEUE_READ_WORD = 0x9421FDA0;
constexpr u32 PAD_SYSTEM_QUEUE = 0x240;
constexpr u32 PAD_QUEUE_OLDEST = 0;
constexpr u32 PAD_QUEUE_NEWEST = 2;
constexpr int PAD_QUEUE_SLOTS = 4;
void PadQueueMark(int readings);

struct DrawHookSite
{
  u32 address;
  u32 word;
  bool reads_task;
};
const std::vector<DrawHookSite>& DrawHookSites();
void DrawMark(u32 address, const std::string& task_name);
void NoteLockedCacheWrite(bool dma, u32 blocks);

constexpr u32 HIDE_SHADOW_TEST = 0x8000E29C;
constexpr u32 HIDE_SHADOW_TEST_WORD = 0x5400D7FF;
constexpr u32 HIDE_LAYER_TEST = 0x8000E350;
constexpr u32 HIDE_LAYER_TEST_WORD = 0x5400CFFF;
constexpr u32 HIDE_COPY_SLOT = 0x8000E4DC;
constexpr u32 HIDE_COPY_SLOT_WORD = 0x7C040775;
constexpr u32 HIDE_SHADOW_BIT = 0x40;
constexpr u32 HIDE_LAYER_BIT = 0x80;
constexpr u32 HIDE_SLOT_SIGN_BIT = 0x80;
constexpr u32 HIDE_NO_COPY_SLOT = 0xFF;
constexpr std::array<u32, 2> GAME_DRAW_CALLS{0x8002E79C, 0x8002E844};
constexpr u32 GAME_DRAW_FIRST_WORD = 0x9421FFE0;
constexpr u32 GAME_DRAW_STACK_BYTES = 0x20;
enum class HiddenDraw
{
  Layer,
  Shadow,
  Copy,
};
struct TraceSite
{
  u32 address;
  u32 word;
  char kind;
  bool reads_r3;
};
const std::vector<TraceSite>& TraceSites();
bool FrameTraceOn();
void TraceEvent(char kind, u64 ticks, u32 arg);

void NoteHiddenFrame();
void NoteHiddenDraw(HiddenDraw kind);
void LogResimHide();

void OnFirstPassBoundary(Core::System& system, int frame);
void LogSummary();

void CopyRam(std::vector<u8>* dst, const u8* src, std::size_t size);
void AddSnapshotSave(double state_ms, double mem1_ms, double mem2_ms);
void AddCowSave(double state_ms, double protect_ms);
void AddRingLoad(double ms, std::size_t changed_blocks);
void AddPortSave(double ms);
void AddPortLoad(double ms);

extern const bool g_jit_code_log;
void JitCodeSetFrame(int frame);
void JitCodeCompiled(u32 block_start, const std::vector<std::pair<u32, u32>>& words);
void JitCodeInvalidated(u32 address, u32 length, bool forced);
void JitCodeCleared(const char* why);
void JitCodeNote(const std::string& line);
void JitCodeCensus(const Core::CPUThreadGuard& guard, const char* why);

enum class CatchUpPart
{
  Gpu,
  GpuWait,
  Sound,
  Jit,
  Count,
};
bool CatchUpProfile();
void CatchUpAdd(CatchUpPart part, u64 nanoseconds);
void CatchUpBoundary(Core::System& system, bool catching, bool fight, double boundary_ms);
void CatchUpFinish();

// Frame cost profile (on unless ORCA_COST_PROFILE=0): every boundary-to-boundary step, split into first runs
// and re-runs, inside and outside fights. Measures what the gameplay-only port guide's step G5.12
// asks for: guest code vs GPU, sound and JIT time, copy-on-write fault time, save and load time,
// blocks compiled, and whether another copy of the emulator shares this PC.
enum class CostPart
{
  CowFault,
  Save,
  Load,
  InputWait,
  Count,
};
bool CostProfile();
void CostAdd(CostPart part, u64 nanoseconds);
// Step 5 measurement logging (Step5Log.h; log only): the running totals behind the cost and
// catch-up profiles, as they stand (they only grow, and only while the cost profile is on). Eight
// atomic loads; nothing is reset.
struct CostTotalsNs
{
  u64 save = 0;
  u64 load = 0;
  u64 cow = 0;
  u64 jit = 0;
  u64 sound = 0;
  u64 gpuwait = 0;
  u64 gpu = 0;
  u32 loads = 0;
};
CostTotalsNs CostTotals();
// Other running processes with this executable's file name (0 if it cannot tell). Takes a
// process list: for a fight's start, not for a frame.
int OtherCopies();
// address: the block's start; counted by where it lives (main program, MEM1 heaps, MEM2) and
// whether JIT warm-up compiled it (SetWarmCompiling).
void CostNoteBlockCompiled(u32 address);
void SetWarmCompiling(bool warm);
// Blocks on restored pages that a load kept (code bytes unchanged) and erased.
void CostNoteRestoredCode(u64 kept, u64 erased);
// Guest cache invalidations (icbi/dcbi/dcbf/dcbst over compiled code): blocks kept because
// their code bytes are unchanged (Orca::KeepUnchangedCodeOn) and blocks erased.
void CostNoteGuestInvalidation(u64 kept, u64 erased, u64 check_ns);
// A shown in-match frame's emulated cycles: busy (not idle-skipped) and in all.
void NoteShownFrameCycles(u64 busy, u64 total);
// One boundary's wait for other seats' input (online, not catching up), for the per-match
// histogram.
void NoteInputWait(double ms);

// Block life tracking (cost profile): every compiled block's start, who compiled it (JIT warm-up
// or the game), its feature flags, and, once destroyed, why. A compile at an address seen before
// is then classed: the earlier copy was erased (and why), or is still cached under other flags,
// or is still cached with the same flags (a lookup miss). Reports in-fight recompiles of code the
// warm-up had compiled.
enum class BlockGone : u8
{
  Other,
  GuestChanged,      // guest invalidation, code bytes changed (Orca::KeepUnchangedCodeOn)
  GuestInvalidated,  // guest invalidation, Dolphin's erase-all path (keep off, or forced)
  RestoreChanged,    // rollback load, code bytes changed (InvalidateRestoredCode)
  Cleared,           // the whole block cache cleared (JIT code space full, ClearCache)
  Count,
};
class BlockGoneScope
{
public:
  explicit BlockGoneScope(BlockGone why, u32 address = 0, u32 length = 0);
  ~BlockGoneScope();
  BlockGoneScope(const BlockGoneScope&) = delete;
  BlockGoneScope& operator=(const BlockGoneScope&) = delete;

private:
  BlockGone m_why;
  u32 m_address;
  u32 m_length;
};
// words: the block's instructions (address, word). Kept for blocks outside the main program, to
// name the words that differ when an erased block is compiled again; every word's address marks
// MEM1 coverage, to tell a new block start inside code compiled before.
void NoteBlockFinalized(u32 address, u32 flags, std::span<const std::pair<u32, u32>> words);
void NoteBlockDestroyed(u32 address, u32 flags);

// Brawl's module linker (RVL OSLink.c, rev 2 main.dol): Link, OSUnlink, and Relocate / Undo, which
// rewrite the import sites of one loaded module against another. Start hooks, logging only.
constexpr u32 MODULE_RELOCATE = 0x801DD6A4;  // Relocate(newModule r3 or 0, module r4)
constexpr u32 MODULE_LINK = 0x801DD964;      // Link(newModule r3, bss r4, fixed r5)
constexpr u32 MODULE_UNDO = 0x801DDC70;      // Undo(oldModule r3, module r4)
constexpr u32 MODULE_UNLINK = 0x801DDEAC;    // OSUnlink(oldModule r3)
constexpr u32 MODULE_RELOCATE_WORD = 0x9421FFD0;  // stwu r1,-0x30(r1)
constexpr u32 MODULE_LINK_WORD = 0x9421FFE0;      // stwu r1,-0x20(r1)
constexpr u32 MODULE_UNDO_WORD = 0x9421FFD0;      // stwu r1,-0x30(r1)
constexpr u32 MODULE_UNLINK_WORD = 0x9421FFF0;    // stwu r1,-0x10(r1)
void NoteModuleEvent(Core::System& system, u32 hook, u32 r3, u32 r4);
// Host memcpy / __fill_mem (Orca::HostMemOn): one call of `bytes`; fell_back: not plain RAM, the
// guest code ran instead.
void NoteHostMem(bool fill, u32 bytes, bool fell_back);
// pre_wait_ms: time spent just before this boundary waiting (throttle, idle rollback, early pad
// read). Left out of the frame's work, like the throttle's own sleep.
void CostBoundary(Core::System& system, bool fight, double boundary_ms, double pre_wait_ms);
void CostLog(const char* when);

// Two-PC tests (PORT_GUIDE "Logs each step needs", step 1). At boot: the build, the PC, the
// settings that can change results, and every ORCA_ / SUBSPACE_ switch set. At a fight's start:
// the game and its code as it stands in memory, and the match setup block.
constexpr int LOG_FORMAT = 3;
void LogIdentity();
void LogFightStart(Core::System& system);
// At the end of an online match: writes the match's totals to User\Logs\Cost\cost-<time>.txt
// and starts the next match's totals from zero.
void CostReport(const char* when);

class CostTimer
{
public:
  explicit CostTimer(CostPart part)
      : m_part(part), m_on(CostProfile()),
        m_start(m_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{})
  {
  }
  ~CostTimer()
  {
    if (!m_on)
      return;
    const auto elapsed = std::chrono::steady_clock::now() - m_start;
    CostAdd(m_part, static_cast<u64>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
  }
  CostTimer(const CostTimer&) = delete;
  CostTimer& operator=(const CostTimer&) = delete;

private:
  CostPart m_part;
  bool m_on;
  std::chrono::steady_clock::time_point m_start;
};

class CatchUpTimer
{
public:
  explicit CatchUpTimer(CatchUpPart part)
      : m_part(part), m_on(CatchUpProfile() || CostProfile()),
        m_start(m_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{})
  {
  }
  ~CatchUpTimer()
  {
    if (!m_on)
      return;
    const auto elapsed = std::chrono::steady_clock::now() - m_start;
    CatchUpAdd(m_part, static_cast<u64>(
                           std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
  }
  CatchUpTimer(const CatchUpTimer&) = delete;
  CatchUpTimer& operator=(const CatchUpTimer&) = delete;

private:
  CatchUpPart m_part;
  bool m_on;
  std::chrono::steady_clock::time_point m_start;
};

bool CrumbsOn();
void Crumb(const char* where);
void WatchStop();

class CrumbScope
{
public:
  CrumbScope(const char* inside, const char* after) : m_after(after) { Crumb(inside); }
  ~CrumbScope() { Crumb(m_after); }
  CrumbScope(const CrumbScope&) = delete;
  CrumbScope& operator=(const CrumbScope&) = delete;

private:
  const char* m_after;
};
}
