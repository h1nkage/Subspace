// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>

namespace Rollback::InputAge
{
void Applied(std::chrono::steady_clock::time_point sampled);
void Resumed();
void Presented();
}
