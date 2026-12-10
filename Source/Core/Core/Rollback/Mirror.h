// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <optional>

#include "Common/CommonTypes.h"
#include "Core/Rollback/Cow.h"

namespace Core
{
class System;
}

namespace Rollback::Mirror
{
bool Requested();
bool Arm(Core::System& system, const void* owner);
void Disarm(const void* owner);
bool IsArmed();
bool IsArmedFor(const void* owner);

u64 Snapshot();
bool Has(u64 id);
bool Restore(u64 id, const std::function<void(u32 physical_address, u32 length)>& changed);
void Drop(u64 id);
std::optional<u64> Checksum(u64 id);

void PrepareHostWrite(const void* ptr, std::size_t size);
void OnMappingsChanged(Core::System& system);
void StopTracking();
Cow::Counters GetCounters();
}
