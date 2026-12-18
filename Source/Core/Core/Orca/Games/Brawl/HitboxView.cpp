// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/HitboxView.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <atomic>
#include <mutex>
#include <numbers>
#include <string>
#include <string_view>
#include <unordered_map>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/CoreTiming.h"
#include "Core/System.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Core.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"

namespace Orca::Brawl::HitboxView
{
namespace
{
using UX::GuestMemory;
using Matrix = std::array<float, 12>;

constexpr u32 OS_MODULE_LIST = 0x800030C8;
constexpr u32 SORA_MELEE = 27;
constexpr u32 SORA_MELEE_BSS_SECTION = 6;
constexpr u32 FT_ENTRY_MANAGER = 0x2E88;
constexpr u32 FT_MANAGER = 0x2E68;
constexpr u32 FT_GAME_PROGRESS = 0x6C;
constexpr u8 FT_GAME_STARTED = 0x40;
constexpr u32 MAX_ENTRIES = 9;
constexpr u32 ENTRY_SIZE = 0x244;
constexpr u32 ENTRY_ID = 0x04;
constexpr u32 ENTRY_ACTIVE = 0x0A;
constexpr u32 ENTRY_INSTANCES = 0x30;
constexpr u32 ENTRY_PLAYER_NO = 0x58;
constexpr u32 FIGHTER_MODULES = 0x60;
constexpr u32 MODULES_LIST = 0xD8;
constexpr u32 LIST_MODEL = 0x04;
constexpr u32 LIST_MOTION = 0x08;
constexpr u32 LIST_STOP = 0x44;
constexpr u32 LIST_STATUS = 0x70;
constexpr u32 STATUS_KIND = 0x34;
constexpr u32 STATUS_KIND_LIMIT = 0x400;
constexpr u32 STATUS_DEAD = 0x10B;
constexpr u32 MOTION_FRAME = 0x40;
constexpr u32 MOTION_KIND = 0x58;
constexpr u32 STOP_FLAGS = 0x1C;
constexpr u8 STOP_STOPPED = 0x80;
constexpr u32 ENTRY_PARTNER = 0x3C;
constexpr u32 ENTRY_CHARACTER = 0x5C;
constexpr u32 CHARACTER_ICE_CLIMBERS = 0x10;
constexpr u32 FIGHTER_ACTIVE = 0x44;
constexpr float MOTION_RESTART_SLACK = 0.5f;
constexpr int OBJECT_GROUP_BASE = 1000;
constexpr u32 LIST_GROUND = 0x10;
constexpr u32 LIST_ATTACK = 0x1C;
constexpr u32 LIST_HIT = 0x20;
constexpr u32 LIST_CATCH = 0x30;
constexpr u32 MISSING = 0xFFFFFFFF;
constexpr int PORTS = 4;

constexpr u32 TASK_SCHEDULER = 0x805A0068;
constexpr u32 SCHEDULER_CATEGORY_LISTS = 0x58;
constexpr u32 TASK_CATEGORY_NEXT = 0x10;
constexpr u32 TASK_ID = 0x28;
constexpr u32 CATEGORY_ITEM = 0x0B;
constexpr u32 CATEGORY_WEAPON = 0x0C;
constexpr u32 STAGE_OBJECT_MODULES = 0x60;
constexpr int MAX_TASKS_PER_CATEGORY = 256;

constexpr u32 ARRAY_ELEMENTS = 0x0C;
constexpr u32 HIT_PARTS = 0x30;
constexpr u32 HIT_GROUPS = 0x58;
constexpr u32 HIT_PART_SIZE = 0x68;
constexpr u32 HIT_SLOTS = 32;
constexpr u32 HIT_DATA = 0x08;
constexpr u32 HIT_GROUP_PART_COUNT = 0x06;
constexpr u32 HIT_GROUP_WHOLE = 0x1C;
constexpr u32 HIT_GROUP_GLOBAL = 0x20;
constexpr u32 HIT_STATUS_MAX = 3;
constexpr u32 SHAPE_CAPSULE = 1;

constexpr u32 ATTACK_PARTS = 0x30;
constexpr u32 ATTACK_PART_SIZE = 0x90;
constexpr u32 ATTACK_SLOTS = 16;
constexpr u32 ATTACK_DATA = 0x04;
constexpr u32 ATTACK_GROUP = 0x88;
constexpr u32 ATTACK_VECTOR = 0x14;
constexpr u32 ATTACK_MODULE_LR = 0x8C;
constexpr u32 ATTACK_STATUS_MAX = 2;
constexpr u32 ATTACK_GROUP_MAX = 16;

constexpr u32 CATCH_PARTS = 0x2C;
constexpr u32 CATCH_PART_SIZE = 0x5C;
constexpr u32 FIGHTER_CATCH_SLOTS = 2;
constexpr u32 OBJECT_CATCH_SLOTS = 5;

constexpr u32 GROUND_SHAPES = 0x28;
constexpr u32 GROUND_Z = 0x4C;
constexpr u32 GROUND_SHAPE_STATUS = 0x04;
constexpr u32 STATUS_CURRENT_SHAPE = 0x60;
constexpr u32 RHOMBUS_TOP = 0x0C;
constexpr u32 RHOMBUS_BOTTOM = 0x14;
constexpr u32 RHOMBUS_LEFT = 0x1C;
constexpr u32 RHOMBUS_RIGHT = 0x24;
constexpr float MAX_ECB_SPAN = 100.0f;

constexpr u32 MODEL_SCN_MDL = 0x0C;
constexpr u32 MODEL_EXTEND_NODES = 0x8C;
constexpr u32 SCN_MDL_RES_MDL = 0xE8;
constexpr u32 SCN_MDL_WORLD_MATRICES = 0xEC;
constexpr u32 MATRIX_SIZE = 0x30;
constexpr u32 RES_MDL_NODES = 0x14;
constexpr u32 DIC_COUNT = 0x04;
constexpr u32 DIC_ENTRIES = 0x08;
constexpr u32 DIC_ENTRY_SIZE = 0x10;
constexpr u32 DIC_ENTRY_DATA = 0x0C;
constexpr u32 NODE_INDEX = 0x0C;
constexpr u32 NODE_MATRIX_ID = 0x10;
constexpr u32 MAX_DIC_ENTRIES = 1024;
constexpr u32 MAX_NODE = 1024;
constexpr u32 EXTEND_NODE_BASE = 300;
constexpr u32 VARIABLE_NODE_BASE = 400;

constexpr u32 GAME_GLOBAL = 0x805A00E0;
constexpr u32 GLOBAL_MODE_MELEE = 0x08;
constexpr u32 MODE_MELEE_GAME_MODE = 0x08;
constexpr u32 GAME_MODE_TRAINING = 0x0D;
constexpr u32 MODE_MELEE_PLAYERS = 0x98;
constexpr u32 MODE_MELEE_PLAYER_SIZE = 0x5C;
constexpr u32 MODE_MELEE_PLAYER_STATE = 0x01;
constexpr u32 PLAYER_STATE_HUMAN = 0;

constexpr u32 CAMERA_MANAGER = 0x8059FFC0;
constexpr u32 CAMERA_VIEW = 0x00;
constexpr u32 CAMERA_FOV_Y = 0xD8;
constexpr u32 CAMERA_NEAR = 0xDC;
constexpr u32 CAMERA_FAR = 0xE0;
constexpr u32 CAMERA_ASPECT = 0xE4;
constexpr u32 CAMERA_PROJECTION = 0x100;
constexpr u32 PROJECTION_PERSPECTIVE = 1;

constexpr float MAX_HURT_RADIUS = 50.0f;
constexpr float MAX_HIT_RADIUS = 200.0f;
constexpr float MAX_COORDINATE = 10000.0f;
constexpr int LOG_EVERY = 300;

struct PreviousHit
{
  int frame = -1;
  Vec3 centre{};
};

using SlotHistory = std::array<PreviousHit, ATTACK_SLOTS>;

struct MoveCount
{
  bool known = false;
  u32 status = 0;
  u32 motion = 0;
  float motion_frame = 0;
  int count = 0;
  int seen = -1;
};

struct ObjectHistory
{
  int seen = -1;
  SlotHistory slots{};
};

struct ObjectCount
{
  u32 objects = 0;
  u32 hurt = 0;
  u32 grabs = 0;
  u32 hits = 0;
};

struct HurtSummary
{
  u32 part_count = 0;
  u32 whole = MISSING;
  u32 global = MISSING;
  std::string statuses;
};

std::atomic<bool> s_shown_here{false};
std::atomic<int> s_training_help{0};
constexpr int HELP_SHOWN = 1;
constexpr int HELP_BUTTON_SHIFT = 1;
constexpr int STEP_BUTTONS = 4;
constexpr u32 INTERFACE_MANAGER = 0x805A02D0;
constexpr u32 MANAGER_TRAINING = 0x78;
constexpr u32 TRAINING_HELP = 0x30;
constexpr u32 STEP_CODE = 0x806F2678;
constexpr u32 STEP_CODE_WORD = 0x2C050001;
constexpr u32 STEP_BUTTON = 0x806F2677;
std::mutex s_mutex;
std::optional<Snapshot> s_latest;
std::array<SlotHistory, PORTS> s_previous_hits;
std::array<std::array<MoveCount, 2>, PORTS> s_move_counts;
std::unordered_map<u32, ObjectHistory> s_object_hits;
int s_captures = 0;
int s_shown = 0;

u32 Word(const GuestMemory& m, u32 at)
{
  return at && m.Valid(at) && m.Valid(at + 3) ? m.Read32(at) : MISSING;
}

u32 Half(const GuestMemory& m, u32 at)
{
  return at && m.Valid(at) && m.Valid(at + 1) ? m.Read16(at) : MISSING;
}

u32 Ptr(const GuestMemory& m, u32 at)
{
  if (!at || at % 4)
    return 0;
  const u32 p = Word(m, at);
  return p != MISSING && p % 4 == 0 && p >= 0x80000000 && m.Valid(p) ? p : 0;
}

float Float(const GuestMemory& m, u32 at)
{
  return std::bit_cast<float>(Word(m, at));
}

Vec3 Vector(const GuestMemory& m, u32 at)
{
  return {Float(m, at), Float(m, at + 4), Float(m, at + 8)};
}

u32 SoraMeleeBss(const GuestMemory& m)
{
  u32 module = Ptr(m, OS_MODULE_LIST);
  for (int count = 0; module && count < 64; ++count)
  {
    if (Word(m, module) == SORA_MELEE)
    {
      if (Word(m, module + 0x0C) <= SORA_MELEE_BSS_SECTION)
        return 0;
      const u32 sections = Ptr(m, module + 0x10);
      const u32 bss = sections ? Word(m, sections + 8 * SORA_MELEE_BSS_SECTION) & ~1u : 0;
      return bss && m.Valid(bss) ? bss : 0;
    }
    module = Ptr(m, module + 4);
  }
  return 0;
}

u32 NodeId(const GuestMemory& m, u32 model, u32 bone)
{
  u32 node = bone >= VARIABLE_NODE_BASE ? bone - VARIABLE_NODE_BASE : bone;
  if (node >= EXTEND_NODE_BASE)
  {
    const u32 table = Ptr(m, model + MODEL_EXTEND_NODES);
    node = table ? Word(m, table + 4 * (node - EXTEND_NODE_BASE)) : MISSING;
  }
  return node;
}

u32 MatrixId(const GuestMemory& m, u32 scene_model, u32 node)
{
  const u32 res_mdl = Ptr(m, scene_model + SCN_MDL_RES_MDL);
  const u32 nodes_offset = res_mdl ? Word(m, res_mdl + RES_MDL_NODES) : MISSING;
  if (!res_mdl || nodes_offset == MISSING || nodes_offset == 0)
    return MISSING;
  const u32 dic = res_mdl + nodes_offset;
  const u32 count = std::min(Word(m, dic + DIC_COUNT), MAX_DIC_ENTRIES);
  for (u32 entry = 1; entry <= count; ++entry)
  {
    const u32 offset = Word(m, dic + DIC_ENTRIES + entry * DIC_ENTRY_SIZE + DIC_ENTRY_DATA);
    if (offset == MISSING || offset == 0)
      continue;
    if (Word(m, dic + offset + NODE_INDEX) == node)
      return Word(m, dic + offset + NODE_MATRIX_ID);
  }
  return MISSING;
}

std::optional<Matrix> NodeMatrix(const GuestMemory& m, u32 model, u32 bone)
{
  const u32 scene_model = model ? Ptr(m, model + MODEL_SCN_MDL) : 0;
  const u32 world = scene_model ? Ptr(m, scene_model + SCN_MDL_WORLD_MATRICES) : 0;
  const u32 node = NodeId(m, model, bone);
  if (!world || node >= MAX_NODE)
    return std::nullopt;
  const u32 matrix_id = MatrixId(m, scene_model, node);
  if (matrix_id >= MAX_NODE || !m.Valid(world + (matrix_id + 1) * MATRIX_SIZE - 1))
    return std::nullopt;
  Matrix matrix{};
  for (u32 i = 0; i < matrix.size(); ++i)
    matrix[i] = Float(m, world + matrix_id * MATRIX_SIZE + 4 * i);
  return matrix;
}

Vec3 Transform(const Matrix& matrix, const Vec3& point)
{
  Vec3 out{};
  for (std::size_t row = 0; row < 3; ++row)
  {
    out[row] = matrix[row * 4] * point[0] + matrix[row * 4 + 1] * point[1] +
               matrix[row * 4 + 2] * point[2] + matrix[row * 4 + 3];
  }
  return out;
}

Vec3 RotateOnly(const Matrix& matrix, const Vec3& point)
{
  Vec3 lengths{};
  for (std::size_t column = 0; column < 3; ++column)
  {
    const float length = std::sqrt(matrix[column] * matrix[column] +
                                   matrix[4 + column] * matrix[4 + column] +
                                   matrix[8 + column] * matrix[8 + column]);
    lengths[column] = length > 0.0f ? length : 1.0f;
  }
  Vec3 out{};
  for (std::size_t row = 0; row < 3; ++row)
  {
    float sum = matrix[row * 4 + 3];
    for (std::size_t column = 0; column < 3; ++column)
      sum += matrix[row * 4 + column] / lengths[column] * point[column];
    out[row] = sum;
  }
  return out;
}

bool Sane(const Vec3& point)
{
  return std::ranges::all_of(point, [](float value) {
    return std::isfinite(value) && std::abs(value) < MAX_COORDINATE;
  });
}

HurtSummary AddHurtboxes(const GuestMemory& m, u32 hit_module, u32 model, int port,
                         std::vector<Capsule>* capsules)
{
  HurtSummary summary;
  summary.part_count = HIT_SLOTS;
  u32 group_status = 0;
  if (const u32 groups = Ptr(m, hit_module + HIT_GROUPS))
  {
    const u32 group = groups + ARRAY_ELEMENTS;
    const u32 count = Half(m, group + HIT_GROUP_PART_COUNT);
    if (count >= 1 && count <= HIT_SLOTS)
      summary.part_count = count;
    summary.whole = Word(m, group + HIT_GROUP_WHOLE);
    summary.global = Word(m, group + HIT_GROUP_GLOBAL);
    if (summary.whole <= HIT_STATUS_MAX)
      group_status = std::max(group_status, summary.whole);
    if (summary.global <= HIT_STATUS_MAX)
      group_status = std::max(group_status, summary.global);
  }
  const u32 parts = Ptr(m, hit_module + HIT_PARTS);
  if (!parts)
    return summary;
  for (u32 slot = 0; slot < summary.part_count; ++slot)
  {
    const u32 part = parts + ARRAY_ELEMENTS + slot * HIT_PART_SIZE;
    const u32 data = part + HIT_DATA;
    const u32 status = Word(m, part);
    const float radius = Float(m, data + 0x18);
    summary.statuses += status <= HIT_STATUS_MAX ? static_cast<char>('0' + status) : 'x';
    if (status > HIT_STATUS_MAX || !(radius > 0.0f && radius < MAX_HURT_RADIUS))
      continue;
    const u32 bits = Word(m, data + 0x1C) >> 16;
    const std::optional<Matrix> matrix = NodeMatrix(m, model, bits >> 7);
    if (!matrix)
      continue;
    const Vec3 start = Transform(*matrix, Vector(m, data));
    const Vec3 end = (bits & 1) == SHAPE_CAPSULE ? Transform(*matrix, Vector(m, data + 0x0C)) :
                                                   start;
    if (!Sane(start) || !Sane(end))
      continue;
    capsules->push_back({start, end, radius, port, Shape::Hurt, std::max(status, group_status)});
  }
  return summary;
}

bool AttackSlotLooksValid(const GuestMemory& m, u32 part)
{
  const u32 status = Word(m, part);
  const float size = Float(m, part + ATTACK_DATA + 0x10);
  return status != 0 && status <= ATTACK_STATUS_MAX &&
         Word(m, part + ATTACK_GROUP) < ATTACK_GROUP_MAX && size > 0.0f &&
         size < MAX_HIT_RADIUS;
}

u32 AddHitboxes(const GuestMemory& m, u32 attack_module, u32 model, int port, int frame,
                SlotHistory& previous, int group, std::vector<Capsule>* capsules)
{
  const float facing = Float(m, attack_module + ATTACK_MODULE_LR) < 0.0f ? -1.0f : 1.0f;
  const u32 parts = Ptr(m, attack_module + ATTACK_PARTS);
  u32 added = 0;
  for (u32 slot = 0; slot < ATTACK_SLOTS; ++slot)
  {
    PreviousHit& last = previous[slot];
    const u32 part = parts ? parts + ARRAY_ELEMENTS + slot * ATTACK_PART_SIZE : 0;
    if (!part || !AttackSlotLooksValid(m, part))
    {
      last.frame = -1;
      continue;
    }
    const u32 data = part + ATTACK_DATA;
    const std::optional<Matrix> matrix = NodeMatrix(m, model, Word(m, data + 0x30) >> 23);
    const Vec3 centre = matrix ? RotateOnly(*matrix, Vector(m, data + 0x04)) : Vec3{};
    if (!matrix || !Sane(centre))
    {
      last.frame = -1;
      continue;
    }
    const Vec3 start = last.frame == frame - 1 ? last.centre : centre;
    last = {frame, centre};
    capsules->push_back({start, centre, Float(m, data + 0x10), port, Shape::Hit, Word(m, part)});
    capsules->back().angle = static_cast<int>(Word(m, data + ATTACK_VECTOR));
    capsules->back().facing = facing;
    capsules->back().group = group;
    ++added;
  }
  return added;
}

float AddEcb(const GuestMemory& m, u32 list, int port, float body_z, std::vector<Ecb>* ecbs)
{
  const u32 ground = Ptr(m, list + LIST_GROUND);
  const u32 shapes = ground ? Ptr(m, ground + GROUND_SHAPES) : 0;
  const u32 status = shapes ? Ptr(m, shapes + ARRAY_ELEMENTS + GROUND_SHAPE_STATUS) : 0;
  const u32 rhombus = status ? Ptr(m, status + STATUS_CURRENT_SHAPE) : 0;
  if (!rhombus)
    return std::numeric_limits<float>::quiet_NaN();
  const auto corner = [&m, rhombus, body_z](u32 offset) {
    return Vec3{Float(m, rhombus + offset), Float(m, rhombus + offset + 4), body_z};
  };
  Ecb ecb;
  ecb.port = port;
  ecb.corners = {corner(RHOMBUS_TOP), corner(RHOMBUS_RIGHT), corner(RHOMBUS_BOTTOM),
                 corner(RHOMBUS_LEFT)};
  const bool sane = std::ranges::all_of(ecb.corners, Sane) &&
                    std::abs(ecb.corners[0][1] - ecb.corners[2][1]) < MAX_ECB_SPAN &&
                    std::abs(ecb.corners[1][0] - ecb.corners[3][0]) < MAX_ECB_SPAN;
  if (sane)
    ecbs->push_back(ecb);
  return Float(m, ground + GROUND_Z);
}

u32 AddGrabboxes(const GuestMemory& m, u32 catch_module, u32 model, int port, u32 slots,
                 std::vector<Capsule>* capsules)
{
  const u32 parts = Ptr(m, catch_module + CATCH_PARTS);
  if (!parts)
    return 0;
  u32 added = 0;
  for (u32 slot = 0; slot < slots; ++slot)
  {
    const u32 part = parts + ARRAY_ELEMENTS + slot * CATCH_PART_SIZE;
    const float size = Float(m, part + 0x10);
    const u32 status = Word(m, part);
    if (status == 0 || status == MISSING || !(size > 0.0f && size < MAX_HIT_RADIUS))
      continue;
    const std::optional<Matrix> matrix = NodeMatrix(m, model, Word(m, part + 0x14) >> 23);
    if (!matrix)
      continue;
    const Vec3 centre = RotateOnly(*matrix, Vector(m, part + 0x04));
    if (!Sane(centre))
      continue;
    capsules->push_back({centre, centre, size, port, Shape::Grab, status});
    ++added;
  }
  return added;
}

ObjectCount AddObjects(const GuestMemory& m, u32 category, int frame,
                       std::vector<Capsule>* capsules)
{
  ObjectCount count;
  const u32 scheduler = Ptr(m, TASK_SCHEDULER);
  u32 task = scheduler ? Ptr(m, scheduler + SCHEDULER_CATEGORY_LISTS + 4 * category) : 0;
  for (int walked = 0; task && walked < MAX_TASKS_PER_CATEGORY; ++walked)
  {
    const u32 accesser = Ptr(m, task + STAGE_OBJECT_MODULES);
    const u32 list = accesser ? Ptr(m, accesser + MODULES_LIST) : 0;
    const u32 model = list ? Ptr(m, list + LIST_MODEL) : 0;
    if (model)
    {
      ++count.objects;
      const std::size_t before = capsules->size();
      if (const u32 hit = Ptr(m, list + LIST_HIT))
        AddHurtboxes(m, hit, model, -1, capsules);
      count.hurt += static_cast<u32>(capsules->size() - before);
      if (const u32 grab = Ptr(m, list + LIST_CATCH))
        count.grabs += AddGrabboxes(m, grab, model, -1, OBJECT_CATCH_SLOTS, capsules);
      if (const u32 attack = Ptr(m, list + LIST_ATTACK))
      {
        ObjectHistory& history = s_object_hits[Word(m, task + TASK_ID)];
        history.seen = frame;
        count.hits += AddHitboxes(m, attack, model, -1, frame, history.slots,
                                  OBJECT_GROUP_BASE + static_cast<int>(Word(m, task + TASK_ID)),
                                  capsules);
      }
    }
    task = Ptr(m, task + TASK_CATEGORY_NEXT);
  }
  return count;
}

u32 GameMode(const GuestMemory& m)
{
  const u32 global = Ptr(m, GAME_GLOBAL);
  const u32 melee = global ? Ptr(m, global + GLOBAL_MODE_MELEE) : 0;
  if (!melee || !m.Valid(melee + MODE_MELEE_GAME_MODE))
    return MISSING;
  return (m.Read8(melee + MODE_MELEE_GAME_MODE) >> 2) & 0x3F;
}

bool ReplayPlay()
{
  static const bool s_replay = !std::string(std::getenv("ORCA_REPLAY_PLAY") ?
                                                std::getenv("ORCA_REPLAY_PLAY") :
                                                "")
                                    .empty();
  return s_replay;
}

bool MoveFramesShown()
{
  static const bool s_shown_switch = [] {
    const char* const value = std::getenv("ORCA_MOVE_FRAMES");
    return value && std::string_view(value) == "1";
  }();
  return s_shown_switch;
}

bool ShownHere(const GuestMemory& m)
{
  if (!Orca::SessionActive() || (ReplayPlay() && !Online::Watching()))
    return true;
  return GameMode(m) == GAME_MODE_TRAINING;
}

bool ReadCamera(const GuestMemory& m, Camera* camera)
{
  const u32 manager = Ptr(m, CAMERA_MANAGER);
  if (!manager || !m.Valid(manager + CAMERA_PROJECTION + 3))
    return false;
  for (u32 i = 0; i < camera->view.size(); ++i)
    camera->view[i] = Float(m, manager + CAMERA_VIEW + 4 * i);
  camera->fov_y = Float(m, manager + CAMERA_FOV_Y);
  camera->near_z = Float(m, manager + CAMERA_NEAR);
  camera->far_z = Float(m, manager + CAMERA_FAR);
  camera->aspect = Float(m, manager + CAMERA_ASPECT);
  camera->projection = Word(m, manager + CAMERA_PROJECTION);
  return camera->projection == PROJECTION_PERSPECTIVE && camera->fov_y > 0.0f &&
         camera->aspect > 0.0f;
}
}

bool TestSwitch()
{
  static const bool s_enabled = [] {
    const char* value = std::getenv("ORCA_TEST_HITBOXES");
    return value && std::string(value) == "1";
  }();
  return s_enabled;
}

bool Tournament()
{
  return Online::TournamentBestOf() != 0;
}

bool ShowHits()
{
  return TestSwitch() || (!Tournament() && Online::ShowHitboxes());
}

bool ShowHurts()
{
  return TestSwitch() || (!Tournament() && Online::ShowHurtboxes());
}

bool ShowEcb()
{
  return TestSwitch() || (!Tournament() && Online::ShowEcb());
}

bool ShowAngles()
{
  return ShowHits() && !Tournament() && Online::ShowHitboxAngles();
}

bool Enabled()
{
  return ShowHits() || ShowHurts() || ShowEcb();
}

namespace
{
constexpr u32 PAD_SYSTEM = 0x805A0040;
constexpr u32 PAD_GAME_HELD = 0x448;
constexpr u32 PAD_STRIDE = 0x40;
constexpr u32 PAD_DPAD = 0xF;
constexpr u32 DPAD_LEFT = 0x1;
constexpr u32 DPAD_DOWN = 0x4;
constexpr u32 DPAD_UP = 0x8;
constexpr u32 IF_MNGR = 0x805A02D0;
constexpr u32 IF_MNGR_TRAINING = 0x78;
constexpr u32 TRAINING_MENU_STEP = 0xDC;

std::array<u32, PORTS> s_dpad_before{};
void (*s_toggle_output)(const std::string& line) = nullptr;

bool PadTogglesHere(const GuestMemory& m)
{
  if (Tournament() || (ReplayPlay() && !Online::Watching()) || GameMode(m) != GAME_MODE_TRAINING)
    return false;
  const u32 manager = Ptr(m, IF_MNGR);
  const u32 training = manager ? Ptr(m, manager + IF_MNGR_TRAINING) : 0;
  return training && Word(m, training + TRAINING_MENU_STEP) == 0;
}

bool LocalPort(int port)
{
  if (!Orca::SessionActive())
    return true;
  for (int seat = 0; seat < PORTS; ++seat)
  {
    if (Online::SeatPort(seat) == port)
      return Online::LocalIndex(seat) >= 0;
  }
  return false;
}

void FlipShape(std::string_view name, bool tell, int port)
{
  if (!Orca::SessionActive())
  {
    const Config::Info<bool>* const setting =
        name == "hitboxes"  ? &Config::NETPLAY_SUBSPACE_SHOW_HITBOXES :
        name == "hurtboxes" ? &Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES :
        name == "angles"    ? &Config::NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES :
                              &Config::NETPLAY_SUBSPACE_SHOW_ECB;
    ::Core::QueueHostJob(
        [setting](::Core::System&) { Config::SetBaseOrCurrent(*setting, !Config::Get(*setting)); });
    return;
  }
  const std::optional<bool> on = Online::ToggleTrainingShape(name);
  if (on)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Training: P{}'s D-pad turned {} {} at tick {}", port + 1, name,
                   *on ? "on" : "off",
                   ::Core::System::GetInstance().GetCoreTiming().GetTicks());
  }
  if (on && tell && s_toggle_output)
    s_toggle_output("orca training-pad " + std::string(name) + (*on ? " 1" : " 0"));
}

bool HumanPort(const GuestMemory& m, int port)
{
  const u32 global = Ptr(m, GAME_GLOBAL);
  const u32 melee = global ? Ptr(m, global + GLOBAL_MODE_MELEE) : 0;
  const u32 state = melee + MODE_MELEE_PLAYERS + static_cast<u32>(port) * MODE_MELEE_PLAYER_SIZE +
                    MODE_MELEE_PLAYER_STATE;
  return melee && m.Valid(state) && m.Read8(state) == PLAYER_STATE_HUMAN;
}

void NoteTrainingOwner(const GuestMemory& m)
{
  static int s_told = -1;
  bool owner = false;
  if (Orca::SessionActive() && !ReplayPlay() && !Online::Watching() &&
      GameMode(m) == GAME_MODE_TRAINING)
  {
    for (int port = 0; port < PORTS; ++port)
      owner = owner || (HumanPort(m, port) && LocalPort(port));
  }
  if (static_cast<int>(owner) == s_told || !s_toggle_output)
    return;
  s_told = owner ? 1 : 0;
  s_toggle_output(std::string("orca training-owner ") + (owner ? "1" : "0"));
}

void ResetShapesOnTrainingStart(const GuestMemory& m)
{
  static bool s_was_training = false;
  const bool training = Orca::SessionActive() && (!ReplayPlay() || Online::Watching()) &&
                        GameMode(m) == GAME_MODE_TRAINING;
  if (training && !s_was_training)
  {
    for (const char* shape : {"hitboxes", "hurtboxes", "ecb", "angles"})
      Online::SetTrainingShape(shape, false);
    NOTICE_LOG_FMT(ROLLBACK, "Training: shapes start off for every player");
  }
  s_was_training = training;
}

void ReadPadToggles(const GuestMemory& m)
{
  const u32 pads = Ptr(m, PAD_SYSTEM);
  const bool here = pads && PadTogglesHere(m);
  for (int port = 0; port < PORTS; ++port)
  {
    const u32 word = pads ? Word(m, pads + PAD_GAME_HELD + port * PAD_STRIDE) : MISSING;
    const u32 held = word == MISSING ? 0 : word & PAD_DPAD;
    const u32 pressed = held & ~s_dpad_before[port];
    s_dpad_before[port] = held;
    if (!here || !pressed || (Orca::SessionActive() ? !HumanPort(m, port) : !LocalPort(port)))
      continue;
    const bool tell = LocalPort(port) && !Online::Watching();
    if (pressed & DPAD_UP)
    {
      const bool hits = Online::ShowHitboxes();
      const bool angles = Online::ShowHitboxAngles();
      if (!hits || angles)
        FlipShape("hitboxes", tell, port);
      if (hits || angles)
        FlipShape("angles", tell, port);
    }
    if (pressed & DPAD_DOWN)
      FlipShape("hurtboxes", tell, port);
    if (pressed & DPAD_LEFT)
      FlipShape("ecb", tell, port);
  }
}
}

namespace
{
constexpr int HELP_AFTER_FRAMES = 60;
constexpr int STOPPED_FRAMES_TO_FORGET = 30;
int s_started_frames = 0;
int s_stopped_frames = 0;

int ReadTrainingHelp(const GuestMemory& m)
{
  if (GameMode(m) != GAME_MODE_TRAINING)
  {
    s_started_frames = 0;
    s_stopped_frames = 0;
    return 0;
  }
  const u32 bss = SoraMeleeBss(m);
  const u32 fighters = bss ? Ptr(m, bss + FT_MANAGER) : 0;
  const bool started = fighters && m.Valid(fighters + FT_GAME_PROGRESS) &&
                       (m.Read8(fighters + FT_GAME_PROGRESS) & FT_GAME_STARTED) != 0;
  if (!started)
  {
    if (s_stopped_frames == 0 && s_started_frames > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Training: the game-started bit went off (fighter manager {:08x}, "
                               "byte {:02x})",
                     fighters, fighters && m.Valid(fighters + FT_GAME_PROGRESS) ?
                                   m.Read8(fighters + FT_GAME_PROGRESS) : 0);
    }
    if (s_stopped_frames < STOPPED_FRAMES_TO_FORGET)
      ++s_stopped_frames;
    if (s_stopped_frames >= STOPPED_FRAMES_TO_FORGET)
      s_started_frames = 0;
  }
  else
  {
    s_stopped_frames = 0;
  }
  if (started && s_started_frames < HELP_AFTER_FRAMES)
  {
    if (s_started_frames == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Training: game started, help in {} frames", HELP_AFTER_FRAMES);
    }
    ++s_started_frames;
  }
  const u32 entry_manager = bss ? Ptr(m, bss + FT_ENTRY_MANAGER) : 0;
  const u32 interfaces = Ptr(m, INTERFACE_MANAGER);
  const u32 training = interfaces ? Ptr(m, interfaces + MANAGER_TRAINING) : 0;
  if (!entry_manager || !Ptr(m, entry_manager) || !training || !m.Valid(training + TRAINING_HELP) ||
      m.Read8(training + TRAINING_HELP) == 0)
  {
    return 0;
  }
  if (s_started_frames < HELP_AFTER_FRAMES)
    return 0;
  const int button =
      Word(m, STEP_CODE) == STEP_CODE_WORD ? m.Read8(STEP_BUTTON) & (STEP_BUTTONS - 1) : 0;
  return HELP_SHOWN | (button << HELP_BUTTON_SHIFT);
}
}

namespace
{
int CountMove(const GuestMemory& m, u32 list, MoveCount& move, int capture)
{
  const u32 status_module = Ptr(m, list + LIST_STATUS);
  const u32 motion_module = Ptr(m, list + LIST_MOTION);
  const u32 stop_module = Ptr(m, list + LIST_STOP);
  const u32 status = status_module ? Word(m, status_module + STATUS_KIND) : MISSING;
  if (!motion_module || status >= STATUS_KIND_LIMIT)
  {
    move = {};
    return 0;
  }
  const u32 motion = Word(m, motion_module + MOTION_KIND);
  const float motion_frame = Float(m, motion_module + MOTION_FRAME);
  const bool stopped = stop_module && m.Valid(stop_module + STOP_FLAGS) &&
                       (m.Read8(stop_module + STOP_FLAGS) & STOP_STOPPED) != 0;
  if (!move.known || move.seen != capture - 1)
    move.count = 0;
  else if (status != move.status || motion != move.motion ||
           motion_frame + MOTION_RESTART_SLACK < move.motion_frame)
    move.count = 1;
  else if (move.count > 0 && !stopped)
    ++move.count;
  move.known = true;
  move.status = status;
  move.motion = motion;
  move.motion_frame = motion_frame;
  move.seen = capture;
  return move.count;
}

u32 PartnerList(const GuestMemory& m, u32 entry)
{
  if (Word(m, entry + ENTRY_CHARACTER) != CHARACTER_ICE_CLIMBERS)
    return 0;
  const u32 partner = Ptr(m, entry + ENTRY_PARTNER);
  if (!partner || !m.Valid(partner + FIGHTER_ACTIVE) || m.Read8(partner + FIGHTER_ACTIVE) == 0)
    return 0;
  const u32 modules = Ptr(m, partner + FIGHTER_MODULES);
  const u32 list = modules ? Ptr(m, modules + MODULES_LIST) : 0;
  const u32 status_module = list ? Ptr(m, list + LIST_STATUS) : 0;
  if (!status_module || Word(m, status_module + STATUS_KIND) == STATUS_DEAD)
    return 0;
  return list;
}

constexpr u32 APPLICATION = 0x8059FFAC;
constexpr u32 APP_PAUSE_WORD = 0xEC;
constexpr u32 APP_FLAGS = 0xED;
constexpr u32 APP_STEP_RATE = 0xF8;
constexpr u32 APP_STEP_ACCUMULATOR = 0xFC;
constexpr u32 PAD_READ_FLAG = 0x8059C4AC;
constexpr u32 FILE_IO_MANAGER = 0x8059FFF4;
constexpr u32 FILE_IO_FLAGS = 0x98;
constexpr u32 FILE_IO_QUEUE_A = 0x08;
constexpr u32 FILE_IO_QUEUE_B = 0x0C;
constexpr u32 FILE_IO_QUEUE_LIST = 0x18;
constexpr u32 SOUND_SYSTEM = 0x805A01D0;
constexpr u32 SOUND_LOADER = 0xB98;
constexpr u32 SOUND_LOADER_QUEUED = 0xCC8;
constexpr u32 SOUND_LOADER_LOADING = 0xCCC;
constexpr u32 TRAINING_SPEED = 0x18;
constexpr u32 STEP_DATA = 0x806F2674;
constexpr int STALL_REPORT_FRAMES = 180;
constexpr int STALL_REPEAT_FRAMES = 600;
constexpr std::array<u32, STEP_BUTTONS> STEP_BUTTON_BITS{0x40, 0x20, 0x400, 0x800};

struct StallWatch
{
  u64 fingerprint = 0;
  u64 last_ticks = 0;
  int frames = 0;
  int presses = 0;
  int reports = 0;
};
StallWatch s_stall;

u32 ByteAt(const GuestMemory& m, u32 at)
{
  return at && m.Valid(at) ? m.Read8(at) : MISSING;
}

u32 IoQueued(const GuestMemory& m, u32 manager, u32 offset)
{
  const u32 queue = manager ? Ptr(m, manager + offset) : 0;
  const u32 list = queue ? Ptr(m, queue + FILE_IO_QUEUE_LIST) : 0;
  const u32 head = list ? Word(m, list) : MISSING;
  return head == MISSING ? MISSING : head & 0xFFFF;
}

u64 FightersFingerprint(const GuestMemory& m, std::string* text)
{
  const u32 bss = SoraMeleeBss(m);
  const u32 manager = bss ? Ptr(m, bss + FT_ENTRY_MANAGER) : 0;
  const u32 entries = manager ? Ptr(m, manager) : 0;
  if (!entries)
    return 0;
  u64 print = 1469598103934665603ULL;
  const auto mix = [&print](u32 value) { print = (print ^ value) * 1099511628211ULL; };
  const u32 count = std::min(Word(m, manager + 4), MAX_ENTRIES);
  for (u32 k = 0; k < count; ++k)
  {
    const u32 entry = entries + k * ENTRY_SIZE;
    const u32 port = Word(m, entry + ENTRY_PLAYER_NO);
    if (Word(m, entry + ENTRY_ID) == MISSING || port >= PORTS || !m.Valid(entry + ENTRY_ACTIVE))
      continue;
    const u32 active = m.Read8(entry + ENTRY_ACTIVE);
    const u32 fighter = active < 4 ? Ptr(m, entry + ENTRY_INSTANCES + 8 * active + 4) : 0;
    const u32 modules = fighter ? Ptr(m, fighter + FIGHTER_MODULES) : 0;
    const u32 list = modules ? Ptr(m, modules + MODULES_LIST) : 0;
    if (!list)
      continue;
    const u32 status_module = Ptr(m, list + LIST_STATUS);
    const u32 motion_module = Ptr(m, list + LIST_MOTION);
    const u32 stop_module = Ptr(m, list + LIST_STOP);
    const u32 status = status_module ? Word(m, status_module + STATUS_KIND) : MISSING;
    const u32 motion = motion_module ? Word(m, motion_module + MOTION_KIND) : MISSING;
    const u32 frame_bits = motion_module ? Word(m, motion_module + MOTION_FRAME) : MISSING;
    const u32 stop = stop_module ? ByteAt(m, stop_module + STOP_FLAGS) : MISSING;
    mix(port);
    mix(status);
    mix(motion);
    mix(frame_bits);
    mix(stop);
    *text += fmt::format(" P{} status {:#x} motion {:#x} frame {:.2f} stop {:02x};", port + 1,
                         status, motion, std::bit_cast<float>(frame_bits), stop);
  }
  return print;
}

void ReportStall(const GuestMemory& m, u32 training, const std::string& fighters)
{
  const u32 app = Ptr(m, APPLICATION);
  const u32 io = Ptr(m, FILE_IO_MANAGER);
  const u32 sound = Ptr(m, SOUND_SYSTEM);
  const u32 loader = sound ? Ptr(m, sound + SOUND_LOADER) : 0;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Training: the fight has not moved for {} frames (frame advance button held on "
                 "{} of them): speed {} menu {}; frame advance data {:08x}; game pause word "
                 "{:08x} flags {:02x} step rate {} accumulator {:08x}; pad read flag {:02x}; file "
                 "loads: flags {:02x} queued {} and {}; sound loads queued {} loading {};{}",
                 s_stall.frames, s_stall.presses, Word(m, training + TRAINING_SPEED),
                 Word(m, training + TRAINING_MENU_STEP), Word(m, STEP_DATA),
                 app ? Word(m, app + APP_PAUSE_WORD) : MISSING,
                 app ? ByteAt(m, app + APP_FLAGS) : MISSING,
                 app ? Half(m, app + APP_STEP_RATE) : MISSING,
                 app ? Word(m, app + APP_STEP_ACCUMULATOR) : MISSING, ByteAt(m, PAD_READ_FLAG),
                 io ? ByteAt(m, io + FILE_IO_FLAGS) : MISSING, IoQueued(m, io, FILE_IO_QUEUE_A),
                 IoQueued(m, io, FILE_IO_QUEUE_B),
                 loader ? Word(m, loader + SOUND_LOADER_QUEUED) : MISSING,
                 loader ? Word(m, loader + SOUND_LOADER_LOADING) : MISSING, fighters);
}

void WatchTrainingProgress(const GuestMemory& m)
{
  const u64 ticks = Core::System::GetInstance().GetCoreTiming().GetTicks();
  if (ticks == s_stall.last_ticks)
    return;
  s_stall.last_ticks = ticks;
  const u32 interfaces = Ptr(m, INTERFACE_MANAGER);
  const u32 training = interfaces ? Ptr(m, interfaces + MANAGER_TRAINING) : 0;
  if (GameMode(m) != GAME_MODE_TRAINING || !training || s_started_frames == 0 ||
      s_stopped_frames != 0 || Word(m, STEP_CODE) != STEP_CODE_WORD)
  {
    s_stall = {};
    s_stall.last_ticks = ticks;
    return;
  }
  std::string fighters;
  const u64 print = FightersFingerprint(m, &fighters);
  if (print != s_stall.fingerprint)
  {
    if (s_stall.reports > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Training: the fight moves again after {} frames", s_stall.frames);
    }
    s_stall.fingerprint = print;
    s_stall.frames = 0;
    s_stall.presses = 0;
    s_stall.reports = 0;
    return;
  }
  ++s_stall.frames;
  const u32 pads = Ptr(m, PAD_SYSTEM);
  const u32 button = STEP_BUTTON_BITS[m.Read8(STEP_BUTTON) & (STEP_BUTTONS - 1)];
  bool held = false;
  for (int port = 0; port < PORTS && pads; ++port)
  {
    const u32 word = Word(m, pads + PAD_GAME_HELD + port * PAD_STRIDE);
    held = held || (HumanPort(m, port) && word != MISSING && (word & button) != 0);
  }
  s_stall.presses += held ? 1 : 0;
  const bool idle = Word(m, training + TRAINING_SPEED) == 0 && s_stall.presses == 0;
  const bool due = s_stall.frames == STALL_REPORT_FRAMES ||
                   (s_stall.frames > STALL_REPORT_FRAMES &&
                    (s_stall.frames - STALL_REPORT_FRAMES) % STALL_REPEAT_FRAMES == 0);
  if (!due || idle)
    return;
  ++s_stall.reports;
  ReportStall(m, training, fighters);
}
}

TrainingHelp TrainingHelpNow()
{
  const int state = s_training_help.load(std::memory_order_relaxed);
  return {(state & HELP_SHOWN) != 0, (state >> HELP_BUTTON_SHIFT) & (STEP_BUTTONS - 1)};
}

void SetToggleOutput(void (*output)(const std::string& line))
{
  s_toggle_output = output;
}

void Capture(const UX::GuestMemory& m, bool shown)
{
  if (shown)
  {
    s_shown_here.store(ShownHere(m), std::memory_order_relaxed);
    s_training_help.store(ReadTrainingHelp(m), std::memory_order_relaxed);
    NoteTrainingOwner(m);
    ResetShapesOnTrainingStart(m);
    ReadPadToggles(m);
    WatchTrainingProgress(m);
  }
  if (!Enabled())
    return;
  const int frame = ++s_captures;
  Snapshot snapshot;
  snapshot.frame = frame;
  const u32 bss = SoraMeleeBss(m);
  const u32 manager = bss ? Ptr(m, bss + FT_ENTRY_MANAGER) : 0;
  const u32 entries = manager ? Ptr(m, manager) : 0;
  if (!entries || !ShownHere(m) || !ReadCamera(m, &snapshot.camera))
  {
    if (shown)
    {
      std::lock_guard lock(s_mutex);
      s_latest.reset();
    }
    return;
  }
  const bool log = shown && ++s_shown % LOG_EVERY == 0;
  const bool count_moves = MoveFramesShown() && shown && ShowHits() && !ReplayPlay();
  std::string line;
  const u32 count = std::min(Word(m, manager + 4), MAX_ENTRIES);
  for (u32 k = 0; k < count; ++k)
  {
    const u32 entry = entries + k * ENTRY_SIZE;
    const u32 port = Word(m, entry + ENTRY_PLAYER_NO);
    if (Word(m, entry + ENTRY_ID) == MISSING || port >= PORTS || !m.Valid(entry + ENTRY_ACTIVE))
      continue;
    const u32 active = m.Read8(entry + ENTRY_ACTIVE);
    const u32 fighter = active < 4 ? Ptr(m, entry + ENTRY_INSTANCES + 8 * active + 4) : 0;
    const u32 modules = fighter ? Ptr(m, fighter + FIGHTER_MODULES) : 0;
    const u32 list = modules ? Ptr(m, modules + MODULES_LIST) : 0;
    const u32 model = list ? Ptr(m, list + LIST_MODEL) : 0;
    if (!model)
      continue;
    const int player = static_cast<int>(port);
    const std::size_t hurts_before = snapshot.capsules.size();
    HurtSummary hurt;
    if (const u32 hit = Ptr(m, list + LIST_HIT))
      hurt = AddHurtboxes(m, hit, model, player, &snapshot.capsules);
    float body_z = 0.0f;
    if (snapshot.capsules.size() > hurts_before)
    {
      for (std::size_t i = hurts_before; i < snapshot.capsules.size(); ++i)
        body_z += snapshot.capsules[i].start[2] + snapshot.capsules[i].end[2];
      body_z /= 2.0f * static_cast<float>(snapshot.capsules.size() - hurts_before);
    }
    const std::size_t ecbs_before = snapshot.ecbs.size();
    const float ground_z = AddEcb(m, list, player, body_z, &snapshot.ecbs);
    u32 grabs = 0;
    if (const u32 grab = Ptr(m, list + LIST_CATCH))
      grabs = AddGrabboxes(m, grab, model, player, FIGHTER_CATCH_SLOTS, &snapshot.capsules);
    u32 hits = 0;
    if (const u32 attack = Ptr(m, list + LIST_ATTACK))
      hits = AddHitboxes(m, attack, model, player, frame, s_previous_hits[port],
                         static_cast<int>(k), &snapshot.capsules);
    if (count_moves && snapshot.ecbs.size() > ecbs_before)
    {
      const Vec3 anchor = snapshot.ecbs.back().corners[2];
      const int lead_frame = CountMove(m, list, s_move_counts[port][0], s_shown);
      if (lead_frame > 0)
        snapshot.move_frames.push_back({anchor, 0, lead_frame});
      const u32 partner = PartnerList(m, entry);
      const int partner_frame =
          partner ? CountMove(m, partner, s_move_counts[port][1], s_shown) : 0;
      if (partner_frame > 0)
        snapshot.move_frames.push_back({anchor, 1, partner_frame});
    }
    if (log)
    {
      line += fmt::format(" P{} hurt parts {} whole {:#x} global {:#x} status {} grabs {} hits {} "
                          "ecb {} ground z {:.3f} body z {:.3f};",
                          player + 1, hurt.part_count, hurt.whole, hurt.global, hurt.statuses,
                          grabs, hits, snapshot.ecbs.size() - ecbs_before, ground_z, body_z);
    }
  }
  const ObjectCount items = AddObjects(m, CATEGORY_ITEM, frame, &snapshot.capsules);
  const ObjectCount weapons = AddObjects(m, CATEGORY_WEAPON, frame, &snapshot.capsules);
  std::erase_if(s_object_hits, [frame](const auto& entry) { return entry.second.seen != frame; });
  if (log)
  {
    line += fmt::format(" items {} hurt {} grabs {} hits {}; weapons {} hurt {} grabs {} hits {};",
                        items.objects, items.hurt, items.grabs, items.hits, weapons.objects,
                        weapons.hurt, weapons.grabs, weapons.hits);
    NOTICE_LOG_FMT(ROLLBACK, "Hitbox view: shown frame {} of {} captured, shapes {}{}", s_shown,
                   frame, snapshot.capsules.size(), line);
  }
  if (!shown)
    return;
  std::lock_guard lock(s_mutex);
  s_latest = std::move(snapshot);
}

void Refresh(const UX::GuestMemory& m)
{
  if (!Enabled())
    return;
  const std::array<SlotHistory, PORTS> hits = s_previous_hits;
  const std::array<std::array<MoveCount, 2>, PORTS> move_counts = s_move_counts;
  const std::unordered_map<u32, ObjectHistory> object_hits = s_object_hits;
  const int captures = s_captures;
  const int shown = s_shown;
  Capture(m, true);
  s_previous_hits = hits;
  s_move_counts = move_counts;
  s_object_hits = object_hits;
  s_captures = captures;
  s_shown = shown;
}

void Reset()
{
  {
    std::lock_guard lock(s_mutex);
    s_latest.reset();
  }
  s_previous_hits = {};
  s_move_counts = {};
  s_object_hits.clear();
}

bool InTraining(const UX::GuestMemory& memory)
{
  return GameMode(memory) == GAME_MODE_TRAINING;
}

bool ShownHereNow()
{
  return s_shown_here.load(std::memory_order_relaxed);
}

std::optional<Snapshot> Latest()
{
  std::lock_guard lock(s_mutex);
  return s_latest;
}

std::optional<Circle> ProjectSphere(const Camera& camera, const Vec3& centre, float radius)
{
  const Vec3 eye = Transform(camera.view, centre);
  if (eye[2] >= -camera.near_z)
    return std::nullopt;
  const float fov = camera.fov_y < std::numbers::pi_v<float> ?
                        camera.fov_y :
                        camera.fov_y * std::numbers::pi_v<float> / 180.0f;
  const float cot = 1.0f / std::tan(fov / 2.0f);
  const float depth = -eye[2];
  return Circle{cot / camera.aspect * eye[0] / depth, cot * eye[1] / depth,
                cot * radius / depth};
}
}
