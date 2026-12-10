// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

#include <xxh3.h>

#include "Common/CommonTypes.h"

namespace Rollback
{
constexpr std::size_t CHECKSUM_CHUNK = 4096;

inline u64 ChunkTerm(u32 physical_address, const u8* chunk)
{
  const u64 hash = XXH3_64bits(chunk, CHECKSUM_CHUNK);
  return XXH3_64bits_withSeed(&hash, sizeof(hash), physical_address);
}

inline u64 ChunkSum(u32 physical_address, const u8* data, std::size_t size)
{
  u64 sum = 0;
  for (std::size_t offset = 0; offset + CHECKSUM_CHUNK <= size; offset += CHECKSUM_CHUNK)
    sum += ChunkTerm(physical_address + static_cast<u32>(offset), data + offset);
  return sum;
}
}
