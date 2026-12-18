// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VideoState.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "Common/ChunkFile.h"
#include "Common/Logging/Log.h"
#include "Core/HW/GPFifo.h"
#include "Core/Orca/Profile.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/BPStructs.h"
#include "VideoCommon/BoundingBox.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameDumper.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/GpuWorkProbe.h"
#include "VideoCommon/PixelEngine.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/TMEM.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/TextureDecoder.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/Widescreen.h"
#include "VideoCommon/XFMemory.h"
#include "VideoCommon/XFStateManager.h"

static std::atomic<bool> s_skip_render{false};
static std::atomic<RollbackTmemSnapshot*> s_rollback_tmem{nullptr};

void VideoCommon_SetRollbackTmem(RollbackTmemSnapshot* snapshot)
{
  s_rollback_tmem.store(snapshot, std::memory_order_release);
}
static bool s_rollback_snapshot = false;
static bool s_snapshot_redisplays = false;

void VideoCommon_SetRollbackSnapshot(bool snapshot)
{
  s_rollback_snapshot = snapshot;
}

bool VideoCommon_IsRollbackSnapshot()
{
  return s_rollback_snapshot;
}

void VideoCommon_SetSnapshotRedisplays(bool redisplays)
{
  s_snapshot_redisplays = redisplays;
}

bool VideoCommon_LoadRedisplays()
{
  return !s_rollback_snapshot || s_snapshot_redisplays;
}

namespace
{
struct SkipChange
{
  u64 position;
  bool skip;
  int boundaries;
  bool at_frame_start;
};

std::deque<SkipChange> s_skip_changes;
u64 s_decoded_bytes = 0;
std::atomic<bool> s_present_suppressed{false};
bool s_skip_fallback_logged = false;
std::atomic<bool> s_resume_at_frame_start{false};
std::atomic<u32> s_frame_start_resumes{0};
int s_resume_wait_boundaries = 0;
u32 s_resume_requests = 0;
u32 s_resume_fallbacks = 0;
bool s_skip_queued = false;
bool s_resume_queued = false;
u32 s_resume_seen = 0;
u64 s_boundary_marks_queued = 0;
std::atomic<u64> s_boundary_marks_reached{0};
constexpr std::size_t BOUNDARY_TIMES = 64;
std::array<std::atomic<s64>, BOUNDARY_TIMES> s_boundary_time_ns{};
constexpr u16 END_OF_RENDER_TOKEN = 0xFFE0;
constexpr u32 FRAME_END_OVERLAY_COPIES = 120;
constexpr u64 FRAME_END_LOG_EVERY = 3600;
bool s_frame_end_awaits = false;
bool s_frame_end_ready = false;
bool s_after_frame_end_token = false;
u32 s_frame_end_overlay_copies_left = 0;
u32 s_frame_end_overlay_logs = 0;
u64 s_frame_end_overlay_presents = 0;
u64 s_frame_end_resumes = 0;
u64 s_frame_end_presents = 0;
u64 s_frame_end_fallbacks = 0;
u64 s_frame_end_not_ready = 0;
constexpr auto BOUNDARY_WAIT_LIMIT = std::chrono::milliseconds(100);

bool OldSkipTiming()
{
  static const bool old = [] {
    const char* env = std::getenv("ORCA_OLD_SKIP");
    return env && *env == '1';
  }();
  return old;
}

void ApplySkip(bool skip)
{
  if (skip)
  {
    g_vertex_manager->Flush();
    s_frame_end_ready = false;
  }
  s_skip_render.store(skip, std::memory_order_relaxed);
  if (!skip)
  {
    BPReload();
    VertexLoaderManager::MarkAllDirty();
  }
}

void ApplySkipOnGpuThread(bool skip)
{
  if (s_skip_render.load(std::memory_order_relaxed) == skip)
    return;
  if (!g_vertex_manager || !g_framebuffer_manager)
  {
    s_skip_render.store(skip, std::memory_order_relaxed);
    return;
  }
  ApplySkip(skip);
}

void QueueSkip(bool skip)
{
  s_skip_queued = skip;
  Core::System::GetInstance().GetFifo().QueueAtPreprocessed([skip](bool run) {
    if (run)
      ApplySkipOnGpuThread(skip);
  });
}

bool TwoFramesBehindAllowed()
{
  static const bool allowed = Orca::GetEnv("ORCA_TEST_GPU_TWO_FRAMES_BEHIND") == "1";
  return allowed;
}

void WaitForBoundaryMark(u64 boundaries_behind)
{
  auto& fifo = Core::System::GetInstance().GetFifo();
  const u64 marks_before = s_boundary_marks_queued;
  ++s_boundary_marks_queued;
  s_boundary_time_ns[s_boundary_marks_queued % BOUNDARY_TIMES].store(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count(),
      std::memory_order_release);
  fifo.QueueAtPreprocessed(
      [](bool) { s_boundary_marks_reached.fetch_add(1, std::memory_order_release); });
  if (marks_before + 1 <= boundaries_behind)
    return;
  const u64 target = marks_before + 1 - boundaries_behind;
  if (s_boundary_marks_reached.load(std::memory_order_acquire) >= target)
    return;
  const auto start = std::chrono::steady_clock::now();
  const GpuWorkProbe::Scope probe(GpuWorkProbe::Work::BoundaryWait);
  while (s_boundary_marks_reached.load(std::memory_order_acquire) < target)
  {
    if (!fifo.GpuLoopRunning() || std::chrono::steady_clock::now() - start > BOUNDARY_WAIT_LIMIT)
    {
      if (fifo.GpuLoopRunning())
        GpuWorkProbe::NoteBoundaryWaitCap();
      fifo.SyncGPU(Fifo::SyncGPUReason::Other);
      return;
    }
    fifo.WakeGpuThread();
    std::this_thread::yield();
  }
}

void RequestSkipQueued(bool skip)
{
  const bool change_pending = s_resume_queued || s_skip_queued != skip;
  WaitForBoundaryMark(TwoFramesBehindAllowed() && !change_pending ? 2 : 1);
  if (s_resume_queued)
  {
    if (s_frame_start_resumes.load(std::memory_order_acquire) != s_resume_seen)
    {
      s_resume_queued = false;
      s_skip_queued = false;
    }
    else if (!skip && ++s_resume_wait_boundaries < 3)
    {
      return;
    }
    else
    {
      if (!skip)
        ++s_resume_fallbacks;
      s_resume_queued = false;
      Core::System::GetInstance().GetFifo().QueueAtPreprocessed([](bool run) {
        if (run)
          s_resume_at_frame_start.store(false, std::memory_order_relaxed);
      });
    }
  }
  if (s_skip_queued != skip)
    QueueSkip(skip);
}

void StoreSkip(bool skip)
{
  auto& system = Core::System::GetInstance();
  if (skip && system.IsDualCoreMode() && !system.GetFifo().UseDeterministicGPUThread())
  {
    WARN_LOG_FMT(VIDEO, "Skip render refused: dual core without a deterministic GPU thread");
    skip = false;
  }
  if (s_skip_render.load(std::memory_order_relaxed) == skip)
    return;
  if (!g_vertex_manager || !g_framebuffer_manager)
  {
    s_skip_render.store(skip, std::memory_order_relaxed);
    return;
  }
  AsyncRequests::GetInstance()->PushBlockingEvent([skip] { ApplySkip(skip); });
}
}  // namespace

void VideoCommon_SetSkipRender(bool skip)
{
  s_skip_changes.clear();
  s_resume_at_frame_start.store(false, std::memory_order_relaxed);
  s_resume_queued = false;
  s_skip_queued = skip;
  StoreSkip(skip);
}

bool VideoCommon_IsSkippingRender()
{
  return s_skip_render.load(std::memory_order_relaxed);
}

void VideoCommon_RequestSkipRender(bool skip)
{
  auto& system = Core::System::GetInstance();
  if (VideoCommon_UsesQueuedCapture())
  {
    RequestSkipQueued(skip);
    return;
  }
  if (system.IsDualCoreMode())
  {
    system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other);
    if (s_resume_at_frame_start.load(std::memory_order_relaxed))
    {
      if (!skip && ++s_resume_wait_boundaries < 3)
        return;
      if (!skip)
        ++s_resume_fallbacks;
      s_resume_at_frame_start.store(false, std::memory_order_relaxed);
    }
    if (VideoCommon_IsSkippingRender() != skip)
      VideoCommon_SetSkipRender(skip);
    return;
  }
  if (OldSkipTiming())
  {
    VideoCommon_SetSkipRender(skip);
    return;
  }
  for (SkipChange& change : s_skip_changes)
    ++change.boundaries;
  while (!s_skip_changes.empty() && s_skip_changes.front().boundaries >= 3 &&
         s_skip_changes.front().position <= s_decoded_bytes)
  {
    if (!s_skip_fallback_logged)
    {
      WARN_LOG_FMT(VIDEO, "Skip render: no XFB copy for three frames, switching without one");
      s_skip_fallback_logged = true;
    }
    if (s_skip_changes.front().at_frame_start)
      ++s_resume_fallbacks;
    StoreSkip(s_skip_changes.front().skip);
    s_skip_changes.pop_front();
  }
  const bool last = s_skip_changes.empty() ? VideoCommon_IsSkippingRender() :
                                             s_skip_changes.back().skip;
  if (last == skip)
    return;
  const u64 ahead =
      static_cast<u64>(system.GetGPFifo().GetGatherPipeCount()) +
      system.GetCommandProcessor().GetFifo().CPReadWriteDistance.load(std::memory_order_relaxed) +
      system.GetFifo().UndecodedBytes();
  if (!skip && ahead == 0 && s_skip_changes.empty())
  {
    StoreSkip(false);
    return;
  }
  s_skip_changes.push_back({s_decoded_bytes + ahead, skip, 0, false});
}

void VideoCommon_DrawRestOfFrame()
{
  auto& system = Core::System::GetInstance();
  if (VideoCommon_UsesQueuedCapture())
  {
    if (s_skip_queued)
      QueueSkip(false);
    return;
  }
  if (system.IsDualCoreMode())
  {
    system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other);
    if (VideoCommon_IsSkippingRender())
    {
      s_skip_changes.clear();
      StoreSkip(false);
    }
    return;
  }
  if (OldSkipTiming())
  {
    VideoCommon_SetSkipRender(false);
    return;
  }
  const bool last =
      s_skip_changes.empty() ? VideoCommon_IsSkippingRender() : s_skip_changes.back().skip;
  if (!last)
    return;
  const u64 ahead =
      static_cast<u64>(system.GetGPFifo().GetGatherPipeCount()) +
      system.GetCommandProcessor().GetFifo().CPReadWriteDistance.load(std::memory_order_relaxed) +
      system.GetFifo().UndecodedBytes();
  if (ahead == 0 && s_skip_changes.empty())
  {
    StoreSkip(false);
    return;
  }
  s_skip_changes.push_back({s_decoded_bytes + ahead, false, 0, false});
}

void VideoCommon_ResumeAtNextFrame()
{
  static const bool disabled = [] {
    const char* env = std::getenv("ORCA_TEST_NO_FRAME_START_RESUME");
    return env && *env == '1';
  }();
  if (disabled || OldSkipTiming())
    return;
  auto& system = Core::System::GetInstance();
  const bool dual_core = system.IsDualCoreMode();
  const bool queued = VideoCommon_UsesQueuedCapture();
  const bool last = queued                              ? s_skip_queued :
                    dual_core || s_skip_changes.empty() ? VideoCommon_IsSkippingRender() :
                                                          s_skip_changes.back().skip;
  if (!last)
    return;
  ++s_resume_requests;
  if (s_resume_requests % 200 == 0 || s_resume_requests == 20)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Hand-off ({}): {} rollbacks: drawing resumed at a frame start {} times, {} by "
                   "the three-boundary fallback",
                   dual_core ? "dual core" : "single core", s_resume_requests,
                   s_frame_start_resumes.load(std::memory_order_relaxed), s_resume_fallbacks);
  }
  if (queued)
  {
    s_resume_wait_boundaries = 0;
    s_resume_queued = true;
    s_resume_seen = s_frame_start_resumes.load(std::memory_order_acquire);
    system.GetFifo().QueueAtPreprocessed([](bool run) {
      if (run)
        s_resume_at_frame_start.store(true, std::memory_order_relaxed);
    });
    return;
  }
  if (dual_core)
  {
    s_resume_wait_boundaries = 0;
    s_resume_at_frame_start.store(true, std::memory_order_relaxed);
    return;
  }
  const u64 ahead =
      static_cast<u64>(system.GetGPFifo().GetGatherPipeCount()) +
      system.GetCommandProcessor().GetFifo().CPReadWriteDistance.load(std::memory_order_relaxed) +
      system.GetFifo().UndecodedBytes();
  s_skip_changes.push_back({s_decoded_bytes + ahead, false, 0, true});
}

static std::atomic<u64> s_command_ns_skipping{0};
static std::atomic<u64> s_command_ns_drawing{0};

void VideoCommon_NoteMainThreadCommandTime(u64 nanoseconds)
{
  if (VideoCommon_IsSkippingRender())
    s_command_ns_skipping.fetch_add(nanoseconds, std::memory_order_relaxed);
  else
    s_command_ns_drawing.fetch_add(nanoseconds, std::memory_order_relaxed);
}

void VideoCommon_TakeMainThreadCommandTime(u64* skipping_ns, u64* drawing_ns)
{
  *skipping_ns = s_command_ns_skipping.exchange(0, std::memory_order_relaxed);
  *drawing_ns = s_command_ns_drawing.exchange(0, std::memory_order_relaxed);
}

bool VideoCommon_DrainForLoad(bool target_captured)
{
  static const bool abort_gpu_load = Orca::GetEnv("ORCA_TEST_ABORT_GPU_LOAD") == "1";
  auto& system = Core::System::GetInstance();
  if (system.IsDualCoreMode())
  {
    const bool can_abort_gpu = abort_gpu_load && target_captured;
    if (can_abort_gpu && system.GetFifo().SyncGPUForRollbackLoad())
      return true;
    system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other);
    if (VideoCommon_UsesQueuedCapture())
      system.GetFifo().CancelQueuedActions();
    return false;
  }
  if (OldSkipTiming() || !g_vertex_manager)
    return false;
  system.GetFifo().DrainOnCpu();
  g_vertex_manager->Flush();
  return false;
}

namespace
{
struct PictureStats
{
  u64 shown = 0;
  u64 gaps = 0;
  u64 uneven = 0;
  u64 long_gaps = 0;
  double gap_ms = 0.0;
  double max_gap_ms = 0.0;
  double held_ms = 0.0;
  double max_held_ms = 0.0;
  u64 delays = 0;
  double delay_ms = 0.0;
  double max_delay_ms = 0.0;
  std::chrono::steady_clock::time_point last{};
};
std::mutex s_picture_mutex;
PictureStats s_pictures;
double s_queued_load_ms = 0.0;
}  // namespace

void VideoCommon_NotePictureShown(double held_ms)
{
  constexpr double FIELD_MS = 1000.0 / 59.94;
  constexpr double UNEVEN_MS = 4.0;
  constexpr double LONG_GAP_MS = 100.0;
  const auto now = std::chrono::steady_clock::now();
  const u64 reached = s_boundary_marks_reached.load(std::memory_order_acquire);
  const s64 boundary_ns =
      s_boundary_time_ns[reached % BOUNDARY_TIMES].load(std::memory_order_acquire);
  const double since_boundary_ms =
      reached == 0 ? -1.0 :
                     (std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch())
                          .count() -
                      boundary_ns) /
                         1e6;
  std::lock_guard lock(s_picture_mutex);
  PictureStats& stats = s_pictures;
  ++stats.shown;
  if (since_boundary_ms >= 0.0 && since_boundary_ms < LONG_GAP_MS)
  {
    ++stats.delays;
    stats.delay_ms += since_boundary_ms;
    stats.max_delay_ms = std::max(stats.max_delay_ms, since_boundary_ms);
  }
  stats.held_ms += held_ms;
  stats.max_held_ms = std::max(stats.max_held_ms, held_ms);
  if (stats.last != std::chrono::steady_clock::time_point{})
  {
    const double gap = std::chrono::duration<double, std::milli>(now - stats.last).count();
    if (gap > LONG_GAP_MS)
    {
      ++stats.long_gaps;
    }
    else
    {
      ++stats.gaps;
      stats.gap_ms += gap;
      stats.max_gap_ms = std::max(stats.max_gap_ms, gap);
      if (std::abs(gap - FIELD_MS) > UNEVEN_MS)
        ++stats.uneven;
    }
  }
  stats.last = now;
}

std::string VideoCommon_DescribePictures()
{
  std::lock_guard lock(s_picture_mutex);
  const PictureStats& stats = s_pictures;
  if (stats.shown == 0 || stats.gaps == 0)
    return "none";
  std::string text =
      fmt::format("{} shown, {:.2f} ms apart on average ({:.2f} max), {} ({:.1f}%) more than "
                  "4 ms off 16.7, {} gaps over 100 ms left out; held before showing {:.2f} ms "
                  "avg, {:.2f} max",
                  stats.shown, stats.gap_ms / stats.gaps, stats.max_gap_ms, stats.uneven,
                  100.0 * stats.uneven / stats.gaps, stats.long_gaps,
                  stats.held_ms / stats.shown, stats.max_held_ms);
  if (stats.delays != 0)
  {
    text += fmt::format("; shown {:.2f} ms avg ({:.2f} max) after the last frame boundary the "
                        "graphics thread had drawn up to",
                        stats.delay_ms / stats.delays, stats.max_delay_ms);
  }
  return text;
}

void VideoCommon_ResetPictures()
{
  std::lock_guard lock(s_picture_mutex);
  s_pictures = PictureStats{};
}

double VideoCommon_TakeQueuedLoadMs()
{
  return std::exchange(s_queued_load_ms, 0.0);
}

std::string VideoCommon_DescribeAbortWaits()
{
  return Core::System::GetInstance().GetFifo().DescribeAbortWaits();
}

void VideoCommon_ResetAbortWaits()
{
  Core::System::GetInstance().GetFifo().ResetAbortWaits();
}

void VideoCommon_SyncForSave()
{
  auto& system = Core::System::GetInstance();
  if (system.IsDualCoreMode() && !VideoCommon_UsesQueuedCapture())
    system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other);
}

void VideoCommon_SyncGpu()
{
  auto& system = Core::System::GetInstance();
  if (system.IsDualCoreMode())
    system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other);
}

void VideoCommon_ResetSkipForLoad()
{
  if (OldSkipTiming())
    return;
  VideoCommon_SetSkipRender(true);
}

void VideoCommon_NoteDecodedBytes(u32 bytes)
{
  s_decoded_bytes += bytes;
  while (!s_skip_changes.empty() && !s_skip_changes.front().skip &&
         !s_skip_changes.front().at_frame_start &&
         s_skip_changes.front().position <= s_decoded_bytes)
  {
    s_skip_changes.pop_front();
    StoreSkip(false);
  }
}

void VideoCommon_OnXfbCopy()
{
  if (s_resume_at_frame_start.exchange(false, std::memory_order_relaxed))
  {
    s_frame_start_resumes.fetch_add(1, std::memory_order_relaxed);
    if (VideoCommon_IsSkippingRender())
      ApplySkip(false);
    return;
  }
  if (Core::System::GetInstance().IsDualCoreMode())
    return;
  bool changed = false;
  bool skip = false;
  while (!s_skip_changes.empty() && s_skip_changes.front().position <= s_decoded_bytes)
  {
    skip = s_skip_changes.front().skip;
    changed = true;
    if (s_skip_changes.front().at_frame_start)
      s_frame_start_resumes.fetch_add(1, std::memory_order_relaxed);
    s_skip_changes.pop_front();
  }
  if (changed)
    StoreSkip(skip);
}

namespace
{
constexpr std::size_t POST_TOKEN_KEPT = 4;
constexpr u64 POST_TOKEN_FIRST_LOGS = 10;
constexpr u64 POST_TOKEN_LOG_EVERY = 600;

struct PostTokenDraws
{
  bool active = false;
  u32 draws = 0;
  u32 vertices = 0;
  u32 flat_draws = 0;
  u32 efb_copies = 0;
  u32 first_efb_copy = 0;
  std::array<u32, POST_TOKEN_KEPT> textures{};
  std::size_t texture_count = 0;
  std::array<u16, POST_TOKEN_KEPT> tokens{};
  std::size_t token_count = 0;
};
PostTokenDraws s_post_token;
u64 s_post_token_frames = 0;

bool PostTokenLogWanted()
{
  static const bool wanted = Orca::GetEnv("ORCA_TEST_FRAME_END_PRESENT") == "1";
  return wanted && Orca::SessionActive();
}

void ReportPostTokenDraws()
{
  if (!s_post_token.active)
    return;
  s_post_token.active = false;
  if (s_post_token.draws == 0)
    return;
  ++s_post_token_frames;
  if (s_post_token_frames > POST_TOKEN_FIRST_LOGS &&
      s_post_token_frames % POST_TOKEN_LOG_EVERY != 0)
  {
    return;
  }
  std::string textures;
  for (std::size_t i = 0; i < s_post_token.texture_count; ++i)
    textures += fmt::format("{}{:08x}", i ? " " : "", s_post_token.textures[i]);
  std::string tokens;
  for (std::size_t i = 0; i < s_post_token.token_count; ++i)
    tokens += fmt::format("{}{:04x}", i ? " " : "", s_post_token.tokens[i]);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Frame-end present: frame {} with draws after the end-of-drawing token: {} draws, "
                 "{} vertices, {} of them flat (2D), {} EFB copies (first to {:08x}), textures "
                 "[{}], later tokens [{}]",
                 s_post_token_frames, s_post_token.draws, s_post_token.vertices,
                 s_post_token.flat_draws, s_post_token.efb_copies, s_post_token.first_efb_copy,
                 textures, tokens);
}
}

void VideoCommon_NotePostTokenDraw(u16 vertices)
{
  if (!s_post_token.active || VideoCommon_IsSkippingRender())
    return;
  ++s_post_token.draws;
  s_post_token.vertices += vertices;
  if (xfmem.projection.type == ProjectionType::Orthographic)
    ++s_post_token.flat_draws;
  if (bpmem.genMode.numtexgens == 0)
    return;
  const u32 address = bpmem.tex.GetUnit(0).texImage3.image_base << 5;
  for (std::size_t i = 0; i < s_post_token.texture_count; ++i)
  {
    if (s_post_token.textures[i] == address)
      return;
  }
  if (s_post_token.texture_count < POST_TOKEN_KEPT)
    s_post_token.textures[s_post_token.texture_count++] = address;
}

void VideoCommon_NotePostTokenToken(u16 token)
{
  if (!s_post_token.active || token == END_OF_RENDER_TOKEN)
    return;
  if (s_post_token.token_count < POST_TOKEN_KEPT)
    s_post_token.tokens[s_post_token.token_count++] = token;
}

void VideoCommon_NotePostTokenEfbCopy(u32 address)
{
  if (!s_post_token.active || VideoCommon_IsSkippingRender())
    return;
  if (s_post_token.efb_copies++ == 0)
    s_post_token.first_efb_copy = address;
}

bool VideoCommon_FrameEndPresentActive()
{
  static const bool wanted = Orca::GetEnv("ORCA_TEST_FRAME_END_PRESENT") == "1";
  return wanted && Orca::SessionActive() && g_ActiveConfig.bImmediateXFB &&
         g_backend_info.bSupportsCopyToVram && !g_ActiveConfig.bDisableCopyToVRAM &&
         s_frame_end_overlay_copies_left == 0;
}

bool VideoCommon_PresentAtXfbCopy()
{
  if (s_frame_end_overlay_copies_left != 0)
    ++s_frame_end_overlay_presents;
  if (!VideoCommon_FrameEndPresentActive())
    return true;
  if (!s_frame_end_awaits)
    return false;
  ++s_frame_end_fallbacks;
  return true;
}

void VideoCommon_NoteXfbCopyDone()
{
  ReportPostTokenDraws();
  s_after_frame_end_token = false;
  if (s_frame_end_overlay_copies_left != 0 && --s_frame_end_overlay_copies_left == 0)
  {
    ++s_frame_end_resumes;
    if (s_frame_end_resumes <= 10 || s_frame_end_resumes % 100 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Frame-end present: {} copies came without draws after the end-of-drawing "
                     "token, so pictures are shown at the end of drawing again ({} shown at the "
                     "XFB copy meanwhile; {} times so far)",
                     FRAME_END_OVERLAY_COPIES, s_frame_end_overlay_presents,
                     s_frame_end_resumes);
    }
    s_frame_end_overlay_presents = 0;
  }
  s_frame_end_awaits = VideoCommon_FrameEndPresentActive();
  s_frame_end_ready = !VideoCommon_IsSkippingRender();
}

bool VideoCommon_IsFrameEndToken(u16 token)
{
  return token == END_OF_RENDER_TOKEN;
}

bool VideoCommon_TakeFrameEndPresent()
{
  s_after_frame_end_token = true;
  if (PostTokenLogWanted() && !VideoCommon_IsSkippingRender())
  {
    s_post_token = {};
    s_post_token.active = true;
  }
  if (!s_frame_end_awaits)
    return false;
  if (!VideoCommon_FrameEndPresentActive() || VideoCommon_IsSkippingRender())
  {
    s_frame_end_awaits = false;
    return false;
  }
  if (!s_frame_end_ready || VideoCommon_IsPresentSuppressed())
  {
    ++s_frame_end_not_ready;
    return false;
  }
  s_frame_end_awaits = false;
  if (++s_frame_end_presents % FRAME_END_LOG_EVERY == 0 || s_frame_end_presents == 60)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Frame-end present: {} pictures shown at the end of drawing, {} at the XFB "
                   "copy instead ({} of them because the frame was not fully drawn when its "
                   "drawing ended)",
                   s_frame_end_presents, s_frame_end_fallbacks, s_frame_end_not_ready);
  }
  return true;
}

void VideoCommon_OnGuestDraw()
{
  if (!s_after_frame_end_token || VideoCommon_IsSkippingRender())
    return;
  s_after_frame_end_token = false;
  if (!VideoCommon_FrameEndPresentActive() && s_frame_end_overlay_copies_left == 0)
    return;
  s_frame_end_overlay_copies_left = FRAME_END_OVERLAY_COPIES;
  if (s_frame_end_overlay_logs < 5)
  {
    ++s_frame_end_overlay_logs;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Frame-end present: the game drew after its end-of-drawing token, so pictures "
                   "are shown at the XFB copy until {} copies come without such a draw",
                   FRAME_END_OVERLAY_COPIES);
  }
}

void VideoCommon_SetPresentSuppressed(bool suppressed)
{
  s_present_suppressed.store(suppressed, std::memory_order_relaxed);
}

bool VideoCommon_IsPresentSuppressed()
{
  return s_present_suppressed.load(std::memory_order_relaxed);
}

namespace
{
thread_local bool s_quiet_sections = false;
std::shared_ptr<RollbackVideoCapture> s_save_capture;
std::shared_ptr<RollbackVideoCapture> s_load_capture;

void Section(const char* name)
{
  if (!s_quiet_sections)
    Rollback::NoteStateSection(name);
}

void DoVideoStart(PointerWrap& p)
{
  bool software = false;
  p.Do(software);

  if (p.IsReadMode() && software == true)
  {
    // change mode to abort load of incompatible save state.
    p.SetVerifyMode();
  }

  if (p.IsReadMode())
    g_vertex_manager->Flush();
}

void DoVideoRegisters(PointerWrap& p, RollbackTmemSnapshot* tmem)
{
  // BP Memory
  p.Do(bpmem);
  p.DoMarker("BP Memory");
  Section("video BP Memory");

  // CP Memory
  // We don't save g_preprocess_cp_state separately because the GPU should be
  // synced around state save/load.
  p.Do(g_main_cp_state);
  p.DoMarker("CP Memory");
  Section("video CP Memory");
  if (p.IsReadMode())
    CopyPreprocessCPStateFromMain();

  // XF Memory
  p.Do(xfmem);
  p.DoMarker("XF Memory");
  Section("video XF Memory");

  // Texture decoder
  if (tmem)
  {
    if (p.IsWriteMode())
      TexDecoder_SaveRollbackTmem(tmem);
    else if (p.IsReadMode())
      TexDecoder_LoadRollbackTmem(*tmem);
  }
  else
  {
    p.DoArray(s_tex_mem);
    if (p.IsReadMode())
      TexDecoder_MarkAllTmemDirty();
  }
  p.DoMarker("texMem");
  Section("video texMem");

  // TMEM
  TMEM::DoState(p);
  p.DoMarker("TMEM");
  Section("video TMEM");
}

void DoVideoCommandState(PointerWrap& p)
{
  // FIFO
  auto& system = Core::System::GetInstance();
  system.GetFifo().DoState(p);
  p.DoMarker("Fifo");
  Section("video Fifo");

  auto& command_processor = system.GetCommandProcessor();
  command_processor.DoState(p);
  p.DoMarker("CommandProcessor");
  Section("video CommandProcessor");

  system.GetPixelEngine().DoState(p);
  p.DoMarker("PixelEngine");
  Section("video PixelEngine");
}

void DoVideoManagers(PointerWrap& p, bool rollback)
{
  auto& system = Core::System::GetInstance();
  // the old way of replaying current bpmem as writes to push side effects to pixel shader manager
  // doesn't really work.
  system.GetPixelShaderManager().DoState(p);
  p.DoMarker("PixelShaderManager");
  Section("video PixelShaderManager");

  system.GetVertexShaderManager().DoState(p);
  p.DoMarker("VertexShaderManager");
  Section("video VertexShaderManager");

  system.GetGeometryShaderManager().DoState(p);
  p.DoMarker("GeometryShaderManager");
  Section("video GeometryShaderManager");

  g_vertex_manager->DoState(p);
  p.DoMarker("VertexManager");
  Section("video VertexManager");

  if (!rollback)
    g_framebuffer_manager->DoState(p);
  p.DoMarker("FramebufferManager");
  Section("video FramebufferManager");

  if (!rollback)
    g_texture_cache->DoState(p);
  p.DoMarker("TextureCache");
  Section("video TextureCache");

  g_presenter->DoState(p);
  g_frame_dumper->DoState(p);
  p.DoMarker("Presenter");
  Section("video Presenter");

  if (!rollback)
    g_bounding_box->DoState(p);
  p.DoMarker("Bounding Box");
  Section("video Bounding Box");

  g_widescreen->DoState(p);
  p.DoMarker("Widescreen");
  Section("video Widescreen");

  system.GetXFStateManager().DoState(p);
  p.DoMarker("XFStateManager");
  Section("video XFStateManager");
}

void DoVideoFinish(PointerWrap& p, bool rollback)
{
  // Refresh state.
  if (p.IsReadMode())
  {
    // Inform backend of new state from registers.
    BPReload();
    VertexLoaderManager::MarkAllDirty();
  }

  if (rollback && !p.IsMeasureMode())
    g_gfx->Flush();
}

void DoVideoGpuPart(PointerWrap& p, RollbackTmemSnapshot* tmem)
{
  DoVideoRegisters(p, tmem);
  DoVideoManagers(p, true);
}

void CaptureGpuPart(RollbackVideoCapture& capture, bool run)
{
  if (!run)
  {
    capture.state.store(RollbackVideoCapture::NONE, std::memory_order_release);
    return;
  }
  static std::size_t s_size_hint = std::size_t{1} << 18;
  s_quiet_sections = true;
  bool written = false;
  std::size_t size = s_size_hint;
  for (int attempt = 0; attempt < 2 && !written; ++attempt)
  {
    capture.data.resize(size);
    u8* const base = capture.data.data();
    u8* pointer = base;
    PointerWrap write(&pointer, size, PointerWrap::Mode::Write);
    DoVideoGpuPart(write, &capture.tmem);
    const std::size_t used = static_cast<std::size_t>(pointer - base);
    written = write.IsWriteMode();
    if (written)
      capture.data.resize(used);
    size = used;
    s_size_hint = std::max(s_size_hint, used * 2);
  }
  s_quiet_sections = false;
  capture.state.store(written ? RollbackVideoCapture::READY : RollbackVideoCapture::NONE,
                      std::memory_order_release);
}

bool LoadSplit(PointerWrap& p, RollbackVideoCapture& capture)
{
  if (capture.state.load(std::memory_order_acquire) != RollbackVideoCapture::READY)
  {
    ERROR_LOG_FMT(VIDEO, "Rollback: the video state of this snapshot was never captured");
    p.SetMeasureMode();
    return false;
  }
  DoVideoStart(p);
  u8* read_pointer = capture.data.data();
  PointerWrap gpu(&read_pointer, capture.data.size(), PointerWrap::Mode::Read);
  DoVideoRegisters(gpu, &capture.tmem);
  DoVideoCommandState(p);
  DoVideoManagers(gpu, true);
  if (!gpu.IsReadMode())
  {
    ERROR_LOG_FMT(VIDEO, "Rollback: the captured video state did not load");
    p.SetMeasureMode();
    return false;
  }
  DoVideoFinish(p, true);
  return p.IsReadMode();
}
}  // namespace

void VideoCommon_DoState(PointerWrap& p)
{
  DoVideoStart(p);
  DoVideoRegisters(p, s_rollback_tmem.load(std::memory_order_acquire));
  DoVideoCommandState(p);
  DoVideoManagers(p, s_rollback_snapshot);
  DoVideoFinish(p, s_rollback_snapshot);
}

bool VideoCommon_UsesQueuedCapture()
{
  static const bool sync_at_saves = [] {
    const char* env = std::getenv("ORCA_TEST_GPU_SYNC_SAVES");
    return env && *env == '1';
  }();
  auto& system = Core::System::GetInstance();
  return !sync_at_saves && system.IsDualCoreMode() &&
         system.GetFifo().UseDeterministicGPUThread();
}

void VideoCommon_SetSaveCapture(std::shared_ptr<RollbackVideoCapture> capture)
{
  s_save_capture = std::move(capture);
}

void VideoCommon_SetLoadCapture(std::shared_ptr<RollbackVideoCapture> capture)
{
  s_load_capture = std::move(capture);
}

bool VideoCommon_DoStateQueued(PointerWrap& p)
{
  auto& system = Core::System::GetInstance();
  if (p.IsReadMode())
  {
    const std::shared_ptr<RollbackVideoCapture> capture = s_load_capture;
    if (!capture)
      return false;
    const auto restore_start = std::chrono::steady_clock::now();
    AsyncRequests::GetInstance()->PushBlockingEvent([&] { LoadSplit(p, *capture); });
    s_queued_load_ms += std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - restore_start)
                            .count();
    system.GetFifo().GpuMaySleep();
    return true;
  }
  const std::shared_ptr<RollbackVideoCapture> capture = s_save_capture;
  if (!capture)
    return false;
  DoVideoStart(p);
  DoVideoCommandState(p);
  if (p.IsWriteMode())
  {
    capture->state.store(RollbackVideoCapture::PENDING, std::memory_order_release);
    system.GetFifo().QueueAtPreprocessed(
        [capture](bool run) { CaptureGpuPart(*capture, run); });
  }
  return true;
}
