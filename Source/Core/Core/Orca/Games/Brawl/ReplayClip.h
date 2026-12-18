// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "Common/CommonTypes.h"

namespace Orca::UX::ReplayClip
{
struct Job
{
  std::string path;
  int frames = 0;
  int rate_num = 60;
  int rate_den = 1;
  u64 ticks_per_second = 0;
  int video_kbps = 0;
  int max_height = 0;
  int height = 0;
  int sound_kbps = 128;
  std::string info;
};

class Encoder
{
public:
  virtual ~Encoder() = default;
  virtual void Frame(const u8* rgba, int width, int height, int stride, int index) = 0;
  virtual void Sound(const s16* big_endian_right_left, std::size_t count, u32 rate) = 0;
  virtual void EndAt(int frames) = 0;
  virtual bool Failed() const = 0;
  virtual bool Finish(std::string* error) = 0;
};

using Factory = std::shared_ptr<Encoder> (*)(const Job& job);

enum class State
{
  Idle,
  Working,
  Done,
  Failed,
};

void SetFactory(Factory factory);
bool Available();
bool Begin(const Job& job);
int FramesTaken();
bool Failing();
int PictureHeight();
void FlushFrames();
void Finish(int frames = 0);
void Drop();
State Poll();
std::string Error();
u64 Bytes();
void Reset();
}
