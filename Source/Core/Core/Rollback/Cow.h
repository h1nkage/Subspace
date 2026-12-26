// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Rollback::Region
{
class Mask;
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

// Step 5 measurement (2026-12-24, findings 7.4). LOG ONLY: a probe changes nothing that is saved
// or restored, no order and no thread hand-off. The caller passes one only while an S5 fight is
// open; a null probe is the build before, plus the test "is an S5 line pending" in Snapshot.
// The times are 0 unless `timed` (the caller sets it from Diag::CostProfile()).
struct SaveProbe
{
  // In.
  bool timed = false;                  // take the clock reads
  const Region::Mask* mask = nullptr;  // the gameplay set, for the outside-the-set counts only
  // Out, nanoseconds of this one Snapshot. compare = the walk over the open pages, the page
  // compare (helper threads included) and the sorting of its results; protect = sorting the cold
  // pages and write-protecting them again; hash = the checksum terms (not run in region mode);
  // copy = CopyHotPages; total = the whole call from the lock on.
  u64 compare_ns = 0;
  u64 protect_ns = 0;
  u64 hash_ns = 0;
  u64 copy_ns = 0;
  u64 total_ns = 0;
};
struct LoadProbe
{
  // Out, nanoseconds of this one Restore, from the clock reads Restore always took: walk = the
  // pre-image walk that writes memory back (the `changed` calls included); settle = rewinding
  // the log and write-protecting the cold pages; hot_copy = KeepHotPagesAfterLoad, which copies
  // every page still open.
  u64 walk_ns = 0;
  u64 settle_ns = 0;
  u64 hot_copy_ns = 0;
};

u64 Snapshot(SaveProbe* probe = nullptr);
bool Has(u64 id);
bool Restore(u64 id, const std::function<void(u32 physical_address, u32 length)>& changed,
             LoadProbe* probe = nullptr);
void Drop(u64 id);
std::optional<u64> Checksum(u64 id);

// Gameplay-only rollback (port guide G2.3): with a mask set, Restore writes back only the 64-byte
// granules of the set (and of a partly kept granule only its kept bytes); memory outside the set
// keeps running. Every page is still tracked, so saves are unchanged. Load sharing is off while a
// mask is set, and checksum terms from the first mask until Disarm: live memory no longer equals
// a pre-image outside the set. The snapshot ring sets the mask around a region slot's Restore only.
// The mask must outlive its use; null turns it off. False on the test engine (Mirror).
bool SetRegion(const Region::Mask* mask);
bool RegionActive();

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
  u64 region_granules_restored = 0;
  u64 region_blocks_skipped = 0;
  // Pages in the tally ranges (SetTallyRanges): recorded by a fault, copied at a save.
  u64 tally_pages_recorded = 0;
  u64 tally_pages_copied = 0;
  // Step 5 measurement (2026-12-24). LOG ONLY, plain adds under the tracker's lock. They grow
  // only in a Snapshot or Restore that was given a probe (an S5 fight is open), on the
  // copy-on-write engine; the test engine (Mirror) leaves them 0. Printed as differences in
  // "S5 cowsave v1:" and "S5 cowload v1:" (Cow.cpp, LogStep5Counts).
  u64 s5_saves = 0;                 // Snapshots with a probe
  u64 s5_save_pages_walked = 0;     // pages open at the save's start (every one is walked)
  u64 s5_save_pages_faulted = 0;    // of them: recorded by a fault since the save before
  u64 s5_save_pages_compared = 0;   // of them: compared with their newest copy
  u64 s5_save_pages_changed = 0;    // of the compared: different
  u64 s5_save_pages_cold = 0;       // of the walked: write-protected again by this save
  u64 s5_save_pages_copied = 0;     // pages copied by this save (CopyHotPages)
  u64 s5_save_pages_shared = 0;     // hot pages not copied (unchanged, shared with the save before)
  u64 s5_save_bytes_copied = 0;     // s5_save_pages_copied x the page size
  u64 s5_save_helper_runs = 0;      // saves whose compare was split over the helper threads
  u64 s5_save_helper_threads = 0;   // helper threads used, summed over those saves (caller not counted)
  u64 s5_save_timed = 0;            // saves that took the clock reads
  u64 s5_save_walk_ns = 0;          // inside compare: the walk before the compare
  u64 s5_save_memcmp_ns = 0;        // inside compare: the page compare itself
  u64 s5_save_classify_ns = 0;      // inside compare: sorting the results into hot and cold
  u64 s5_save_count_ns = 0;         // the outside-the-set count's own cost (sample saves only)
  // Every S5_SAMPLE_EVERY-th probed save with a mask: which walked and copied pages hold no
  // byte of the gameplay set.
  u64 s5_sample_saves = 0;
  u64 s5_sample_pages_walked = 0;
  u64 s5_sample_pages_outside = 0;
  u64 s5_sample_pages_copied = 0;
  u64 s5_sample_pages_copied_outside = 0;
  u64 s5_loads = 0;                 // Restores with a probe
  u64 s5_load_pages_walked = 0;     // saved page copies the load walked
  u64 s5_load_granules = 0;         // 64-byte granules written back
  u64 s5_load_blocks_skipped = 0;   // 4 KiB blocks with nothing of the set
  u64 s5_load_hot_pages = 0;        // pages still open after the load
  u64 s5_load_hot_pages_copied = 0; // of them: copied again (the load's hot-page copy)
  u64 s5_load_bytes_copied = 0;     // s5_load_hot_pages_copied x the page size
  u64 s5_load_walk_ns = 0;
  u64 s5_load_settle_ns = 0;
  u64 s5_load_hot_copy_ns = 0;
};
constexpr u64 S5_SAMPLE_EVERY = 16;
Counters GetCounters();
// Diagnostic: physical ranges (at most 64) whose faulted and saved pages are counted apart in
// Counters (sound rollback's save-side cost). Empty turns it off. CPU thread, between frames.
void SetTallyRanges(const std::vector<std::pair<u32, u32>>& ranges);
}
