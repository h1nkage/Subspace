// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/Fifo.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>

#include "Common/Assert.h"
#include "Common/BlockingLoop.h"
#include "Common/ChunkFile.h"
#include "Common/Event.h"
#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Common/MemoryUtil.h"
#include "Common/MsgHandler.h"

#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/Host.h"
#include "Core/Rollback/Diag.h"
#include "Core/System.h"

#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/DataReader.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/GpuWorkProbe.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoState.h"
#include "VideoCommon/VideoBackendBase.h"

namespace Fifo
{
static constexpr int GPU_TIME_SLOT_SIZE = 1000;
static constexpr int DETERMINISTIC_GPU_TIME_SLOT_SIZE = 16000;

static bool OldGpuTiming()
{
  static const bool old = [] {
    const char* env = std::getenv("ORCA_TEST_OLD_GPU_TIMING");
    return env && *env == '1';
  }();
  return old;
}

static int GpuTimeSlotSize(bool deterministic_gpu_thread)
{
  if (OldGpuTiming())
    return GPU_TIME_SLOT_SIZE;
  return deterministic_gpu_thread ? DETERMINISTIC_GPU_TIME_SLOT_SIZE : GPU_TIME_SLOT_SIZE;
}

FifoManager::FifoManager(Core::System& system) : m_system{system}
{
}

FifoManager::~FifoManager() = default;

void FifoManager::RefreshConfig()
{
  m_config_sync_gpu = Config::Get(Config::MAIN_SYNC_GPU);
  m_config_sync_gpu_max_distance = Config::Get(Config::MAIN_SYNC_GPU_MAX_DISTANCE);
  m_config_sync_gpu_min_distance = Config::Get(Config::MAIN_SYNC_GPU_MIN_DISTANCE);
  m_config_sync_gpu_overclock = Config::Get(Config::MAIN_SYNC_GPU_OVERCLOCK);
}

void FifoManager::DoState(PointerWrap& p)
{
  if (VideoCommon_IsRollbackSnapshot())
  {
    u8* const saved_from =
        m_use_deterministic_gpu_thread ? m_video_buffer_pp_read_ptr : m_video_buffer_read_ptr;
    u32 read_offset = static_cast<u32>(saved_from - m_video_buffer);
    u32 write_offset = static_cast<u32>(m_video_buffer_write_ptr - m_video_buffer);
    p.Do(read_offset);
    p.Do(write_offset);
    if (p.IsReadMode() && (read_offset > write_offset || write_offset > FIFO_SIZE))
    {
      p.SetMeasureMode();
      return;
    }
    p.DoArray(m_video_buffer + read_offset, write_offset - read_offset);
    if (p.IsReadMode())
    {
      m_video_buffer_write_ptr = m_video_buffer + write_offset;
      m_video_buffer_read_ptr = m_video_buffer + read_offset;
      if (m_use_deterministic_gpu_thread)
        m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
    }
    p.Do(m_sync_ticks);
    p.Do(m_syncing_suspended);
    return;
  }

  if (p.IsReadMode())
    CancelQueuedActions();
  p.DoArray(m_video_buffer, FIFO_SIZE);
  u8* write_ptr = m_video_buffer_write_ptr;
  if (!p.DoPointer(write_ptr, m_video_buffer, FIFO_SIZE))
    return;
  m_video_buffer_write_ptr = write_ptr;
  if (!p.DoPointer(m_video_buffer_read_ptr, m_video_buffer, FIFO_SIZE))
    return;
  if (p.IsReadMode() && m_video_buffer_read_ptr > write_ptr)
  {
    p.SetMeasureMode();
    return;
  }
  if (p.IsReadMode() && m_use_deterministic_gpu_thread)
  {
    // We're good and paused, right?
    m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
  }

  p.Do(m_sync_ticks);
  p.Do(m_syncing_suspended);
}

void FifoManager::PauseAndLock()
{
  if (m_system.IsDualCoreMode() && m_use_deterministic_gpu_thread)
    m_gpu_mainloop.WaitYield(std::chrono::milliseconds(100), Host_YieldToUI);

  SyncGPU(SyncGPUReason::Other);
  EmulatorState(false);

  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  m_gpu_mainloop.WaitYield(std::chrono::milliseconds(100), Host_YieldToUI);
}

void FifoManager::RestoreState(const bool was_running)
{
  if (was_running)
    EmulatorState(true);
}

void FifoManager::Init()
{
  if (!m_config_callback_id)
    m_config_callback_id = Config::AddConfigChangedCallback([this] { RefreshConfig(); });
  RefreshConfig();

  // Padded so that SIMD overreads in the vertex loader are safe
  m_video_buffer = static_cast<u8*>(Common::AllocateMemoryPages(FIFO_SIZE + 4));
  ResetVideoBuffer();
  if (m_system.IsDualCoreMode())
    m_gpu_mainloop.Prepare();
  m_sync_ticks.store(0);
}

void FifoManager::Shutdown()
{
  if (m_gpu_mainloop.IsRunning())
    PanicAlertFmt("FIFO shutting down while active");
  CancelQueuedActions();

  Common::FreeMemoryPages(m_video_buffer, FIFO_SIZE + 4);
  m_video_buffer = nullptr;
  m_video_buffer_write_ptr = nullptr;
  m_video_buffer_pp_read_ptr = nullptr;
  m_video_buffer_read_ptr = nullptr;
  m_video_buffer_seen_ptr = nullptr;
  m_fifo_aux_write_ptr = nullptr;
  m_fifo_aux_read_ptr = nullptr;

  if (m_config_callback_id)
  {
    Config::RemoveConfigChangedCallback(*m_config_callback_id);
    m_config_callback_id = std::nullopt;
  }
}

// May be executed from any thread, even the graphics thread.
// Created to allow for self shutdown.
void FifoManager::ExitGpuLoop()
{
  auto& command_processor = m_system.GetCommandProcessor();
  auto& fifo = command_processor.GetFifo();

  // This should break the wait loop in CPU thread
  fifo.bFF_GPReadEnable.store(0, std::memory_order_relaxed);
  FlushGpu();

  // Terminate GPU thread loop
  m_emu_running_state.Set();
  m_gpu_mainloop.Stop(Common::BlockingLoop::StopMode::NonBlock);
}

void FifoManager::EmulatorState(bool running)
{
  m_emu_running_state.Set(running);
  if (running)
    m_gpu_mainloop.Wakeup();
  else
    m_gpu_mainloop.AllowSleep();
}

void FifoManager::SyncGPU(SyncGPUReason reason, bool may_move_read_ptr)
{
  const Rollback::Diag::CatchUpTimer catch_up_timer(Rollback::Diag::CatchUpPart::GpuWait);
  if (m_use_deterministic_gpu_thread)
  {
    if (m_video_buffer_write_ptr > m_video_buffer_seen_ptr.load() ||
        m_queued_actions_pending.load(std::memory_order_acquire))
    {
      m_gpu_mainloop.Wakeup();
    }
    Rollback::Diag::Crumb("waiting for the video thread to catch up");
    m_gpu_mainloop.Wait();
    Rollback::Diag::Crumb("running the game (after waiting for the video thread)");
    if (!m_gpu_mainloop.IsRunning())
      return;

    // Opportunistically reset FIFOs so we don't wrap around.
    if (may_move_read_ptr && m_fifo_aux_write_ptr != m_fifo_aux_read_ptr)
    {
      PanicAlertFmt("Aux FIFO not synced ({}, {})", fmt::ptr(m_fifo_aux_write_ptr),
                    fmt::ptr(m_fifo_aux_read_ptr));
    }

    memmove(m_fifo_aux_data, m_fifo_aux_read_ptr, m_fifo_aux_write_ptr - m_fifo_aux_read_ptr);
    m_fifo_aux_write_ptr -= (m_fifo_aux_read_ptr - m_fifo_aux_data);
    m_fifo_aux_read_ptr = m_fifo_aux_data;

    if (may_move_read_ptr)
    {
      u8* write_ptr = m_video_buffer_write_ptr;

      u8* const keep_from = std::min(m_video_buffer_read_ptr, m_video_buffer_pp_read_ptr);
      const bool unexecuted = m_video_buffer_read_ptr < m_video_buffer_pp_read_ptr;
      const size_t size = write_ptr - keep_from;
      const size_t preprocessed_offset = m_video_buffer_pp_read_ptr - keep_from;

      memmove(m_video_buffer, keep_from, size);
      {
        std::lock_guard lock(m_queued_mutex);
        for (QueuedAction& queued : m_queued_actions)
          queued.position = m_video_buffer + (queued.position - keep_from);
      }
      // This change always decreases the pointers.  We write seen_ptr
      // after write_ptr here, and read it before in RunGpuLoop, so
      // 'write_ptr > seen_ptr' there cannot become spuriously true.
      m_video_buffer_write_ptr = write_ptr = m_video_buffer + size;
      m_video_buffer_pp_read_ptr = m_video_buffer + preprocessed_offset;
      m_video_buffer_read_ptr = m_video_buffer;
      m_video_buffer_seen_ptr = unexecuted ? m_video_buffer : write_ptr;
    }
  }
}

bool FifoManager::SyncGPUForRollbackLoad()
{
  if (!m_system.IsDualCoreMode())
    return false;
  if (!m_use_deterministic_gpu_thread || !m_emu_running_state.IsSet())
    return false;

  const Rollback::Diag::CatchUpTimer catch_up_timer(Rollback::Diag::CatchUpPart::GpuWait);
  const std::size_t wait_kind =
      m_gpu_mainloop.IsDone() ?
          0 :
          1 + static_cast<std::size_t>(m_gpu_activity.load(std::memory_order_relaxed));
  const auto wait_start = std::chrono::steady_clock::now();
  m_abort_for_rollback.store(true, std::memory_order_release);
  if (m_gpu_mainloop.IsRunning())
    m_gpu_mainloop.Wakeup();
  Rollback::Diag::Crumb("waiting for the video thread to drop its queued commands");
  m_gpu_mainloop.Wait();
  Rollback::Diag::Crumb("running the game (after waiting for the video thread)");
  const auto wait_end = std::chrono::steady_clock::now();
  CancelQueuedActions();
  const auto cancel_end = std::chrono::steady_clock::now();
  ++m_abort_wait_count[wait_kind];
  m_abort_wait_ms[wait_kind] +=
      std::chrono::duration<double, std::milli>(wait_end - wait_start).count();
  m_abort_cancel_ms += std::chrono::duration<double, std::milli>(cancel_end - wait_end).count();

  if (m_gpu_mainloop.IsRunning())
  {
    m_fifo_aux_write_ptr = m_fifo_aux_data;
    m_fifo_aux_read_ptr = m_fifo_aux_data;
    m_video_buffer_read_ptr = m_video_buffer;
    m_video_buffer_pp_read_ptr = m_video_buffer;
    m_video_buffer_write_ptr = m_video_buffer;
    m_video_buffer_seen_ptr = m_video_buffer;
  }
  m_abort_for_rollback.store(false, std::memory_order_release);
  return true;
}

std::string FifoManager::DescribeAbortWaits() const
{
  static constexpr std::array<const char*, ABORT_WAIT_KINDS> names = {
      "asleep",          "awake between jobs", "handling requests", "drawing commands",
      "in a display list", "in a queued action", "showing a picture"};
  std::string text;
  u64 total = 0;
  for (std::size_t kind = 0; kind < ABORT_WAIT_KINDS; ++kind)
  {
    const u64 count = m_abort_wait_count[kind];
    if (count == 0)
      continue;
    total += count;
    text += fmt::format("{}{} {} ({:.2f} ms avg)", text.empty() ? "" : ", ", names[kind], count,
                        m_abort_wait_ms[kind] / count);
  }
  if (total == 0)
    return "none";
  text += fmt::format("; cancelling queued actions {:.2f} ms avg", m_abort_cancel_ms / total);
  return text;
}

void FifoManager::ResetAbortWaits()
{
  m_abort_wait_count = {};
  m_abort_wait_ms = {};
  m_abort_cancel_ms = 0.0;
}

void FifoManager::PushFifoAuxBuffer(const void* ptr, size_t size)
{
  if (size > (size_t)(m_fifo_aux_data + AUX_FIFO_SIZE - m_fifo_aux_write_ptr))
  {
    SyncGPU(SyncGPUReason::AuxSpace, /* may_move_read_ptr */ false);
    if (!m_gpu_mainloop.IsRunning())
    {
      // GPU is shutting down
      return;
    }
    if (size > (size_t)(m_fifo_aux_data + AUX_FIFO_SIZE - m_fifo_aux_write_ptr))
    {
      // That will sync us up to the last 32 bytes, so this short region
      // of FIFO would have to point to a 2MB display list or something.
      PanicAlertFmt("Absurdly large aux buffer");
      return;
    }
  }
  if (ptr)
    memcpy(m_fifo_aux_write_ptr, ptr, size);
  else
    memset(m_fifo_aux_write_ptr, 0, size);
  m_fifo_aux_write_ptr += size;
}

void* FifoManager::PopFifoAuxBuffer(size_t size)
{
  void* ret = m_fifo_aux_read_ptr;
  m_fifo_aux_read_ptr += size;
  return ret;
}

// Description: RunGpuLoop() sends data through this function.
void FifoManager::ReadDataFromFifo(u32 read_ptr)
{
  if (GPFifo::GATHER_PIPE_SIZE >
      static_cast<size_t>(m_video_buffer + FIFO_SIZE - m_video_buffer_write_ptr))
  {
    const size_t existing_len = m_video_buffer_write_ptr - m_video_buffer_read_ptr;
    if (GPFifo::GATHER_PIPE_SIZE > static_cast<size_t>(FIFO_SIZE - existing_len))
    {
      PanicAlertFmt("FIFO out of bounds (existing {} + new {} > {})", existing_len,
                    GPFifo::GATHER_PIPE_SIZE, FIFO_SIZE);
      return;
    }
    memmove(m_video_buffer, m_video_buffer_read_ptr, existing_len);
    m_video_buffer_write_ptr = m_video_buffer + existing_len;
    m_video_buffer_read_ptr = m_video_buffer;
  }
  // Copy new video instructions to m_video_buffer for future use in rendering the new picture
  auto& memory = m_system.GetMemory();
  memory.CopyFromEmu(m_video_buffer_write_ptr, read_ptr, GPFifo::GATHER_PIPE_SIZE);
  m_video_buffer_write_ptr += GPFifo::GATHER_PIPE_SIZE;
}

// The deterministic_gpu_thread version.
void FifoManager::ReadDataFromFifoOnCPU(u32 read_ptr, u32 bytes)
{
  u8* write_ptr = m_video_buffer_write_ptr;
  if (bytes > static_cast<size_t>(m_video_buffer + FIFO_SIZE - write_ptr))
  {
    // We can't wrap around while the GPU is working on the data.
    // This should be very rare due to the reset in SyncGPU.
    SyncGPU(SyncGPUReason::Wraparound);
    if (!m_gpu_mainloop.IsRunning())
    {
      // GPU is shutting down, so the next asserts may fail
      return;
    }

    if (m_video_buffer_pp_read_ptr < m_video_buffer_read_ptr)
    {
      PanicAlertFmt("Desynced read pointers");
      return;
    }
    write_ptr = m_video_buffer_write_ptr;
    const size_t existing_len = write_ptr - m_video_buffer_read_ptr;
    if (bytes > static_cast<size_t>(FIFO_SIZE - existing_len))
    {
      PanicAlertFmt("FIFO out of bounds (existing {} + new {} > {})", existing_len,
                    bytes, FIFO_SIZE);
      return;
    }
  }
  auto& memory = m_system.GetMemory();
  memory.CopyFromEmu(write_ptr, read_ptr, bytes);
  m_video_buffer_pp_read_ptr = OpcodeDecoder::RunFifo<true>(
      DataReader(m_video_buffer_pp_read_ptr, write_ptr + bytes), nullptr);
  // This would have to be locked if the GPU thread didn't spin.
  m_video_buffer_write_ptr = write_ptr + bytes;
}

void FifoManager::QueueAtPreprocessed(std::function<void(bool)> action)
{
  {
    std::lock_guard lock(m_queued_mutex);
    m_queued_actions.push_back({m_video_buffer_pp_read_ptr, std::move(action)});
    m_queued_actions_pending.store(true, std::memory_order_release);
  }
  m_gpu_mainloop.Wakeup();
}

void FifoManager::CancelQueuedActions()
{
  std::deque<QueuedAction> cancelled;
  {
    std::lock_guard run_lock(m_queued_run_mutex);
    std::lock_guard lock(m_queued_mutex);
    cancelled.swap(m_queued_actions);
    m_queued_actions_pending.store(false, std::memory_order_release);
  }
  for (QueuedAction& queued : cancelled)
  {
    if (queued.action)
      queued.action(false);
  }
}

void FifoManager::RunQueuedActions(u8* write_ptr)
{
  while (true)
  {
    std::unique_lock run_lock(m_queued_run_mutex);
    QueuedAction next;
    {
      std::lock_guard lock(m_queued_mutex);
      if (m_queued_actions.empty())
      {
        m_queued_actions_pending.store(false, std::memory_order_release);
        return;
      }
      if (m_queued_actions.front().position > write_ptr)
        return;
      next = std::move(m_queued_actions.front());
      m_queued_actions.pop_front();
    }
    if (m_video_buffer_read_ptr < next.position)
    {
      NoteGpuActivity(GpuActivity::Commands);
      m_video_buffer_read_ptr =
          OpcodeDecoder::RunFifo(DataReader(m_video_buffer_read_ptr, next.position), nullptr);
    }
    NoteGpuActivity(GpuActivity::QueuedAction);
    if (m_abort_for_rollback.load(std::memory_order_acquire))
    {
      if (next.action)
        next.action(false);
      return;
    }
    if (m_video_buffer_read_ptr != next.position)
    {
      ERROR_LOG_FMT(VIDEO, "Queued video action ran {} bytes from its position",
                    next.position - m_video_buffer_read_ptr);
    }
    if (next.action)
      next.action(true);
  }
}

void FifoManager::ResetVideoBuffer()
{
  m_video_buffer_read_ptr = m_video_buffer;
  m_video_buffer_write_ptr = m_video_buffer;
  m_video_buffer_seen_ptr = m_video_buffer;
  m_video_buffer_pp_read_ptr = m_video_buffer;
  m_fifo_aux_write_ptr = m_fifo_aux_data;
  m_fifo_aux_read_ptr = m_fifo_aux_data;
}

// Description: Main FIFO update loop
// Purpose: Keep the Core HW updated about the CPU-GPU distance
void FifoManager::RunGpuLoop()
{
  m_gpu_mainloop.Run(
      [this] {
        // Run events from the CPU thread.
        Rollback::Diag::Crumb("handling requests from other threads");
        NoteGpuActivity(GpuActivity::Requests);
        AsyncRequests::GetInstance()->PullEvents();
        NoteGpuActivity(GpuActivity::Idle);
        Rollback::Diag::Crumb("idle");

        // Do nothing while paused
        if (!m_emu_running_state.IsSet())
        {
          Rollback::Diag::Crumb("paused");
          return;
        }

        if (m_use_deterministic_gpu_thread)
        {
          // All the fifo/CP stuff is on the CPU.  We just need to run the opcode decoder.
          u8* seen_ptr = m_video_buffer_seen_ptr;
          u8* write_ptr = m_video_buffer_write_ptr;
          if (m_queued_actions_pending.load(std::memory_order_acquire))
            RunQueuedActions(write_ptr);
          NoteGpuActivity(GpuActivity::Idle);
          if (m_abort_for_rollback.load(std::memory_order_acquire))
          {
            if (g_vertex_manager)
              g_vertex_manager->Flush();
            m_video_buffer_seen_ptr = write_ptr;
            return;
          }
          // See comment in SyncGPU
          if (write_ptr > seen_ptr)
          {
            const GpuWorkProbe::Scope probe(GpuWorkProbe::Work::Commands);
            Rollback::Diag::Crumb("drawing the game's commands");
            NoteGpuActivity(GpuActivity::Commands);
            m_video_buffer_read_ptr =
                OpcodeDecoder::RunFifo(DataReader(m_video_buffer_read_ptr, write_ptr), nullptr);
            m_video_buffer_seen_ptr = write_ptr;
            if (m_abort_for_rollback.load(std::memory_order_acquire) && g_vertex_manager)
              g_vertex_manager->Flush();
            NoteGpuActivity(GpuActivity::Idle);
            Rollback::Diag::Crumb("idle (commands drawn)");
          }
        }
        else
        {
          auto& command_processor = m_system.GetCommandProcessor();
          auto& fifo = command_processor.GetFifo();
          command_processor.SetCPStatusFromGPU();

          // check if we are able to run this buffer
          while (!command_processor.IsInterruptWaiting() &&
                 fifo.bFF_GPReadEnable.load(std::memory_order_relaxed) &&
                 fifo.CPReadWriteDistance.load(std::memory_order_relaxed) &&
                 !AtBreakpoint(m_system))
          {
            if (m_config_sync_gpu && m_sync_ticks.load() < m_config_sync_gpu_min_distance)
              break;

            u32 cyclesExecuted = 0;
            u32 readPtr = fifo.CPReadPointer.load(std::memory_order_relaxed);
            ReadDataFromFifo(readPtr);

            if (readPtr == fifo.CPEnd.load(std::memory_order_relaxed))
              readPtr = fifo.CPBase.load(std::memory_order_relaxed);
            else
              readPtr += GPFifo::GATHER_PIPE_SIZE;

            const s32 distance =
                static_cast<s32>(fifo.CPReadWriteDistance.load(std::memory_order_relaxed)) -
                GPFifo::GATHER_PIPE_SIZE;
            ASSERT_MSG(COMMANDPROCESSOR, distance >= 0,
                       "Negative fifo.CPReadWriteDistance = {} in FIFO Loop !\nThat can produce "
                       "instability in the game. Please report it.",
                       distance);

            u8* write_ptr = m_video_buffer_write_ptr;
            m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
                DataReader(m_video_buffer_read_ptr, write_ptr), &cyclesExecuted);

            fifo.CPReadPointer.store(readPtr, std::memory_order_relaxed);
            fifo.CPReadWriteDistance.fetch_sub(GPFifo::GATHER_PIPE_SIZE, std::memory_order_seq_cst);
            if ((write_ptr - m_video_buffer_read_ptr) == 0)
            {
              fifo.SafeCPReadPointer.store(fifo.CPReadPointer.load(std::memory_order_relaxed),
                                           std::memory_order_relaxed);
            }

            command_processor.SetCPStatusFromGPU();

            if (m_config_sync_gpu)
            {
              cyclesExecuted = (int)(cyclesExecuted / m_config_sync_gpu_overclock);
              int old = m_sync_ticks.fetch_sub(cyclesExecuted);
              if (old >= m_config_sync_gpu_max_distance &&
                  old - (int)cyclesExecuted < m_config_sync_gpu_max_distance)
              {
                m_sync_wakeup_event.Set();
              }
            }

            // This call is pretty important in DualCore mode and must be called in the FIFO Loop.
            // If we don't, s_swapRequested or s_efbAccessRequested won't be set to false
            // leading the CPU thread to wait in Video_OutputXFB or Video_AccessEFB thus slowing
            // things down.
            AsyncRequests::GetInstance()->PullEvents();
          }

          // fast skip remaining GPU time if fifo is empty
          if (m_sync_ticks.load() > 0)
          {
            int old = m_sync_ticks.exchange(0);
            if (old >= m_config_sync_gpu_max_distance)
              m_sync_wakeup_event.Set();
          }

          // The fifo is empty and it's unlikely we will get any more work in the near future.
          // Make sure VertexManager finishes drawing any primitives it has stored in it's buffer.
          g_vertex_manager->Flush();
          g_framebuffer_manager->RefreshPeekCache();
        }
      },
      100);
}

u32 FifoManager::UndecodedBytes() const
{
  return static_cast<u32>(m_video_buffer_write_ptr - m_video_buffer_read_ptr);
}

void FifoManager::DrainOnCpu()
{
  if (m_system.IsDualCoreMode())
    return;
  RunGpuOnCpu(1 << 28);
}

void FifoManager::WakeGpuThread()
{
  if (m_system.IsDualCoreMode())
    m_gpu_mainloop.Wakeup();
}

void FifoManager::FlushGpu()
{
  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  m_gpu_mainloop.Wait();
}

void FifoManager::GpuMaySleep()
{
  m_gpu_mainloop.AllowSleep();
}

bool AtBreakpoint(Core::System& system)
{
  auto& command_processor = system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  return fifo.bFF_BPEnable.load(std::memory_order_relaxed) &&
         (fifo.CPReadPointer.load(std::memory_order_relaxed) ==
          fifo.CPBreakpoint.load(std::memory_order_relaxed));
}

void FifoManager::RunGpu()
{
  const bool is_dual_core = m_system.IsDualCoreMode();

  // wake up GPU thread
  if (is_dual_core && !m_use_deterministic_gpu_thread)
  {
    m_gpu_mainloop.Wakeup();
  }

  // if the sync GPU callback is suspended, wake it up.
  if (!is_dual_core || m_use_deterministic_gpu_thread || m_config_sync_gpu)
  {
    if (m_syncing_suspended)
    {
      m_syncing_suspended = false;
      const int time_slot = GpuTimeSlotSize(m_use_deterministic_gpu_thread);
      m_system.GetCoreTiming().ScheduleEvent(time_slot, m_event_sync_gpu, time_slot);
    }
  }
}

int FifoManager::RunGpuOnCpu(int ticks)
{
  const Rollback::Diag::CatchUpTimer catch_up_timer(Rollback::Diag::CatchUpPart::Gpu);
  const Rollback::Diag::CrumbScope crumb("reading the game's draw commands",
                                         "running the game (after reading draw commands)");
  static const bool timed = [] {
    const char* env = std::getenv("ORCA_SNAPTIME");
    return env && *env == '1';
  }();
  struct CommandTimer
  {
    bool active;
    std::chrono::steady_clock::time_point start;
    ~CommandTimer()
    {
      if (!active)
        return;
      VideoCommon_NoteMainThreadCommandTime(
          static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count()));
    }
  } command_timer{timed, timed ? std::chrono::steady_clock::now() :
                                 std::chrono::steady_clock::time_point{}};
  auto& command_processor = m_system.GetCommandProcessor();
  auto& fifo = command_processor.GetFifo();
  bool reset_simd_state = false;
  bool deterministic_work_produced = false;
  int available_ticks = int(ticks * m_config_sync_gpu_overclock) + m_sync_ticks.load();
  while (fifo.bFF_GPReadEnable.load(std::memory_order_relaxed) &&
         fifo.CPReadWriteDistance.load(std::memory_order_relaxed) && !AtBreakpoint(m_system) &&
         available_ticks >= 0)
  {
    if (m_use_deterministic_gpu_thread)
    {
      const u32 MAX_BATCH_BYTES = OldGpuTiming() ? GPFifo::GATHER_PIPE_SIZE : 4096;
      const u32 read_ptr = fifo.CPReadPointer.load(std::memory_order_relaxed);
      const u32 distance = fifo.CPReadWriteDistance.load(std::memory_order_relaxed);
      const u32 cp_end = fifo.CPEnd.load(std::memory_order_relaxed);
      const u32 cp_base = fifo.CPBase.load(std::memory_order_relaxed);
      const bool breakpoint_enabled = fifo.bFF_BPEnable.load(std::memory_order_relaxed);
      const u32 breakpoint = fifo.CPBreakpoint.load(std::memory_order_relaxed);

      u32 batch_bytes = std::min(distance, MAX_BATCH_BYTES);
      if (read_ptr <= cp_end)
        batch_bytes = std::min(batch_bytes, cp_end - read_ptr + GPFifo::GATHER_PIPE_SIZE);
      else
        batch_bytes = GPFifo::GATHER_PIPE_SIZE;
      if (breakpoint_enabled && breakpoint > read_ptr)
        batch_bytes = std::min(batch_bytes, breakpoint - read_ptr);
      batch_bytes =
          std::max<u32>(GPFifo::GATHER_PIPE_SIZE, batch_bytes & ~(GPFifo::GATHER_PIPE_SIZE - 1));

      ReadDataFromFifoOnCPU(read_ptr, batch_bytes);
      deterministic_work_produced = true;

      if (read_ptr + batch_bytes == cp_end + GPFifo::GATHER_PIPE_SIZE)
        fifo.CPReadPointer.store(cp_base, std::memory_order_relaxed);
      else
        fifo.CPReadPointer.store(read_ptr + batch_bytes, std::memory_order_relaxed);
      fifo.CPReadWriteDistance.fetch_sub(batch_bytes, std::memory_order_relaxed);
      continue;
    }
    else
    {
      if (!reset_simd_state)
      {
        Common::FPU::SaveSIMDState();
        Common::FPU::LoadDefaultSIMDState();
        reset_simd_state = true;
      }
      ReadDataFromFifo(fifo.CPReadPointer.load(std::memory_order_relaxed));
      u32 cycles = 0;
      m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
          DataReader(m_video_buffer_read_ptr, m_video_buffer_write_ptr), &cycles);
      available_ticks -= cycles;
    }

    if (fifo.CPReadPointer.load(std::memory_order_relaxed) ==
        fifo.CPEnd.load(std::memory_order_relaxed))
    {
      fifo.CPReadPointer.store(fifo.CPBase.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    }
    else
    {
      fifo.CPReadPointer.fetch_add(GPFifo::GATHER_PIPE_SIZE, std::memory_order_relaxed);
    }

    fifo.CPReadWriteDistance.fetch_sub(GPFifo::GATHER_PIPE_SIZE, std::memory_order_relaxed);
  }

  if (deterministic_work_produced)
    m_gpu_mainloop.Wakeup();

  command_processor.SetCPStatusFromGPU();

  if (reset_simd_state)
  {
    Common::FPU::LoadSIMDState();
  }

  // Discard all available ticks as there is nothing to do any more.
  m_sync_ticks.store(std::min(available_ticks, 0));

  // If the GPU is idle, drop the handler.
  if (available_ticks >= 0)
    return -1;

  // Always wait at least for GPU_TIME_SLOT_SIZE cycles.
  return -available_ticks + GpuTimeSlotSize(m_use_deterministic_gpu_thread);
}

void FifoManager::UpdateWantDeterminism(bool want)
{
  // We are paused (or not running at all yet), so
  // it should be safe to change this.
  bool gpu_thread = false;
  switch (Config::GetGPUDeterminismMode())
  {
  case Config::GPUDeterminismMode::Auto:
    gpu_thread = want;
    break;
  case Config::GPUDeterminismMode::Disabled:
    gpu_thread = false;
    break;
  case Config::GPUDeterminismMode::FakeCompletion:
    gpu_thread = true;
    break;
  }

  gpu_thread = gpu_thread && m_system.IsDualCoreMode();

  if (m_use_deterministic_gpu_thread != gpu_thread)
  {
    m_use_deterministic_gpu_thread = gpu_thread;
    if (gpu_thread)
    {
      // These haven't been updated in non-deterministic mode.
      m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
      CopyPreprocessCPStateFromMain();
      VertexLoaderManager::MarkAllDirty();
    }
  }
}

/* This function checks the emulated CPU - GPU distance and may wake up the GPU,
 * or block the CPU if required. It should be called by the CPU thread regularly.
 * @ticks The gone emulated CPU time.
 * @return A good time to call WaitForGpuThread() next.
 */
int FifoManager::WaitForGpuThread(int ticks)
{
  int old = m_sync_ticks.fetch_add(ticks);
  int now = old + ticks;

  // GPU is idle, so stop polling.
  if (old >= 0 && m_gpu_mainloop.IsDone())
    return -1;

  // Wakeup GPU
  if (old < m_config_sync_gpu_min_distance && now >= m_config_sync_gpu_min_distance)
    RunGpu();

  // If the GPU is still sleeping, wait for a longer time
  if (now < m_config_sync_gpu_min_distance)
    return GpuTimeSlotSize(m_use_deterministic_gpu_thread) + m_config_sync_gpu_min_distance -
           now;

  // Wait for GPU
  if (now >= m_config_sync_gpu_max_distance)
  {
    const Rollback::Diag::CrumbScope crumb("waiting for the video thread's wake-up",
                                           "running the game (after the video thread woke it)");
    m_sync_wakeup_event.Wait();
  }

  return GpuTimeSlotSize(m_use_deterministic_gpu_thread);
}

void FifoManager::SyncGPUCallback(Core::System& system, u64 ticks, s64 cyclesLate)
{
  ticks += cyclesLate;
  int next = -1;

  auto& fifo = system.GetFifo();
  if (!system.IsDualCoreMode() || fifo.m_use_deterministic_gpu_thread)
  {
    next = fifo.RunGpuOnCpu(int(ticks));
  }
  else if (fifo.m_config_sync_gpu)
  {
    next = fifo.WaitForGpuThread(int(ticks));
  }

  fifo.m_syncing_suspended = next < 0;
  if (!fifo.m_syncing_suspended)
    system.GetCoreTiming().ScheduleEvent(next, fifo.m_event_sync_gpu, next);
}

void FifoManager::SyncGPUForRegisterAccess()
{
  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
  {
    RunGpuOnCpu(GpuTimeSlotSize(m_use_deterministic_gpu_thread));
    return;
  }

  SyncGPU(SyncGPUReason::Other);
  if (m_config_sync_gpu)
    WaitForGpuThread(GPU_TIME_SLOT_SIZE);
}

// Initialize GPU - CPU thread syncing, this gives us a deterministic way to start the GPU thread.
void FifoManager::Prepare()
{
  m_event_sync_gpu = m_system.GetCoreTiming().RegisterEvent("SyncGPUCallback", SyncGPUCallback);
  m_syncing_suspended = true;
}
}  // namespace Fifo
