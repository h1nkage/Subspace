// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/HitboxLog.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/IOFile.h"
#include "Core/Orca/Engine/GuestMemory.h"

namespace Orca::Brawl::HitboxLog
{
namespace
{
using UX::GuestMemory;

constexpr u32 OS_MODULE_LIST = 0x800030C8;
constexpr u32 SORA_MELEE = 27;
constexpr u32 SORA_MELEE_BSS_SECTION = 6;
constexpr u32 FT_ENTRY_MANAGER = 0x2E88;
constexpr u32 MAX_ENTRIES = 9;
constexpr u32 ENTRY_SIZE = 0x244;
constexpr u32 ENTRY_ID = 0x04;
constexpr u32 ENTRY_ACTIVE = 0x0A;
constexpr u32 ENTRY_INSTANCES = 0x30;
constexpr u32 ENTRY_PLAYER_NO = 0x58;
constexpr u32 FIGHTER_MODULES = 0x60;
constexpr u32 MODULES_LIST = 0xD8;
constexpr u32 LIST_MODEL = 0x04;
constexpr u32 LIST_POSTURE = 0x0C;
constexpr u32 LIST_ATTACK = 0x1C;
constexpr u32 LIST_HIT = 0x20;
constexpr u32 LIST_STATUS = 0x70;
constexpr u32 POSTURE_X = 0x0C;
constexpr u32 POSTURE_Y = 0x10;
constexpr u32 STATUS_KIND = 0x34;
constexpr u32 MISSING = 0xFFFFFFFF;

constexpr u32 ATTACK_PARTS = 0x30;
constexpr u32 ATTACK_COLLISION = 0x68;
constexpr u32 ATTACK_FLAGS = 0x9C;
constexpr u32 ATTACK_PART_SIZE = 0x90;
constexpr u32 ATTACK_SLOTS = 16;
constexpr u32 HIT_PARTS = 0x30;
constexpr u32 HIT_COLLISION = 0x38;
constexpr u32 HIT_GROUPS = 0x58;
constexpr u32 HIT_PART_SIZE = 0x68;
constexpr u32 HIT_SLOTS = 32;
constexpr u32 HIT_GROUP_SIZE = 0x38;
constexpr u32 HIT_GROUP_SLOTS = 4;
constexpr u32 COLLISION_GROUPS = 0x08;
constexpr u32 COLLISION_GROUP_SIZE = 0x78;
constexpr u32 COLLISION_GROUP_SLOTS = 8;
constexpr u32 ARRAY_ELEMENTS = 0x0C;
constexpr u32 MODEL_SCN_MDL = 0x0C;
constexpr u32 MODEL_EXTEND_NODES = 0x8C;
constexpr u32 SCN_MDL_WORLD_MATRICES = 0xEC;
constexpr u32 SCN_MDL_RES_MDL = 0xE8;
constexpr u32 RES_MDL_NODES = 0x14;
constexpr u32 DIC_COUNT = 0x04;
constexpr u32 DIC_ENTRIES = 0x08;
constexpr u32 DIC_ENTRY_SIZE = 0x10;
constexpr u32 DIC_ENTRY_DATA = 0x0C;
constexpr u32 NODE_INDEX = 0x0C;
constexpr u32 NODE_MATRIX_ID = 0x10;
constexpr u32 MAX_DIC_ENTRIES = 1024;
constexpr u32 MATRIX_SIZE = 0x30;
constexpr u32 EXTEND_NODE_BASE = 300;
constexpr u32 VARIABLE_NODE_BASE = 400;
constexpr u32 MAX_NODE = 1024;
constexpr u32 GROUP_SHAPE_POINTERS = 0x34;
constexpr u32 SHAPE_DUMP_SIZE = 0x80;
constexpr u32 SHAPE_INNER_DUMP_SIZE = 0x40;
constexpr u32 MAX_INNER_POINTERS = 8;
constexpr int HURT_EVERY = 300;
constexpr int RAW_ATTACK_FRAMES = 400;
constexpr int MAX_HURT_CHANGES = 200;

std::string TracePath()
{
  const char* value = std::getenv("ORCA_TEST_HITBOX_LOG");
  return value ? std::string(value) : std::string();
}

File::IOFile& Out()
{
  static File::IOFile file(TracePath(), "w");
  return file;
}

u32 Word(const GuestMemory& m, u32 at)
{
  return at && m.Valid(at) && m.Valid(at + 3) ? m.Read32(at) : MISSING;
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

std::string Hex(const GuestMemory& m, u32 at, u32 size)
{
  std::string text;
  for (u32 offset = 0; offset < size; offset += 4)
    text += fmt::format("{}{:08x}", offset ? " " : "", Word(m, at + offset));
  return text;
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

struct Matrix
{
  std::array<float, 12> values{};
  bool valid = false;
  u32 matrix_id = 0;

  float At(int row, int column) const
  {
    return values[static_cast<std::size_t>(row * 4 + column)];
  }

  std::array<float, 3> Full(const std::array<float, 3>& point) const
  {
    std::array<float, 3> out{};
    for (int row = 0; row < 3; ++row)
    {
      out[static_cast<std::size_t>(row)] = At(row, 0) * point[0] + At(row, 1) * point[1] +
                                           At(row, 2) * point[2] + At(row, 3);
    }
    return out;
  }

  std::array<float, 3> RotationOnly(const std::array<float, 3>& point) const
  {
    std::array<float, 3> lengths{};
    for (int column = 0; column < 3; ++column)
    {
      const float length = std::sqrt(At(0, column) * At(0, column) +
                                     At(1, column) * At(1, column) +
                                     At(2, column) * At(2, column));
      lengths[static_cast<std::size_t>(column)] = length > 0.0f ? length : 1.0f;
    }
    std::array<float, 3> out{};
    for (int row = 0; row < 3; ++row)
    {
      float sum = At(row, 3);
      for (int column = 0; column < 3; ++column)
      {
        sum += At(row, column) / lengths[static_cast<std::size_t>(column)] *
               point[static_cast<std::size_t>(column)];
      }
      out[static_cast<std::size_t>(row)] = sum;
    }
    return out;
  }

  float Scale() const
  {
    return std::sqrt(At(0, 0) * At(0, 0) + At(1, 0) * At(1, 0) + At(2, 0) * At(2, 0));
  }
};

std::string Vec(const std::array<float, 3>& v)
{
  return fmt::format("{:.3f} {:.3f} {:.3f}", v[0], v[1], v[2]);
}

std::string MatrixText(const Matrix& matrix)
{
  std::string text;
  for (std::size_t i = 0; i < matrix.values.size(); ++i)
    text += fmt::format("{}{:.4f}", i ? " " : "", matrix.values[i]);
  return text;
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

u32 MatrixId(const GuestMemory& m, u32 model, u32 node)
{
  const u32 scene_model = model ? Ptr(m, model + MODEL_SCN_MDL) : 0;
  const u32 res_mdl = scene_model ? Ptr(m, scene_model + SCN_MDL_RES_MDL) : 0;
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
    const u32 data = dic + offset;
    if (Word(m, data + NODE_INDEX) == node)
      return Word(m, data + NODE_MATRIX_ID);
  }
  return MISSING;
}

Matrix NodeMatrix(const GuestMemory& m, u32 model, u32 node)
{
  Matrix matrix;
  const u32 scene_model = model ? Ptr(m, model + MODEL_SCN_MDL) : 0;
  const u32 world = scene_model ? Ptr(m, scene_model + SCN_MDL_WORLD_MATRICES) : 0;
  const u32 matrix_id = MatrixId(m, model, node);
  if (!world || node >= MAX_NODE || matrix_id >= MAX_NODE)
    return matrix;
  matrix.matrix_id = matrix_id;
  const u32 at = world + matrix_id * MATRIX_SIZE;
  if (!m.Valid(at + MATRIX_SIZE - 1))
    return matrix;
  for (u32 i = 0; i < 12; ++i)
    matrix.values[i] = Float(m, at + 4 * i);
  matrix.valid = true;
  return matrix;
}

bool LooksLikePointer(const GuestMemory& m, u32 value)
{
  return value % 4 == 0 && value >= 0x80000000 && value < 0x81800000 && m.Valid(value);
}

std::string ShapeDump(const GuestMemory& m, int frame, u32 port, std::string_view what, u32 group)
{
  std::string lines;
  for (u32 index = 0; index < 3; ++index)
  {
    const u32 pointer = Word(m, group + GROUP_SHAPE_POINTERS + 4 * index);
    if (!LooksLikePointer(m, pointer))
      continue;
    lines += fmt::format("F {} P{} {} shape {} at {:08x} raw {}\n", frame, port + 1, what, index,
                         pointer, Hex(m, pointer, SHAPE_DUMP_SIZE));
    u32 inner_count = 0;
    for (u32 offset = 0; offset < SHAPE_DUMP_SIZE && inner_count < MAX_INNER_POINTERS;
         offset += 4)
    {
      const u32 inner = Word(m, pointer + offset);
      if (!LooksLikePointer(m, inner) || inner < 0x80800000)
        continue;
      ++inner_count;
      lines += fmt::format("F {} P{} {} shape {} +{:02x} -> {:08x} raw {}\n", frame, port + 1,
                           what, index, offset, inner, Hex(m, inner, SHAPE_INNER_DUMP_SIZE));
    }
  }
  return lines;
}

void Write(const std::string& text)
{
  if (std::FILE* file = Out().GetHandle())
    std::fputs(text.c_str(), file);
}

bool AttackSlotLooksValid(const GuestMemory& m, u32 part)
{
  const u32 status = Word(m, part);
  const float size = Float(m, part + 0x14);
  const u32 group = Word(m, part + 0x88);
  return status <= 2 && group < 16 && size >= 0.0f && size < 1000.0f;
}

void LogAttacks(const GuestMemory& m, int frame, u32 port, u32 module, u32 model,
                int& raw_frames)
{
  const u32 parts = Ptr(m, module + ATTACK_PARTS);
  if (!parts)
    return;
  std::string lines;
  std::array<bool, COLLISION_GROUP_SLOTS> groups{};
  for (u32 slot = 0; slot < ATTACK_SLOTS; ++slot)
  {
    const u32 part = parts + ARRAY_ELEMENTS + slot * ATTACK_PART_SIZE;
    if (!AttackSlotLooksValid(m, part) || Word(m, part) == 0)
      continue;
    const u32 data = part + 0x04;
    const u32 flags = Word(m, data + 0x30);
    const u32 group = Word(m, part + 0x88);
    if (group < groups.size())
      groups[group] = true;
    lines += fmt::format(
        "F {} P{} atk slot {} status {} group {} power {} offset {:.3f} {:.3f} {:.3f} size {:.3f} "
        "angle {} kbg {} fkb {} bkb {} node {} flags {:08x} {:08x} {:08x} {:08x} tail {}\n",
        frame, port + 1, slot, Word(m, part), group, static_cast<s32>(Word(m, data)),
        Float(m, data + 0x04), Float(m, data + 0x08), Float(m, data + 0x0C), Float(m, data + 0x10),
        static_cast<s32>(Word(m, data + 0x14)), static_cast<s32>(Word(m, data + 0x18)),
        static_cast<s32>(Word(m, data + 0x1C)), static_cast<s32>(Word(m, data + 0x20)),
        flags >> 23, flags, Word(m, data + 0x34), Word(m, data + 0x38), Word(m, data + 0x3C),
        Hex(m, part + 0x44, 0x4C));
    if (raw_frames < RAW_ATTACK_FRAMES)
      lines += fmt::format("F {} P{} atk slot {} raw {}\n", frame, port + 1, slot,
                           Hex(m, part, ATTACK_PART_SIZE));
    const u32 bone = flags >> 23;
    const u32 node = NodeId(m, model, bone);
    const Matrix matrix = NodeMatrix(m, model, node);
    if (matrix.valid)
    {
      const std::array<float, 3> offset{Float(m, data + 0x04), Float(m, data + 0x08),
                                        Float(m, data + 0x0C)};
      lines += fmt::format("F {} P{} atk world slot {} bone {} node {} mtx {} full {} rotation {} "
                           "matrix {}\n",
                           frame, port + 1, slot, bone, node, matrix.matrix_id,
                           Vec(matrix.Full(offset)),
                           Vec(matrix.RotationOnly(offset)), MatrixText(matrix));
    }
  }
  if (lines.empty())
    return;
  lines += fmt::format("F {} P{} atk module flags {:08x} array header {}\n", frame, port + 1,
                       Word(m, module + ATTACK_FLAGS), Hex(m, parts, ARRAY_ELEMENTS));
  const u32 collision_groups = Ptr(m, module + ATTACK_COLLISION + COLLISION_GROUPS);
  if (collision_groups && raw_frames < RAW_ATTACK_FRAMES)
  {
    lines += fmt::format("F {} P{} atk groups header {}\n", frame, port + 1,
                         Hex(m, collision_groups, ARRAY_ELEMENTS));
    for (u32 group = 0; group < groups.size(); ++group)
    {
      if (!groups[group])
        continue;
      const u32 at = collision_groups + ARRAY_ELEMENTS + group * COLLISION_GROUP_SIZE;
      lines += fmt::format("F {} P{} atk group {} raw {}\n", frame, port + 1, group,
                           Hex(m, at, COLLISION_GROUP_SIZE));
      lines += ShapeDump(m, frame, port, "atk", at);
    }
  }
  ++raw_frames;
  Write(lines);
}

void LogHurtboxes(const GuestMemory& m, int frame, u32 port, u32 module, u32 model)
{
  const u32 parts = Ptr(m, module + HIT_PARTS);
  const u32 groups = Ptr(m, module + HIT_GROUPS);
  std::string lines;
  if (groups)
  {
    lines += fmt::format("F {} P{} hurt groups header {}\n", frame, port + 1,
                         Hex(m, groups, ARRAY_ELEMENTS));
    for (u32 slot = 0; slot < HIT_GROUP_SLOTS; ++slot)
    {
      const u32 group = groups + ARRAY_ELEMENTS + slot * HIT_GROUP_SIZE;
      lines += fmt::format("F {} P{} hurt group {} raw {}\n", frame, port + 1, slot,
                           Hex(m, group, HIT_GROUP_SIZE));
    }
  }
  if (parts)
  {
    lines += fmt::format("F {} P{} hurt parts header {}\n", frame, port + 1,
                         Hex(m, parts, ARRAY_ELEMENTS));
    for (u32 slot = 0; slot < HIT_SLOTS; ++slot)
    {
      const u32 part = parts + ARRAY_ELEMENTS + slot * HIT_PART_SIZE;
      const u32 data = part + 0x04;
      lines += fmt::format(
          "F {} P{} hurt slot {} status {} start {:.3f} {:.3f} {:.3f} end {:.3f} {:.3f} {:.3f} "
          "size {:.3f} bits {:08x} raw {}\n",
          frame, port + 1, slot, Word(m, part), Float(m, data), Float(m, data + 0x04),
          Float(m, data + 0x08), Float(m, data + 0x0C), Float(m, data + 0x10),
          Float(m, data + 0x14), Float(m, data + 0x18), Word(m, data + 0x1C),
          Hex(m, part, HIT_PART_SIZE));
      const u32 hurt = part + 0x08;
      const u32 hurt_flags = Word(m, hurt + 0x1C) >> 16;
      const u32 bone = hurt_flags >> 7;
      const u32 node = NodeId(m, model, bone);
      const Matrix matrix = NodeMatrix(m, model, node);
      if (!matrix.valid || Word(m, part) > 3)
        continue;
      const std::array<float, 3> start{Float(m, hurt), Float(m, hurt + 0x04),
                                       Float(m, hurt + 0x08)};
      const std::array<float, 3> end{Float(m, hurt + 0x0C), Float(m, hurt + 0x10),
                                     Float(m, hurt + 0x14)};
      lines += fmt::format("F {} P{} hurt world slot {} flags {:04x} enabled {} zone {} "
                           "region {} bone {} node {} mtx {} radius {:.3f} scale {:.4f} from {} "
                           "to {} matrix {}\n",
                           frame, port + 1, slot, hurt_flags, hurt_flags & 1, (hurt_flags >> 3) & 3,
                           (hurt_flags >> 5) & 3, bone, node, matrix.matrix_id,
                           Float(m, hurt + 0x18), matrix.Scale(), Vec(matrix.Full(start)),
                           Vec(matrix.Full(end)), MatrixText(matrix));
    }
  }
  const u32 collision_groups = Ptr(m, module + HIT_COLLISION + COLLISION_GROUPS);
  if (collision_groups)
  {
    lines += fmt::format("F {} P{} hurt collision groups header {}\n", frame, port + 1,
                         Hex(m, collision_groups, ARRAY_ELEMENTS));
    for (u32 slot = 0; slot < COLLISION_GROUP_SLOTS; ++slot)
    {
      const u32 at = collision_groups + ARRAY_ELEMENTS + slot * COLLISION_GROUP_SIZE;
      lines += fmt::format("F {} P{} hurt collision group {} raw {}\n", frame, port + 1, slot,
                           Hex(m, at, COLLISION_GROUP_SIZE));
      if (slot == 0)
        lines += ShapeDump(m, frame, port, "hurt", at);
    }
  }
  Write(lines);
}
}  // namespace

bool Enabled()
{
  static const bool s_enabled = !TracePath().empty();
  return s_enabled;
}

void Frame(const GuestMemory& m, int frame)
{
  if (!Enabled() || !Out().GetHandle())
    return;
  const u32 bss = SoraMeleeBss(m);
  const u32 manager = bss ? Ptr(m, bss + FT_ENTRY_MANAGER) : 0;
  const u32 entries = manager ? Ptr(m, manager) : 0;
  if (!entries)
    return;
  static std::array<int, 4> s_raw_frames{};
  static std::array<u32, 4> s_hurt_status{MISSING, MISSING, MISSING, MISSING};
  static std::array<int, 4> s_hurt_changes{};
  const u32 count = std::min(Word(m, manager + 4), MAX_ENTRIES);
  for (u32 k = 0; k < count; ++k)
  {
    const u32 entry = entries + k * ENTRY_SIZE;
    const u32 port = Word(m, entry + ENTRY_PLAYER_NO);
    if (Word(m, entry + ENTRY_ID) == MISSING || port >= 4 || !m.Valid(entry + ENTRY_ACTIVE))
      continue;
    const u32 active = m.Read8(entry + ENTRY_ACTIVE);
    const u32 fighter = active < 4 ? Ptr(m, entry + ENTRY_INSTANCES + 8 * active + 4) : 0;
    const u32 modules = fighter ? Ptr(m, fighter + FIGHTER_MODULES) : 0;
    const u32 list = modules ? Ptr(m, modules + MODULES_LIST) : 0;
    if (!list)
      continue;
    const u32 posture = Ptr(m, list + LIST_POSTURE);
    const u32 status = Ptr(m, list + LIST_STATUS);
    const u32 model = Ptr(m, list + LIST_MODEL);
    const Matrix top = NodeMatrix(m, model, 0);
    const u32 status_kind = status ? Word(m, status + STATUS_KIND) : MISSING;
    Write(fmt::format("F {} P{} fighter {:08x} modules {:08x} x {:.3f} y {:.3f} status {:#x} "
                      "attack module {:08x} hit module {:08x} model {:08x} top {}\n",
                      frame, port + 1, fighter, list,
                      posture ? Float(m, posture + POSTURE_X) : 0.0f,
                      posture ? Float(m, posture + POSTURE_Y) : 0.0f, status_kind,
                      Word(m, list + LIST_ATTACK), Word(m, list + LIST_HIT), model,
                      top.valid ? MatrixText(top) : std::string("none")));
    if (const u32 attack = Ptr(m, list + LIST_ATTACK))
      LogAttacks(m, frame, port, attack, model, s_raw_frames[port]);
    const u32 hit = Ptr(m, list + LIST_HIT);
    if (!hit)
      continue;
    u32 statuses = 0;
    if (const u32 parts = Ptr(m, hit + HIT_PARTS))
    {
      for (u32 slot = 0; slot < HIT_SLOTS; ++slot)
      {
        const u32 value = Word(m, parts + ARRAY_ELEMENTS + slot * HIT_PART_SIZE);
        if (value <= 3)
          statuses = statuses * 31 + value;
      }
    }
    const bool changed = statuses != s_hurt_status[port] &&
                         s_hurt_changes[port] < MAX_HURT_CHANGES;
    if (frame % HURT_EVERY == 0 || changed)
    {
      if (changed)
        ++s_hurt_changes[port];
      s_hurt_status[port] = statuses;
      LogHurtboxes(m, frame, port, hit, model);
    }
  }
  std::fflush(Out().GetHandle());
}
}  // namespace Orca::Brawl::HitboxLog
