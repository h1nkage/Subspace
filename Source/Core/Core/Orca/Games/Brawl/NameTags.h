// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Session/Events.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::UX
{
constexpr int TAG_CHARS = 5;
constexpr int TAG_SLOTS = 120;

std::u16string BrawlTag(std::string_view username, bool view_names = false);

constexpr u32 CONTROLS_LAYOUT_SIZE = 0x2D;
constexpr u32 CONTROLS_PROFILE_SIZE = 1 + CONTROLS_LAYOUT_SIZE;

int ApplyNameTags(GuestMemory& memory, const std::vector<Events::PortInfo>& ports,
                  bool view_names = false);

std::string ControlsHex(const std::vector<u8>& profile);
std::optional<std::vector<u8>> ParseControlsHex(std::string_view hex);
bool ControlsValid(const std::vector<u8>& profile);

std::vector<u8> ReadOwnControls(const GuestMemory& memory, int port, std::string_view own_name,
                                std::u16string* last_worn, std::u16string* read_tag = nullptr,
                                std::u16string* last_edited = nullptr);

class ControlsPageEdits
{
public:
  std::optional<std::u16string> Next(const GuestMemory& memory);

private:
  struct Seen
  {
    std::u16string name;
    std::vector<u8> profile;
  };
  std::vector<Seen> m_seen;
};

class OwnControlsWatch
{
public:
  void Rebase() { m_rebase = true; }
  std::optional<std::vector<u8>> Next(const std::vector<u8>& read, std::u16string_view tag,
                                      const std::vector<u8>& own, bool is_default);

private:
  std::vector<u8> m_last;
  std::u16string m_tag;
  bool m_rebase = false;
};

class OwnControlsReader
{
public:
  // The own controls came from outside the game: the table's older buttons don't replace them.
  void Rebase() { m_rebase = true; }
  std::optional<std::vector<u8>> Read(const GuestMemory& memory,
                                      const std::vector<Events::PortInfo>& ports,
                                      const std::vector<u8>& own, u64 resyncs);

private:
  std::u16string m_last_worn;
  std::u16string m_last_edited;
  ControlsPageEdits m_edits;
  OwnControlsWatch m_watch;
  std::vector<std::u16string> m_seen;
  // This player's slots as a rebase found them, where they differ from the own controls: not a
  // change of theirs until they change.
  std::vector<std::pair<std::u16string, std::vector<u8>>> m_stale;
  u64 m_resyncs = 0;
  int m_port = -1;
  bool m_on_page = false;
  bool m_rebase = false;
};

std::optional<std::vector<u8>> NameTagsFrame(GuestMemory& memory,
                                             const std::vector<Events::PortInfo>& write_ports,
                                             const std::vector<Events::PortInfo>& ports,
                                             OwnControlsReader* reader, const std::vector<u8>& own,
                                             u64 resyncs);

void NameTagsFrameHook(const Core::CPUThreadGuard& guard,
                       const std::vector<Events::PortInfo>& write_ports,
                       const std::vector<Events::PortInfo>& ports, bool read_own);

// Local menus (stage 3d): the name tag a player wears into a fight travels as content. A fight's
// player entry holds only a slot number of that PC's own tag table, and the game reads the
// player's controls from that slot.
struct WornTag
{
  bool worn = false;
  std::u16string name;
  std::vector<u8> profile;  // rumble, then the 0x2D layout bytes (the synced bits only)
};
// The tag in this PC's table at `slot`; not worn when the slot is none or empty.
WornTag ReadWornTag(const Core::CPUThreadGuard& guard, u32 slot);
// A slot of this PC's table that holds the other player's tag for the fight: one that already
// has the name and the controls, else the one listed for their port with the controls put right,
// else an empty one filled in ("lent", given back by ReturnLentTags). -1 when there is none.
// `note` says which, for the log.
int LendTag(const Core::CPUThreadGuard& guard, int port, const WornTag& tag, std::string* note);
// Empties the slots LendTag filled that still hold the lent tag. Returns how many.
int ReturnLentTags(const Core::CPUThreadGuard& guard);

void LoadOwnControls();
bool SetOwnControlsFromApp(std::string_view hex);
}
