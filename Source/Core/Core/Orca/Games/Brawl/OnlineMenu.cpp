// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/OnlineMenu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/Replay.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Brawl/CssTitle.h"
#include "Core/Orca/Games/Brawl/MatchBlock.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/Search.h"
#include "Core/Orca/Games/Brawl/Queue.h"

namespace Orca::UX
{
namespace
{
constexpr u32 SCENE_MANAGER = 0x805A0060;
constexpr u32 MANAGER_SCENE = 0x4;
constexpr u32 MANAGER_SEQUENCE = 0x10;
constexpr u32 MANAGER_EXIT_CODE = 0x284;
constexpr u32 MANAGER_STEP = 0x288;
constexpr u32 SCENE_NAME_MAX = 32;

bool Pointer(const GuestMemory& m, u32 p)
{
  return p % 4 == 0 && m.Valid(p);
}

std::string ReadManagerName(const GuestMemory& m, u32 field)
{
  if (!Pointer(m, SCENE_MANAGER))
    return {};
  const u32 manager = m.Read32(SCENE_MANAGER);
  if (!Pointer(m, manager + field))
    return {};
  const u32 object = m.Read32(manager + field);
  if (!Pointer(m, object))
    return {};
  const u32 name = m.Read32(object);
  std::string out;
  for (u32 i = 0; i < SCENE_NAME_MAX && m.Valid(name + i); ++i)
  {
    const char c = static_cast<char>(m.Read8(name + i));
    if (c == '\0')
      return out;
    out.push_back(c);
  }
  return {};
}

bool BrawlExecutable()
{
  return Builtin().Active();
}
}

std::string ReadSceneName(const GuestMemory& m)
{
  return ReadManagerName(m, MANAGER_SCENE);
}

std::string ReadSequenceName(const GuestMemory& m)
{
  return ReadManagerName(m, MANAGER_SEQUENCE);
}

std::string DescribeSceneRead(const GuestMemory& m)
{
  if (!Pointer(m, SCENE_MANAGER))
    return "the scene manager's address is not readable";
  const u32 manager = m.Read32(SCENE_MANAGER);
  if (!Pointer(m, manager + MANAGER_SCENE))
    return fmt::format("scene manager {:08x} is not readable", manager);
  const u32 object = m.Read32(manager + MANAGER_SCENE);
  const u32 name = Pointer(m, object) ? m.Read32(object) : 0;
  const u32 step = Pointer(m, manager + MANAGER_STEP) ? m.Read32(manager + MANAGER_STEP) : 0;
  return fmt::format("scene manager {:08x}, scene {:08x}, name at {:08x} \"{}\", sequence \"{}\", "
                     "step {:08x}",
                     manager, object, name, ReadSceneName(m), ReadSequenceName(m), step);
}

MenuState ReadMenuState(const GuestMemory& m)
{
  MenuState state;
  const std::string scene = ReadSceneName(m);
  if (scene == "muMenuMain")
    state.where = MenuState::Where::Menu;
  else if (scene == "scMemoryChange")
    state.where = MenuState::Where::Leaving;
  if (state.where != MenuState::Where::Other)
  {
    const u32 manager = m.Read32(SCENE_MANAGER);
    if (Pointer(m, manager + MANAGER_EXIT_CODE))
      state.exit_code = m.Read32(manager + MANAGER_EXIT_CODE);
  }
  return state;
}

std::optional<OnlinePick> PickForExitCode(u32 exit_code)
{
  switch (exit_code)
  {
  case 24:
  case 25:
  case 26:
  case 27:
    return OnlinePick::Friends;
  case 30:
    return OnlinePick::Casual;
  case 31:
    return OnlinePick::Ranked;
  default:
    return std::nullopt;
  }
}

std::optional<OnlinePick> OnlineMenuReader::Boundary(const MenuState& state, bool resimulating,
                                                     bool alone, u64 resyncs)
{
  m_busy.reset();
  if (resimulating)
    return std::nullopt;
  using Where = MenuState::Where;
  if (!m_started || resyncs != m_resyncs)
  {
    m_started = true;
    m_resyncs = resyncs;
    m_from_menu = state.where == Where::Menu;
    m_seen = state.where == Where::Leaving;
    return std::nullopt;
  }
  switch (state.where)
  {
  case Where::Menu:
    m_from_menu = true;
    m_seen = false;
    return std::nullopt;
  case Where::Other:
    m_from_menu = false;
    m_seen = false;
    return std::nullopt;
  case Where::Leaving:
    break;
  }
  if (!m_from_menu || m_seen || state.exit_code == 0)
    return std::nullopt;
  m_seen = true;
  const std::optional<OnlinePick> pick = PickForExitCode(state.exit_code);
  if (!pick)
    return std::nullopt;
  if (!alone)
  {
    m_busy = pick;
    return std::nullopt;
  }
  return pick;
}

std::optional<OnlinePick> OnlineMenuReader::TakeBusyPick()
{
  return std::exchange(m_busy, std::nullopt);
}

namespace
{
bool s_on_menus = false;
std::optional<OnlinePick> s_leaving_pick;
std::optional<OnlinePick> s_css_pick;
std::optional<OnlinePick> s_lobby_pick;
}

std::optional<OnlinePick> TakeLobbyPick()
{
  return std::exchange(s_lobby_pick, std::nullopt);
}

bool MenusScene(std::string_view scene, std::string_view sequence)
{
  return (scene == "muMenuMain" || scene == "scSelctCharacter") && !SequenceHoldsDropIn(sequence);
}

bool OnTheMenus()
{
  return s_on_menus;
}

std::optional<OnlinePick> QueuePickForCssCode(u32 code)
{
  const std::optional<OnlinePick> pick = PickForExitCode(code);
  if (pick == OnlinePick::Friends)
    return std::nullopt;
  return pick;
}

std::optional<OnlinePick> CssPick()
{
  return s_css_pick;
}

bool PickStands(OnlinePick pick)
{
  return s_leaving_pick == pick || s_css_pick == pick;
}

void ReadOnlineMenu(const Core::CPUThreadGuard& guard, bool resimulating, bool alone)
{
  s_lobby_pick.reset();
  if (resimulating || !BrawlExecutable())
    return;
  static OnlineMenuReader s_reader;
  GuardMemory memory(guard);
  const MenuState state = ReadMenuState(memory);
  const std::string scene = ReadSceneName(memory);
  s_on_menus = MenusScene(scene, ReadSequenceName(memory));
  s_leaving_pick = state.where == MenuState::Where::Leaving ?
                       QueuePickForCssCode(state.exit_code) :
                       std::nullopt;
  s_css_pick = scene == "scSelctCharacter" ? QueuePickForCssCode(CssTitle::ReadPick(memory)) :
                                             std::nullopt;
  if (const auto pick = s_reader.Boundary(state, false, alone, Orca::Events::Resyncs()))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: exit code {}: orca menu {}", state.exit_code,
                   MenuEventText(*pick, Orca::Status::Cap("host")));
    AnnounceOnlinePick(*pick);
    return;
  }
  if (const auto busy = s_reader.TakeBusyPick(); busy && *busy != OnlinePick::Friends)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Online menu: exit code {} ({}) while this game isn't alone",
                   state.exit_code, MenuEventText(*busy, true));
    s_lobby_pick = busy;
  }
  if (alone && state.where == MenuState::Where::Menu &&
      (Search::Current() != Search::State::None || QueueApp::Active()))
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Online menu: back on the main menu while searching: orca menu cancel");
    AnnounceMenuCancel();
  }
}

namespace
{
std::atomic<bool> s_drop_in_held{false};
FightHoldLatch s_fight_in_progress;
std::atomic<bool> s_training{false};

bool IsVersusSequence(std::string_view sequence)
{
  constexpr std::array<std::string_view, 4> versus{"sqVsMelee", "sqSpMelee", "sqToMelee",
                                                    "sqQuMelee"};
  return std::ranges::find(versus, sequence) != versus.end();
}
}

bool SequenceHoldsDropIn(std::string_view sequence)
{
  constexpr std::array<std::string_view, 16> held{
      "sqSingleSimple", "sqSingleAllstar", "sqSingleBoss",  "sqEvent",
      "sqTraining",     "sqHomerun",       "sqTargetBreak", "sqKumite",
      "sqAdventure",    "sqCoinShooter",   "sqCoinshooter", "sqEdit",
      "sqReplay",       "sqTyFigDisp",     "sqChallenger",  "sqDebugDefault"};
  return std::ranges::find(held, sequence) != held.end();
}

bool FightHoldsDropIn(std::string_view scene, std::string_view sequence, bool held)
{
  if (sequence == "sqToMelee" || sequence == "sqQuMelee" || MenusScene(scene, sequence))
    return false;
  return held || (IsVersusSequence(sequence) && (scene == "scMelee" || scene == "scVsResult"));
}

bool FightInProgress()
{
  return s_fight_in_progress.Held();
}

void ResetFightHold()
{
  s_fight_in_progress.Reset();
}

bool DropInHeld()
{
  return s_drop_in_held.load();
}

bool InTraining()
{
  return s_training.load(std::memory_order_relaxed);
}

bool ReadTraining(const GuestMemory& m)
{
  return ReadSequenceName(m) == "sqTraining";
}

namespace FriendsMove
{
namespace
{
bool IsKeypadTask(const GuestMemory& m, u32 task)
{
  if (!Pointer(m, task))
    return false;
  const u32 name = m.Read32(task);
  for (u32 i = 0; i <= KEYPAD_TASK.size(); ++i)
  {
    if (!m.Valid(name + i))
      return false;
    const char want = i < KEYPAD_TASK.size() ? KEYPAD_TASK[i] : '\0';
    if (static_cast<char>(m.Read8(name + i)) != want)
      return false;
  }
  return true;
}
}

bool KeypadOpen(const GuestMemory& m, u32 menu)
{
  if (!Pointer(m, menu + MENU_TASK))
    return false;
  const u32 own = m.Read32(menu + MENU_TASK);
  for (const u32 link : {TASK_NEXT, TASK_PREV})
  {
    u32 task = own;
    for (int i = 0; i < TASK_WALK_MAX && Pointer(m, task) && Pointer(m, task + link); ++i)
    {
      if (IsKeypadTask(m, task))
        return true;
      task = m.Read32(task + link);
    }
  }
  return false;
}

int FirstFriendFrame()
{
  return Orca::Mod::ActiveMod() ? static_cast<int>(Orca::Mod::FirstKeyframeFrame()) :
                                  FIRST_FRIEND_FRAME;
}

Outputs Decide(const Inputs& in)
{
  namespace B = MatchBlock;
  const u8 FRIEND_PORTS = static_cast<u8>(0x0F & ~(1u << Orca::Online::SeatPort(0)));
  Outputs out;
  const bool kept = in.tag == B::FRIENDS_TAG_VALUE;
  if (!kept && !(in.plugged & FRIEND_PORTS))
    return out;
  out.keep = true;
  const u8 seen = kept                          ? in.seen :
                  in.frame < FirstFriendFrame() ? in.plugged :
                                                  static_cast<u8>(in.plugged & ~FRIEND_PORTS);
  bool pending = kept && in.pending != 0;
  if (in.plugged & ~seen & FRIEND_PORTS)
    pending = true;
  if (!(in.plugged & FRIEND_PORTS) || in.queue || IsVersusSequence(in.sequence))
    pending = false;
  const bool menu = in.scene == "muMenuMain" && in.step == STEP_RUNNING && in.menu_built &&
                    !in.keypad && in.exit_code == 0 && in.frame >= 0;
  const u32 since = kept ? in.menu_since : 0;
  out.menu_since = pending && menu ? (since != 0 ? since : static_cast<u32>(in.frame) + 1) : 0;
  if (out.menu_since != 0 &&
      static_cast<u32>(in.frame) + 1 - out.menu_since >= MENU_SETTLE_FRAMES)
  {
    out.move = true;
    pending = false;
    out.menu_since = 0;
  }
  out.seen = in.plugged;
  out.pending = pending ? 1 : 0;
  return out;
}

bool Frame(const Core::CPUThreadGuard& guard, int frame, bool resimulating,
           const std::vector<Events::PortInfo>& ports)
{
  namespace B = MatchBlock;
  if (!BrawlExecutable())
    return false;
  GuardMemory m(guard);
  Inputs in;
  in.sequence = ReadSequenceName(m);
  static const std::pair<int, int> s_test_hold = [] {
    const char* v = std::getenv("ORCA_TEST_HOLD");
    int from = -1, to = -1;
    if (v && std::sscanf(v, "%d-%d", &from, &to) != 2)
      from = to = -1;
    return std::pair(from, to);
  }();
  if (!resimulating)
  {
    static bool s_test_hold_over = false;
    if (frame >= s_test_hold.second)
      s_test_hold_over = true;
    const bool test_hold = !s_test_hold_over && frame >= s_test_hold.first &&
                           frame < s_test_hold.second && TestKnobsAllowed();
    s_drop_in_held = SequenceHoldsDropIn(in.sequence) || test_hold;
    s_fight_in_progress.Observe(ReadSceneName(m), in.sequence);
    s_training.store(in.sequence == "sqTraining", std::memory_order_relaxed);
  }
  if (!BrawlGame::UsesFreeSpace(Builtin().Describe()))
    return false;
  in.present = B::Present(m) && m.Valid(B::FRIENDS) && m.Valid(B::FRIENDS_END - 1);
  if (!in.present || !Pointer(m, SCENE_MANAGER))
    return false;
  const u32 manager = m.Read32(SCENE_MANAGER);
  if (!Pointer(m, manager + MANAGER_EXIT_CODE) || !Pointer(m, manager + MANAGER_STEP))
    return false;
  for (const Events::PortInfo& p : ports)
  {
    if (p.port >= 0 && p.port < 4)
      in.plugged |= static_cast<u8>(1 << p.port);
  }
  static const bool s_launcher_match = [] {
    const char* value = std::getenv("ORCA_QUEUED_MATCH");
    return (value && std::string_view(value) == "1") || Orca::Online::TournamentBestOf() != 0;
  }();
  in.queue = !s_launcher_match && m.Read32(B::MAGIC) == B::MAGIC_VALUE &&
             m.Read8(B::VERSION) == B::VERSION_VALUE && m.Read8(B::MODE) != B::MODE_NONE;
  // Local menus (stage 3d-3): no fresh start takes a casual or ranked room's games off the main
  // menu together; each PC's own menu leaves when the other player's port is plugged in, exactly
  // as a private room's does, by the exit its room's header names. The mode is Orca::LocalMenus()
  // (Profile.cpp: ORCA_LOCAL_MENUS forces it, otherwise ranked rooms only), the same answer
  // OnlineMatch and the frame boundary use.
  static const bool s_local_menus = Orca::LocalMenus();
  u32 exit = EXIT_WITH_FRIENDS;
  if (s_local_menus && in.queue)
  {
    exit = m.Read8(B::MODE) == 2 ? Orca::Net::MENU_EXIT_RANKED : Orca::Net::MENU_EXIT_CASUAL;
    in.queue = false;
  }
  in.scene = ReadSceneName(m);
  in.step = m.Read32(manager + MANAGER_STEP);
  in.exit_code = m.Read32(manager + MANAGER_EXIT_CODE);
  if (in.scene == "muMenuMain")
  {
    const u32 menu = m.Read32(manager + MANAGER_SCENE);
    in.menu_built = m.Valid(menu + MENU_BUILT) && m.Read8(menu + MENU_BUILT) != 0;
    in.keypad = in.menu_built && KeypadOpen(m, menu);
  }
  in.frame = frame;
  in.tag = m.Read8(B::FRIENDS_TAG);
  in.seen = m.Read8(B::FRIENDS_SEEN);
  in.pending = m.Read8(B::FRIENDS_PENDING);
  in.menu_since = m.Read32(B::FRIENDS_MENU_SINCE);
  const Outputs out = Decide(in);
  if (!out.keep)
    return false;
  const bool kept_tag = in.tag == B::FRIENDS_TAG_VALUE;
  const auto put8 = [&](u32 address, u8 value) {
    if (m.Read8(address) != value)
      m.Write8(address, value);
  };
  if (!kept_tag)
    put8(B::FRIENDS_SEATS, 0);
  put8(B::FRIENDS_SEEN, out.seen);
  put8(B::FRIENDS_PENDING, out.pending);
  if (m.Read32(B::FRIENDS_MENU_SINCE) != out.menu_since)
    m.Write32(B::FRIENDS_MENU_SINCE, out.menu_since);
  put8(B::FRIENDS_TAG, B::FRIENDS_TAG_VALUE);
  if (!out.move)
    return false;
  m.Write32(manager + MANAGER_EXIT_CODE, exit);
  m.Write32(manager + MANAGER_STEP, STEP_EXIT);
  if (!resimulating)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Online menu: frame {}: a friend plugged in, the main menu goes to {} "
                   "character select (exit code {})",
                   frame,
                   exit == EXIT_WITH_FRIENDS ? "With Friends'" :
                                               "the room's own (local menus, by its header)",
                   exit);
  }
  return true;
}
}

namespace FreshMove
{
namespace
{
Seen s_seen;
}

Seen Read(const GuestMemory& m)
{
  Seen seen;
  if (!Pointer(m, SCENE_MANAGER))
    return seen;
  const std::string scene = ReadSceneName(m);
  if (scene == "scSelctCharacter")
  {
    seen.css = Queue::CssTaskReadable(m);
    return seen;
  }
  if (scene != "muMenuMain")
    return seen;
  const u32 manager = m.Read32(SCENE_MANAGER);
  if (!Pointer(m, manager + MANAGER_EXIT_CODE) || !Pointer(m, manager + MANAGER_STEP))
    return seen;
  const u32 menu = m.Read32(manager + MANAGER_SCENE);
  seen.menu_built = m.Read32(manager + MANAGER_STEP) == FriendsMove::STEP_RUNNING &&
                    m.Read32(manager + MANAGER_EXIT_CODE) == 0 &&
                    m.Valid(menu + FriendsMove::MENU_BUILT) &&
                    m.Read8(menu + FriendsMove::MENU_BUILT) != 0;
  return seen;
}

bool Apply(GuestMemory& m, u32 exit)
{
  if (!Orca::Net::ValidMenuExit(exit) || !Read(m).menu_built)
    return false;
  const u32 manager = m.Read32(SCENE_MANAGER);
  m.Write32(manager + MANAGER_EXIT_CODE, exit);
  m.Write32(manager + MANAGER_STEP, FriendsMove::STEP_EXIT);
  return true;
}

u32 RngSeed(u32 seed, u32 rng)
{
  u32 h = seed ^ (rng * 0x9E3779B9u);
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  h *= 0xC2B2AE35u;
  h ^= h >> 16;
  return h & 0x7FFFFFFFu;
}

bool ApplySeed(GuestMemory& m, u32 seed)
{
  if (seed == 0)
    return false;
  for (const u32 rng : {RNG_DEFAULT, RNG_MENU})
  {
    if (!m.Valid(rng) || !m.Valid(rng + RNG_SEED + 3) || m.Read32(rng) != RNG_VTABLE)
      return false;
  }
  for (const u32 rng : {RNG_DEFAULT, RNG_MENU})
    m.Write32(rng + RNG_SEED, RngSeed(seed, rng));
  return true;
}

std::optional<MenuSongPick> PickMenuSong(GuestMemory& m, u32 seed)
{
  constexpr u32 MOST_SONGS = 512;
  constexpr u32 MOST_FIRST_INDEX = 0xFFFF;
  if (seed == 0 || !m.Valid(MUSIC_MANAGER) || !m.Valid(MUSIC_MANAGER + 3))
    return std::nullopt;
  const u32 manager = m.Read32(MUSIC_MANAGER);
  const u32 first_slot = manager + MUSIC_LIST_FIRST + MUSIC_MENU_LIST * 4;
  if (!m.Valid(manager) || !m.Valid(manager + MUSIC_MENU_SONG + 3) || !m.Valid(first_slot + 3))
    return std::nullopt;
  const u32 table = m.Read32(manager);
  const u32 first_index = m.Read32(first_slot);
  if (first_index > MOST_FIRST_INDEX)
    return std::nullopt;
  const u32 song_before = m.Read32(manager + MUSIC_MENU_SONG);
  std::vector<std::pair<u32, u32>> songs;
  u32 weight_total = 0;
  bool before_listed = false;
  bool list_ended = false;
  for (u32 i = 0; i < MOST_SONGS && !list_ended; ++i)
  {
    const u32 entry = table + (first_index + i) * MUSIC_ENTRY_BYTES;
    if (!m.Valid(entry) || !m.Valid(entry + MUSIC_ENTRY_BYTES - 1))
      return std::nullopt;
    if (m.Read8(entry + MUSIC_ENTRY_LIST) != MUSIC_MENU_LIST)
    {
      list_ended = true;
      continue;
    }
    const u32 song = m.Read32(entry);
    const u32 weight = m.Read8(entry + MUSIC_ENTRY_WEIGHT);
    before_listed = before_listed || song == song_before;
    songs.emplace_back(song, weight);
    weight_total += weight;
  }
  if (!list_ended || !before_listed || weight_total == 0)
    return std::nullopt;
  u32 roll = RngSeed(seed, MUSIC_MANAGER) % weight_total;
  for (const auto& [song, weight] : songs)
  {
    if (roll < weight)
    {
      m.Write32(manager + MUSIC_MENU_SONG, song);
      return MenuSongPick{song_before, song, static_cast<int>(songs.size()), weight_total};
    }
    roll -= weight;
  }
  return std::nullopt;
}

void Frame(const Core::CPUThreadGuard& guard, int frame)
{
  if (!BrawlExecutable())
  {
    s_seen = {};
    return;
  }
  GuardMemory m(guard);
  const Orca::Net::ReplayFrame* const record = Orca::Net::ReplayScope::Current();
  if (record && record->seed != 0)
  {
    if (ApplySeed(m, record->seed))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Online menu: frame {}: the game's random numbers start from this "
                     "history's seed {:08x}",
                     frame, record->seed);
      if (const std::optional<MenuSongPick> pick = PickMenuSong(m, record->seed))
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Online menu: frame {}: the menu song changes from {:04x} to {:04x} ({} "
                       "songs, weights add up to {})",
                       frame, pick->before, pick->after, pick->songs, pick->weight_total);
      }
      else
      {
        NOTICE_LOG_FMT(ROLLBACK, "Online menu: frame {}: the menu song stays (its list was not "
                                 "found)",
                       frame);
      }
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK,
                   "Online menu: frame {}: this history's seed found no random number "
                   "generators to start",
                   frame);
    }
  }
  if (record && record->menu_exit != 0)
  {
    if (Apply(m, record->menu_exit))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Online menu: frame {}: a fresh start leaves the main menu (exit "
                               "code {})",
                     frame, record->menu_exit);
    }
    else
    {
      NOTICE_LOG_FMT(ROLLBACK, "Online menu: frame {}: a fresh start's exit code {} found no built "
                             "main menu to leave",
                   frame, record->menu_exit);
    }
  }
  if (Orca::Music::WaitingForMenuSong())
  {
    bool menu_song_playing = true;
    if (m.Valid(MUSIC_MANAGER) && m.Valid(MUSIC_MANAGER + 3))
    {
      const u32 manager = m.Read32(MUSIC_MANAGER);
      if (m.Valid(manager + MUSIC_CURRENT_SONG) && m.Valid(manager + MUSIC_MENU_SONG + 3))
      {
        menu_song_playing =
            m.Read32(manager + MUSIC_CURRENT_SONG) == m.Read32(manager + MUSIC_MENU_SONG);
      }
    }
    Orca::Music::NoteMenuSong(menu_song_playing);
  }
  s_seen = Read(m);
}

Seen LastSeen()
{
  return s_seen;
}

bool Supported()
{
  return !Builtin().Describe().id.empty();
}
}
}
