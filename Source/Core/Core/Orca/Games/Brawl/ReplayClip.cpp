// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayClip.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <system_error>
#include <thread>
#include <utility>

#include "AudioCommon/Mixer.h"
#include "Common/Config/Config.h"
#include "Common/StringUtil.h"
#include "Core/Config/GraphicsSettings.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/FrameDumper.h"
#include "VideoCommon/VideoConfig.h"

namespace Orca::UX::ReplayClip
{
namespace
{
struct Timing
{
  bool started = false;
  u64 first = 0;
  int last = -1;
};

std::atomic<Factory> s_factory{nullptr};
std::atomic<Encoder*> s_sound{nullptr};
std::atomic<int> s_frames{0};
std::atomic<int> s_picture_height{0};
std::atomic<State> s_state{State::Idle};
std::shared_ptr<Encoder> s_encoder;
std::string s_path;
std::atomic<bool> s_saving{false};
bool s_capturing = false;
FrameDumpResolutionType s_resolution_before{};
std::mutex s_result_lock;
std::string s_error;
u64 s_bytes = 0;

void SoundTap(const s16* samples, std::size_t count, u32 rate)
{
  if (Encoder* const encoder = s_sound.load(std::memory_order_acquire))
    encoder->Sound(samples, count, rate);
}

void StopCapture()
{
  Mixer::SetClipTap(nullptr);
  s_sound.store(nullptr, std::memory_order_release);
  if (!std::exchange(s_capturing, false))
    return;
  if (g_frame_dumper)
  {
    g_frame_dumper->SetClipSink({});
    g_frame_dumper->SetClipHeight(0);
  }
  Config::SetCurrent(Config::GFX_FRAME_DUMPS_RESOLUTION_TYPE, s_resolution_before);
}
}

void SetFactory(Factory factory)
{
  s_factory = factory;
}

bool Available()
{
  return s_factory.load() != nullptr;
}

bool Begin(const Job& job)
{
  const Factory factory = s_factory;
  if (!factory || !g_frame_dumper || job.frames <= 0 || job.rate_num <= 0 || job.rate_den <= 0 ||
      job.ticks_per_second == 0)
  {
    return false;
  }
  if (s_saving)
    return false;
  StopCapture();
  std::shared_ptr<Encoder> encoder = factory(job);
  if (!encoder)
    return false;
  {
    std::lock_guard lock(s_result_lock);
    s_error.clear();
    s_bytes = 0;
  }
  s_path = job.path;
  s_frames = 0;
  s_picture_height = 0;
  s_state = State::Working;
  s_encoder = encoder;
  s_resolution_before = Config::Get(Config::GFX_FRAME_DUMPS_RESOLUTION_TYPE);
  Config::SetCurrent(Config::GFX_FRAME_DUMPS_RESOLUTION_TYPE,
                     FrameDumpResolutionType::WindowResolution);
  s_capturing = true;
  g_frame_dumper->SetClipHeight(job.height);
  const u64 full_per_frame = job.ticks_per_second * static_cast<u64>(job.rate_den);
  const u64 full_rate = static_cast<u64>(job.rate_num);
  const u64 shared = std::gcd(full_per_frame, full_rate);
  const u64 per_frame = full_per_frame / shared;
  const u64 rate = full_rate / shared;
  const int frames = job.frames;
  g_frame_dumper->SetClipSink(
      [encoder, per_frame, rate, frames, timing = Timing{}](const FrameData& frame) mutable {
        if (!timing.started)
        {
          timing.started = true;
          timing.first = frame.state.ticks;
        }
        if (frame.state.ticks < timing.first)
          return;
        const u64 elapsed = frame.state.ticks - timing.first;
        const u64 whole = elapsed / per_frame * rate;
        const u64 part = (elapsed % per_frame * rate + per_frame / 2) / per_frame;
        const int index = static_cast<int>(whole + part);
        if (index <= timing.last || index >= frames)
          return;
        timing.last = index;
        encoder->Frame(frame.data, frame.width, frame.height, frame.stride, index);
        s_picture_height.store(frame.height, std::memory_order_release);
        s_frames.store(index + 1, std::memory_order_release);
      });
  s_sound.store(encoder.get(), std::memory_order_release);
  Mixer::SetClipTap(&SoundTap);
  return true;
}

int FramesTaken()
{
  return s_frames.load(std::memory_order_acquire);
}

bool Failing()
{
  return s_encoder && s_encoder->Failed();
}

int PictureHeight()
{
  return s_picture_height.load(std::memory_order_acquire);
}

void FlushFrames()
{
  AsyncRequests::GetInstance()->PushEvent([] {
    if (g_frame_dumper)
      g_frame_dumper->FlushFrameDump();
  });
}

void Finish(int frames)
{
  StopCapture();
  if (!s_encoder)
  {
    s_state = State::Failed;
    return;
  }
  if (frames > 0)
    s_encoder->EndAt(frames);
  s_saving = true;
  std::thread([encoder = std::move(s_encoder), path = s_path]() mutable {
    std::string error;
    const bool saved = encoder->Finish(&error);
    u64 bytes = 0;
    if (saved)
    {
      std::error_code ec;
      const auto size = std::filesystem::file_size(StringToPath(path), ec);
      bytes = ec ? 0 : static_cast<u64>(size);
    }
    {
      std::lock_guard lock(s_result_lock);
      s_error = std::move(error);
      s_bytes = bytes;
    }
    encoder.reset();
    s_saving = false;
    s_state = saved ? State::Done : State::Failed;
  }).detach();
  s_encoder.reset();
}

void Drop()
{
  StopCapture();
  s_encoder.reset();
  if (!s_saving)
    s_state = State::Idle;
}

State Poll()
{
  return s_state.load();
}

std::string Error()
{
  std::lock_guard lock(s_result_lock);
  return s_error;
}

u64 Bytes()
{
  std::lock_guard lock(s_result_lock);
  return s_bytes;
}

void Reset()
{
  s_state = State::Idle;
}
}
