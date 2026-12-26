// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/NameTags.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <optional>
#include <utility>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Core.h"
#include "Core/Orca/LocalStore.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Replay.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/UX/Probe.h"

namespace Orca::UX
{
namespace
{
constexpr u32 SCENE_MANAGER = 0x805A0060;
constexpr u32 GAME_GLOBAL = 0x805A00E0;
constexpr u32 GAME_GLOBAL_NAME_RECORDS = 0x28;
constexpr u32 RECORDS_TAGS = 0xE0;
constexpr u32 TAG_SIZE = 0x124;
constexpr u32 TAG_RUMBLE = 0x0C;
constexpr u32 TAG_OWNER = 0x0D;
constexpr u32 TAG_CONTROLS = 0x14;
constexpr u32 CONTROLS_TEMPLATE = 0x80406938;
constexpr u32 CONTROLS_TEMPLATE_SIZE = CONTROLS_LAYOUT_SIZE;
constexpr u32 FLAGS_GAMECUBE = 11, FLAGS_NUNCHUK = 0x1F, FLAGS_CLASSIC = 0x2C;
constexpr u8 BITS_GAMECUBE = 0xF0, BITS_NUNCHUK = 0xC3, BITS_CLASSIC = 0x80;
constexpr u8 GAMECUBE_SAVED = 0x01;
constexpr char CONTROLS_PAGE[] = "scButton";
constexpr u8 MAX_ACTION = 0x0E;
constexpr u32 SCENE_SELCHAR_TASK = 0x400;
constexpr u32 TASK_AREAS = 0x44;
constexpr u32 AREA_INDEX = 0x1B0;
constexpr u32 AREA_PLAYER_KIND = 0x1B4;
constexpr u32 AREA_NAME_ID = 0x1C8;
constexpr u32 PLAYER_KIND_HUMAN = 1;
constexpr u32 NO_TAG = 0xFFFFFFFF;
constexpr char CHARACTER_SELECT[] = "scSelctCharacter";
constexpr char MAIN_MENU[] = "muMenuMain";
// A slot's owner byte: 0 nobody yet, 1-4 the port, or left behind by a player who is gone.
constexpr u8 OWNER_LEFT = 5;

bool Pointer(const GuestMemory& m, u32 p)
{
  return p % 4 == 0 && m.Valid(p);
}

bool SceneIs(const GuestMemory& m, std::string_view want)
{
  if (!Pointer(m, SCENE_MANAGER))
    return false;
  const u32 manager = m.Read32(SCENE_MANAGER);
  if (!Pointer(m, manager + 4))
    return false;
  const u32 scene = m.Read32(manager + 4);
  if (!Pointer(m, scene))
    return false;
  const u32 name = m.Read32(scene);
  for (size_t i = 0; i <= want.size(); ++i)
  {
    if (!m.Valid(name + static_cast<u32>(i)))
      return false;
    const char c = static_cast<char>(m.Read8(name + static_cast<u32>(i)));
    if (c != (i < want.size() ? want[i] : '\0'))
      return false;
  }
  return true;
}

std::u16string TagAt(const GuestMemory& m, u32 tag)
{
  std::u16string name;
  for (u32 i = 0; i < TAG_CHARS; ++i)
  {
    const u16 c = m.Read16(tag + 2 * i);
    if (c == 0)
      break;
    name.push_back(static_cast<char16_t>(c));
  }
  return name;
}

int FindTag(const GuestMemory& m, u32 tags, const std::u16string& name)
{
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    if (TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE) == name)
      return i;
  }
  return -1;
}

char16_t Folded(char16_t c)
{
  if (c >= 0xFF01 && c <= 0xFF5E)
    c = static_cast<char16_t>(c - 0xFF01 + 0x21);
  else if (c == 0x3000)
    c = u' ';
  if (c >= u'a' && c <= u'z')
    c = static_cast<char16_t>(c - u'a' + u'A');
  return c;
}

bool SameName(std::u16string_view a, std::u16string_view b)
{
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(),
                    [](char16_t x, char16_t y) { return Folded(x) == Folded(y); });
}

int MakeTag(GuestMemory& m, u32 tags, const std::u16string& name, int unused = -1)
{
  for (int i = 0; i < TAG_SLOTS && unused < 0; ++i)
  {
    if (TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE).empty())
      unused = i;
  }
  if (unused < 0 || !m.Valid(CONTROLS_TEMPLATE) ||
      !m.Valid(CONTROLS_TEMPLATE + CONTROLS_TEMPLATE_SIZE - 1))
  {
    return -1;
  }
  const u32 tag = tags + static_cast<u32>(unused) * TAG_SIZE;
  const u32 entry = tag - RECORDS_TAGS;
  for (u32 i = 0; i < TAG_SIZE; i += 2)
    m.Write16(entry + i, 0);
  for (u32 i = 0; i < name.size() && i < TAG_CHARS; ++i)
    m.Write16(tag + 2 * i, static_cast<u16>(name[i]));
  m.Write8(tag + TAG_RUMBLE, 1);
  for (u32 i = 0; i < CONTROLS_TEMPLATE_SIZE; ++i)
    m.Write8(tag + TAG_CONTROLS + i, m.Read8(CONTROLS_TEMPLATE + i));
  return unused;
}

std::u16string Variant(std::u16string name, int port)
{
  const char16_t digit = static_cast<char16_t>(u'1' + port);
  if (name.size() < static_cast<size_t>(TAG_CHARS))
    name.push_back(digit);
  else
    name.back() = digit;
  return name;
}

u8 FlagBits(u32 i)
{
  switch (i)
  {
  case FLAGS_GAMECUBE:
    return BITS_GAMECUBE;
  case FLAGS_NUNCHUK:
    return BITS_NUNCHUK;
  case FLAGS_CLASSIC:
    return BITS_CLASSIC;
  default:
    return 0;
  }
}

u8 LayoutByte(u32 i, u8 value, u8 default_value)
{
  if (const u8 bits = FlagBits(i))
    return value & bits;
  return value <= MAX_ACTION ? value : default_value;
}

void WriteControls(GuestMemory& m, u32 tag, const std::vector<u8>& profile)
{
  const u8 rumble = profile[0] != 0 ? 1 : 0;
  if (m.Read8(tag + TAG_RUMBLE) != rumble)
    m.Write8(tag + TAG_RUMBLE, rumble);
  for (u32 i = 0; i < CONTROLS_LAYOUT_SIZE; ++i)
  {
    const u8 current = m.Read8(tag + TAG_CONTROLS + i);
    u8 value = LayoutByte(i, profile[1 + i], m.Read8(CONTROLS_TEMPLATE + i));
    if (const u8 bits = FlagBits(i))
      value = static_cast<u8>((current & ~bits) | value);
    if (current != value)
      m.Write8(tag + TAG_CONTROLS + i, value);
  }
}

// WriteControls would change nothing.
bool ControlsMatch(const GuestMemory& m, u32 tag, const std::vector<u8>& profile)
{
  if (m.Read8(tag + TAG_RUMBLE) != (profile[0] != 0 ? 1 : 0))
    return false;
  for (u32 i = 0; i < CONTROLS_LAYOUT_SIZE; ++i)
  {
    const u8 current = m.Read8(tag + TAG_CONTROLS + i);
    u8 value = LayoutByte(i, profile[1 + i], m.Read8(CONTROLS_TEMPLATE + i));
    if (const u8 bits = FlagBits(i))
      value = static_cast<u8>((current & ~bits) | value);
    if (current != value)
      return false;
  }
  return true;
}

std::vector<u8> TagProfile(const GuestMemory& m, u32 tag)
{
  std::vector<u8> profile;
  profile.reserve(CONTROLS_PROFILE_SIZE);
  profile.push_back(m.Read8(tag + TAG_RUMBLE));
  for (u32 i = 0; i < CONTROLS_LAYOUT_SIZE; ++i)
    profile.push_back(m.Read8(tag + TAG_CONTROLS + i));
  return profile;
}

bool TemplateReadable(const GuestMemory& m)
{
  return m.Valid(CONTROLS_TEMPLATE) && m.Valid(CONTROLS_TEMPLATE + CONTROLS_TEMPLATE_SIZE - 1);
}

bool CharacterSelectTask(const GuestMemory& m, u32* task)
{
  if (!SceneIs(m, CHARACTER_SELECT))
    return false;
  const u32 scene = m.Read32(m.Read32(SCENE_MANAGER) + 4);
  if (!Pointer(m, scene + SCENE_SELCHAR_TASK))
    return false;
  *task = m.Read32(scene + SCENE_SELCHAR_TASK);
  return Pointer(m, *task + TASK_AREAS);
}

bool TagTable(const GuestMemory& m, u32* tags)
{
  if (!Pointer(m, GAME_GLOBAL))
    return false;
  const u32 global = m.Read32(GAME_GLOBAL);
  if (!Pointer(m, global + GAME_GLOBAL_NAME_RECORDS))
    return false;
  const u32 records = m.Read32(global + GAME_GLOBAL_NAME_RECORDS);
  *tags = records + RECORDS_TAGS;
  return Pointer(m, records) && m.Valid(records + TAG_SLOTS * TAG_SIZE - 1);
}

std::optional<u32> JoinedArea(const GuestMemory& m, u32 task, int port)
{
  const u32 at = task + TASK_AREAS + 4 * static_cast<u32>(port);
  if (!Pointer(m, at))
    return std::nullopt;
  const u32 area = m.Read32(at);
  if (!Pointer(m, area) || !Pointer(m, area + AREA_NAME_ID) ||
      m.Read32(area + AREA_INDEX) != static_cast<u32>(port) ||
      m.Read32(area + AREA_PLAYER_KIND) != PLAYER_KIND_HUMAN)
  {
    return std::nullopt;
  }
  return area;
}

std::u16string PortLabel(int port)
{
  return {u'P', static_cast<char16_t>(u'1' + port)};
}

constexpr size_t MAX_SAVED_TAGS = 25;
constexpr size_t SAVED_TAG_HEADER = CONTROLS_PROFILE_SIZE + 1;

struct SavedTag
{
  std::u16string name;
  std::vector<u8> profile;
};

bool ProfileValid(const u8* p)
{
  if (p[0] > 1)
    return false;
  for (u32 i = 0; i < CONTROLS_LAYOUT_SIZE; ++i)
  {
    const u8 v = p[1 + i];
    const u8 bits = FlagBits(i);
    if (bits ? (v & ~bits) != 0 : v > MAX_ACTION)
      return false;
  }
  return true;
}

bool Listed(const std::vector<SavedTag>& list, std::u16string_view name)
{
  return std::ranges::any_of(list, [&](const SavedTag& t) { return t.name == name; });
}

std::optional<std::vector<SavedTag>> DecodeTags(const std::vector<u8>& blob)
{
  std::vector<SavedTag> list;
  size_t at = 0;
  while (at < blob.size())
  {
    if (list.size() >= MAX_SAVED_TAGS || blob.size() - at < SAVED_TAG_HEADER)
      return std::nullopt;
    const u8* p = blob.data() + at;
    const size_t n = p[CONTROLS_PROFILE_SIZE];
    if (n == 0 || n > static_cast<size_t>(TAG_CHARS) || blob.size() - at < SAVED_TAG_HEADER + 2 * n ||
        !ProfileValid(p))
    {
      return std::nullopt;
    }
    SavedTag tag;
    tag.profile.assign(p, p + CONTROLS_PROFILE_SIZE);
    for (size_t i = 0; i < n; ++i)
    {
      const u8* c = p + SAVED_TAG_HEADER + 2 * i;
      const char16_t ch = static_cast<char16_t>(c[0] << 8 | c[1]);
      if (ch == 0)
        return std::nullopt;
      tag.name.push_back(ch);
    }
    if (Listed(list, tag.name))
      return std::nullopt;
    list.push_back(std::move(tag));
    at += SAVED_TAG_HEADER + 2 * n;
  }
  return list;
}

std::vector<SavedTag> TagsOf(const std::vector<u8>& blob)
{
  return DecodeTags(blob).value_or(std::vector<SavedTag>{});
}

std::vector<u8> EncodeTags(const std::vector<SavedTag>& list)
{
  std::vector<u8> blob;
  for (const SavedTag& t : list)
  {
    blob.insert(blob.end(), t.profile.begin(), t.profile.end());
    blob.push_back(static_cast<u8>(t.name.size()));
    for (const char16_t c : t.name)
    {
      blob.push_back(static_cast<u8>(c >> 8));
      blob.push_back(static_cast<u8>(c & 0xFF));
    }
  }
  return blob;
}

struct PortTags
{
  int port = 0;
  std::vector<SavedTag> tags;
};

std::vector<PortTags> TagsByPort(const std::vector<Events::PortInfo>& ports)
{
  std::vector<PortTags> groups;
  for (const Events::PortInfo& p : ports)
  {
    if (p.port < 0 || p.port > 3)
      continue;
    if (std::vector<SavedTag> list = TagsOf(p.controls); !list.empty())
      groups.push_back({p.port, std::move(list)});
  }
  std::ranges::sort(groups, {}, &PortTags::port);
  return groups;
}

u8 Owner(const GuestMemory& m, u32 tags, int slot)
{
  return m.Read8(tags + static_cast<u32>(slot) * TAG_SIZE + TAG_OWNER);
}

void SetOwner(GuestMemory& m, u32 tags, int slot, u8 owner)
{
  const u32 at = tags + static_cast<u32>(slot) * TAG_SIZE + TAG_OWNER;
  if (m.Read8(at) != owner)
    m.Write8(at, owner);
}

int OwnedTag(const GuestMemory& m, u32 tags, u8 owner, std::u16string_view name)
{
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    if (Owner(m, tags, i) == owner && TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE) == name)
      return i;
  }
  return -1;
}

bool InPorts(const std::vector<Events::PortInfo>& ports, int port)
{
  return std::ranges::any_of(ports, [&](const Events::PortInfo& p) { return p.port == port; });
}

// The tags of a player who is gone keep their slots but are nobody's: they must not pass for those
// of whoever has that port next. They are not emptied: Options > Controls stops the game for good
// when slot 0 is empty and another slot is used.
void SettleOwners(GuestMemory& m, u32 tags, const std::vector<Events::PortInfo>& ports)
{
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    const u8 owner = Owner(m, tags, i);
    if (owner == 0)
      continue;
    if (TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE).empty())
      SetOwner(m, tags, i, 0);
    else if (owner < OWNER_LEFT && !InPorts(ports, owner - 1))
      SetOwner(m, tags, i, OWNER_LEFT);
  }
}

bool WornByAnother(const GuestMemory& m, u32 task, int port, int slot)
{
  for (int other = 0; other < 4; ++other)
  {
    const std::optional<u32> area = other == port ? std::nullopt : JoinedArea(m, task, other);
    if (area && m.Read32(*area + AREA_NAME_ID) == static_cast<u32>(slot))
      return true;
  }
  return false;
}

// A slot left behind that `port` may take over: one of that name, or any with no name given.
int LeftTag(const GuestMemory& m, u32 task, u32 tags, int port,
            std::optional<std::u16string_view> name)
{
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    if (Owner(m, tags, i) == OWNER_LEFT &&
        (!name || TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE) == *name) &&
        !WornByAnother(m, task, port, i))
    {
      return i;
    }
  }
  return -1;
}

// A tag made by hand that is this saved one. Alone, any of that name is the player's and its
// buttons are the newer ones; with others here only one that already has the same buttons.
int HandMadeTag(const GuestMemory& m, u32 tags, const SavedTag& saved, bool alone)
{
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    const u32 tag = tags + static_cast<u32>(i) * TAG_SIZE;
    if (Owner(m, tags, i) == 0 && TagAt(m, tag) == saved.name &&
        (alone || ControlsMatch(m, tag, saved.profile)))
    {
      return i;
    }
  }
  return -1;
}

// Decided by guest memory and `ports` only (never `remote`): both PCs and re-runs must agree.
int ListSavedTags(GuestMemory& m, u32 task, u32 tags, const std::vector<Events::PortInfo>& ports,
                  std::vector<Net::TagAssignment>* assignments)
{
  SettleOwners(m, tags, ports);
  // Before the listing: a tag made by hand and worn is its wearer's, whoever else lists that name.
  for (int port = 0; port < 4; ++port)
  {
    const std::optional<u32> area = InPorts(ports, port) ? JoinedArea(m, task, port) : std::nullopt;
    if (!area)
      continue;
    const u32 worn = m.Read32(*area + AREA_NAME_ID);
    if (worn >= static_cast<u32>(TAG_SLOTS) || Owner(m, tags, static_cast<int>(worn)) != 0)
      continue;
    const std::u16string name = TagAt(m, tags + worn * TAG_SIZE);
    if (name.empty())
      continue;
    const u8 owner = static_cast<u8>(port + 1);
    // Made again under the same name: the new one counts.
    if (const int old = OwnedTag(m, tags, owner, name); old >= 0)
      SetOwner(m, tags, old, OWNER_LEFT);
    SetOwner(m, tags, static_cast<int>(worn), owner);
  }
  if (!TemplateReadable(m))
    return 0;
  int listed = 0;
  for (const PortTags& g : TagsByPort(ports))
  {
    const u8 owner = static_cast<u8>(g.port + 1);
    for (const SavedTag& t : g.tags)
    {
      // Theirs already: it may hold a change made in this game.
      if (OwnedTag(m, tags, owner, t.name) >= 0)
        continue;
      if (const int made = HandMadeTag(m, tags, t, ports.size() == 1); made >= 0)
      {
        SetOwner(m, tags, made, owner);
        continue;
      }
      int slot = LeftTag(m, task, tags, g.port, t.name);
      const bool created = slot < 0;
      if (created)
      {
        slot = MakeTag(m, tags, t.name);
        // The table is full: over one left behind.
        if (slot < 0)
        {
          if (const int left = LeftTag(m, task, tags, g.port, std::nullopt); left >= 0)
            slot = MakeTag(m, tags, t.name, left);
        }
      }
      if (slot < 0)
        continue;
      WriteControls(m, tags + static_cast<u32>(slot) * TAG_SIZE, t.profile);
      SetOwner(m, tags, slot, owner);
      if (assignments)
        assignments->push_back({g.port, slot, created, true});
      ++listed;
    }
  }
  return listed;
}
}

std::u16string BrawlTag(std::string_view username, bool view_names)
{
  if (view_names && username.size() > 7 && username.size() <= 9 && username.starts_with("Player ") &&
      std::all_of(username.begin() + 7, username.end(), [](char c) { return c >= '0' && c <= '9'; }))
  {
    std::u16string tag = u"P";
    for (const char c : username.substr(7))
      tag.push_back(static_cast<char16_t>(c));
    return tag;
  }
  std::u16string tag;
  for (const char c : username)
  {
    if (tag.size() >= TAG_CHARS)
      break;
    if (c >= 'a' && c <= 'z')
      tag.push_back(static_cast<char16_t>(c - 'a' + 'A'));
    else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
             c == '!' || c == '?')
      tag.push_back(static_cast<char16_t>(c));
    else if (c == '_' || c == ' ')
      tag.push_back(u'-');
  }
  return tag;
}

int ApplyNameTags(GuestMemory& m, const std::vector<Events::PortInfo>& ports, bool view_names)
{
  std::vector<Net::TagAssignment>* assignments = nullptr;
  if (!view_names)
  {
    auto* frame = Net::ReplayScope::Current();
    if (frame && !Net::ReplayScope::NetworkPlaying() && !Net::ReplayScope::RecordedPlaying())
    {
      frame->tag_assignments.emplace();
      assignments = &*frame->tag_assignments;
    }
  }
  u32 task = 0, tags = 0;
  if (ports.empty() || !TagTable(m, &tags))
    return 0;
  if (!CharacterSelectTask(m, &task))
  {
    // A player can be gone, and a guest home on port 1, with only the main menu in between.
    if (!view_names && SceneIs(m, MAIN_MENU))
      SettleOwners(m, tags, ports);
    return 0;
  }
  if (!view_names)
    return ListSavedTags(m, task, tags, ports, assignments);
  const auto tag_name = [](const Events::PortInfo& p) {
    std::u16string name = BrawlTag(p.name, true);
    if (name.empty())
      name = PortLabel(p.port);
    return name;
  };
  int given = 0;
  for (const Events::PortInfo& p : ports)
  {
    if (p.port < 0 || p.port > 3)
      continue;
    const std::u16string name = tag_name(p);
    const bool shares_name =
        std::any_of(ports.begin(), ports.end(), [&](const Events::PortInfo& o) {
          return o.port != p.port && SameName(tag_name(o), name);
        });
    const std::optional<u32> area = JoinedArea(m, task, p.port);
    if (!area)
      continue;
    const u32 worn = m.Read32(*area + AREA_NAME_ID);
    if (worn >= static_cast<u32>(TAG_SLOTS))
      continue;
    const auto shown = shares_name ? Variant(name, p.port) : name;
    const u32 tag = tags + worn * TAG_SIZE;
    for (u32 i = 0; i < TAG_CHARS; ++i)
    {
      const u16 c = i < shown.size() ? static_cast<u16>(shown[i]) : 0;
      if (m.Read16(tag + 2 * i) != c)
        m.Write16(tag + 2 * i, c);
    }
    ++given;
  }
  return given;
}

namespace
{
bool BrawlRev2()
{
  return Builtin().Active();
}
}

std::string ControlsHex(const std::vector<u8>& profile)
{
  std::string hex;
  hex.reserve(profile.size() * 2);
  for (const u8 b : profile)
    hex += fmt::format("{:02x}", b);
  return hex;
}

bool ControlsValid(const std::vector<u8>& profile)
{
  return !profile.empty() && DecodeTags(profile).has_value();
}

std::optional<std::vector<u8>> ParseControlsHex(std::string_view hex)
{
  if (hex.empty() || hex.size() % 2 != 0 ||
      hex.size() > MAX_SAVED_TAGS * (SAVED_TAG_HEADER + 2 * static_cast<size_t>(TAG_CHARS)) * 2)
  {
    return std::nullopt;
  }
  const auto digit = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    return -1;
  };
  std::vector<u8> profile;
  profile.reserve(CONTROLS_PROFILE_SIZE);
  for (size_t i = 0; i < hex.size(); i += 2)
  {
    const int hi = digit(hex[i]), lo = digit(hex[i + 1]);
    if (hi < 0 || lo < 0)
      return std::nullopt;
    profile.push_back(static_cast<u8>(hi << 4 | lo));
  }
  if (!ControlsValid(profile))
    return std::nullopt;
  return profile;
}

std::vector<u8> ReadOwnControls(const GuestMemory& m, int port, std::string_view,
                                std::u16string* last_worn, std::u16string* read_tag,
                                std::u16string* last_edited)
{
  if (read_tag)
    read_tag->clear();
  u32 tags = 0;
  if (!TagTable(m, &tags))
    return {};
  int slot = -1;
  u32 task = 0;
  if (port >= 0 && port <= 3 && CharacterSelectTask(m, &task))
  {
    if (const std::optional<u32> area = JoinedArea(m, task, port))
    {
      const u32 id = m.Read32(*area + AREA_NAME_ID);
      if (id < static_cast<u32>(TAG_SLOTS))
      {
        if (std::u16string worn = TagAt(m, tags + id * TAG_SIZE); !worn.empty())
        {
          *last_worn = std::move(worn);
          slot = static_cast<int>(id);
          if (last_edited)
            last_edited->clear();
        }
      }
    }
  }
  if (slot < 0 && last_edited && !last_edited->empty())
    slot = FindTag(m, tags, *last_edited);
  if (slot < 0 && !last_worn->empty())
    slot = FindTag(m, tags, *last_worn);
  if (slot < 0)
    return {};
  const u32 tag = tags + static_cast<u32>(slot) * TAG_SIZE;
  if (read_tag)
    *read_tag = TagAt(m, tag);
  return TagProfile(m, tag);
}

std::optional<std::vector<u8>> OwnControlsWatch::Next(const std::vector<u8>& read,
                                                      std::u16string_view tag,
                                                      const std::vector<u8>& own, bool is_default)
{
  if (read.empty())
    return std::nullopt;
  const bool switched = tag != m_tag;
  m_tag = tag;
  if (std::exchange(m_rebase, false))
  {
    m_last = read;
    return std::nullopt;
  }
  if (read == m_last)
    return std::nullopt;
  m_last = read;
  if (read == own || (own.empty() && is_default))
    return std::nullopt;
  if (switched && is_default)
    return std::nullopt;
  return read;
}

namespace
{
std::atomic<bool> s_rebase_own{false};
std::atomic<bool> s_own_loaded{false};
std::atomic<bool> s_keep_pending{false};

void KeepOwnControls(const std::vector<u8>& profile)
{
  if (!Orca::LocalStore::KeepControls(ControlsHex(profile) + "\n"))
    NOTICE_LOG_FMT(ROLLBACK, "Name tags: couldn't keep this player's controls");
}

std::vector<u8> Sanitized(std::vector<u8> profile)
{
  profile[0] = profile[0] != 0 ? 1 : 0;
  for (u32 i = 0; i < CONTROLS_LAYOUT_SIZE; ++i)
    profile[1 + i] = LayoutByte(i, profile[1 + i], 0x0E);
  return profile;
}
}

std::optional<std::u16string> ControlsPageEdits::Next(const GuestMemory& m)
{
  const bool page = SceneIs(m, CONTROLS_PAGE);
  if (!page && m_seen.empty())
    return std::nullopt;
  u32 tags = 0;
  if (!TagTable(m, &tags))
  {
    m_seen.clear();
    return std::nullopt;
  }
  const bool first = m_seen.empty();
  if (first)
    m_seen.resize(TAG_SLOTS);
  std::optional<std::u16string> edited;
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    const u32 tag = tags + static_cast<u32>(i) * TAG_SIZE;
    Seen now{TagAt(m, tag), {}};
    if (!now.name.empty())
      now.profile = Sanitized(TagProfile(m, tag));
    Seen& was = m_seen[static_cast<size_t>(i)];
    if (!first && !edited && !now.name.empty() && now.name == was.name && now.profile != was.profile)
      edited = now.name;
    was = std::move(now);
  }
  if (!page)
    m_seen.clear();
  return edited;
}

void LoadOwnControls()
{
  if (s_own_loaded.exchange(true))
  {
    if (s_keep_pending.exchange(false) && Orca::ActiveProfile())
      KeepOwnControls(Events::OwnControls());
    return;
  }
  std::optional<std::vector<u8>> profile;
  const char* from = "";
  bool kept = false;
  if (const char* env = std::getenv("ORCA_CONTROLS"); env && *env)
  {
    profile = ParseControlsHex(StripWhitespace(env));
    from = "the app";
    if (!profile)
      NOTICE_LOG_FMT(ROLLBACK, "Name tags: ORCA_CONTROLS isn't a controls profile; ignored");
  }
  if (!profile)
  {
    if (const std::optional<std::string> text = Orca::LocalStore::KeptControls())
    {
      profile = ParseControlsHex(StripWhitespace(*text));
      from = "an earlier run";
      kept = true;
    }
  }
  if (!profile)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Name tags: this player's own controls from {}", from);
  if (kept)
    Orca::Status::Line("orca controls " + ControlsHex(*profile));
  Events::SetOwnControls(std::move(*profile));
}

bool SetOwnControlsFromApp(std::string_view hex)
{
  std::optional<std::vector<u8>> profile = ParseControlsHex(hex);
  if (!profile)
    return false;
  s_own_loaded = true;
  s_rebase_own = true;
  if (Orca::ActiveProfile())
    KeepOwnControls(*profile);
  else
    s_keep_pending = true;
  Events::SetOwnControls(std::move(*profile));
  return true;
}

std::optional<std::vector<u8>> OwnControlsReader::Read(const GuestMemory& m,
                                                       const std::vector<Events::PortInfo>& ports,
                                                       const std::vector<u8>& own, u64 resyncs)
{
  const auto mine =
      std::find_if(ports.begin(), ports.end(), [](const Events::PortInfo& p) { return !p.remote; });
  if (mine == ports.end())
    return std::nullopt;
  // Another port or a replaced memory: what the table has there is not this player's newest.
  if (m_port >= 0 && (mine->port != m_port || resyncs != m_resyncs))
  {
    m_rebase = true;
    m_on_page = false;
    m_seen.clear();
  }
  m_port = mine->port;
  m_resyncs = resyncs;
  u32 task = 0, tags = 0;
  const bool select = CharacterSelectTask(m, &task);
  const bool page = SceneIs(m, CONTROLS_PAGE);
  // The frame after the page too: its last change can come as the scene goes. Elsewhere the table
  // may be empty or reloading.
  const bool was_page = std::exchange(m_on_page, page);
  if ((!select && !page && !was_page) || !TagTable(m, &tags))
    return std::nullopt;
  // Only a tag seen on this visit can be deleted on it.
  if (page && !was_page)
    m_seen.clear();
  const u8 me = static_cast<u8>(mine->port + 1);
  // Owners are set on the character select. Until then, with nobody else here, a tag made in
  // Options is this player's.
  const bool count_unowned =
      !select && std::ranges::none_of(ports, [](const Events::PortInfo& p) { return p.remote; });
  // The main menu marks this player's tags as left behind when their port changes, and only the
  // character select gives them back. Until then such a tag of a saved name is read too.
  std::vector<std::u16string> own_names;
  for (const SavedTag& t : TagsOf(own))
    own_names.push_back(t.name);
  const auto slot_of = [&](std::u16string_view name) {
    int slot = OwnedTag(m, tags, me, name);
    if (slot < 0 && count_unowned)
      slot = OwnedTag(m, tags, 0, name);
    if (slot < 0 && count_unowned && std::ranges::find(own_names, name) != own_names.end())
      slot = OwnedTag(m, tags, OWNER_LEFT, name);
    return slot;
  };
  const auto profile_at = [&](int slot) {
    return Sanitized(TagProfile(m, tags + static_cast<u32>(slot) * TAG_SIZE));
  };
  const auto see = [&](const std::u16string& name) {
    if (std::ranges::find(m_seen, name) == m_seen.end())
      m_seen.push_back(name);
  };
  std::vector<SavedTag> saved = TagsOf(own);
  if (std::exchange(m_rebase, false))
  {
    m_stale.clear();
    for (int i = 0; i < TAG_SLOTS; ++i)
    {
      std::u16string name = TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE);
      if (Owner(m, tags, i) != me || name.empty() || OwnedTag(m, tags, me, name) != i)
        continue;
      std::vector<u8> profile = profile_at(i);
      if (std::ranges::none_of(saved, [&](const SavedTag& t) {
            return t.name == name && t.profile == profile;
          }))
      {
        m_stale.emplace_back(std::move(name), std::move(profile));
      }
    }
  }
  // A left-behind tag can also be one that somebody else left: only a change made on this visit is
  // this player's.
  if (page && !was_page)
  {
    for (const std::u16string& name : own_names)
    {
      const int slot = slot_of(name);
      if (slot < 0 || Owner(m, tags, slot) != OWNER_LEFT)
        continue;
      std::erase_if(m_stale, [&](const auto& s) { return s.first == name; });
      m_stale.emplace_back(name, profile_at(slot));
    }
  }
  const auto stale = [&](const std::u16string& name, const std::vector<u8>& profile) {
    const auto it = std::ranges::find_if(m_stale, [&](const auto& s) { return s.first == name; });
    if (it == m_stale.end())
      return false;
    if (it->second == profile)
      return true;
    // Changed since: from here on the slot counts, also when it is set back.
    m_stale.erase(it);
    return false;
  };
  std::vector<SavedTag> list;
  for (SavedTag& t : saved)
  {
    if (const int slot = slot_of(t.name); slot >= 0)
    {
      see(t.name);
      if (std::vector<u8> profile = profile_at(slot); !stale(t.name, profile))
        t.profile = std::move(profile);
    }
    else if ((select || page) && std::ranges::find(m_seen, t.name) != m_seen.end())
    {
      continue;
    }
    list.push_back(std::move(t));
  }
  for (int i = 0; i < TAG_SLOTS && list.size() < MAX_SAVED_TAGS; ++i)
  {
    std::u16string name = TagAt(m, tags + static_cast<u32>(i) * TAG_SIZE);
    if (name.empty() || Listed(list, name) || slot_of(name) != i)
      continue;
    std::vector<u8> profile = profile_at(i);
    if (stale(name, profile))
      continue;
    see(name);
    list.push_back({std::move(name), std::move(profile)});
  }
  std::vector<u8> blob = EncodeTags(list);
  if (blob == own)
    return std::nullopt;
  return blob;
}

namespace
{
void WearTestTags(GuestMemory& m, const std::vector<Events::PortInfo>& ports)
{
  static const bool s_wear = [] {
    const char* v = std::getenv("ORCA_TEST_WEAR_TAGS");
    return v && std::string_view(v) == "1";
  }();
  if (!s_wear || !TestKnobsAllowed())
    return;
  u32 task = 0, tags = 0;
  if (!CharacterSelectTask(m, &task) || !TagTable(m, &tags))
    return;
  for (const Events::PortInfo& p : ports)
  {
    if (p.port < 0 || p.port > 3 || p.name.empty())
      continue;
    const std::optional<u32> area = JoinedArea(m, task, p.port);
    if (!area)
      continue;
    const std::u16string name = BrawlTag(p.name);
    if (name.empty())
      continue;
    int slot = FindTag(m, tags, name);
    if (slot < 0)
      slot = MakeTag(m, tags, name);
    if (slot < 0)
      continue;
    if (m.Read32(*area + AREA_NAME_ID) != static_cast<u32>(slot))
    {
      m.Write32(*area + AREA_NAME_ID, static_cast<u32>(slot));
      NOTICE_LOG_FMT(ROLLBACK, "Name tags: test tag {} worn by P{} (slot {})", p.name,
                     p.port + 1, slot);
    }
  }
}
}

std::optional<std::vector<u8>> NameTagsFrame(GuestMemory& m,
                                             const std::vector<Events::PortInfo>& write_ports,
                                             const std::vector<Events::PortInfo>& ports,
                                             OwnControlsReader* reader, const std::vector<u8>& own,
                                             u64 resyncs)
{
  ApplyNameTags(m, write_ports, false);
  WearTestTags(m, write_ports);
  if (Net::ReplayScope::ViewNamesPlaying())
    ApplyNameTags(m, write_ports, true);
  if (!reader)
    return std::nullopt;
  return reader->Read(m, ports, own, resyncs);
}

void NameTagsFrameHook(const Core::CPUThreadGuard& guard,
                       const std::vector<Events::PortInfo>& write_ports,
                       const std::vector<Events::PortInfo>& ports, bool read_own)
{
  if (!BrawlRev2())
    return;
  static OwnControlsReader s_reader;
  if (read_own && s_rebase_own.exchange(false))
    s_reader.Rebase();
  GuardMemory memory(guard);
  std::optional<std::vector<u8>> changed =
      read_own ? NameTagsFrame(memory, write_ports, ports, &s_reader, Events::OwnControls(),
                               Events::Resyncs()) :
                 NameTagsFrame(memory, write_ports, ports, nullptr, {}, 0);
  if (!changed)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Name tags: this player changed their controls in the game");
  Orca::Status::Line("orca controls " + ControlsHex(*changed));
  KeepOwnControls(*changed);
  Events::SetOwnControls(std::move(*changed));
}

namespace
{
struct LentTag
{
  int slot;
  int port;
  std::u16string name;
};
// CPU thread only.
std::vector<LentTag> s_lent;
}  // namespace

WornTag ReadWornTag(const Core::CPUThreadGuard& guard, u32 slot)
{
  WornTag out;
  if (!BrawlRev2() || slot >= static_cast<u32>(TAG_SLOTS))
    return out;
  GuardMemory m(guard);
  u32 tags = 0;
  if (!TagTable(m, &tags))
    return out;
  const u32 tag = tags + slot * TAG_SIZE;
  out.name = TagAt(m, tag);
  if (out.name.empty())
    return out;
  out.profile = Sanitized(TagProfile(m, tag));
  out.worn = true;
  return out;
}

int LendTag(const Core::CPUThreadGuard& guard, int port, const WornTag& tag, std::string* note)
{
  GuardMemory m(guard);
  u32 tags = 0;
  if (!BrawlRev2() || !TagTable(m, &tags) || !TemplateReadable(m))
  {
    *note = "this game's name-tag table is not readable";
    return -1;
  }
  if (port < 0 || port > 3 || tag.name.empty() ||
      tag.name.size() > static_cast<size_t>(TAG_CHARS) ||
      tag.profile.size() != CONTROLS_PROFILE_SIZE || !ProfileValid(tag.profile.data()) ||
      std::ranges::any_of(tag.name, [](char16_t c) { return c == 0; }))
  {
    *note = "their name tag is not a valid one";
    return -1;
  }
  const u8 owner = static_cast<u8>(port + 1);
  int listed = -1, same_name = 0;
  for (int i = 0; i < TAG_SLOTS; ++i)
  {
    const u32 at = tags + static_cast<u32>(i) * TAG_SIZE;
    if (TagAt(m, at) != tag.name)
      continue;
    ++same_name;
    if (ControlsMatch(m, at, tag.profile))
    {
      *note = fmt::format("slot {} already holds it with these controls (marked for port {}; {} "
                          "slot(s) of that name)",
                          i, Owner(m, tags, i), same_name);
      return i;
    }
    if (listed < 0 && Owner(m, tags, i) == owner)
      listed = i;
  }
  if (listed >= 0)
  {
    WriteControls(m, tags + static_cast<u32>(listed) * TAG_SIZE, tag.profile);
    *note = fmt::format("slot {} was listed for their port with OTHER controls; controls put "
                        "right ({} slot(s) of that name)",
                        listed, same_name);
    return listed;
  }
  const int slot = MakeTag(m, tags, tag.name);
  if (slot < 0)
  {
    *note = fmt::format("no empty slot to lend ({} slot(s) of that name hold other controls)",
                        same_name);
    return -1;
  }
  WriteControls(m, tags + static_cast<u32>(slot) * TAG_SIZE, tag.profile);
  SetOwner(m, tags, slot, owner);
  s_lent.push_back({slot, port, tag.name});
  *note = fmt::format("LENT into empty slot {} until the fight scene ends ({} slot(s) of that "
                      "name hold other controls)",
                      slot, same_name);
  return slot;
}

int ReturnLentTags(const Core::CPUThreadGuard& guard)
{
  if (s_lent.empty())
    return 0;
  GuardMemory m(guard);
  u32 tags = 0;
  int returned = 0;
  if (TagTable(m, &tags))
  {
    for (const LentTag& lent : s_lent)
    {
      const u32 tag = tags + static_cast<u32>(lent.slot) * TAG_SIZE;
      // Only what was lent: a slot the player has since renamed or taken over stays.
      if (TagAt(m, tag) != lent.name || Owner(m, tags, lent.slot) != static_cast<u8>(lent.port + 1))
        continue;
      const u32 entry = tag - RECORDS_TAGS;
      for (u32 i = 0; i < TAG_SIZE; i += 2)
        m.Write16(entry + i, 0);
      ++returned;
    }
  }
  s_lent.clear();
  return returned;
}

}
