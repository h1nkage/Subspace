// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Orca::Voices
{
inline constexpr std::size_t HEAD_BYTES = 16;

struct Clip
{
  std::string name;
  u32 nibbles = 0;
  u32 rate = 0;
  u32 samples = 0;
  std::vector<u8> us_data;
  u32 jp_rate = 0;
  u32 jp_samples = 0;
  std::vector<u8> jp_pcm;
};

bool Active();
bool On();
void SetOn(bool on);
const std::vector<Clip>& Clips();
void OnDisc(const std::string& path);
const Clip* Find(u32 end_nibble, u32 current_nibble, const std::function<u8(u32)>& read_byte,
                 u32* base);
// After Find failed: a clip with the sound's length (as Find places it) whose first bytes mostly
// match (at least a quarter of up to NEAR_BYTES), so a voice line that should have swapped
// didn't. Sets the bytes that matched and those compared.
inline constexpr u32 NEAR_BYTES = 64;
const Clip* NearMiss(u32 end_nibble, u32 current_nibble, const std::function<u8(u32)>& read_byte,
                     u32* same, u32* compared);
u32 SamplesAt(u32 nibble_offset);
void NoteSwap(const Clip& clip);
}
