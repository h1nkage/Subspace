// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/GpuWorkProbe.h"

#include <atomic>

#include <fmt/format.h>

namespace GpuWorkProbe
{
namespace
{
constexpr std::size_t WORK_COUNT = static_cast<std::size_t>(Work::Count);
std::array<std::atomic<u64>, WORK_COUNT> s_ns{};
std::array<std::atomic<u64>, WORK_COUNT> s_count{};
std::atomic<u64> s_boundary_wait_caps{0};
}

void Add(Work work, std::chrono::nanoseconds time)
{
  const std::size_t index = static_cast<std::size_t>(work);
  s_ns[index].fetch_add(static_cast<u64>(time.count()), std::memory_order_relaxed);
  s_count[index].fetch_add(1, std::memory_order_relaxed);
}

void NoteBoundaryWaitCap()
{
  s_boundary_wait_caps.fetch_add(1, std::memory_order_relaxed);
}

Totals Read()
{
  Totals totals;
  for (std::size_t i = 0; i < WORK_COUNT; ++i)
  {
    totals.ns[i] = s_ns[i].load(std::memory_order_relaxed);
    totals.count[i] = s_count[i].load(std::memory_order_relaxed);
  }
  totals.boundary_wait_caps = s_boundary_wait_caps.load(std::memory_order_relaxed);
  return totals;
}

std::string Describe(const Totals& before, const Totals& after)
{
  const auto ms = [&](Work work) {
    const std::size_t i = static_cast<std::size_t>(work);
    return static_cast<double>(after.ns[i] - before.ns[i]) / 1'000'000.0;
  };
  const auto count = [&](Work work) {
    const std::size_t i = static_cast<std::size_t>(work);
    return after.count[i] - before.count[i];
  };
  return fmt::format(
      "graphics thread: commands {:.1f} ms, of which {} texture loads {:.1f} ms, {} pipelines "
      "{:.1f} ms, {} EFB copies {:.1f} ms; {} async shader pickups {:.1f} ms; present {:.1f} ms; "
      "boundary waited for it {:.1f} ms ({} hit the 100 ms cap)",
      ms(Work::Commands), count(Work::TextureLoads), ms(Work::TextureLoads),
      count(Work::Pipelines), ms(Work::Pipelines), count(Work::EfbCopies), ms(Work::EfbCopies),
      count(Work::ShaderResults), ms(Work::ShaderResults), ms(Work::Present),
      ms(Work::BoundaryWait), after.boundary_wait_caps - before.boundary_wait_caps);
}
}
