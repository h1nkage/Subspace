// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

#include "Common/CommonTypes.h"

namespace Rollback::WriteMarks
{
constexpr u32 PAGE_SHIFT = 9;
constexpr u32 PAGE_SIZE = u32{1} << PAGE_SHIFT;
constexpr u32 ADDRESS_MASK = 0x1FFFFFFFu;
constexpr std::size_t COUNT = std::size_t{ADDRESS_MASK + 1} >> PAGE_SHIFT;
// TEST ONLY (2026-12-24, the mark-cost measurement): ORCA_TEST_MARK_SHIFT=<6..8> makes one mark
// cover 1 << n bytes (6 = 64 bytes). Read once at the first use. Not set, or any other value:
// Shift() is PAGE_SHIFT and everything is as before. With another shift the marks are never
// trusted (Cow::MarksTrustedFor). The table is sized for the smallest unit.
constexpr u32 MIN_SHIFT = 6;
constexpr std::size_t MAX_COUNT = std::size_t{ADDRESS_MASK + 1} >> MIN_SHIFT;
u32 Shift();

void Bind(u8* marks);
u8* Table();
void MarkRange(u32 physical_address, std::size_t size);
}
