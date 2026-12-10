// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <string>

#include "Common/CommonTypes.h"

namespace GpuWorkProbe
{
enum class Work : std::size_t
{
  Commands,
  TextureLoads,
  Pipelines,
  ShaderResults,
  EfbCopies,
  Present,
  BoundaryWait,
  Count,
};

struct Totals
{
  std::array<u64, static_cast<std::size_t>(Work::Count)> ns{};
  std::array<u64, static_cast<std::size_t>(Work::Count)> count{};
  u64 boundary_wait_caps = 0;
};

void Add(Work work, std::chrono::nanoseconds time);
void NoteBoundaryWaitCap();
Totals Read();
std::string Describe(const Totals& before, const Totals& after);

class Scope
{
public:
  explicit Scope(Work work) : m_work(work), m_start(std::chrono::steady_clock::now()) {}
  ~Scope() { Add(m_work, std::chrono::steady_clock::now() - m_start); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

private:
  Work m_work;
  std::chrono::steady_clock::time_point m_start;
};
}
