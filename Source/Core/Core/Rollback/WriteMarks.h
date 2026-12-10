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

void Bind(u8* marks);
u8* Table();
void MarkRange(u32 physical_address, std::size_t size);
}
