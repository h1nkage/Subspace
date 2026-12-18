// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Orca::UX
{
class GuestMemory;
}

namespace Orca::Brawl::HitboxView
{
using Vec3 = std::array<float, 3>;

struct Camera
{
  std::array<float, 12> view{};
  float fov_y = 0;
  float near_z = 0;
  float far_z = 0;
  float aspect = 0;
  u32 projection = 0;
};

enum class Shape
{
  Hurt,
  Grab,
  Hit,
};

struct Capsule
{
  Vec3 start{};
  Vec3 end{};
  float radius = 0;
  int port = 0;
  Shape shape = Shape::Hurt;
  u32 status = 0;
  int angle = -1;
  float facing = 1.0f;
  int group = -1;
};

struct Ecb
{
  std::array<Vec3, 4> corners{};
  int port = 0;
};

struct MoveFrame
{
  Vec3 anchor{};
  int line = 0;
  int frame = 0;
};

struct Snapshot
{
  int frame = -1;
  Camera camera;
  std::vector<Capsule> capsules;
  std::vector<Ecb> ecbs;
  std::vector<MoveFrame> move_frames;
};

struct Circle
{
  float x = 0;
  float y = 0;
  float radius = 0;
};

constexpr u32 OFFLINE_FRAME_HOOK = 0x80017504;
constexpr u32 OFFLINE_FRAME_HOOK_WORD = 0x90170100;

bool Enabled();
bool ShownHereNow();
bool InTraining(const UX::GuestMemory& memory);
void Reset();
bool TestSwitch();
bool ShowHits();
bool ShowHurts();
bool ShowEcb();
bool ShowAngles();
void Capture(const UX::GuestMemory& memory, bool shown);
void Refresh(const UX::GuestMemory& memory);

struct TrainingHelp
{
  bool shown = false;
  int button = 0;
};
TrainingHelp TrainingHelpNow();
void SetToggleOutput(void (*output)(const std::string& line));
std::optional<Snapshot> Latest();
std::optional<Circle> ProjectSphere(const Camera& camera, const Vec3& centre, float radius);
}
