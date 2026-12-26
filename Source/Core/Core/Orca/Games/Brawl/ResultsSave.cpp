// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ResultsSave.h"

#include <atomic>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Status.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/System.h"

namespace Orca::UX::ResultsSave
{
namespace
{
constexpr u32 GAME_GLOBAL = 0x805A00E0;
constexpr u32 GLOBAL_RESULT_INFO = 0x18;
constexpr u32 RESULT_PAD = 0x28;  // of a slot: the port it was played on, from 1; 0 = nobody
constexpr u32 RESULT_PORT_SIZE = 0x2AC;
constexpr int PORTS = 4;
constexpr int MOST_PRESS_NOTES = 20;

constexpr int STATE_UNDECIDED = 0;
constexpr int STATE_ON = 1;
constexpr int STATE_OFF = 2;
std::atomic<int> s_state{STATE_UNDECIDED};
std::atomic<bool> s_key_first{false};

struct PendingPress
{
  int frame = 0;
  int port = 0;
  bool local = false;
};
std::vector<PendingPress> s_pending;
int s_frame = -1;
u8 s_local_ports = 0;
std::string s_room;
std::string s_game;  // "": no online game is known
u8 s_reported = 0;   // the current game's ports
bool s_no_game_said = false;
int s_press_notes = 0;

bool Pointer(const GuestMemory& m, u32 p)
{
  return p % 4 == 0 && m.Valid(p);
}

// The port results slot `slot` was played on, or -1.
int ReadPort(const GuestMemory& m, u32 slot)
{
  if (!Pointer(m, GAME_GLOBAL))
    return -1;
  const u32 global = m.Read32(GAME_GLOBAL);
  if (!Pointer(m, global + GLOBAL_RESULT_INFO))
    return -1;
  const u32 info = m.Read32(global + GLOBAL_RESULT_INFO);
  const u32 pad = info + RESULT_PAD + slot * RESULT_PORT_SIZE;
  if (!Pointer(m, info) || !m.Valid(pad))
    return -1;
  return static_cast<int>(m.Read8(pad)) - 1;
}
}  // namespace

bool Decide(u32 prompt_word, u32 press_word)
{
  std::string why;
  if (!SessionActive())
    why = "not an online session";
  else if (Mod::LocalPackRequested())
    why = "a local pack";
  else if (ReplayPlayback::Requested())
    why = "replay playback";
  else if (GetEnv("ORCA_RESULTS_SAVE") == "0")
    why = "ORCA_RESULTS_SAVE=0";
  else if (prompt_word != PROMPT_WORD)
    why = fmt::format("word at {:08X} is {:08X}, expected {:08X}", PROMPT, prompt_word, PROMPT_WORD);
  else if (press_word != PRESS_WORD)
    why = fmt::format("word at {:08X} is {:08X}, expected {:08X}", PRESS, press_word, PRESS_WORD);
  int before = STATE_UNDECIDED;
  if (why.empty() && !s_state.compare_exchange_strong(before, STATE_ON) && before == STATE_OFF)
    why = s_key_first ? "the room key was built first" : "it was off before";
  if (!why.empty())
  {
    s_state = STATE_OFF;
    NOTICE_LOG_FMT(ROLLBACK, "Results save: off: {}", why);
    return false;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Results save: on (prompt and Z hooks)");
  return true;
}

bool On()
{
  return s_state == STATE_ON;
}

bool KeyOn()
{
  int before = STATE_UNDECIDED;
  if (s_state.compare_exchange_strong(before, STATE_OFF))
  {
    s_key_first = true;
    if (SessionActive())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Results save: WARNING: the room key was built before the hooks were "
                               "decided: off");
    }
  }
  return On();
}

void Frame(int frame, u8 local_ports)
{
  s_frame = frame;
  s_local_ports = local_ports;
  std::erase_if(s_pending, [frame](const PendingPress& press) { return press.frame >= frame; });
}

void Press(const Core::CPUThreadGuard& guard)
{
  const u32 slot = guard.GetSystem().GetPPCState().gpr[28];
  NotePress(static_cast<int>(slot),
            slot < static_cast<u32>(PORTS) ? ReadPort(GuardMemory(guard), slot) : -1);
}

void NotePress(int slot, int port)
{
  const bool valid = slot >= 0 && slot < PORTS && port >= 0 && port < PORTS;
  const bool local = valid && (s_local_ports & (1 << port)) != 0;
  if (s_press_notes < MOST_PRESS_NOTES)
  {
    ++s_press_notes;
    NOTICE_LOG_FMT(ROLLBACK, "Results save: Z on the results screen: slot {} port {} frame {} local {}",
                   slot, port, s_frame, local ? 1 : 0);
  }
  if (valid)
    s_pending.push_back({s_frame, port, local});
}

void GameBegan(const std::string& room, const std::string& g)
{
  s_room = room;
  s_game = g;
  s_reported = 0;
  s_no_game_said = false;
}

void FightBegan()
{
  GameBegan({}, {});
}

void Forget()
{
  GameBegan({}, {});
  s_pending.clear();
}

void Settle(int end)
{
  for (const PendingPress& press : std::exchange(s_pending, {}))
  {
    if (press.frame >= end)
    {
      s_pending.push_back(press);
      continue;
    }
    if (!press.local)
      continue;
    if (s_game.empty())
    {
      if (!std::exchange(s_no_game_said, true))
      {
        NOTICE_LOG_FMT(ROLLBACK, "Results save: port {} pressed Z, but no online game is known: "
                                 "nothing is saved",
                       press.port);
      }
      continue;
    }
    const u8 bit = static_cast<u8>(1 << press.port);
    if (s_reported & bit)
      continue;
    s_reported |= bit;
    // Somebody who watches a stream has no say in what is kept.
    if (Rollback::ReplayStream::ProductMode())
      continue;
    picojson::object o;
    o["g"] = picojson::value(s_game);
    o["room"] = picojson::value(s_room);
    o["port"] = picojson::value(static_cast<double>(press.port));
    const bool told = Orca::Status::Ui("save-key", picojson::value(o).serialize());
    NOTICE_LOG_FMT(ROLLBACK, "Results save: save-key sent: game {} room {} port {} frame {} launcher {}",
                   s_game, s_room, press.port, press.frame, told ? 1 : 0);
  }
}

void ResetForTest()
{
  Forget();
  s_state = STATE_UNDECIDED;
  s_key_first = false;
  s_frame = -1;
  s_local_ports = 0;
  s_press_notes = 0;
}
}  // namespace Orca::UX::ResultsSave
