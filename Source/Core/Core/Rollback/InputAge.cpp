// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/InputAge.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <iterator>
#include <mutex>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"

namespace Rollback::InputAge
{
namespace
{
using Clock = std::chrono::steady_clock;

struct PendingFrame
{
  Clock::time_point sampled;
  Clock::time_point applied;
  Clock::time_point resumed;
  bool has_resumed = false;
};

constexpr std::size_t MAX_PENDING = 32;
constexpr std::size_t WINDOW = 600;

std::mutex s_mutex;
std::deque<PendingFrame> s_pending;
std::array<double, WINDOW> s_sample_to_applied{};
std::array<double, WINDOW> s_applied_to_resumed{};
std::array<double, WINDOW> s_resumed_to_shown{};
std::array<double, WINDOW> s_sample_to_shown{};
std::size_t s_count = 0;
u64 s_dropped = 0;
u64 s_unmatched = 0;

double Ms(Clock::duration duration)
{
  return std::chrono::duration<double, std::milli>(duration).count();
}

struct Spread
{
  double median;
  double p95;
  double max;
};

Spread SpreadOf(const std::array<double, WINDOW>& values)
{
  std::array<double, WINDOW> sorted = values;
  std::ranges::sort(sorted);
  return {sorted[WINDOW / 2], sorted[WINDOW * 95 / 100], sorted.back()};
}
}

void Applied(Clock::time_point sampled)
{
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(s_mutex);
  if (s_pending.size() >= MAX_PENDING)
  {
    s_pending.pop_front();
    ++s_dropped;
  }
  s_pending.push_back({sampled, now, {}, false});
}

void Resumed()
{
  const Clock::time_point now = Clock::now();
  std::lock_guard lock(s_mutex);
  if (!s_pending.empty() && !s_pending.back().has_resumed)
  {
    s_pending.back().resumed = now;
    s_pending.back().has_resumed = true;
  }
}

void Presented()
{
  const Clock::time_point shown = Clock::now();
  std::lock_guard lock(s_mutex);
  if (s_pending.empty())
    return;
  const auto newest_resumed =
      std::find_if(s_pending.rbegin(), s_pending.rend(),
                   [](const PendingFrame& frame) { return frame.has_resumed; });
  if (newest_resumed == s_pending.rend())
  {
    ++s_unmatched;
    return;
  }
  const auto ready = std::prev(newest_resumed.base());
  const PendingFrame frame = *ready;
  s_dropped += static_cast<u64>(std::distance(s_pending.begin(), ready));
  s_pending.erase(s_pending.begin(), std::next(ready));
  if (shown < frame.resumed || frame.resumed < frame.applied || frame.applied < frame.sampled)
  {
    ++s_dropped;
    return;
  }

  s_sample_to_applied[s_count] = Ms(frame.applied - frame.sampled);
  s_applied_to_resumed[s_count] = Ms(frame.resumed - frame.applied);
  s_resumed_to_shown[s_count] = Ms(shown - frame.resumed);
  s_sample_to_shown[s_count] = Ms(shown - frame.sampled);
  if (++s_count < WINDOW)
    return;

  const Spread sample_applied = SpreadOf(s_sample_to_applied);
  const Spread applied_resumed = SpreadOf(s_applied_to_resumed);
  const Spread resumed_shown = SpreadOf(s_resumed_to_shown);
  const Spread sample_shown = SpreadOf(s_sample_to_shown);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Input age over {} pictures, median/95th/max ms: input read -> used "
                 "{:.2f}/{:.2f}/{:.2f}, used -> game resumed {:.2f}/{:.2f}/{:.2f}, game resumed "
                 "-> picture shown {:.2f}/{:.2f}/{:.2f}, input read -> picture shown "
                 "{:.2f}/{:.2f}/{:.2f}; {} frames not paired, {} pictures without a frame",
                 WINDOW, sample_applied.median, sample_applied.p95, sample_applied.max,
                 applied_resumed.median, applied_resumed.p95, applied_resumed.max,
                 resumed_shown.median, resumed_shown.p95, resumed_shown.max, sample_shown.median,
                 sample_shown.p95, sample_shown.max, s_dropped, s_unmatched);
  s_count = 0;
  s_dropped = 0;
  s_unmatched = 0;
}
}
