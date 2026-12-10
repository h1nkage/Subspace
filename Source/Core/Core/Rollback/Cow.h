// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Rollback::Cow
{
struct Area
{
  u8* alias;
  u32 physical_address;
  u32 size;
};

struct View
{
  u8* base;
  u32 physical_address;
  u32 size;
  bool writeable;
};

std::size_t PageSize();

bool Arm(const void* owner, const std::vector<Area>& areas, const std::vector<View>& views);
bool ArmForSystem(Core::System& system, const void* owner);
void Disarm(const void* owner);
bool IsArmedFor(const void* owner);

u64 Snapshot();
bool Has(u64 id);
bool Restore(u64 id, const std::function<void(u32 physical_address, u32 length)>& changed);
void Drop(u64 id);
std::optional<u64> Checksum(u64 id);

bool HandleFault(uintptr_t address);
void PrepareHostWrite(const void* ptr, std::size_t size);

void OnMappingsChanged(Core::System& system);
void StopTracking();

bool WriteMarksEnabled();
void RunOnHelpers(std::size_t total, const std::function<void(std::size_t, std::size_t)>& work);
std::size_t HelperThreads();
bool ShouldEmitWriteMarks();
void ForgetCodeWithoutWriteMarks();

struct Counters
{
  u64 faults = 0;
  u64 pages_recorded = 0;
  u64 pages_copied = 0;
  u64 pages_reprotected = 0;
  u64 remaps = 0;
  u64 saves = 0;
  u64 loads = 0;
  u64 hot_pages_at_save = 0;
  u64 hot_pages_compared = 0;
  u64 hot_pages_changed = 0;
  u64 hot_pages_skipped = 0;
  u64 hot_pages_spot_checked = 0;
  u64 changes_without_mark = 0;
  u64 pages_shared = 0;
  u64 pages_shared_on_load = 0;
  u64 save_settle_ns = 0;
  u64 save_copy_ns = 0;
  u64 load_restore_ns = 0;
  u64 load_settle_ns = 0;
  u64 load_copy_ns = 0;
};
Counters GetCounters();
}
