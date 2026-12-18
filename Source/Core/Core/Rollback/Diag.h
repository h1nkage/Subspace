// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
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

class CatchUpTimer
{
public:
  explicit CatchUpTimer(CatchUpPart part)
      : m_part(part), m_on(CatchUpProfile()),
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
