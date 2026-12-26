// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The read hold (Rollback::Region::ReadHold*, Orca::ReadHold*) and replay playback's counterpart
// (Rollback::Region::RunReplayIoWait): the guard against later changes breaking either.
//
// Three suites:
//   OrcaReadHoldSwitch: the switch texts and numbers, as functions of plain values.
//   OrcaReadHoldLive:   the live hold, driven through its five entry points against a made-up
//                       game in guest memory (gfFileIOManager's two queues, the requests, the
//                       replay recorder, the fight scene's flags, the schedule's own memory).
//   OrcaReadHoldReplay: RunReplayIoWait against the same made-up game: the loop-top-wait latch,
//                       the wait that reads a held read to the end, its counters.
// The game side is played by the test: `Finish` is the loader thread ending a disc read, `Deliver`
// is the game's own update taking a read out of its queues.
//
// A fourth, OrcaReadHoldWait: what the live loop-top wait (RunIoWait) still waits for with the
// hold on. A fifth and a sixth (2026-12-26, the two desync fixes): OrcaFightStartGuard, the rule of
// the guard flag at a loop top, and OrcaMenuIoWait, stage select's load wait.
//
// N is always asked from ReadHoldFramesForBytes. This file sets ORCA_READ_HOLD_FRAMES=size for
// the whole test process before anything runs (s_size_rule_set below), so with the hold on (the
// default) N still follows the files' size here: with one length for every load, the
// tests of an event's size in all and of an older event kept first would pass whatever the code
// did. Those tests assert the size rule is in use.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Games/Brawl/FreeSpace.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/LoopTop.h"
#include "Core/Rollback/MatchSync.h"
#include "Core/System.h"

namespace
{
namespace Region = Rollback::Region;

// Before any test of the process, and so before Orca::ReadHoldFrames() reads the switch once:
// N from the size whenever the hold is on. Nothing else reads this switch (off, N is 0 anyway).
const bool s_size_rule_set = [] {
#ifdef _WIN32
  return _putenv_s("ORCA_READ_HOLD_FRAMES", "size") == 0;
#else
  return setenv("ORCA_READ_HOLD_FRAMES", "size", 1) == 0;
#endif
}();

constexpr u64 MIB = 1048576;

// ---------------------------------------------------------------------------------------------
// The made-up game. Field offsets are the ones GameplayRegion.cpp reads.

// Fixed addresses of Brawl (rev 2).
constexpr u32 MANAGER_PTR = 0x8059FFF4;        // g_gfFileIOManager
constexpr u32 IP_SWITCH_PTR = 0x805A00D0;      // g_ipSwitch
constexpr u32 SCENE_MANAGER_PTR = 0x805A0060;  // gfSceneManager
constexpr u32 GAME_FRAME = 0x901812A4;         // g_GameFrame.frameCounter
constexpr u32 FILE_IO_UPDATE = 0x80022F84;     // gfFileIOManager::update
constexpr u32 VI_WAIT_FOR_RETRACE = 0x801E892C;
// Where the test puts the objects.
constexpr u32 MANAGER = 0x80900000;
constexpr u32 PENDING_QUEUE = 0x80900100;
constexpr u32 DONE_QUEUE = 0x80900140;
constexpr u32 PENDING_LIST = 0x80900200;
constexpr u32 DONE_LIST = 0x80900600;
constexpr u32 IP_SWITCH = 0x80901000;
constexpr u32 RECORDER = 0x80901100;
constexpr u32 SCENE_MANAGER = 0x80901200;
constexpr u32 SCENE = 0x80901300;
constexpr u32 SCENE_NAME = 0x80901400;
constexpr u32 OPERATOR_INFO = 0x80901500;
constexpr u32 OPERATOR_NAME = 0x80901700;
constexpr u32 REQUESTS = 0x80902000;
constexpr u32 REQUEST_STEP = 0x100;
constexpr u32 REQUEST_SLOTS = 64;
constexpr u32 OBJECTS_BEGIN = 0x80900000;
constexpr u32 OBJECTS_BYTES = 0x8000;

// gfFileIORequest.
constexpr u8 HELD = 0x02;      // +0x17: held for the replay
constexpr u8 RELEASED = 0x01;  // +0x17: released by the game's replay player
constexpr u8 DONE = 0x20;      // +0x17: physically read
constexpr u8 CANCEL = 0x08;    // +0x17: cancel requested
constexpr u32 NOTE = 0x20000000;     // +0x18: leaves a replay note
constexpr u32 NO_SYNC = 0x80000000;  // +0x18: readRequestNoSync

// The schedule (GameplayRegion.cpp, "Read hold").
constexpr u32 TABLE = Orca::UX::FreeSpace::kReadHoldTable.begin;
constexpr u32 TABLE_BYTES = Orca::UX::FreeSpace::kReadHoldTable.Size();
constexpr u32 TABLE_MAGIC = 0x52444831;  // "RDH1"
constexpr u32 TABLE_ENTRIES = 24;
constexpr u32 NO_RELEASE = 0xFFFFFFFF;
constexpr u8 PENDING = 1, SCHEDULED = 2, DUE = 3, LET_GO = 4, DUE_END = 5;

struct HoldEntry
{
  u32 request = 0;
  u16 crc = 0;
  u8 state = 0;
  u8 n = 0;
  u32 frame = 0;
  u32 release = 0;
};

class Guest
{
public:
  struct Snapshot
  {
    std::vector<u8> objects, table;
    std::vector<u32> pending, done;
    u32 game_frame = 0;
  };

  // Guest memory with Brawl's two mappings, as ModTest.cpp's ResultsGuest sets it up.
  Guest()
  {
    m_old_user = File::GetUserPath(D_USER_IDX);
    m_directory = File::CreateTempDir();
    File::SetUserPath(D_USER_IDX, m_directory + DIR_SEP);
    Config::Init();
    SConfig::Init();
    system.Initialize();
    m_old_wii = system.IsWii();
    system.SetIsWii(true);
    system.GetMemory().Init();
    auto& ppc = system.GetPPCState();
    m_old_npc = ppc.npc;
    m_old_lr = ppc.spr[SPR_LR];
    m_old_r3 = ppc.gpr[3];
    ppc.spr[SPR_DBAT0U] = 0x80001fff;
    ppc.spr[SPR_DBAT0L] = 0x00000002;
    ppc.spr[SPR_DBAT4U] = 0x90001fff;
    ppc.spr[SPR_DBAT4L] = 0x10000002;
    HID4(ppc).SBE = 1;
    system.GetMMU().DBATUpdated();
    ppc.msr.DR = 1;
    system.GetPowerPC().MSRUpdated();
    Core::DeclareAsCPUThread();
    Build();
  }
  ~Guest()
  {
    Core::UndeclareAsCPUThread();
    auto& ppc = system.GetPPCState();
    for (const int spr : {SPR_DBAT0U, SPR_DBAT0L, SPR_DBAT4U, SPR_DBAT4L})
      ppc.spr[spr] = 0;
    HID4(ppc).SBE = 0;
    ppc.msr.DR = 0;
    ppc.npc = m_old_npc;
    ppc.spr[SPR_LR] = m_old_lr;
    ppc.gpr[3] = m_old_r3;
    system.GetPowerPC().MSRUpdated();
    system.GetMMU().DBATUpdated();
    system.GetMemory().Shutdown();
    system.SetIsWii(m_old_wii);
    SConfig::Shutdown();
    Config::Shutdown();
    File::SetUserPath(D_USER_IDX, m_old_user);
    File::DeleteDirRecursively(m_directory);
  }
  Guest(const Guest&) = delete;
  Guest& operator=(const Guest&) = delete;

  u8 R8(u32 address) const { return system.GetMemory().Read_U8(address); }
  u16 R16(u32 address) const { return system.GetMemory().Read_U16(address); }
  u32 R32(u32 address) const { return system.GetMemory().Read_U32(address); }
  void W8(u32 address, u8 value) { system.GetMemory().Write_U8(value, address); }
  void W16(u32 address, u16 value) { system.GetMemory().Write_U16(value, address); }
  void W32(u32 address, u32 value) { system.GetMemory().Write_U32(value, address); }
  void Text(u32 address, const std::string& text)
  {
    for (u32 i = 0; i < text.size(); ++i)
      W8(address + i, static_cast<u8>(text[i]));
    W8(address + static_cast<u32>(text.size()), 0);
  }

  // The fight's state.
  u32 GameFrame() const { return R32(GAME_FRAME); }
  void SetGameFrame(u32 frame) { W32(GAME_FRAME, frame); }
  void SetSceneName(const std::string& name) { Text(SCENE_NAME, name); }
  void SetGameSet(bool on) { W8(SCENE + 0xD8, on ? 0x80 : 0x00); }
  void SetQuit(bool on) { W8(OPERATOR_INFO + 0x11B, on ? 0x10 : 0x00); }
  // The whole flag byte: a quit is either of its bits 0x10 and 0x20.
  void SetQuitByte(u8 value) { W8(OPERATOR_INFO + 0x11B, value); }
  // The replay recorder: 1 playing, 2 recording; its pause status; notes waiting for a record.
  void SetRecorderMode(u32 mode) { W32(RECORDER + 0x00, mode); }
  void SetPauseStatus(u32 status) { W32(RECORDER + 0x3C, status); }
  void SetNotesWaiting(u8 count) { W8(RECORDER + 0x7A, count); }
  // gfFileIOManager +0x98 bit 0x80: the game's own sync mode.
  void SetManagerSyncMode(bool on) { W8(MANAGER + 0x98, on ? 0x80 : 0x00); }
  void SetSwitchSource(u32 source) { W32(IP_SWITCH + 0x00, source); }
  void SetSwitchPointer(u32 address) { W32(IP_SWITCH_PTR, address); }
  // The notes the replay player played before their read was asked for (manager +0x16, +0x1A).
  void SetStored(const std::vector<u16>& crcs)
  {
    W16(MANAGER + 0x16, static_cast<u16>(crcs.size()));
    for (u32 i = 0; i < crcs.size(); ++i)
      W16(MANAGER + 0x1A + 4 * i, crcs[i]);
  }

  // A new request in pool slot `slot`, in the pending queue. `word` is its +0x18 word (kind Read
  // in bits 20-27 = 0), `flags` its +0x17 byte.
  u32 Ask(u32 slot, u16 crc, u32 size, u32 word = NOTE, u8 flags = 0)
  {
    EXPECT_LT(slot, REQUEST_SLOTS);
    const u32 request = REQUESTS + slot * REQUEST_STEP;
    system.GetMemory().Memset(request, 0, REQUEST_STEP);
    W32(request + 0x08, size);
    W32(request + 0x0C, 0x90800000 + slot * 0x10000);
    W8(request + 0x17, flags);
    W32(request + 0x18, word);
    W16(request + 0x1C, crc);
    Text(request + 0x24, "/fighter/test" + std::to_string(slot) + ".pac");
    Remove(request);
    m_pending.push_back(request);
    WriteQueues();
    return request;
  }
  // The loader thread ended the disc read: the request goes to the done queue, marked read.
  void Finish(u32 request)
  {
    Remove(request);
    m_done.push_back(request);
    W8(request + 0x17, static_cast<u8>(R8(request + 0x17) | DONE));
    WriteQueues();
  }
  // The game's update took it out of its queues.
  void Deliver(u32 request)
  {
    Remove(request);
    WriteQueues();
  }
  u8 Flags(u32 request) const { return R8(request + 0x17); }
  void SetFlags(u32 request, u8 flags) { W8(request + 0x17, flags); }
  void SetWord(u32 request, u32 word) { W32(request + 0x18, word); }
  bool Held(u32 request) const { return (Flags(request) & HELD) != 0; }

  // The schedule.
  u32 TableWord() const { return R32(TABLE); }
  u8 TablePhase() const { return R8(TABLE + 0x04); }
  HoldEntry EntryAt(u32 index) const
  {
    const u32 at = TABLE + 0x10 + index * 0x10;
    return {R32(at), R16(at + 4), R8(at + 6), R8(at + 7), R32(at + 8), R32(at + 12)};
  }
  std::optional<HoldEntry> Entry(u32 request) const
  {
    for (u32 i = 0; i < TABLE_ENTRIES; ++i)
    {
      const HoldEntry e = EntryAt(i);
      if (e.request == request)
        return e;
    }
    return std::nullopt;
  }
  u32 EntriesInUse() const
  {
    u32 n = 0;
    for (u32 i = 0; i < TABLE_ENTRIES; ++i)
      n += EntryAt(i).request != 0 ? 1 : 0;
    return n;
  }

  // What a snapshot of the rollback set holds of this game, and its load.
  Snapshot Save() const
  {
    Snapshot s;
    s.objects.resize(OBJECTS_BYTES);
    system.GetMemory().CopyFromEmu(s.objects.data(), OBJECTS_BEGIN, OBJECTS_BYTES);
    s.table.resize(TABLE_BYTES);
    system.GetMemory().CopyFromEmu(s.table.data(), TABLE, TABLE_BYTES);
    s.pending = m_pending;
    s.done = m_done;
    s.game_frame = GameFrame();
    return s;
  }
  void Load(const Snapshot& s)
  {
    system.GetMemory().CopyToEmu(OBJECTS_BEGIN, s.objects.data(), OBJECTS_BYTES);
    system.GetMemory().CopyToEmu(TABLE, s.table.data(), TABLE_BYTES);
    m_pending = s.pending;
    m_done = s.done;
    SetGameFrame(s.game_frame);
  }

  Core::System& system = Core::System::GetInstance();

private:
  // A fight scene in its countdown, a recording recorder, empty queues, and the game's dead code
  // where the schedule will be.
  void Build()
  {
    W32(MANAGER_PTR, MANAGER);
    W32(MANAGER + 0x08, PENDING_QUEUE);
    W32(MANAGER + 0x0C, DONE_QUEUE);
    W32(PENDING_QUEUE + 0x18, PENDING_LIST);
    W32(DONE_QUEUE + 0x18, DONE_LIST);
    W32(IP_SWITCH_PTR, IP_SWITCH);
    W32(IP_SWITCH + 0x18, RECORDER);
    SetRecorderMode(2);
    W32(SCENE_MANAGER_PTR, SCENE_MANAGER);
    W32(SCENE_MANAGER + 0x04, SCENE);
    W32(SCENE, SCENE_NAME);
    SetSceneName("scMelee");
    W32(SCENE + 0x68, OPERATOR_INFO);
    W32(OPERATOR_INFO, OPERATOR_NAME);
    Text(OPERATOR_NAME, "StOperatorInfoMelee");
    SetGameFrame(0);
    system.GetMemory().Memset(TABLE, 0xA5, TABLE_BYTES);
    W32(TABLE, Orca::UX::FreeSpace::kReadHoldTableOriginalWord);
  }
  void Remove(u32 request)
  {
    std::erase(m_pending, request);
    std::erase(m_done, request);
  }
  // utQueue: the count in the low half of the first word, then the pointers.
  void WriteQueues()
  {
    for (const bool done : {false, true})
    {
      const std::vector<u32>& queue = done ? m_done : m_pending;
      const u32 list = done ? DONE_LIST : PENDING_LIST;
      W32(list, static_cast<u32>(queue.size()));
      for (u32 i = 0; i < queue.size(); ++i)
        W32(list + 4 + i * 4, queue[i]);
    }
  }

  std::vector<u32> m_pending, m_done;
  std::string m_old_user, m_directory;
  bool m_old_wii = false;
  u32 m_old_npc = 0, m_old_lr = 0, m_old_r3 = 0;
};

// ---------------------------------------------------------------------------------------------

class OrcaReadHoldLive : public ::testing::Test
{
protected:
  void TearDown() override { Region::ReadHoldEnd(guard, "the test's end"); }

  static u32 N(u64 bytes) { return static_cast<u32>(Region::ReadHoldFramesForBytes(bytes)); }
  // N follows the files' size in this process (a set value would make every N the same).
  static bool SizeRule() { return s_size_rule_set && Orca::ReadHoldFrames() == 0; }

  void Begin() { Region::ReadHoldBegin(guard, nullptr); }
  // The loop top after pass `frame`, RunIoWait's end there, and the logic step of pass `frame`.
  void Top(u32 frame, bool live = true)
  {
    Region::ReadHoldLoopTop(guard, static_cast<int>(frame), g.GameFrame(), live, nullptr);
  }
  void After(u32 frame, bool live = true)
  {
    Region::ReadHoldAfterWait(guard, static_cast<int>(frame), g.GameFrame(), live);
  }
  void Step(u32 frame, bool live = true)
  {
    Region::ReadHoldLogicStep(guard, static_cast<int>(frame), live);
  }
  // One whole pass: its logic step, then the loop top that follows it.
  void Pass(u32 frame, bool live = true)
  {
    g.SetGameFrame(g.GameFrame() + 1);
    Step(frame, live);
    Top(frame, live);
    After(frame, live);
  }
  void Passes(u32 first, u32 last)
  {
    for (u32 frame = first; frame <= last; ++frame)
      Pass(frame);
  }
  // A fight in play: the schedule begun, the countdown seen, game frame 200.
  void Arm()
  {
    Begin();
    g.SetGameFrame(10);
    Top(1);
    g.SetGameFrame(200);
  }
  // A read asked for in pass `frame`, seen at the loop top after it and physically read in that
  // loop top's wait. `live` false: the pass is a rollback's re-run.
  u32 HoldOne(u32 slot, u16 crc, u32 size, u32 frame, bool live = true)
  {
    const u32 request = g.Ask(slot, crc, size);
    Top(frame, live);
    g.Finish(request);
    Top(frame, live);
    After(frame, live);
    return request;
  }
  u32 HeldCount(const std::vector<u32>& requests) const
  {
    u32 n = 0;
    for (const u32 request : requests)
      n += g.Held(request) ? 1 : 0;
    return n;
  }
  // The schedule's entry for a request; a failure and an empty entry when there is none.
  HoldEntry E(u32 request) const
  {
    const std::optional<HoldEntry> e = g.Entry(request);
    EXPECT_TRUE(e.has_value()) << "no schedule entry for request " << std::hex << request;
    return e.value_or(HoldEntry{});
  }

  Guest g;
  const Core::CPUThreadGuard guard{g.system};
};

class OrcaReadHoldWait : public ::testing::Test
{
protected:
  u32 Waiting(bool hold_on) const
  {
    return Region::FileIoPendingFor(Region::GuestRead(g.system.GetMemory()), hold_on);
  }

  Guest g;
};

// Stage select's load wait: the custom stage loaders (gfCollectionIO) in their table of ten.
class OrcaMenuIoWait : public ::testing::Test
{
protected:
  static constexpr u32 LOADER_TABLE = 0x80497780;
  static constexpr u32 LOADERS = 0x80904000;  // inside the made-up game's objects, unused there
  static constexpr u32 THREADS = 0x80905000;

  void SetUp() override
  {
    Region::ResetMenuIoWait();
    for (u32 i = 0; i < 10; ++i)
      g.W32(LOADER_TABLE + i * 4, 0);
    g.SetSceneName("scSelStage");
  }
  void TearDown() override
  {
    Region::EndMenuIoWait(guard, "the test's end");
    Region::ResetMenuIoWait();
    for (u32 i = 0; i < 10; ++i)
      g.W32(LOADER_TABLE + i * 4, 0);
  }
  // An idle loader in table slot `slot`: ready, no thread.
  u32 Loader(u32 slot)
  {
    const u32 io = LOADERS + slot * 0x200;
    g.system.GetMemory().Memset(io, 0, 0x194);
    g.W8(io + 0x5C, 1);
    g.W32(LOADER_TABLE + slot * 4, io);
    return io;
  }
  u32 Thread(u32 index, u16 state)
  {
    const u32 thread = THREADS + index * 0x400;
    g.W16(thread + 0x8 + 0x2C8, state);
    return thread;
  }
  u32 Loaders() const
  {
    return Region::CollectionIoPendingFor(Region::GuestRead(g.system.GetMemory()));
  }
  u32 All() const { return Region::MenuIoPendingFor(Region::GuestRead(g.system.GetMemory())); }
  static Region::MenuIoPass Online(bool live = true)
  {
    Region::MenuIoPass pass;
    pass.on = true;
    pass.drives_loop = true;
    pass.after_fight = true;
    pass.live = live;
    pass.frame = 100;
    return pass;
  }

  Guest g;
  const Core::CPUThreadGuard guard{g.system};
};

class OrcaReadHoldReplay : public ::testing::Test
{
protected:
  void SetUp() override
  {
    // Two test switches RunReplayIoWait reads once: these tests are about the default.
    ASSERT_NE(Orca::GetEnv("ORCA_REPLAY_READ_FIRST"), "0")
        << "unset ORCA_REPLAY_READ_FIRST to run these tests";
    ASSERT_NE(Orca::GetEnv("ORCA_REPLAY_IO_RELEASE"), "1")
        << "unset ORCA_REPLAY_IO_RELEASE to run these tests";
    Region::ResetReplayIoWait();
    g.SetGameFrame(500);  // in play
  }
  void TearDown() override { Region::ResetReplayIoWait(); }

  // One loop top of playback: `notes` are the read notes on the record at the cursor.
  bool Look(const std::vector<u16>& notes, u32 key, int record, bool playing = true)
  {
    return Region::RunReplayIoWait(guard, playing, notes, key, record);
  }
  Region::ReplayIoWaitStats Stats() { return Region::TakeReplayIoWaitStats(); }
  u32 AskHeld(u32 slot, u16 crc, u32 word = NOTE) { return g.Ask(slot, crc, 4096, word, HELD); }
  // Two loop tops with nothing to see (keys 100 and 145).
  void Plain()
  {
    ASSERT_FALSE(Look({}, 100, 1));
    ASSERT_FALSE(Look({}, 145, 2));
  }
  // The file shows it was made under the loop-top wait: a held read whose note the game stored
  // since the loop top before (keys 100 and 145). Leaves nothing queued and the counts at zero.
  void Latch()
  {
    ASSERT_FALSE(Look({}, 100, 1));
    g.SetStored({0x0A0A});
    const u32 request = AskHeld(60, 0x0A0A);
    ASSERT_FALSE(Look({}, 145, 2));
    g.SetStored({});
    g.Deliver(request);
    ASSERT_TRUE(Stats().wait_style);
  }
  // Loop tops until one does not wait; how many waited.
  u32 WaitOut(const std::vector<u16>& notes, u32 key, int record, u32 most = 3000)
  {
    u32 waited = 0;
    while (waited < most && Look(notes, key, record))
      ++waited;
    return waited;
  }

  Guest g;
  const Core::CPUThreadGuard guard{g.system};
};

constexpr u16 CRC_A = 0x1A1A, CRC_B = 0x2B2B, CRC_C = 0x3C3C, CRC_D = 0x4D4D;
}  // namespace

// ---------------------------------------------------------------------------------------------
// 1. The hold's length

// THE DEFAULT LENGTH (2026-12-26, "full swap lowered to 92"): 86 frames for every held load, so a
// Zelda/Sheik change takes 92 (108 and 114 before). A change of the default changes this test, the
// ones below that name 86 and the note texts in TheSwitchNoteSaysWhyTheHoldWasRefused.
TEST(OrcaReadHoldSwitch, UnsetFramesIs86)
{
  static_assert(Orca::READ_HOLD_FRAMES_DEFAULT == 86);
  const auto setting = Orca::ParseReadHoldFrames("");
  EXPECT_EQ(setting.frames, 86);
  // The game's own 6 frames follow the hold.
  EXPECT_EQ(setting.frames + 6, 92);
  // GetEnv gives "" for a switch that is not set and for one set to nothing: neither is a fault.
  EXPECT_FALSE(setting.bad);
}

TEST(OrcaReadHoldSwitch, SizeAsksForTheSizeRule)
{
  const auto setting = Orca::ParseReadHoldFrames("size");
  EXPECT_EQ(setting.frames, 0);
  EXPECT_FALSE(setting.bad);
  // 0 is "from the size" everywhere it is used.
  EXPECT_EQ(Region::ReadHoldFramesFor(setting.frames, 3 * MIB), Region::ReadHoldSizeFrames(3 * MIB));
}

TEST(OrcaReadHoldSwitch, NumbersFrom1To600AreTaken)
{
  for (int n = 1; n <= 600; ++n)
  {
    const auto setting = Orca::ParseReadHoldFrames(std::to_string(n));
    EXPECT_EQ(setting.frames, n);
    EXPECT_FALSE(setting.bad) << n;
  }
}

TEST(OrcaReadHoldSwitch, BadValuesGive86AndAreFlagged)
{
  for (const char* value : {"0", "601", "abc", "12x", "-5", "1.5", "SIZE", "size ", " ",
                            "99999999999999999999", "78 frames", "x78", "108 frames", "x108",
                            "86 frames", "84-128", "108-108"})
  {
    const auto setting = Orca::ParseReadHoldFrames(value);
    EXPECT_EQ(setting.frames, 86) << '"' << value << '"';
    EXPECT_TRUE(setting.bad) << '"' << value << '"';
  }
}

TEST(OrcaReadHoldSwitch, SizeRuleIs10Plus9PerMiBRoundedUp)
{
  EXPECT_EQ(Region::ReadHoldSizeFrames(0), 10);
  EXPECT_EQ(Region::ReadHoldSizeFrames(1), 11);
  // A ninth of a MiB is 116508.4 bytes.
  EXPECT_EQ(Region::ReadHoldSizeFrames(116508), 11);
  EXPECT_EQ(Region::ReadHoldSizeFrames(116509), 12);
  EXPECT_EQ(Region::ReadHoldSizeFrames(MIB - 1), 19);
  EXPECT_EQ(Region::ReadHoldSizeFrames(MIB), 19);
  EXPECT_EQ(Region::ReadHoldSizeFrames(MIB + 1), 20);
  EXPECT_EQ(Region::ReadHoldSizeFrames(2 * MIB), 28);
  EXPECT_EQ(Region::ReadHoldSizeFrames(2 * MIB + 1), 29);
  EXPECT_EQ(Region::ReadHoldSizeFrames(3 * MIB), 37);
  // Lylat's ASTEROID part, 1.875 MiB: measured at 26 retraces.
  EXPECT_EQ(Region::ReadHoldSizeFrames(1966080), 27);
  EXPECT_EQ(Region::ReadHoldSizeFrames(30 * MIB), 280);
}

TEST(OrcaReadHoldSwitch, SizeRuleStopsAt600)
{
  EXPECT_EQ(Region::ReadHoldSizeFrames(65 * MIB), 595);
  EXPECT_EQ(Region::ReadHoldSizeFrames(66 * MIB), 600);
  EXPECT_EQ(Region::ReadHoldSizeFrames(1024 * MIB), 600);
  EXPECT_EQ(Region::ReadHoldSizeFrames(u64{1} << 40), 600);
  // Never below 1, never above 600, never shorter for a larger event.
  int before = 0;
  for (u64 bytes = 0; bytes <= 80 * MIB; bytes += 65536)
  {
    const int n = Region::ReadHoldSizeFrames(bytes);
    ASSERT_GE(n, 1);
    ASSERT_LE(n, 600);
    ASSERT_GE(n, before) << bytes;
    before = n;
  }
}

TEST(OrcaReadHoldSwitch, ASetValueReplacesTheSizeRule)
{
  for (const u64 bytes : {u64{0}, u64{1}, MIB, 30 * MIB, 1024 * MIB})
  {
    EXPECT_EQ(Region::ReadHoldFramesFor(78, bytes), 78);
    EXPECT_EQ(Region::ReadHoldFramesFor(108, bytes), 108);
    EXPECT_EQ(Region::ReadHoldFramesFor(1, bytes), 1);
    EXPECT_EQ(Region::ReadHoldFramesFor(600, bytes), 600);
    EXPECT_EQ(Region::ReadHoldFramesFor(0, bytes), Region::ReadHoldSizeFrames(bytes));
  }
  // The default text gives one length for every load.
  const int by_default = Orca::ParseReadHoldFrames("").frames;
  EXPECT_EQ(Region::ReadHoldFramesFor(by_default, 4096), 86);
  EXPECT_EQ(Region::ReadHoldFramesFor(by_default, 30 * MIB), 86);
}

// The default against the size rule. 10 + 9 per MiB rounded up is above 86 only for an event of
// more than 76/9 MiB (8,854,641 bytes, 8.44 MiB) in all; the largest event seen is 4.5 MiB.
// Such an event is still held 86 frames: the fixed value replaces the size rule, nothing is
// lengthened. ReadHoldAfterWait counts it ("event(s) with a set N below the size rule") and logs
// one line a fight; this build's playback reads the file to the end first.
TEST(OrcaReadHoldSwitch, TheDefaultIsBelowTheSizeRuleOnlyAbove8Point44MiB)
{
  const int by_default = Orca::ParseReadHoldFrames("").frames;
  constexpr u64 LAST_NOT_ABOVE = 8854641;  // floor(76 MiB / 9)
  EXPECT_EQ(Region::ReadHoldSizeFrames(LAST_NOT_ABOVE), 86);
  EXPECT_EQ(Region::ReadHoldSizeFrames(LAST_NOT_ABOVE + 1), 87);
  // Every event up to there: the default is at or above the size rule's length.
  for (u64 bytes = 0; bytes <= LAST_NOT_ABOVE; bytes += 4096)
    ASSERT_LE(Region::ReadHoldSizeFrames(bytes), by_default) << bytes;
  // The largest event of the two-PC runs (Zelda to Sheik, 4,517,376 bytes): the rule's 49.
  EXPECT_EQ(Region::ReadHoldSizeFrames(4517376), 49);
  // Above: the size rule asks for more, the default still gives 86.
  for (const u64 bytes : {LAST_NOT_ABOVE + 1, 9 * MIB, 11 * MIB, 12 * MIB, 30 * MIB, 1024 * MIB})
  {
    EXPECT_GT(Region::ReadHoldSizeFrames(bytes), by_default) << bytes;
    EXPECT_EQ(Region::ReadHoldFramesFor(by_default, bytes), 86) << bytes;
  }
}

// ---------------------------------------------------------------------------------------------
// 2. The key tag, the settings text, the pairing key's parts

TEST(OrcaReadHoldSwitch, KeyTag)
{
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(true, 78), "rec.78");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(true, 108), "rec.108");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(true, Orca::READ_HOLD_FRAMES_DEFAULT), "rec.86");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(true, 0), "rec.size");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(true, 1), "rec.1");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(true, 600), "rec.600");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(false, 78), "");
  EXPECT_EQ(Orca::ReadHoldKeyTagFor(false, 0), "");
  // From the switch's text to the tag.
  const auto tag = [](const char* value) {
    return Orca::ReadHoldKeyTagFor(true, Orca::ParseReadHoldFrames(value).frames);
  };
  EXPECT_EQ(tag(""), "rec.86");
  EXPECT_EQ(tag("size"), "rec.size");
  EXPECT_EQ(tag("120"), "rec.120");
  EXPECT_EQ(tag("78"), "rec.78");
  EXPECT_EQ(tag("108"), "rec.108");
  EXPECT_EQ(tag("abc"), "rec.86");
}

// The hold on with nothing else set: what the settings text and the pairing key carry. A PC
// whose hold is on at an old default ("rec.108", "rec.78") gets another key, so
// the two refuse each other.
TEST(OrcaReadHoldSwitch, TheDefaultInTheSettingsTextAndTheKey)
{
  const std::string tag =
      Orca::ReadHoldKeyTagFor(true, Orca::ParseReadHoldFrames("").frames);
  ASSERT_EQ(tag, "rec.86");
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(true, tag, false), " rdhold=rec.86");
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(true, tag, true), " rdhold=rec.86 prefight=console");
  const std::string held = "|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1|iowait=held|";
  EXPECT_EQ(Orca::AppendHoldKeyParts(held, true, tag, false) + "thread=1",
            "|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1|iowait=held|rdhold=rec.86|"
            "thread=1");
  EXPECT_EQ(Orca::AppendHoldKeyParts(held, true, tag, true) + "thread=1",
            "|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1|iowait=held|rdhold=rec.86|"
            "prefight=console|thread=1");
  EXPECT_NE(Orca::AppendHoldKeyParts(held, true, tag, false),
            Orca::AppendHoldKeyParts(held, true, "rec.78", false));
  EXPECT_NE(Orca::AppendHoldKeyParts(held, true, tag, false),
            Orca::AppendHoldKeyParts(held, true, "rec.108", false));
  // Off, the default length is not in the key or the text at all.
  EXPECT_EQ(Orca::AppendHoldKeyParts(held, false, Orca::ReadHoldKeyTagFor(false, 108), false),
            held);
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(false, Orca::ReadHoldKeyTagFor(false, 108), false), "");
}

TEST(OrcaReadHoldSwitch, SettingsTextPart)
{
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(false, "", false), "");
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(true, "rec.78", false), " rdhold=rec.78");
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(true, "rec.size", false), " rdhold=rec.size");
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(false, "", true), " prefight=console");
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(true, "rec.78", true), " rdhold=rec.78 prefight=console");
  // Off, the tag is not shown, whatever it holds.
  EXPECT_EQ(Orca::ReadHoldSettingsExtra(false, "rec.78", false), "");
}

TEST(OrcaReadHoldSwitch, KeyTextIsUntouchedWithNoSwitchSet)
{
  // Build 10's key up to "thread=" and the same with ORCA_IO_WAIT=throttled (the older parts run
  // into "thread=" with no bar there).
  for (const std::string base :
       {std::string("|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1|iowait=held|"),
        std::string("|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1"), std::string("|gprb=1"),
        std::string()})
  {
    EXPECT_EQ(Orca::AppendHoldKeyParts(base, false, "", false), base);
    // A tag is not looked at when the hold is off.
    EXPECT_EQ(Orca::AppendHoldKeyParts(base, false, "rec.78", false), base);
  }
  EXPECT_EQ(Orca::AppendHoldKeyParts(
                "|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1|iowait=held|", false, "",
                false) +
                "thread=1|fma=0",
            "|gprb=1|hostmem=1|hostmusic=host|soundrb=1|resultsz=1|iowait=held|thread=1|fma=0");
}

TEST(OrcaReadHoldSwitch, KeyPartsForEachSwitchCombination)
{
  const std::string held = "|gprb=1|hostmem=1|resultsz=1|iowait=held|";
  const std::string throttled = "|gprb=1|hostmem=1|resultsz=1";
  const auto key = [](const std::string& base, bool hold, const std::string& tag, bool prefight) {
    return Orca::AppendHoldKeyParts(base, hold, tag, prefight) + "thread=1";
  };
  EXPECT_EQ(key(held, true, "rec.78", false),
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|rdhold=rec.78|thread=1");
  EXPECT_EQ(key(held, true, "rec.108", false),
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|rdhold=rec.108|thread=1");
  EXPECT_EQ(key(held, true, "rec.size", false),
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|rdhold=rec.size|thread=1");
  EXPECT_EQ(key(held, true, "rec.600", false),
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|rdhold=rec.600|thread=1");
  EXPECT_EQ(key(held, false, "", true),
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|prefight=console|thread=1");
  EXPECT_EQ(key(held, true, "rec.78", true),
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|rdhold=rec.78|prefight=console|thread=1");
  EXPECT_EQ(key(throttled, true, "rec.78", false),
            "|gprb=1|hostmem=1|resultsz=1|rdhold=rec.78|thread=1");
  EXPECT_EQ(key(throttled, false, "", true),
            "|gprb=1|hostmem=1|resultsz=1|prefight=console|thread=1");
  EXPECT_EQ(key(throttled, true, "rec.size", true),
            "|gprb=1|hostmem=1|resultsz=1|rdhold=rec.size|prefight=console|thread=1");
  EXPECT_EQ(key(throttled, false, "", false), "|gprb=1|hostmem=1|resultsz=1thread=1");
  EXPECT_EQ(Orca::AppendHoldKeyParts("", true, "rec.5", false), "|rdhold=rec.5|");
}

TEST(OrcaReadHoldSwitch, KeyPartsAreSeparatedByOneBar)
{
  for (const std::string base : {std::string("|gprb=1|iowait=held|"), std::string("|gprb=1")})
  {
    for (const bool hold : {false, true})
    {
      for (const bool prefight : {false, true})
      {
        const std::string text =
            Orca::AppendHoldKeyParts(base, hold, hold ? "rec.78" : "", prefight);
        EXPECT_EQ(text.find("||"), std::string::npos) << text;
        EXPECT_TRUE(text.starts_with(base)) << text;
        EXPECT_EQ(text.find("rdhold=") != std::string::npos, hold) << text;
        EXPECT_EQ(text.find("prefight=") != std::string::npos, prefight) << text;
        if (hold || prefight)
        {
          EXPECT_EQ(text.back(), '|') << text;
        }
        // Two PCs that differ in a switch never get the same text.
        for (const bool other_hold : {false, true})
        {
          for (const bool other_prefight : {false, true})
          {
            const std::string other = Orca::AppendHoldKeyParts(
                base, other_hold, other_hold ? "rec.78" : "", other_prefight);
            EXPECT_EQ(text == other, hold == other_hold && prefight == other_prefight);
          }
        }
      }
    }
    EXPECT_NE(Orca::AppendHoldKeyParts(base, true, "rec.78", false),
              Orca::AppendHoldKeyParts(base, true, "rec.size", false));
    EXPECT_NE(Orca::AppendHoldKeyParts(base, true, "rec.78", false),
              Orca::AppendHoldKeyParts(base, true, "rec.84", false));
  }
}

// The menu load wait's part (2026-12-26). With gameplay rollback it is always there, so neither
// setting pairs with a build from before it; without gameplay rollback nothing changes.
TEST(OrcaReadHoldSwitch, TheMenuLoadWaitIsAlwaysInTheKeyWithGameplayRollback)
{
  const std::string before = "|gprb=1|hostmem=1|resultsz=1|iowait=held|";
  EXPECT_EQ(Orca::AppendMenuIoKeyPart(before, true, true) + "thread=1",
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|menuio=held|thread=1");
  EXPECT_EQ(Orca::AppendMenuIoKeyPart(before, true, false) + "thread=1",
            "|gprb=1|hostmem=1|resultsz=1|iowait=held|menuio=off|thread=1");
  EXPECT_EQ(Orca::AppendMenuIoKeyPart("|gprb=1", true, true), "|gprb=1|menuio=held|");
  for (const std::string text : {std::string(), std::string("|hostmusic=game"), before})
  {
    EXPECT_EQ(Orca::AppendMenuIoKeyPart(text, false, false), text);
    EXPECT_EQ(Orca::AppendMenuIoKeyPart(text, false, true), text);
  }
  for (const bool hold : {false, true})
  {
    for (const bool prefight : {false, true})
    {
      const std::string old = Orca::AppendHoldKeyParts(before, hold, hold ? "rec.108" : "", prefight);
      const std::string on = Orca::AppendMenuIoKeyPart(old, true, true);
      const std::string off = Orca::AppendMenuIoKeyPart(old, true, false);
      EXPECT_NE(on, old);
      EXPECT_NE(off, old);
      EXPECT_NE(on, off);
      EXPECT_TRUE(on.starts_with(old));
      EXPECT_EQ(on.find("||"), std::string::npos) << on;
      EXPECT_EQ(on.back(), '|');
    }
  }
}

TEST(OrcaReadHoldSwitch, TheMenuLoadWaitIsOnUnlessSwitchedOff)
{
  for (const char* text : {"", "1", "on", "off", "00"})
  {
    EXPECT_TRUE(Orca::MenuIoWaitOnFor(true, text)) << text;
    EXPECT_FALSE(Orca::MenuIoWaitOnFor(false, text)) << text;
  }
  EXPECT_FALSE(Orca::MenuIoWaitOnFor(true, "0"));
  EXPECT_FALSE(Orca::MenuIoWaitOnFor(false, "0"));
  EXPECT_EQ(Orca::MenuIoSettingsExtra(true, true), " menuio=held");
  EXPECT_EQ(Orca::MenuIoSettingsExtra(true, false), " menuio=off");
  EXPECT_EQ(Orca::MenuIoSettingsExtra(false, true), "");
  // The room's hello is compared on the last field.
  const std::string text = Orca::SettingsText();
  EXPECT_EQ(text.rfind(" lm="), text.size() - 5) << text;
}

// The stage pick hold's length and the shared random numbers (2026-12-26): in the key by value.
TEST(OrcaReadHoldSwitch, TheStagePickHoldAndTheSharedRandomNumbersAreInTheKey)
{
  const std::string before = "|gprb=1|iowait=held|menuio=held|";
  EXPECT_EQ(Orca::AppendStagePickKeyParts(before, true, 120, true) + "thread=1",
            "|gprb=1|iowait=held|menuio=held|stagehold=120|fightseed=shared|thread=1");
  EXPECT_EQ(Orca::AppendStagePickKeyParts("|gprb=1", true, 0, false),
            "|gprb=1|stagehold=0|fightseed=own|");
  EXPECT_NE(Orca::AppendStagePickKeyParts(before, true, 119, true),
            Orca::AppendStagePickKeyParts(before, true, 120, true));
  EXPECT_EQ(Orca::AppendStagePickKeyParts(before, false, 120, true), before);
  EXPECT_EQ(Orca::StagePickSettingsExtra(true, 120, true), " stagehold=120 fightseed=shared");
  EXPECT_EQ(Orca::StagePickSettingsExtra(true, 0, false), " stagehold=0 fightseed=own");
  EXPECT_EQ(Orca::StagePickSettingsExtra(false, 120, true), "");
  for (const char* text : {"", "120", "x", "12x", "-1", "601", " 5"})
    EXPECT_EQ(Orca::StagePickHoldFramesFor(true, text), 120) << text;
  EXPECT_EQ(Orca::StagePickHoldFramesFor(true, "0"), 0);
  EXPECT_EQ(Orca::StagePickHoldFramesFor(true, "600"), 600);
  EXPECT_EQ(Orca::StagePickHoldFramesFor(false, ""), 0);
  EXPECT_TRUE(Orca::FightReseedOnFor(true, ""));
  EXPECT_FALSE(Orca::FightReseedOnFor(true, "0"));
  EXPECT_FALSE(Orca::FightReseedOnFor(false, ""));
}

// ---------------------------------------------------------------------------------------------
// 2a-. The stage pick hold (2026-12-26), against a made-up muSelectStageTask

// One frame of the task on the versus screen, as the disassembly has it: step 2 ends with the
// banner, step 10 waits for the read in progress, step 11 is the end of the scene.
void RunStageTask(Region::StagePick* t, bool banner_over, bool reads_done)
{
  if (t->step == 2 && banner_over)
  {
    t->step = 10;
    t->decision = 1;
  }
  else if (t->step == 10 && reads_done)
  {
    t->step = 11;
  }
}
void ApplyHold(Region::StagePick* t, const Region::StagePickStep& now)
{
  t->count = now.count;
  if (now.held)
    t->step = 2;
}
// The session frame whose loop top first sees step 11. `reads_end`: the frame the last read ends.
u32 LeaveFrame(u32 picked_at, u32 reads_end, u32 hold, u32 count_before = 0)
{
  Region::StagePick t{0, 2, 0, count_before};
  for (u32 frame = picked_at;; ++frame)
  {
    if (t.step == 11 || frame > picked_at + 2000)
      return frame;
    ApplyHold(&t, Region::StagePickStepFor(t, frame, hold));
    // Read waits come back to the same loop top: again changes nothing.
    const Region::StagePick once = t;
    ApplyHold(&t, Region::StagePickStepFor(t, frame, hold));
    EXPECT_EQ(once.step, t.step);
    EXPECT_EQ(once.count, t.count);
    RunStageTask(&t, frame + 1 >= picked_at + 7, frame + 1 >= reads_end);
  }
}

TEST(OrcaStagePickHold, TheScreenIsLeftAtOneFrameWhateverTheReads)
{
  // The old way: the frame the last read ends decides.
  EXPECT_NE(LeaveFrame(1000, 1041, 0), LeaveFrame(1000, 1043, 0));
  const u32 left = LeaveFrame(1000, 0, 120);
  EXPECT_GE(left, 1000u + 120);
  EXPECT_LE(left, 1000u + 122);
  for (const u32 reads_end : {1001u, 1041u, 1043u, 1100u, 1119u})
    EXPECT_EQ(LeaveFrame(1000, reads_end, 120), left) << reads_end;
  // Step 5's countdown, or nothing, is not taken for the hold's mark; nor does the frame number's
  // wrap in 24 bits matter.
  EXPECT_EQ(LeaveFrame(1000, 0, 120, 0x78), left);
  EXPECT_EQ(LeaveFrame(1000, 0, 120, 0xFFFFFFFF), left);
  EXPECT_EQ(LeaveFrame(0x00FFFFF0, 0, 120) - 0x00FFFFF0, left - 1000);
}

TEST(OrcaStagePickHold, ARollbackIntoItEndsAtTheSameFrame)
{
  Region::StagePick t{0, 2, 0, 0};
  ApplyHold(&t, Region::StagePickStepFor(t, 500, 120));
  for (u32 frame = 500; frame < 560; ++frame)
  {
    RunStageTask(&t, true, true);
    ApplyHold(&t, Region::StagePickStepFor(t, frame + 1, 120));
  }
  const Region::StagePick saved = t;  // the state after frame 560
  for (int run = 0; run < 2; ++run)
  {
    t = saved;
    u32 frame = 560;
    while (t.step != 11 && frame < 2000)
    {
      RunStageTask(&t, true, true);
      ++frame;
      ApplyHold(&t, Region::StagePickStepFor(t, frame, 120));
    }
    EXPECT_EQ(frame, 621u);
  }
}

TEST(OrcaStagePickHold, OnlyAPickedStageOfTheVersusScreenIsHeld)
{
  for (const u32 step : {0u, 1u, 3u, 4u, 5u, 6u, 7u, 8u, 9u})
  {
    const auto now = Region::StagePickStepFor({0, step, 0, 0x78}, 100, 120);
    EXPECT_FALSE(now.picked || now.held || now.leaving) << step;
    EXPECT_EQ(now.count, 0x78u) << step;
  }
  for (const u32 back : {2u, 3u})
    EXPECT_FALSE(Region::StagePickStepFor({0, 10, back, 0}, 100, 120).held) << back;
  EXPECT_FALSE(Region::StagePickStepFor({2, 10, 1, 0}, 100, 120).held);  // another mode
  EXPECT_TRUE(Region::StagePickStepFor({0, 10, 1, 0}, 100, 120).held);
  EXPECT_FALSE(Region::StagePickStepFor({0, 11, 1, 0}, 100, 120).held);
  // Off: nothing is written; leaving is still known.
  const auto off = Region::StagePickStepFor({0, 10, 1, 7}, 100, 0);
  EXPECT_FALSE(off.held);
  EXPECT_TRUE(off.leaving);
  EXPECT_EQ(off.count, 7u);
}

// ---------------------------------------------------------------------------------------------
// 2a. The guard flag at a loop top (2026-12-26)

TEST(OrcaFightStartGuard, TheSceneChangeGuardFollowsTheSceneOnEveryPass)
{
  for (const bool live : {false, true})
  {
    Region::GuardPass pass;
    pass.live = live;
    // The bug: a re-run pass on scMemoryChange cleared the guard.
    pass.scene_change = true;
    EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::On) << live;
    pass.scene_change = false;
    EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Off) << live;
    // The match's end is no matter of a pass outside region mode.
    pass.ending = true;
    EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Off) << live;
    // ORCA_TEST_NO_MATCH_END_GUARD=1.
    pass.scene_change = true;
    pass.enabled = false;
    EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Off) << live;
  }
}

TEST(OrcaFightStartGuard, InAFightAReRunOnlyTurnsItOn)
{
  Region::GuardPass pass;
  pass.region_mode = true;
  pass.in_match = true;
  pass.ending = true;
  EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::On);
  pass.live = false;
  EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::On);
  pass.ending = false;
  EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Leave);
  pass.live = true;
  EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Off);
}

TEST(OrcaFightStartGuard, ReRunsOfTheFramesBeforeTheFightLeaveItAlone)
{
  // Region mode is on, the re-run is still on scMemoryChange.
  for (const bool ending : {false, true})
  {
    Region::GuardPass pass;
    pass.region_mode = true;
    pass.live = false;
    pass.scene_change = true;
    pass.ending = ending;
    EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Leave);
    pass.in_match = true;
    pass.enabled = false;
    EXPECT_EQ(Region::GuardFor(pass), Region::GuardSet::Leave);
  }
}

// ---------------------------------------------------------------------------------------------
// 2b. On or off, the note about a refused switch, the schedule in the rollback set

// These hold whatever the default is.
TEST(OrcaReadHoldSwitch, OnNeedsGameplayRollbackAndNoIdleRollbackTest)
{
  EXPECT_TRUE(Orca::ReadHoldOnFor(true, "1", false));
  EXPECT_FALSE(Orca::ReadHoldOnFor(true, "0", false));
  for (const char* text : {"", "0", "1", "2", "on", "size"})
  {
    // Never without gameplay rollback, never with the idle-rollback test switch.
    EXPECT_FALSE(Orca::ReadHoldOnFor(false, text, false)) << '"' << text << '"';
    EXPECT_FALSE(Orca::ReadHoldOnFor(false, text, true)) << '"' << text << '"';
    EXPECT_FALSE(Orca::ReadHoldOnFor(true, text, true)) << '"' << text << '"';
  }
}

// THE DEFAULT, since 2026-12-26: on, unless ORCA_READ_HOLD is exactly "0".
TEST(OrcaReadHoldSwitch, EverythingBut0TurnsItOn)
{
  EXPECT_FALSE(Orca::ReadHoldOnFor(true, "0", false));
  for (const char* text : {"", "1", "2", "on", "true", "yes", " 1", "1 ", "01", "size", "78", "108"})
    EXPECT_TRUE(Orca::ReadHoldOnFor(true, text, false)) << '"' << text << '"';
}

TEST(OrcaReadHoldSwitch, TheSwitchNoteSaysWhyTheHoldWasRefused)
{
  const std::string idle =
      "off for this run: the read hold is not supported with ORCA_TEST_IDLE_ROLLBACK=1";
  // On and well set: nothing to say.
  for (const char* frames : {"", "size", "1", "78", "108", "600"})
    EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "1", false, frames), "") << frames;
  // Turned off by the idle-rollback test switch: said, whatever the frames are.
  EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "1", true, ""), idle);
  EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "1", true, "abc"), idle);
  EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "", true, ""), idle);
  // A value that is ignored.
  EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "1", false, "abc"),
            "ORCA_READ_HOLD_FRAMES=\"abc\" is not a number from 1 to 600 or \"size\": ignored, N "
            "is 86");
  EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "1", false, "601"),
            "ORCA_READ_HOLD_FRAMES=\"601\" is not a number from 1 to 600 or \"size\": ignored, N "
            "is 86");
  // Off anyway: nothing, whatever else is set.
  for (const bool idle_rollback : {false, true})
  {
    for (const char* frames : {"", "abc"})
    {
      EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(false, "1", idle_rollback, frames), "");
      EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(true, "0", idle_rollback, frames), "");
      EXPECT_EQ(Orca::ReadHoldSwitchNoteFor(false, "", idle_rollback, frames), "");
    }
  }
}

// The note and the switch never disagree: the note names the idle-rollback switch exactly when
// that switch alone turned the hold off, and a frames note comes only with the hold on.
TEST(OrcaReadHoldSwitch, TheSwitchNoteFollowsTheSwitch)
{
  for (const bool gameplay : {false, true})
  {
    for (const char* text : {"", "0", "1", "2", "on"})
    {
      for (const bool idle_rollback : {false, true})
      {
        const bool on = Orca::ReadHoldOnFor(gameplay, text, idle_rollback);
        const bool asked = Orca::ReadHoldOnFor(gameplay, text, false);
        const std::string note = Orca::ReadHoldSwitchNoteFor(gameplay, text, idle_rollback, "");
        const std::string bad = Orca::ReadHoldSwitchNoteFor(gameplay, text, idle_rollback, "abc");
        const std::string where = std::string(gameplay ? "gprb " : "no gprb ") + '"' + text +
                                  '"' + (idle_rollback ? " idle" : "");
        EXPECT_EQ(!note.empty(), asked && !on) << where;
        EXPECT_EQ(note.find("ORCA_TEST_IDLE_ROLLBACK") != std::string::npos, asked && !on) << where;
        EXPECT_EQ(bad.find("ORCA_READ_HOLD_FRAMES") != std::string::npos, on) << where;
        // The key and the settings text carry the hold exactly when it is on.
        const std::string tag = Orca::ReadHoldKeyTagFor(on, Orca::READ_HOLD_FRAMES_DEFAULT);
        EXPECT_EQ(Orca::AppendHoldKeyParts("|gprb=1|", on, tag, false).find("rdhold=") !=
                      std::string::npos,
                  on)
            << where;
      }
    }
  }
}

// "Nothing on the host decides": the schedule must come back with the requests a load restores.
TEST(OrcaReadHoldSwitch, TheScheduleIsInTheRollbackSetExactlyWhenTheHoldIsOn)
{
  std::vector<Region::Range> ranges;
  Region::AddReadHoldRange(ranges, false);
  EXPECT_TRUE(ranges.empty());
  ranges.push_back({0x80001000, 0x40, "something else"});
  Region::AddReadHoldRange(ranges, false);
  ASSERT_EQ(ranges.size(), 1u);
  Region::AddReadHoldRange(ranges, true);
  ASSERT_EQ(ranges.size(), 2u);
  EXPECT_EQ(ranges[0].address, 0x80001000u);
  EXPECT_EQ(ranges[0].size, 0x40u);
  EXPECT_EQ(ranges[1].address, Orca::UX::FreeSpace::kReadHoldTable.begin);
  EXPECT_EQ(ranges[1].size, Orca::UX::FreeSpace::kReadHoldTable.Size());
  EXPECT_EQ(ranges[1].label, "Subspace read-hold schedule");
  // The whole schedule: its header and every entry.
  EXPECT_EQ(ranges[1].address, TABLE);
  EXPECT_GE(ranges[1].size, 0x10 + TABLE_ENTRIES * 0x10);
}

// ---------------------------------------------------------------------------------------------
// 3. The schedule

TEST_F(OrcaReadHoldLive, TheCachedSwitchFunctionsFollowThePureRules)
{
  EXPECT_EQ(Orca::ReadHoldKeyTag(),
            Orca::ReadHoldKeyTagFor(Orca::ReadHoldOn(), Orca::ReadHoldFrames()));
  // Off, N is 0; on, it is 0 too in this process ("size", set at the top of this file).
  EXPECT_TRUE(s_size_rule_set);
  EXPECT_EQ(Orca::ReadHoldFrames(), 0);
  // The cached switch and its note are the pure rules applied to this process's own switches.
  const bool gameplay = Orca::GameplayRollback();
  const std::string text = Orca::GetEnv("ORCA_READ_HOLD");
  const bool idle = Orca::GetEnv("ORCA_TEST_IDLE_ROLLBACK") == "1";
  EXPECT_EQ(Orca::ReadHoldOn(), Orca::ReadHoldOnFor(gameplay, text, idle));
  EXPECT_EQ(Orca::ReadHoldSwitchNote(),
            Orca::ReadHoldSwitchNoteFor(gameplay, text, idle,
                                        Orca::GetEnv("ORCA_READ_HOLD_FRAMES")));
  for (const u64 bytes : {u64{0}, MIB, 30 * MIB})
  {
    EXPECT_EQ(Region::ReadHoldFramesForBytes(bytes),
              Region::ReadHoldFramesFor(Orca::ReadHoldFrames(), bytes));
  }
}

TEST_F(OrcaReadHoldLive, NothingIsHeldBeforeBegin)
{
  g.SetGameFrame(200);
  const u32 r = g.Ask(0, CRC_A, 4096);
  Top(5);
  Step(6);
  After(6);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(g.TableWord(), Orca::UX::FreeSpace::kReadHoldTableOriginalWord);
}

TEST_F(OrcaReadHoldLive, BeginWritesAnEmptyScheduleOverTheDeadCode)
{
  Begin();
  EXPECT_EQ(g.TableWord(), TABLE_MAGIC);
  for (u32 at = 4; at < TABLE_BYTES; at += 4)
    ASSERT_EQ(g.R32(TABLE + at), 0u) << at;
}

TEST_F(OrcaReadHoldLive, BeginClearsAScheduleLeftRunning)
{
  g.W32(TABLE, TABLE_MAGIC);
  g.W8(TABLE + 0x04, 1);
  g.W32(TABLE + 0x10, REQUESTS);
  Begin();
  EXPECT_EQ(g.TableWord(), TABLE_MAGIC);
  EXPECT_EQ(g.TablePhase(), 0);
  for (u32 at = 4; at < TABLE_BYTES; at += 4)
    ASSERT_EQ(g.R32(TABLE + at), 0u) << at;
  // Cleared, it has not seen a countdown: a read in play is not held.
  g.SetGameFrame(200);
  const u32 r = g.Ask(0, CRC_A, 4096);
  Top(5);
  EXPECT_FALSE(g.Held(r));
}

TEST_F(OrcaReadHoldLive, MemoryThatIsNeitherGameCodeNorAScheduleTurnsTheHoldOff)
{
  g.W32(TABLE, 0x12345678);
  Arm();
  const u32 r = g.Ask(0, CRC_A, 4096);
  Top(100);
  Step(101);
  g.Finish(r);
  After(101);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(g.TableWord(), 0x12345678u);
  EXPECT_EQ(g.R8(TABLE + 0x08), 0xA5);
}

TEST_F(OrcaReadHoldLive, ArmsOnlyAfterTheCountdownWasSeen)
{
  Begin();
  EXPECT_EQ(g.TablePhase(), 0);
  // Region mode began with the game frame already past the countdown.
  g.SetGameFrame(200);
  const u32 r = g.Ask(0, CRC_A, 4096);
  Top(5);
  Step(6);
  EXPECT_EQ(g.TablePhase(), 0);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, HoldsFromGameFrame120)
{
  Begin();
  g.SetGameFrame(10);
  Top(1);
  EXPECT_EQ(g.TablePhase(), 1);
  const u32 r = g.Ask(0, CRC_A, 4096);
  Top(2);
  EXPECT_FALSE(g.Held(r));
  g.SetGameFrame(119);
  Top(3);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(g.EntriesInUse(), 0u);
  g.SetGameFrame(120);
  Top(4);
  EXPECT_TRUE(g.Held(r));
  const auto e = g.Entry(r);
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->crc, CRC_A);
  EXPECT_EQ(e->state, PENDING);
  EXPECT_EQ(e->frame, 4u);
  EXPECT_EQ(e->release, NO_RELEASE);
}

TEST_F(OrcaReadHoldLive, HoldsOnlyUnderItsGuards)
{
  Arm();
  u32 frame = 100;
  u32 slot = 0;
  const auto held = [&] {
    const u32 r = g.Ask(slot, static_cast<u16>(0x5000 + slot), 4096);
    ++slot;
    Top(frame++);
    const bool is_held = g.Held(r);
    EXPECT_EQ(g.Entry(r).has_value(), is_held);
    g.Deliver(r);
    Top(frame++);
    return is_held;
  };
  EXPECT_TRUE(held());
  // Not the fight scene.
  g.SetSceneName("scMenu");
  EXPECT_FALSE(held());
  g.SetSceneName("scMelee");
  EXPECT_TRUE(held());
  // The game plays a replay.
  g.SetRecorderMode(1);
  EXPECT_FALSE(held());
  // Not recording is no reason not to hold.
  g.SetRecorderMode(0);
  EXPECT_TRUE(held());
  g.SetRecorderMode(2);
  // The game's own sync mode.
  g.SetManagerSyncMode(true);
  EXPECT_FALSE(held());
  g.SetManagerSyncMode(false);
  // Input comes from somewhere else than the pads.
  g.SetSwitchSource(1);
  EXPECT_FALSE(held());
  g.SetSwitchSource(0);
  g.SetSwitchPointer(0);
  EXPECT_FALSE(held());
  g.SetSwitchPointer(IP_SWITCH);
  EXPECT_TRUE(held());
  // Game set and a quit.
  g.SetGameSet(true);
  EXPECT_FALSE(held());
  g.SetGameSet(false);
  g.SetQuit(true);
  EXPECT_FALSE(held());
  g.SetQuit(false);
  EXPECT_TRUE(held());
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, OnlyReadsThatLeaveANoteAreHeld)
{
  Arm();
  const u32 no_note = g.Ask(0, CRC_A, 4096, 0);
  const u32 no_sync = g.Ask(1, CRC_B, 4096, NOTE | NO_SYNC);
  const u32 not_a_read = g.Ask(2, CRC_C, 4096, NOTE | (1u << 20));
  const u32 note = g.Ask(3, CRC_D, 4096, NOTE);
  Top(100);
  Step(101);
  EXPECT_FALSE(g.Held(no_note));
  EXPECT_FALSE(g.Held(no_sync));
  EXPECT_FALSE(g.Held(not_a_read));
  EXPECT_TRUE(g.Held(note));
  EXPECT_EQ(g.EntriesInUse(), 1u);
}

TEST_F(OrcaReadHoldLive, ReleaseIsRequestPlusN)
{
  Arm();
  const u32 size = static_cast<u32>(3 * MIB);
  const u32 n = N(size);
  const u32 r = HoldOne(0, CRC_A, size, 100);
  auto e = g.Entry(r);
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->crc, CRC_A);
  EXPECT_EQ(e->state, SCHEDULED);
  EXPECT_EQ(e->frame, 100u);
  EXPECT_EQ(e->release, 100 + n);
  EXPECT_EQ(u32{e->n}, std::min<u32>(n, 255));
  EXPECT_TRUE(g.Held(r));
  for (u32 frame = 101; frame < 100 + n; ++frame)
  {
    Pass(frame);
    ASSERT_TRUE(g.Held(r)) << "let go in frame " << frame << ", due " << 100 + n;
  }
  Step(100 + n);
  EXPECT_FALSE(g.Held(r));
  // The request is otherwise as it was: the game's own update delivers it.
  EXPECT_EQ(g.Flags(r), DONE);
  e = g.Entry(r);
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->state, LET_GO);
  g.Deliver(r);
  Top(100 + n);
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, AnEventsFilesShareOneReleaseFromTheirSizeInAll)
{
  ASSERT_TRUE(SizeRule()) << "ORCA_READ_HOLD_FRAMES is not \"size\" here: the sum is not tested";
  // 19 for the first file alone, 28 for the second, 37 for both.
  ASSERT_EQ(N(3 * MIB), 37u);
  Arm();
  const u32 a = g.Ask(0, CRC_A, static_cast<u32>(MIB));
  const u32 b = g.Ask(1, CRC_B, static_cast<u32>(2 * MIB));
  Top(100);
  g.Finish(a);
  g.Finish(b);
  Top(100);
  After(100);
  const u32 n = N(3 * MIB);
  for (const u32 r : {a, b})
  {
    const auto e = g.Entry(r);
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->state, SCHEDULED);
    EXPECT_EQ(e->frame, 100u);
    EXPECT_EQ(e->release, 100 + n);
  }
  Passes(101, 100 + n - 1);
  EXPECT_EQ(HeldCount({a, b}), 2u);
  Step(100 + n);
  EXPECT_EQ(HeldCount({a, b}), 0u);
}

TEST_F(OrcaReadHoldLive, AReadFirstSeenAtALogicStepIsHeldFromThere)
{
  Arm();
  const u32 r = g.Ask(0, CRC_A, 4096);
  Step(100);
  EXPECT_TRUE(g.Held(r));
  const auto e = g.Entry(r);
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->state, PENDING);
  EXPECT_EQ(e->frame, 100u);
}

TEST_F(OrcaReadHoldLive, APausedStepMovesTheReleaseOnAndReleasesNothing)
{
  Arm();
  const u32 n = N(MIB);
  const u32 r = HoldOne(0, CRC_A, static_cast<u32>(MIB), 100);
  const u32 due = 100 + n;
  Passes(101, due - 1);
  ASSERT_TRUE(g.Held(r));
  g.SetPauseStatus(1);
  Step(due);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).release, due + 1);
  EXPECT_EQ(E(r).state, SCHEDULED);
  Top(due);
  After(due);
  Step(due + 1);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).release, due + 2);
  Top(due + 1);
  After(due + 1);
  g.SetPauseStatus(0);
  Step(due + 2);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(E(r).state, LET_GO);
  // The request frame and N are kept: the release went on by the two paused steps.
  EXPECT_EQ(E(r).frame, 100u);
  EXPECT_EQ(E(r).release, due + 2);
}

TEST_F(OrcaReadHoldLive, SeveralPausedStepsMoveEveryScheduledRelease)
{
  Arm();
  const u32 n = N(MIB);
  ASSERT_GT(n, 6u) << "this test needs a hold longer than its pause";
  const u32 a = HoldOne(0, CRC_A, static_cast<u32>(MIB), 100);
  const u32 b = HoldOne(1, CRC_B, static_cast<u32>(MIB), 101);
  EXPECT_EQ(E(a).release, 100 + n);
  EXPECT_EQ(E(b).release, 101 + n);
  Passes(102, 104);
  g.SetPauseStatus(1);
  for (u32 frame = 105; frame < 110; ++frame)
  {
    Pass(frame);
    EXPECT_EQ(E(a).release, 100 + n + (frame - 104));
    EXPECT_EQ(E(b).release, 101 + n + (frame - 104));
  }
  g.SetPauseStatus(0);
  const u32 due = 100 + n + 5;
  for (u32 frame = 110; frame < due; ++frame)
  {
    Pass(frame);
    ASSERT_EQ(HeldCount({a, b}), 2u) << frame;
  }
  Step(due);
  EXPECT_FALSE(g.Held(a));
  EXPECT_TRUE(g.Held(b));
  Top(due);
  After(due);
  Step(due + 1);
  EXPECT_FALSE(g.Held(b));
}

TEST_F(OrcaReadHoldLive, APauseCountsOnlyWhileTheGameRecords)
{
  Arm();
  const u32 n = N(MIB);
  const u32 r = HoldOne(0, CRC_A, static_cast<u32>(MIB), 100);
  g.SetRecorderMode(0);
  g.SetPauseStatus(1);
  Passes(101, 100 + n - 1);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).release, 100 + n);
  Step(100 + n);
  EXPECT_FALSE(g.Held(r));
}

TEST_F(OrcaReadHoldLive, OnlyPauseStatus1IsAPause)
{
  Arm();
  const u32 n = N(MIB);
  const u32 r = HoldOne(0, CRC_A, static_cast<u32>(MIB), 100);
  g.SetPauseStatus(2);
  Passes(101, 100 + n - 1);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).release, 100 + n);
  Step(100 + n);
  EXPECT_FALSE(g.Held(r));
}

TEST_F(OrcaReadHoldLive, TwoReadsOfOneFileAreNeverLetGoInOneStep)
{
  Arm();
  const u32 first = g.Ask(0, CRC_A, static_cast<u32>(MIB));
  const u32 second = g.Ask(1, CRC_A, static_cast<u32>(MIB));
  const u32 other = g.Ask(2, CRC_B, static_cast<u32>(MIB));
  Top(100);
  for (const u32 r : {first, second, other})
    g.Finish(r);
  Top(100);
  After(100);
  const u32 due = 100 + N(3 * MIB);
  Passes(101, due - 1);
  ASSERT_EQ(HeldCount({first, second, other}), 3u);
  Step(due);
  EXPECT_FALSE(g.Held(first));
  EXPECT_TRUE(g.Held(second));
  // A read of another file asked for after it is not kept back by it.
  EXPECT_FALSE(g.Held(other));
  EXPECT_EQ(E(second).state, SCHEDULED);
  EXPECT_EQ(E(second).release, due);
  g.Deliver(first);
  g.Deliver(other);
  Top(due);
  After(due);
  Step(due + 1);
  EXPECT_FALSE(g.Held(second));
}

TEST_F(OrcaReadHoldLive, ThreeReadsOfOneFileTakeThreeSteps)
{
  Arm();
  std::vector<u32> reads;
  for (u32 i = 0; i < 3; ++i)
    reads.push_back(g.Ask(i, CRC_A, 4096));
  Top(100);
  for (const u32 r : reads)
    g.Finish(r);
  Top(100);
  After(100);
  const u32 due = 100 + N(3 * 4096);
  Passes(101, due - 1);
  for (u32 i = 0; i < 3; ++i)
  {
    ASSERT_EQ(HeldCount(reads), 3 - i);
    Step(due + i);
    ASSERT_EQ(HeldCount(reads), 2 - i);
    EXPECT_FALSE(g.Held(reads[i]));
    Top(due + i);
    After(due + i);
  }
}

TEST_F(OrcaReadHoldLive, AtMostSevenReadsAreLetGoInAPass)
{
  Arm();
  std::vector<u32> reads;
  for (u32 i = 0; i < 9; ++i)
    reads.push_back(g.Ask(i, static_cast<u16>(0x6000 + i), 4096));
  Top(100);
  for (const u32 r : reads)
    g.Finish(r);
  Top(100);
  After(100);
  const u32 due = 100 + N(9 * 4096);
  Passes(101, due - 1);
  ASSERT_EQ(HeldCount(reads), 9u);
  Step(due);
  EXPECT_EQ(HeldCount(reads), 2u);
  // In the order they were asked for.
  EXPECT_TRUE(g.Held(reads[7]));
  EXPECT_TRUE(g.Held(reads[8]));
  Top(due);
  After(due);
  Step(due + 1);
  EXPECT_EQ(HeldCount(reads), 0u);
}

TEST_F(OrcaReadHoldLive, NotesAlreadyWaitingForTheRecordLeaveLessRoom)
{
  Arm();
  std::vector<u32> reads;
  for (u32 i = 0; i < 9; ++i)
    reads.push_back(g.Ask(i, static_cast<u16>(0x6000 + i), 4096));
  Top(100);
  for (const u32 r : reads)
    g.Finish(r);
  Top(100);
  After(100);
  const u32 due = 100 + N(9 * 4096);
  Passes(101, due - 1);
  // The record is full: nothing is let go, and nothing is lost.
  g.SetNotesWaiting(7);
  Step(due);
  EXPECT_EQ(HeldCount(reads), 9u);
  g.SetNotesWaiting(200);
  Step(due + 1);
  EXPECT_EQ(HeldCount(reads), 9u);
  g.SetNotesWaiting(3);
  Step(due + 2);
  EXPECT_EQ(HeldCount(reads), 5u);
  Step(due + 3);
  EXPECT_EQ(HeldCount(reads), 1u);
  EXPECT_TRUE(g.Held(reads[8]));
  // Not recording, the notes' count means nothing.
  g.SetRecorderMode(0);
  g.SetNotesWaiting(7);
  Step(due + 4);
  EXPECT_EQ(HeldCount(reads), 0u);
}

TEST_F(OrcaReadHoldLive, ALaterEventIsNeverReleasedBeforeAnOlderOne)
{
  ASSERT_TRUE(SizeRule()) << "ORCA_READ_HOLD_FRAMES is not \"size\" here: the order is not tested";
  Arm();
  const u32 large_size = static_cast<u32>(30 * MIB), little_size = static_cast<u32>(MIB);
  // By its own size the later, little one would be due at 101 + 19, long before 100 + 280.
  ASSERT_EQ(N(large_size), 280u);
  ASSERT_EQ(N(little_size), 19u);
  const u32 a = HoldOne(0, CRC_A, large_size, 100);
  const u32 b = HoldOne(1, CRC_B, little_size, 101);
  const u32 a_due = 100 + N(large_size);
  EXPECT_EQ(E(a).release, a_due);
  EXPECT_EQ(E(b).release, a_due);
  // The table's N is a byte: 255 stands for anything longer.
  EXPECT_EQ(u32{E(a).n}, 255u);
  EXPECT_EQ(u32{E(b).n}, 19u);
  EXPECT_EQ(E(b).release, std::max<u32>(101 + N(little_size), a_due));
  EXPECT_GE(E(b).release, E(a).release);
  // Each keeps its own request frame and N.
  EXPECT_EQ(E(b).frame, 101u);
  EXPECT_EQ(u32{E(b).n}, std::min<u32>(N(little_size), 255));
  EXPECT_EQ(u32{E(a).n}, std::min<u32>(N(large_size), 255));
}

TEST_F(OrcaReadHoldLive, AnOlderEventMovedOnByAPauseKeepsALaterOneBehindIt)
{
  Arm();
  const u32 size = static_cast<u32>(MIB);
  const u32 n = N(size);
  ASSERT_GT(n, 6u) << "this test needs a hold longer than its pause";
  const u32 a = HoldOne(0, CRC_A, size, 100);
  // The second read is asked for one frame later and is not read yet when the wait gives up.
  Step(101);
  const u32 b = g.Ask(1, CRC_B, size);
  Top(101);
  After(101);
  EXPECT_EQ(E(b).state, PENDING);
  EXPECT_EQ(E(b).release, NO_RELEASE);
  g.SetPauseStatus(1);
  Passes(102, 104);
  g.SetPauseStatus(0);
  EXPECT_EQ(E(a).release, 103 + n);
  // A pause moves only what has a release frame.
  EXPECT_EQ(E(b).release, NO_RELEASE);
  g.Finish(b);
  Top(104);
  After(104);
  // By its own request frame it would be due at 101 + N, before the older event.
  EXPECT_EQ(E(b).state, SCHEDULED);
  EXPECT_EQ(E(b).frame, 101u);
  EXPECT_EQ(E(b).release, 103 + n);
  for (u32 frame = 105; frame < 103 + n; ++frame)
  {
    Pass(frame);
    ASSERT_EQ(HeldCount({a, b}), 2u) << frame;
  }
  Step(103 + n);
  EXPECT_EQ(HeldCount({a, b}), 0u);
}

TEST_F(OrcaReadHoldLive, AReadNotReadWhenTheWaitGaveUpKeepsItsRequestFrame)
{
  Arm();
  const u32 size = static_cast<u32>(MIB);
  const u32 r = g.Ask(0, CRC_A, size);
  Top(100);
  After(100);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).state, PENDING);
  for (u32 frame = 101; frame <= 105; ++frame)
  {
    Pass(frame);
    ASSERT_TRUE(g.Held(r));
    ASSERT_EQ(E(r).state, PENDING);
    ASSERT_EQ(E(r).release, NO_RELEASE);
  }
  g.Finish(r);
  Top(105);
  After(105);
  EXPECT_EQ(E(r).state, SCHEDULED);
  EXPECT_EQ(E(r).frame, 100u);
  EXPECT_EQ(E(r).release, 100 + N(size));
}

TEST_F(OrcaReadHoldLive, ADueReadThatIsNotReadYetIsNotLetGo)
{
  Arm();
  // An orphan is due at once, read or not.
  const u32 r = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  Top(100);
  ASSERT_TRUE(g.Entry(r).has_value());
  EXPECT_EQ(E(r).state, DUE);
  Step(101);
  EXPECT_TRUE(g.Held(r));
  g.Finish(r);
  Step(102);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(E(r).state, LET_GO);
}

TEST_F(OrcaReadHoldLive, GameSetLetsEverythingGo)
{
  Arm();
  const u32 size = static_cast<u32>(MIB);
  ASSERT_GT(N(size), 6u);
  const u32 a = HoldOne(0, CRC_A, size, 100);
  const u32 b = HoldOne(1, CRC_B, size, 101);
  const u32 c = g.Ask(2, CRC_C, size);
  Top(102);
  ASSERT_EQ(HeldCount({a, b, c}), 3u);
  g.SetGameSet(true);
  // A pause status at game set is not a pause.
  g.SetPauseStatus(1);
  Step(103);
  EXPECT_FALSE(g.Held(a));
  EXPECT_FALSE(g.Held(b));
  // Not physically read yet: it stays due and goes as soon as it is.
  EXPECT_TRUE(g.Held(c));
  EXPECT_EQ(E(c).state, DUE_END);
  // A read asked for after game set is the game's own.
  const u32 d = g.Ask(3, CRC_D, size);
  Top(103);
  After(103);
  EXPECT_FALSE(g.Held(d));
  g.Finish(c);
  Step(104);
  EXPECT_FALSE(g.Held(c));
  EXPECT_FALSE(g.Held(d));
}

TEST_F(OrcaReadHoldLive, AQuitLetsEverythingGo)
{
  Arm();
  const u32 size = static_cast<u32>(MIB);
  ASSERT_GT(N(size), 6u);
  const u32 a = HoldOne(0, CRC_A, size, 100);
  const u32 b = HoldOne(1, CRC_B, size, 101);
  Passes(102, 103);
  ASSERT_EQ(HeldCount({a, b}), 2u);
  g.SetQuit(true);
  Step(104);
  EXPECT_EQ(HeldCount({a, b}), 0u);
  EXPECT_EQ(E(a).state, LET_GO);
  EXPECT_EQ(E(b).state, LET_GO);
}

TEST_F(OrcaReadHoldLive, GameSetStillKeepsTwoReadsOfOneFileApart)
{
  Arm();
  const u32 first = HoldOne(0, CRC_A, 4096, 100);
  const u32 second = HoldOne(1, CRC_A, 4096, 101);
  g.SetGameSet(true);
  Step(102);
  EXPECT_FALSE(g.Held(first));
  EXPECT_TRUE(g.Held(second));
  Step(103);
  EXPECT_FALSE(g.Held(second));
}

TEST_F(OrcaReadHoldLive, AFullScheduleLeavesTheNextReadToTheGame)
{
  Arm();
  std::vector<u32> reads;
  for (u32 i = 0; i < TABLE_ENTRIES + 1; ++i)
    reads.push_back(g.Ask(i, static_cast<u16>(0x7000 + i), 4096));
  Top(100);
  const u32 extra = reads.back();
  reads.pop_back();
  EXPECT_EQ(g.EntriesInUse(), TABLE_ENTRIES);
  EXPECT_EQ(HeldCount(reads), TABLE_ENTRIES);
  EXPECT_FALSE(g.Held(extra));
  EXPECT_FALSE(g.Entry(extra).has_value());
  // The game takes the one that is not held; the rest go by the schedule, seven a pass.
  for (const u32 r : reads)
    g.Finish(r);
  g.Finish(extra);
  Top(100);
  EXPECT_FALSE(g.Held(extra));
  g.Deliver(extra);
  After(100);
  const u32 due = 100 + N(u64{TABLE_ENTRIES} * 4096);
  Passes(101, due - 1);
  ASSERT_EQ(HeldCount(reads), TABLE_ENTRIES);
  const u32 left[] = {17, 10, 3, 0};
  for (u32 i = 0; i < 4; ++i)
  {
    Step(due + i);
    EXPECT_EQ(HeldCount(reads), left[i]);
  }
}

TEST_F(OrcaReadHoldLive, AnEntryIsDroppedWhenItsReadIsGone)
{
  Arm();
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  ASSERT_EQ(g.EntriesInUse(), 1u);
  g.Deliver(r);
  Top(101);
  EXPECT_EQ(g.EntriesInUse(), 0u);
  // The slot is free for the next read.
  const u32 next = g.Ask(1, CRC_B, 4096);
  Top(102);
  EXPECT_TRUE(g.Held(next));
  EXPECT_EQ(g.EntryAt(0).request, next);
}

TEST_F(OrcaReadHoldLive, AnEntryIsDroppedAtALogicStepToo)
{
  Arm();
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  g.Deliver(r);
  Step(101);
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, AnEntryIsDroppedWhenItsSlotHoldsAnotherFile)
{
  Arm();
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  // The same pool slot, a new request for another file.
  ASSERT_EQ(g.Ask(0, CRC_B, 4096), r);
  Top(101);
  EXPECT_EQ(g.EntriesInUse(), 1u);
  const auto e = g.Entry(r);
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->crc, CRC_B);
  EXPECT_EQ(e->state, PENDING);
  EXPECT_EQ(e->frame, 101u);
  EXPECT_EQ(e->release, NO_RELEASE);
  EXPECT_TRUE(g.Held(r));
}

TEST_F(OrcaReadHoldLive, AnEntryIsDroppedWhenTheGameCancelsOrTakesTheRead)
{
  Arm();
  const u32 cancelled = HoldOne(0, CRC_A, 4096, 100);
  const u32 ready = HoldOne(1, CRC_B, 4096, 100);
  const u32 released = HoldOne(2, CRC_C, 4096, 100);
  const u32 no_note = HoldOne(3, CRC_D, 4096, 100);
  ASSERT_EQ(g.EntriesInUse(), 4u);
  g.SetFlags(cancelled, HELD | DONE | CANCEL);
  g.SetWord(ready, NOTE | 0x1000);
  g.SetFlags(released, HELD | DONE | RELEASED);
  g.SetWord(no_note, 0);
  Top(101);
  EXPECT_EQ(g.EntriesInUse(), 0u);
  // The requests are left as the game made them.
  EXPECT_EQ(g.Flags(cancelled), HELD | DONE | CANCEL);
  EXPECT_EQ(g.Flags(ready), HELD | DONE);
  EXPECT_EQ(g.Flags(released), HELD | DONE | RELEASED);
  EXPECT_EQ(g.Flags(no_note), HELD | DONE);
}

TEST_F(OrcaReadHoldLive, ALetGoEntryMakesWayForANewRequestInItsSlot)
{
  Arm();
  const u32 n = N(4096);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  Passes(101, 100 + n - 1);
  Step(100 + n);
  ASSERT_FALSE(g.Held(r));
  ASSERT_EQ(E(r).state, LET_GO);
  // Delivered, and the same file asked for again from the same pool slot before the next look.
  ASSERT_EQ(g.Ask(0, CRC_A, 4096), r);
  Top(100 + n);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(g.EntriesInUse(), 1u);
  EXPECT_EQ(E(r).state, PENDING);
  EXPECT_EQ(E(r).frame, 100 + n);
}

TEST_F(OrcaReadHoldLive, AHeldReadWithNoEntryIsLetGoAtOnce)
{
  Arm();
  const u32 r = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  g.Finish(r);
  Top(100);
  const auto e = g.Entry(r);
  ASSERT_TRUE(e.has_value());
  EXPECT_EQ(e->state, DUE);
  Step(101);
  EXPECT_FALSE(g.Held(r));
}

TEST_F(OrcaReadHoldLive, AReadTheGameHoldsItselfIsLeftAlone)
{
  Arm();
  g.SetManagerSyncMode(true);
  const u32 r = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  g.Finish(r);
  Top(100);
  Step(101);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, ALostHoldBitIsSetAgainAndTheReadLetGoAtOnce)
{
  Arm();
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  g.SetFlags(r, DONE);
  Top(101);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).state, DUE);
  Step(102);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(E(r).state, LET_GO);
}

TEST_F(OrcaReadHoldLive, ALostHoldBitBeforeTheScheduleIsOnlySetAgain)
{
  Arm();
  const u32 r = g.Ask(0, CRC_A, 4096);
  Top(100);
  ASSERT_TRUE(g.Held(r));
  g.SetFlags(r, 0);
  Top(100);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).state, PENDING);
}

TEST_F(OrcaReadHoldLive, ALostHoldBitWithTheGuardsGoneLeavesTheReadToTheGame)
{
  Arm();
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  g.SetFlags(r, DONE);
  g.SetRecorderMode(1);
  Top(101);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, NothingIsHeldOrLetGoWhileTheScheduleIsGone)
{
  Arm();
  const u32 n = N(4096);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  Passes(101, 100 + n - 1);
  // A load from before the fight's start put the game's code back.
  g.W32(TABLE, Orca::UX::FreeSpace::kReadHoldTableOriginalWord);
  const u32 other = g.Ask(1, CRC_B, 4096);
  Step(100 + n);
  Top(100 + n);
  After(100 + n);
  EXPECT_TRUE(g.Held(r));
  EXPECT_FALSE(g.Held(other));
  // A later load brings it back.
  g.W32(TABLE, TABLE_MAGIC);
  Step(100 + n + 1);
  EXPECT_FALSE(g.Held(r));
}

TEST(OrcaReadHoldSwitch, TheScheduleIsSetUpAgainOnlyOverGameCodeBeforeTheFightIsArmed)
{
  Region::HoldSetupLook look;
  look.running = true;
  look.readable = true;
  look.valid = false;
  look.first_word = Orca::UX::FreeSpace::kReadHoldTableOriginalWord;
  look.in_fight = true;
  look.before_arming = true;
  EXPECT_TRUE(Region::HoldTableNeedsSetup(look));
  const auto without = [&look](auto change) {
    Region::HoldSetupLook other = look;
    change(other);
    return Region::HoldTableNeedsSetup(other);
  };
  EXPECT_FALSE(without([](auto& l) { l.running = false; }));
  EXPECT_FALSE(without([](auto& l) { l.readable = false; }));
  EXPECT_FALSE(without([](auto& l) { l.valid = true; }));
  EXPECT_FALSE(without([](auto& l) { l.first_word = 0; }));
  EXPECT_FALSE(without([](auto& l) { l.first_word = TABLE_MAGIC; }));
  EXPECT_FALSE(without([](auto& l) { l.in_fight = false; }));
  EXPECT_FALSE(without([](auto& l) { l.before_arming = false; }));
}

TEST_F(OrcaReadHoldLive, AReRunPastTheFightsStartGetsTheScheduleAgain)
{
  // The state one pass before the fight: the game's code where the schedule will be.
  const Guest::Snapshot before = g.Save();
  const auto play = [&](bool rerun) {
    g.SetGameFrame(10);
    Top(1, !rerun);
    g.SetGameFrame(200);
    const u32 r = HoldOne(0, CRC_A, 4096, 100);
    EXPECT_TRUE(g.Held(r));
    return E(r).release;
  };
  Begin();
  const Guest::Snapshot begun = g.Save();
  const u32 release = play(false);
  ASSERT_EQ(release, 100 + N(4096));
  // A rollback from before the fight's start, whose re-run enters the fight again.
  g.Load(before);
  ASSERT_NE(g.TableWord(), TABLE_MAGIC);
  EXPECT_TRUE(Region::ReadHoldRestore(guard, 0, false, true));
  EXPECT_EQ(g.Save().table, begun.table);
  EXPECT_FALSE(Region::ReadHoldRestore(guard, 0, false, true));
  // The held read then goes at the frame it goes at on the PC that did not roll back.
  EXPECT_EQ(play(true), release);
}

TEST_F(OrcaReadHoldLive, TheScheduleIsNotSetUpAgainWhereItIsNotDue)
{
  // Not begun.
  EXPECT_FALSE(Region::ReadHoldRestore(guard, 0, false, true));
  Begin();
  g.SetGameFrame(10);
  Top(1);
  g.SetGameFrame(200);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  // In use: left alone.
  const Guest::Snapshot in_use = g.Save();
  EXPECT_FALSE(Region::ReadHoldRestore(guard, 100, false, true));
  EXPECT_EQ(g.Save().table, in_use.table);
  EXPECT_TRUE(g.Held(r));
  // Gone, but the fight is in play already: an empty schedule here would not be the other PC's.
  g.W32(TABLE, Orca::UX::FreeSpace::kReadHoldTableOriginalWord);
  EXPECT_FALSE(Region::ReadHoldRestore(guard, 100, false, false));
  // Not the fight scene yet, or not the game's code.
  g.SetSceneName("scMemoryChange");
  EXPECT_FALSE(Region::ReadHoldRestore(guard, 100, false, true));
  g.SetSceneName("scMelee");
  g.W32(TABLE, 0x12345678);
  EXPECT_FALSE(Region::ReadHoldRestore(guard, 100, false, true));
  EXPECT_EQ(g.TableWord(), 0x12345678u);
}

TEST_F(OrcaReadHoldLive, AReRunAfterALoadLetsGoInTheSameFrame)
{
  Arm();
  const u32 n = N(4096);
  ASSERT_GT(n, 6u);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  Passes(101, 103);
  const Guest::Snapshot saved = g.Save();
  Passes(104, 100 + n - 1);
  ASSERT_TRUE(g.Held(r));
  Step(100 + n);
  ASSERT_FALSE(g.Held(r));
  g.Deliver(r);
  Top(100 + n);
  After(100 + n);
  ASSERT_EQ(g.EntriesInUse(), 0u);
  // The rollback: the schedule comes back with the request it describes.
  g.Load(saved);
  ASSERT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).state, SCHEDULED);
  EXPECT_EQ(E(r).release, 100 + n);
  for (u32 frame = 104; frame < 100 + n; ++frame)
  {
    Pass(frame, false);
    ASSERT_TRUE(g.Held(r)) << frame;
  }
  Step(100 + n, false);
  EXPECT_FALSE(g.Held(r));
}

TEST_F(OrcaReadHoldLive, AReRunSeesThePauseAgain)
{
  Arm();
  const u32 n = N(4096);
  ASSERT_GT(n, 6u);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  Passes(101, 102);
  const Guest::Snapshot saved = g.Save();
  for (const bool live : {true, false})
  {
    g.Load(saved);
    g.SetPauseStatus(1);
    Pass(103, live);
    Pass(104, live);
    g.SetPauseStatus(0);
    EXPECT_EQ(E(r).release, 100 + n + 2) << live;
    for (u32 frame = 105; frame < 100 + n + 2; ++frame)
    {
      Pass(frame, live);
      ASSERT_TRUE(g.Held(r)) << frame;
    }
    Step(100 + n + 2, live);
    EXPECT_FALSE(g.Held(r)) << live;
  }
}

TEST_F(OrcaReadHoldLive, EndLetsGoWhatIsStillHeldAndEmptiesTheSchedule)
{
  Arm();
  const u32 a = HoldOne(0, CRC_A, 4096, 100);
  const u32 b = g.Ask(1, CRC_B, 4096);
  Top(101);
  ASSERT_EQ(HeldCount({a, b}), 2u);
  Region::ReadHoldEnd(guard, "a test's fight end");
  EXPECT_EQ(HeldCount({a, b}), 0u);
  EXPECT_EQ(g.Flags(a), DONE);
  EXPECT_EQ(g.TableWord(), TABLE_MAGIC);
  EXPECT_EQ(g.TablePhase(), 0);
  EXPECT_EQ(g.EntriesInUse(), 0u);
  // Closed: nothing is held until the next fight begins.
  const u32 c = g.Ask(2, CRC_C, 4096);
  Top(102);
  Step(103);
  EXPECT_FALSE(g.Held(c));
}

TEST_F(OrcaReadHoldLive, EndLeavesTheGamesOwnHoldsAlone)
{
  Arm();
  const u32 a = HoldOne(0, CRC_A, 4096, 100);
  g.SetRecorderMode(1);
  Region::ReadHoldEnd(guard, "a test's fight end");
  EXPECT_TRUE(g.Held(a));
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, TheNextFightStartsFromAnEmptySchedule)
{
  Arm();
  const u32 a = HoldOne(0, CRC_A, 4096, 100);
  Region::ReadHoldEnd(guard, "a test's fight end");
  g.Deliver(a);
  // The next fight: not armed until its own countdown is seen.
  Begin();
  g.SetGameFrame(300);
  const u32 b = g.Ask(1, CRC_B, 4096);
  Top(200);
  EXPECT_FALSE(g.Held(b));
  g.SetGameFrame(5);
  Top(201);
  g.SetGameFrame(130);
  Top(202);
  EXPECT_TRUE(g.Held(b));
  EXPECT_EQ(E(b).frame, 202u);
}

// The order of release is the order of asking, not the order of the schedule's entries: an entry
// freed early is taken by a later request (the "two Zeldas" order).
TEST_F(OrcaReadHoldLive, ReleaseOrderIsRequestOrderNotTableOrder)
{
  Arm();
  const u32 x = HoldOne(0, CRC_C, 4096, 100);
  const u32 a = HoldOne(1, CRC_A, 4096, 100);
  ASSERT_EQ(g.EntryAt(0).request, x);
  ASSERT_EQ(g.EntryAt(1).request, a);
  g.Deliver(x);
  Top(101);
  ASSERT_EQ(g.EntryAt(0).request, 0u);
  const u32 b = HoldOne(2, CRC_A, 4096, 102);
  // The later read of the same file sits in front of the older one.
  ASSERT_EQ(g.EntryAt(0).request, b);
  ASSERT_EQ(g.EntryAt(1).request, a);
  EXPECT_EQ(E(a).frame, 100u);
  EXPECT_EQ(E(b).frame, 102u);
  g.SetGameSet(true);
  Step(103);
  EXPECT_FALSE(g.Held(a));
  EXPECT_TRUE(g.Held(b));
  EXPECT_EQ(E(a).state, LET_GO);
  EXPECT_EQ(E(b).state, DUE_END);
  Step(104);
  EXPECT_FALSE(g.Held(b));
}

// A rollback to before the request: the re-run asks again and must come to the same schedule.
TEST_F(OrcaReadHoldLive, ARequestFirstMadeInAReRunIsHeldAndScheduledTheSame)
{
  Arm();
  const u32 n = N(4096);
  ASSERT_GT(n, 2u);
  const Guest::Snapshot saved = g.Save();
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  const HoldEntry first = E(r);
  ASSERT_EQ(first.state, SCHEDULED);
  ASSERT_EQ(first.release, 100 + n);
  Passes(101, 100 + n - 1);
  ASSERT_TRUE(g.Held(r));
  Step(100 + n);
  ASSERT_FALSE(g.Held(r));
  g.Load(saved);
  ASSERT_EQ(g.EntriesInUse(), 0u);
  ASSERT_EQ(HoldOne(0, CRC_A, 4096, 100, false), r);
  EXPECT_TRUE(g.Held(r));
  const HoldEntry again = E(r);
  EXPECT_EQ(again.crc, first.crc);
  EXPECT_EQ(again.state, first.state);
  EXPECT_EQ(again.n, first.n);
  EXPECT_EQ(again.frame, first.frame);
  EXPECT_EQ(again.release, first.release);
  // A read first seen at a re-run's logic step is held from there too.
  const u32 at_step = g.Ask(1, CRC_B, 4096);
  Step(101, false);
  EXPECT_TRUE(g.Held(at_step));
  EXPECT_EQ(E(at_step).state, PENDING);
  EXPECT_EQ(E(at_step).frame, 101u);
  g.Deliver(at_step);
  Top(101, false);
  After(101, false);
  for (u32 frame = 102; frame < 100 + n; ++frame)
  {
    Pass(frame, false);
    ASSERT_TRUE(g.Held(r)) << frame;
  }
  Step(100 + n, false);
  EXPECT_FALSE(g.Held(r));
}

// A pause keeps back what is scheduled, not what is due at once (an orphan, a lost hold bit).
TEST_F(OrcaReadHoldLive, AReadDueAtOnceIsLetGoInAPausedStep)
{
  Arm();
  const u32 size = static_cast<u32>(MIB);
  const u32 r = HoldOne(0, CRC_A, size, 100);
  const u32 s = HoldOne(1, CRC_B, size, 100);
  g.SetFlags(r, DONE);
  Top(101);
  ASSERT_TRUE(g.Held(r));
  ASSERT_EQ(E(r).state, DUE);
  const u32 s_release = E(s).release;
  g.SetPauseStatus(1);
  Step(102);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(E(r).state, LET_GO);
  EXPECT_TRUE(g.Held(s));
  EXPECT_EQ(E(s).state, SCHEDULED);
  EXPECT_EQ(E(s).release, s_release + 1);
}

TEST_F(OrcaReadHoldLive, AnEventWaitsForItsLastFileAndCountsThemAll)
{
  ASSERT_TRUE(SizeRule()) << "ORCA_READ_HOLD_FRAMES is not \"size\" here: the sum is not tested";
  Arm();
  const u32 a = g.Ask(0, CRC_A, static_cast<u32>(MIB));
  const u32 b = g.Ask(1, CRC_B, static_cast<u32>(2 * MIB));
  Top(100);
  // The wait gave up with one of the two read.
  g.Finish(a);
  Top(100);
  After(100);
  for (const u32 r : {a, b})
  {
    EXPECT_TRUE(g.Held(r));
    EXPECT_EQ(E(r).state, PENDING);
    EXPECT_EQ(E(r).release, NO_RELEASE);
  }
  Step(101);
  EXPECT_EQ(HeldCount({a, b}), 2u);
  g.Finish(b);
  Top(101);
  After(101);
  // 10 + 9 per MiB of both: 37, not the 19 of the file that was read first.
  for (const u32 r : {a, b})
  {
    EXPECT_EQ(E(r).state, SCHEDULED);
    EXPECT_EQ(E(r).frame, 100u);
    EXPECT_EQ(E(r).release, 137u);
    EXPECT_EQ(u32{E(r).n}, 37u);
  }
}

TEST_F(OrcaReadHoldLive, AHeldReadWithNoEntryAndAFullScheduleIsLetGoAtTheStepItself)
{
  Arm();
  std::vector<u32> reads;
  for (u32 i = 0; i < TABLE_ENTRIES; ++i)
    reads.push_back(g.Ask(i, static_cast<u16>(0x7000 + i), 4096));
  Top(100);
  ASSERT_EQ(g.EntriesInUse(), TABLE_ENTRIES);
  const u32 orphan = g.Ask(TABLE_ENTRIES, CRC_A, 4096, NOTE, HELD);
  // A loop top writes no request bit but the hold's own: left for the step.
  Top(100);
  EXPECT_TRUE(g.Held(orphan));
  EXPECT_FALSE(g.Entry(orphan).has_value());
  Step(101);
  EXPECT_EQ(g.Flags(orphan), 0);
  EXPECT_FALSE(g.Entry(orphan).has_value());
  EXPECT_EQ(HeldCount(reads), TABLE_ENTRIES);
  EXPECT_EQ(g.EntriesInUse(), TABLE_ENTRIES);
}

TEST_F(OrcaReadHoldLive, ALetGoReadHeldAgainIsLetGoAgain)
{
  Arm();
  const u32 n = N(4096);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  Passes(101, 100 + n - 1);
  Step(100 + n);
  ASSERT_FALSE(g.Held(r));
  ASSERT_EQ(E(r).state, LET_GO);
  // Something else set the bit before the game's update took the read.
  g.SetFlags(r, HELD | DONE);
  Top(100 + n);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(E(r).state, DUE);
  Step(100 + n + 1);
  EXPECT_EQ(g.Flags(r), DONE);
  EXPECT_EQ(E(r).state, LET_GO);
}

TEST_F(OrcaReadHoldLive, AReadHeldByThePlayingGameIsLeftAlone)
{
  Arm();
  g.SetRecorderMode(1);
  const u32 r = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  g.Finish(r);
  Top(100);
  Step(101);
  EXPECT_TRUE(g.Held(r));
  EXPECT_EQ(g.EntriesInUse(), 0u);
}

TEST_F(OrcaReadHoldLive, EndLeavesHoldsAloneInTheGamesSyncMode)
{
  Arm();
  const u32 a = HoldOne(0, CRC_A, 4096, 100);
  g.SetManagerSyncMode(true);
  Region::ReadHoldEnd(guard, "a test's fight end");
  EXPECT_TRUE(g.Held(a));
  EXPECT_EQ(g.EntriesInUse(), 0u);
  EXPECT_EQ(g.TablePhase(), 0);
}

// A sudden death's countdown: the game frame is back under 120 with reads still scheduled.
TEST_F(OrcaReadHoldLive, AScheduledReadIsLetGoOnTimeWhenTheHoldIsNoLongerArmed)
{
  Arm();
  const u32 n = N(4096);
  ASSERT_GT(n, 2u);
  const u32 r = HoldOne(0, CRC_A, 4096, 100);
  g.SetGameFrame(5);
  for (u32 frame = 101; frame < 100 + n; ++frame)
  {
    Step(frame);
    Top(frame);
    After(frame);
    ASSERT_TRUE(g.Held(r)) << frame;
    ASSERT_EQ(E(r).state, SCHEDULED) << frame;
    ASSERT_EQ(E(r).release, 100 + n) << frame;
  }
  // Nothing new is held there.
  const u32 other = g.Ask(1, CRC_B, 4096);
  Top(100 + n - 1);
  EXPECT_FALSE(g.Held(other));
  Step(100 + n);
  EXPECT_FALSE(g.Held(r));
  EXPECT_EQ(E(r).state, LET_GO);
  EXPECT_FALSE(g.Held(other));
  EXPECT_FALSE(g.Entry(other).has_value());
}

TEST_F(OrcaReadHoldLive, EitherQuitBitIsAQuit)
{
  Arm();
  const u32 a = HoldOne(0, CRC_A, 4096, 100);
  g.SetQuitByte(0x20);
  Step(101);
  EXPECT_FALSE(g.Held(a));
  EXPECT_EQ(E(a).state, LET_GO);
  const u32 b = g.Ask(1, CRC_B, 4096);
  Top(101);
  EXPECT_FALSE(g.Held(b));
  g.Deliver(a);
  g.Deliver(b);
  // The byte's other bits are not a quit.
  g.SetQuitByte(0xCF);
  const u32 c = g.Ask(2, CRC_C, 4096);
  Top(102);
  EXPECT_TRUE(g.Held(c));
}

// ---------------------------------------------------------------------------------------------
// 3b. What the loop-top wait still waits for (RunIoWait's count)

TEST_F(OrcaReadHoldWait, AHeldReadThatIsReadDoesNotKeepTheWaitOpen)
{
  EXPECT_EQ(Waiting(true), 0u);
  const u32 r = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  // Not read yet: the wait finishes the physical read between two frames.
  EXPECT_EQ(Waiting(true), 1u);
  g.Finish(r);
  ASSERT_EQ(g.Flags(r), HELD | DONE);
  // Read and held: it waits for its release frame, not for the disc.
  EXPECT_EQ(Waiting(true), 0u);
  // Let go by the hold: the game's update takes it, the wait sees it out.
  g.SetFlags(r, DONE);
  EXPECT_EQ(Waiting(true), 1u);
  // Released by the game's own replay player.
  g.SetFlags(r, HELD | RELEASED | DONE);
  EXPECT_EQ(Waiting(true), 1u);
  // Another kind of request carries the bit without being held.
  g.SetFlags(r, HELD | DONE);
  g.SetWord(r, NOTE | (1u << 20));
  EXPECT_EQ(Waiting(true), 1u);
  g.SetWord(r, NOTE);
  EXPECT_EQ(Waiting(true), 0u);
}

TEST_F(OrcaReadHoldWait, EveryOtherRequestCounts)
{
  const u32 held_read = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  const u32 held_read_2 = g.Ask(1, CRC_B, 4096, NOTE, HELD);
  const u32 held_not_read = g.Ask(2, CRC_C, 4096, NOTE, HELD);
  const u32 plain_read = g.Ask(3, CRC_D, 4096, 0);
  g.Ask(4, 0x5E5E, 4096, 0);
  g.Finish(held_read);
  g.Finish(held_read_2);
  g.Finish(plain_read);
  // Pending queue: one held, one not. Done queue: two held, one not.
  EXPECT_EQ(Waiting(true), 3u);
  g.Deliver(plain_read);
  EXPECT_EQ(Waiting(true), 2u);
  g.Finish(held_not_read);
  EXPECT_EQ(Waiting(true), 1u);
}

TEST_F(OrcaReadHoldWait, WithTheHoldOffEveryQueuedRequestCounts)
{
  EXPECT_EQ(Waiting(false), 0u);
  const u32 a = g.Ask(0, CRC_A, 4096, NOTE, HELD);
  const u32 b = g.Ask(1, CRC_B, 4096, NOTE, HELD | RELEASED);
  const u32 c = g.Ask(2, CRC_C, 4096, 0);
  g.Ask(3, CRC_D, 4096, NOTE | (1u << 20), HELD);
  EXPECT_EQ(Waiting(false), 4u);
  for (const u32 r : {a, b, c})
    g.Finish(r);
  EXPECT_EQ(Waiting(false), 4u);
  EXPECT_EQ(Waiting(true), 3u);
  g.Deliver(a);
  EXPECT_EQ(Waiting(false), 3u);
}

TEST_F(OrcaReadHoldWait, NoManagerIsNothingToWaitFor)
{
  const u32 r = g.Ask(0, CRC_A, 4096, 0);
  ASSERT_EQ(Waiting(true), 1u);
  g.W32(MANAGER_PTR, 0);
  EXPECT_EQ(Waiting(true), 0u);
  EXPECT_EQ(Waiting(false), 0u);
  g.W32(MANAGER_PTR, MANAGER);
  g.Finish(r);
  EXPECT_EQ(Waiting(false), 1u);
}

// ---------------------------------------------------------------------------------------------
// 3c. Stage select's load wait (2026-12-26)

TEST_F(OrcaMenuIoWait, AnIdleLoaderIsNothingToWaitFor)
{
  EXPECT_EQ(Loaders(), 0u);
  const u32 io = Loader(0);
  EXPECT_EQ(Loaders(), 0u);
  // A thread that ended is still there until the game's next step takes it away.
  g.W32(io + 0x58, Thread(0, 0));
  EXPECT_EQ(Loaders(), 0u);
  g.W32(io + 0x58, Thread(0, 8));
  EXPECT_EQ(Loaders(), 0u);
  // The SD card's own state moves only in the game's steps: waiting for it would never end.
  g.W32(io + 0x18C, 2);
  g.W32(io + 0x190, 1);
  EXPECT_EQ(Loaders(), 0u);
}

TEST_F(OrcaMenuIoWait, ARequestOrARunningThreadIsWaitedFor)
{
  const u32 io = Loader(0);
  g.W8(io + 0x5C, 0);
  EXPECT_EQ(Loaders(), 1u);
  // Its thread runs or sleeps, before and after it says it is ready.
  for (const u16 state : {u16{1}, u16{2}, u16{4}})
  {
    g.W8(io + 0x5C, 0);
    g.W32(io + 0x58, Thread(0, state));
    EXPECT_EQ(Loaders(), 1u) << state;
    g.W8(io + 0x5C, 1);
    EXPECT_EQ(Loaders(), 1u) << state;
    g.W32(io + 0x58, 0);
    EXPECT_EQ(Loaders(), 0u);
    // The SD card thread alone.
    g.W32(io + 0x188, Thread(1, state));
    EXPECT_EQ(Loaders(), 1u) << state;
    g.W32(io + 0x188, 0);
  }
}

TEST_F(OrcaMenuIoWait, EverySlotOfTheTableIsLookedAt)
{
  // The game takes a free slot, so the table has gaps.
  g.W8(Loader(3) + 0x5C, 0);
  EXPECT_EQ(Loaders(), 1u);
  g.W8(Loader(9) + 0x5C, 0);
  EXPECT_EQ(Loaders(), 2u);
  // No object there.
  g.W32(LOADER_TABLE + 5 * 4, 0x00000004);
  g.W32(LOADER_TABLE + 6 * 4, 0x817FFFFC);
  EXPECT_EQ(Loaders(), 2u);
  // A thread pointer that is none.
  g.W32(Loader(0) + 0x58, 0x12345678);
  EXPECT_EQ(Loaders(), 2u);
}

TEST_F(OrcaMenuIoWait, TheFileQueuesCountToo)
{
  const u32 r = g.Ask(0, CRC_A, 4096, 0);
  EXPECT_EQ(All(), 1u);
  g.W8(Loader(0) + 0x5C, 0);
  EXPECT_EQ(All(), 2u);
  g.Finish(r);
  EXPECT_EQ(All(), 2u);
  g.Deliver(r);
  EXPECT_EQ(All(), 1u);
}

TEST_F(OrcaMenuIoWait, RunsOnlyOnlineOnTheTwoScenesOutsideAFight)
{
  EXPECT_TRUE(Region::MenuIoWaitRuns(Online(), "scSelStage"));
  EXPECT_TRUE(Region::MenuIoWaitRuns(Online(), "scMemoryChange"));
  EXPECT_TRUE(Region::MenuIoWaitRuns(Online(false), "scSelStage"));  // re-runs too
  for (const char* scene : {"", "scMelee", "scSelctCharacter", "scVsResult", "scSelStag"})
    EXPECT_FALSE(Region::MenuIoWaitRuns(Online(), scene)) << scene;
  Region::MenuIoPass pass = Online();
  pass.on = false;
  EXPECT_FALSE(Region::MenuIoWaitRuns(pass, "scSelStage"));
  pass = Online();
  pass.drives_loop = false;
  EXPECT_FALSE(Region::MenuIoWaitRuns(pass, "scSelStage"));
  pass = Online();
  pass.after_fight = false;  // the session's first stage select stays as it was
  EXPECT_FALSE(Region::MenuIoWaitRuns(pass, "scSelStage"));
  pass = Online();
  pass.region_mode = true;
  EXPECT_FALSE(Region::MenuIoWaitRuns(pass, "scSelStage"));
  pass = Online();
  pass.in_match = true;
  EXPECT_FALSE(Region::MenuIoWaitRuns(pass, "scMemoryChange"));
}

// The two functions against guest memory: the hold's writes and the shared random numbers.
TEST_F(OrcaMenuIoWait, APickedStageIsHeldInGuestMemory)
{
  constexpr u32 TASK = 0x80910000;
  g.W32(SCENE + 0x3AC, TASK);
  g.W32(TASK + 0x40, 0);
  g.W32(TASK + 0x224, 10);
  g.W32(TASK + 0x274, 1);
  g.W32(TASK + 0x6140, 0);
  const auto word = [&](u32 at) { return Region::GuestRead(g.system.GetMemory()).U32(at).value(); };
  Region::MenuIoPass pass = Online(false);
  pass.after_fight = false;  // from the first stage select on
  EXPECT_FALSE(Region::StagePickHold(guard, pass, 120));
  EXPECT_EQ(word(TASK + 0x224), 2u);
  EXPECT_EQ(word(TASK + 0x6140), 0x5A000064u);
  g.W32(TASK + 0x224, 10);
  pass.frame = 219;
  EXPECT_FALSE(Region::StagePickHold(guard, pass, 120));
  EXPECT_EQ(word(TASK + 0x224), 2u);
  g.W32(TASK + 0x224, 10);
  pass.frame = 220;
  EXPECT_TRUE(Region::StagePickHold(guard, pass, 120));
  EXPECT_EQ(word(TASK + 0x224), 10u);
  // Not online, or another scene: nothing.
  pass.frame = 150;
  pass.drives_loop = false;
  EXPECT_FALSE(Region::StagePickHold(guard, pass, 120));
  EXPECT_EQ(word(TASK + 0x224), 10u);
  pass.drives_loop = true;
  g.SetSceneName("scSelctCharacter");
  EXPECT_FALSE(Region::StagePickHold(guard, pass, 120));
  EXPECT_EQ(word(TASK + 0x224), 10u);
  g.W32(SCENE + 0x3AC, 0);
}

TEST_F(OrcaMenuIoWait, TheRandomNumbersBeforeAFightAreTheRooms)
{
  constexpr std::array<u32, 3> AT{0x805A00BC, 0x805A0424, 0x8059FF58};
  const auto words = [&] {
    const Region::GuestRead read(g.system.GetMemory());
    return std::array<u32, 3>{read.U32(AT[0]).value(), read.U32(AT[1]).value(),
                              read.U32(AT[2]).value()};
  };
  const auto spoil = [&](u32 v) {
    for (const u32 at : AT)
      g.W32(at, v);
  };
  Region::MenuIoPass pass = Online(false);
  pass.frame = 6687;
  g.SetSceneName("scMemoryChange");
  // Two PCs that differ come out with the same words, and a re-run too.
  spoil(1);
  Region::MenuRandom(guard, pass, false, true, 0x12345678);
  const auto first = words();
  spoil(2);
  Region::MenuRandom(guard, pass, false, true, 0x12345678);
  EXPECT_EQ(words(), first);
  EXPECT_EQ(first, Rollback::MatchSync::MatchSeeds(0x12345678, 6687));
  pass.frame = 6688;
  Region::MenuRandom(guard, pass, false, true, 0x12345678);
  EXPECT_NE(words(), first);
  // Off, no number, before the first fight, in a fight, offline: untouched.
  const std::array<u32, 3> own{3, 3, 3};
  spoil(3);
  Region::MenuRandom(guard, pass, false, false, 0x12345678);
  Region::MenuRandom(guard, pass, false, true, 0);
  for (const int which : {0, 1, 2})
  {
    Region::MenuIoPass other = pass;
    (which == 0 ? other.after_fight : which == 1 ? other.drives_loop : other.in_match) = which == 2;
    Region::MenuRandom(guard, other, false, true, 0x12345678);
  }
  EXPECT_EQ(words(), own);
  // On stage select only while it is being left: before the stage's song is drawn.
  g.SetSceneName("scSelStage");
  Region::MenuRandom(guard, pass, false, true, 0x12345678);
  EXPECT_EQ(words(), own);
  Region::MenuRandom(guard, pass, true, true, 0x12345678);
  EXPECT_NE(words(), own);
}

TEST_F(OrcaMenuIoWait, TheWaitCallsUpdateAndRetraceInTurnUntilTheLoaderIsDone)
{
  auto& ppc = g.system.GetPPCState();
  const u32 io = Loader(0);
  g.W8(io + 0x5C, 0);
  ppc.gpr[3] = 0x1234;
  for (int i = 0; i < 6; ++i)
  {
    ASSERT_TRUE(Region::RunMenuIoWait(guard, Online())) << i;
    EXPECT_EQ(ppc.npc, i % 2 == 0 ? FILE_IO_UPDATE : VI_WAIT_FOR_RETRACE) << i;
  }
  g.W8(io + 0x5C, 1);
  EXPECT_FALSE(Region::RunMenuIoWait(guard, Online()));
  // The main thread is back where it was.
  EXPECT_EQ(ppc.gpr[3], 0x1234u);
  EXPECT_FALSE(Region::RunMenuIoWait(guard, Online()));
}

TEST_F(OrcaMenuIoWait, OffOrInAnotherSceneNothingIsCalled)
{
  g.W8(Loader(0) + 0x5C, 0);
  Region::MenuIoPass pass = Online();
  pass.on = false;
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
  g.SetSceneName("scSelctCharacter");
  EXPECT_FALSE(Region::RunMenuIoWait(guard, Online()));
}

TEST_F(OrcaMenuIoWait, AWaitWhoseSessionEndsPutsTheMainThreadBack)
{
  auto& ppc = g.system.GetPPCState();
  g.W8(Loader(0) + 0x5C, 0);
  ppc.gpr[3] = 0x4321;
  ASSERT_TRUE(Region::RunMenuIoWait(guard, Online()));
  ppc.gpr[3] = 0;
  Region::EndMenuIoWait(guard, "test");
  EXPECT_EQ(ppc.gpr[3], 0x4321u);
}

TEST_F(OrcaMenuIoWait, AWaitThatNeverEndsIsGivenUpOnce)
{
  const u32 io = Loader(0);
  g.W8(io + 0x5C, 0);
  int steps = 0;
  while (steps < 5000 && Region::RunMenuIoWait(guard, Online()))
    ++steps;
  EXPECT_GE(steps, 1200);
  EXPECT_LE(steps, 1201);
  // Not begun again at the next frames while the same load hangs.
  EXPECT_FALSE(Region::RunMenuIoWait(guard, Online()));
  EXPECT_FALSE(Region::RunMenuIoWait(guard, Online()));
  // Done once, the next load is waited for.
  g.W8(io + 0x5C, 1);
  EXPECT_FALSE(Region::RunMenuIoWait(guard, Online()));
  g.W8(io + 0x5C, 0);
  EXPECT_TRUE(Region::RunMenuIoWait(guard, Online()));
}

// Ranked: each PC's menus are its own.
TEST_F(OrcaMenuIoWait, LocalMenusNeverWait)
{
  g.W8(Loader(0) + 0x5C, 0);
  Region::MenuIoPass pass = Online();
  pass.local_menus = true;
  auto& ppc = g.system.GetPPCState();
  ppc.npc = 0x1234;
  for (const char* scene : {"scSelStage", "scMemoryChange"})
  {
    g.SetSceneName(scene);
    for (const bool live : {true, false})
    {
      pass.live = live;
      EXPECT_FALSE(Region::RunMenuIoWait(guard, pass)) << scene;
      EXPECT_EQ(ppc.npc, 0x1234u);
    }
  }
  // The same loads with shared menus.
  pass.local_menus = false;
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
}

TEST_F(OrcaMenuIoWait, AStuckLoadCostsOneWaitInAVisit)
{
  const auto at = [&](const char* scene, int frame, bool live = true) {
    g.SetSceneName(scene);
    Region::MenuIoPass pass = Online(live);
    pass.frame = frame;
    int steps = 0;
    while (steps < 5000 && Region::RunMenuIoWait(guard, pass))
      ++steps;
    return steps;
  };
  // As seen in the logs: the loader and its file request are both busy.
  const u32 io = Loader(0);
  g.W8(io + 0x5C, 0);
  g.Ask(0, CRC_A, 4096, 0);
  EXPECT_EQ(at("scSelctCharacter", 99), 0);
  EXPECT_GE(at("scSelStage", 100), 1200);
  EXPECT_EQ(at("scSelStage", 101), 0);
  EXPECT_EQ(at("scMemoryChange", 102), 0);
  EXPECT_EQ(at("scMemoryChange", 103), 0);
  // Rollbacks into the visit, to its first frame and to before it: still the same visit.
  EXPECT_EQ(at("scSelStage", 101, false), 0);
  EXPECT_EQ(at("scMemoryChange", 102, false), 0);
  EXPECT_EQ(at("scSelctCharacter", 99, false), 0);
  EXPECT_EQ(at("scSelStage", 100, false), 0);
  EXPECT_EQ(at("scSelStage", 101, false), 0);
  EXPECT_EQ(at("scMemoryChange", 102, false), 0);
  EXPECT_EQ(at("scMemoryChange", 103), 0);
  // Another load on scMemoryChange is waited for: it ends while the stuck one does not.
  const u32 other = Loader(1);
  g.W8(other + 0x5C, 0);
  Region::MenuIoPass pass = Online();
  pass.frame = 104;
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
  g.W8(other + 0x5C, 1);
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
  // The next visit to stage select waits once more, first seen in a re-run or not.
  EXPECT_EQ(at("scSelctCharacter", 105), 0);
  EXPECT_GE(at("scSelStage", 106, false), 1200);
  EXPECT_EQ(at("scSelStage", 107), 0);
  EXPECT_EQ(at("scMemoryChange", 108), 0);
}

// Run 055311-dfix-stuckboth: both copies gave up at one frame and left the scene a frame apart, by a
// file that nothing waited for any more.
TEST_F(OrcaMenuIoWait, AfterGivingUpOtherLoadsOnTheSameSceneAreStillWaitedFor)
{
  g.W8(Loader(0) + 0x5C, 0);
  Region::MenuIoPass pass = Online();
  while (Region::RunMenuIoWait(guard, pass))
  {
  }
  pass.frame = 101;
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
  const u32 file = g.Ask(0, CRC_A, 4096, 0);
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
  g.Finish(file);
  g.Deliver(file);
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
}

// A file request behind a stuck one costs no wait of its own.
TEST_F(OrcaMenuIoWait, AFileBehindAStuckFileCostsNoWait)
{
  const u32 stuck = g.Ask(0, CRC_A, 4096, 0);
  Region::MenuIoPass pass = Online();
  int steps = 0;
  while (steps < 5000 && Region::RunMenuIoWait(guard, pass))
    ++steps;
  EXPECT_GE(steps, 1200);
  g.Ask(1, CRC_A, 4096, 0);
  pass.frame = 101;
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
  g.Finish(stuck);
  g.Deliver(stuck);
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
}

TEST_F(OrcaMenuIoWait, AStuckLoadSeenDoneIsWaitedForAgain)
{
  const u32 io = Loader(0);
  g.W8(io + 0x5C, 0);
  Region::MenuIoPass pass = Online();
  while (Region::RunMenuIoWait(guard, pass))
  {
  }
  g.SetSceneName("scMemoryChange");
  pass.frame = 101;
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
  g.W8(io + 0x5C, 1);
  EXPECT_FALSE(Region::RunMenuIoWait(guard, pass));
  g.W8(io + 0x5C, 0);
  EXPECT_TRUE(Region::RunMenuIoWait(guard, pass));
}

// ---------------------------------------------------------------------------------------------
// 4. Playback

TEST_F(OrcaReadHoldReplay, NothingQueuedIsNoWait)
{
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({CRC_A}, 145, 2));
  EXPECT_FALSE(Region::ReplayIoWaitActive());
  const auto stats = Stats();
  EXPECT_FALSE(stats.wait_style);
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_early, 1u);
}

TEST_F(OrcaReadHoldReplay, LatchFromAFreshStoredNoteMeetingAHeldRead)
{
  g.SetGameFrame(777);
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 145, 2));
  const auto stats = Stats();
  EXPECT_TRUE(stats.wait_style);
  EXPECT_EQ(stats.wait_style_record, 2);
  EXPECT_EQ(stats.wait_style_game_frame, 777u);
  EXPECT_EQ(stats.waits, 0u);
  // The counts start again, what the file showed stays.
  EXPECT_TRUE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, LatchWhenTheReadComesALoopTopLaterBeforeTheSameRecord)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  EXPECT_FALSE(Look({}, 145, 2));
  EXPECT_FALSE(Stats().wait_style);
  // The step that played the note stalled; the next one asked for the read.
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 145, 2));
  EXPECT_TRUE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchFromANoteThatHasLainAcrossARecord)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  EXPECT_FALSE(Look({}, 145, 2));
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_FALSE(Look({}, 235, 4));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchAtTheFirstLookOfAFile)
{
  g.SetStored({CRC_A});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({}, 145, 2));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchAfterALoopTopThatDidNotLook)
{
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({}, 0, 0, false));
  g.SetStored({CRC_A});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 145, 2));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchWithoutAStoredNoteOfThatFile)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_B});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 145, 2));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchFromAReadTheGameAlreadyReleased)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  g.Ask(0, CRC_A, 4096, NOTE, HELD | RELEASED);
  // Released, it is the loop-top wait's to give: a wait starts.
  EXPECT_TRUE(Look({}, 145, 2));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchRightAfterASeekBack)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 55, 1));
  EXPECT_FALSE(Look({}, 100, 2));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, NoLatchRightAfterAJumpAhead)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 100 + 513, 12));
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, AStepOf512BytesIsNotAJump)
{
  EXPECT_FALSE(Look({}, 100, 1));
  g.SetStored({CRC_A});
  AskHeld(0, CRC_A);
  EXPECT_FALSE(Look({}, 100 + 512, 12));
  EXPECT_TRUE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, ANewFileForgetsTheLatch)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  Region::ResetReplayIoNotes();
  EXPECT_FALSE(Stats().wait_style);
}

TEST_F(OrcaReadHoldReplay, AHeldReadIsReadToTheEndBeforeItsNotesRecord)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  auto& ppc = g.system.GetPPCState();
  ppc.gpr[3] = 0x11111111;
  ppc.spr[SPR_LR] = 0x22222222;
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  // The coming record carries its note and it is not read yet: retrace calls only.
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  EXPECT_TRUE(Region::ReplayIoWaitActive());
  EXPECT_EQ(ppc.npc, VI_WAIT_FOR_RETRACE);
  EXPECT_EQ(ppc.spr[SPR_LR], Rollback::LoopTop::LOOP_TOP);
  ppc.npc = 0;
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  EXPECT_EQ(ppc.npc, VI_WAIT_FOR_RETRACE);
  // The wait writes nothing to the request.
  EXPECT_EQ(g.Flags(r), HELD);
  g.Finish(r);
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  EXPECT_FALSE(Region::ReplayIoWaitActive());
  EXPECT_EQ(g.Flags(r), HELD | DONE);
  EXPECT_EQ(ppc.gpr[3], 0x11111111u);
  EXPECT_EQ(ppc.spr[SPR_LR], 0x22222222u);
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 1u);
  EXPECT_EQ(stats.retraces, 2u);
  EXPECT_EQ(stats.finish_retraces, 2u);
  EXPECT_EQ(stats.finish_waits, 1u);
  EXPECT_EQ(stats.finish_reads, 1u);
  EXPECT_EQ(stats.finish_timeouts, 0u);
  EXPECT_EQ(stats.timeouts, 0u);
  EXPECT_EQ(stats.notes_met, 1u);
  EXPECT_EQ(stats.met_not_read, 1u);
  EXPECT_EQ(stats.top_one_early, 0u);
  EXPECT_EQ(stats.top_unheld, 0u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitWithoutTheLatch)
{
  ASSERT_NO_FATAL_FAILURE(Plain());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  const auto stats = Stats();
  EXPECT_FALSE(stats.wait_style);
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_met, 1u);
  EXPECT_EQ(stats.met_not_read, 1u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitForAReadFirstSeenOutsidePlay)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  g.SetGameFrame(119);
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  // In play by the time its note comes: decided at first sight.
  g.SetGameFrame(500);
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_met, 1u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitForAReadFirstSeenAfterGameSetOrAQuitOrOutsideTheFight)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  u32 key = 190;
  int record = 3;
  u32 slot = 0;
  const auto seen_then_noted = [&] {
    const u32 r = AskHeld(slot++, CRC_B);
    EXPECT_FALSE(Look({}, key, record));
    g.SetGameSet(false);
    g.SetQuit(false);
    g.SetSceneName("scMelee");
    const bool waited = Look({CRC_B}, key + 45, record + 1);
    g.Deliver(r);
    EXPECT_FALSE(Look({}, key + 45, record + 1));
    key += 90;
    record += 2;
    return waited;
  };
  g.SetGameSet(true);
  EXPECT_FALSE(seen_then_noted());
  g.SetQuit(true);
  EXPECT_FALSE(seen_then_noted());
  g.SetSceneName("scMenu");
  EXPECT_FALSE(seen_then_noted());
  // The same steps in play do wait.
  EXPECT_TRUE(seen_then_noted());
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitForAReadThatHadAStoredNoteAtFirstSight)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  g.SetStored({CRC_B});
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  g.SetStored({});
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  EXPECT_EQ(Stats().waits, 0u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitWhileANoteOfThatFileIsStored)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  g.SetStored({CRC_B});
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_stored_first, 1u);
  EXPECT_EQ(stats.notes_met, 0u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitWhenTheReadIsAlreadyRead)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  g.Finish(r);
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_met, 1u);
  EXPECT_EQ(stats.met_not_read, 0u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitWithoutTheNoteOnTheComingRecord)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_FALSE(Look({}, 235, 4));
  EXPECT_FALSE(Look({CRC_C}, 280, 5));
  // Not in the pad stream: the record is not known.
  EXPECT_FALSE(Look({CRC_B}, 0, 0));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_met, 0u);
  EXPECT_EQ(stats.notes_early, 1u);
}

TEST_F(OrcaReadHoldReplay, NoSuchWaitForAReadThatLeavesNoNote)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B, 0);
  AskHeld(1, CRC_C, NOTE | NO_SYNC);
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_FALSE(Look({CRC_B, CRC_C}, 235, 4));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_met, 0u);
}

TEST_F(OrcaReadHoldReplay, AReadAskedForInPlayIsStillWaitedForAfterGameSet)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  // The live hold lets such a read go inside a step too.
  g.SetGameSet(true);
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  g.Finish(r);
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  const auto stats = Stats();
  EXPECT_EQ(stats.finish_waits, 1u);
  EXPECT_EQ(stats.finish_reads, 1u);
}

TEST_F(OrcaReadHoldReplay, ASeekBackForgetsHowAReadStood)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  g.SetGameSet(true);
  // Without this look the test before this one waits.
  EXPECT_FALSE(Look({}, 150, 2));
  EXPECT_FALSE(Look({CRC_B}, 195, 3));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 0u);
  EXPECT_EQ(stats.notes_met, 1u);
  // The latch is the file's, not a place's.
  EXPECT_TRUE(stats.wait_style);
}

TEST_F(OrcaReadHoldReplay, AJumpAheadForgetsHowAReadStood)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  g.SetGameSet(true);
  EXPECT_FALSE(Look({}, 190 + 513, 20));
  EXPECT_FALSE(Look({CRC_B}, 190 + 513 + 45, 21));
  EXPECT_EQ(Stats().waits, 0u);
}

TEST_F(OrcaReadHoldReplay, AStepOf512BytesKeepsHowAReadStood)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  g.SetGameSet(true);
  EXPECT_FALSE(Look({}, 190 + 512, 20));
  EXPECT_TRUE(Look({CRC_B}, 190 + 512 + 45, 21));
}

TEST_F(OrcaReadHoldReplay, ASeekBackAllowsAWaitThatGaveUpAgain)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_EQ(WaitOut({CRC_B}, 235, 4), 600u);
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  // Back before the request's first sight and forward again.
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
}

TEST_F(OrcaReadHoldReplay, NotesAreCountedOncePerRecord)
{
  // Stored before the first look, so it is not the fresh note that sets the latch.
  g.SetStored({CRC_C});
  EXPECT_FALSE(Look({CRC_B}, 100, 1));
  EXPECT_FALSE(Look({CRC_B}, 100, 1));
  AskHeld(0, CRC_C);
  EXPECT_FALSE(Look({CRC_C}, 145, 2));
  EXPECT_FALSE(Look({CRC_C}, 145, 2));
  AskHeld(1, CRC_D);
  EXPECT_FALSE(Look({CRC_D}, 190, 3));
  EXPECT_FALSE(Look({CRC_D}, 190, 3));
  const auto stats = Stats();
  EXPECT_FALSE(stats.wait_style);
  EXPECT_EQ(stats.notes_early, 1u);
  EXPECT_EQ(stats.notes_stored_first, 1u);
  EXPECT_EQ(stats.notes_met, 1u);
  EXPECT_EQ(stats.met_not_read, 1u);
  EXPECT_EQ(stats.waits, 0u);
}

TEST_F(OrcaReadHoldReplay, TheLoopTopWaitCallsUpdateAndRetraceInTurn)
{
  auto& ppc = g.system.GetPPCState();
  ppc.gpr[3] = 0x11111111;
  ppc.spr[SPR_LR] = 0x22222222;
  const u32 r = g.Ask(0, CRC_B, 4096, 0);
  EXPECT_TRUE(Look({}, 100, 1));
  EXPECT_EQ(ppc.npc, FILE_IO_UPDATE);
  EXPECT_EQ(ppc.gpr[3], MANAGER);
  EXPECT_EQ(ppc.spr[SPR_LR], Rollback::LoopTop::LOOP_TOP);
  EXPECT_TRUE(Look({}, 100, 1));
  EXPECT_EQ(ppc.npc, VI_WAIT_FOR_RETRACE);
  EXPECT_TRUE(Look({}, 100, 1));
  EXPECT_EQ(ppc.npc, FILE_IO_UPDATE);
  g.Deliver(r);
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_EQ(ppc.gpr[3], 0x11111111u);
  EXPECT_EQ(ppc.spr[SPR_LR], 0x22222222u);
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 1u);
  EXPECT_EQ(stats.retraces, 1u);
  EXPECT_EQ(stats.finish_retraces, 0u);
  EXPECT_EQ(stats.timeouts, 0u);
}

TEST_F(OrcaReadHoldReplay, AHeldReadAloneIsNotWaitedFor)
{
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 100, 1));
  // Released by the game's player, it is.
  g.SetFlags(r, HELD | RELEASED);
  EXPECT_TRUE(Look({}, 145, 2));
}

TEST_F(OrcaReadHoldReplay, NotPlayingEndsAWait)
{
  g.Ask(0, CRC_B, 4096, 0);
  EXPECT_TRUE(Look({}, 100, 1));
  EXPECT_TRUE(Region::ReplayIoWaitActive());
  EXPECT_FALSE(Look({}, 100, 1, false));
  EXPECT_FALSE(Region::ReplayIoWaitActive());
  EXPECT_TRUE(Look({}, 100, 1));
  EXPECT_EQ(Stats().waits, 2u);
}

TEST_F(OrcaReadHoldReplay, AnUnheldNoteReadInPlayIsAWarningCount)
{
  g.SetGameFrame(120);
  const u32 r = g.Ask(0, CRC_B, 4096, NOTE);
  EXPECT_TRUE(Look({}, 100, 1));
  // Once per wait, however long it is.
  EXPECT_TRUE(Look({}, 100, 1));
  EXPECT_TRUE(Look({}, 100, 1));
  g.Deliver(r);
  EXPECT_FALSE(Look({}, 100, 1));
  const auto stats = Stats();
  EXPECT_EQ(stats.top_unheld, 1u);
  EXPECT_EQ(stats.top_unheld_out, 0u);
  EXPECT_EQ(stats.waits, 1u);
}

TEST_F(OrcaReadHoldReplay, AnUnheldNoteReadOutsidePlayIsCountedApart)
{
  for (int kind = 0; kind < 4; ++kind)
  {
    Region::ResetReplayIoWait();
    g.SetGameFrame(kind == 0 ? 119 : 500);
    g.SetGameSet(kind == 1);
    g.SetQuit(kind == 2);
    g.SetSceneName(kind == 3 ? "scMenu" : "scMelee");
    const u32 r = g.Ask(static_cast<u32>(kind), CRC_B, 4096, NOTE);
    EXPECT_TRUE(Look({}, 100, 1)) << kind;
    const auto stats = Stats();
    EXPECT_EQ(stats.top_unheld, 0u) << kind;
    EXPECT_EQ(stats.top_unheld_out, 1u) << kind;
    g.Deliver(r);
    EXPECT_FALSE(Look({}, 100, 1)) << kind;
  }
}

TEST_F(OrcaReadHoldReplay, ReadsThatLeaveNoNoteAreNotCounted)
{
  g.Ask(0, CRC_B, 4096, 0);
  g.Ask(1, CRC_C, 4096, NOTE | NO_SYNC);
  g.Ask(2, CRC_D, 4096, NOTE, CANCEL);
  EXPECT_TRUE(Look({}, 100, 1));
  const auto stats = Stats();
  EXPECT_EQ(stats.top_unheld, 0u);
  EXPECT_EQ(stats.top_unheld_out, 0u);
  EXPECT_EQ(stats.top_after_stored, 0u);
  EXPECT_EQ(stats.top_after_met, 0u);
  EXPECT_EQ(stats.top_one_early, 0u);
}

TEST_F(OrcaReadHoldReplay, AReadLetGoByAStoredNoteIsCountedAsSuch)
{
  g.Ask(0, CRC_B, 4096, NOTE, HELD | RELEASED);
  EXPECT_TRUE(Look({}, 100, 1));
  const auto stats = Stats();
  EXPECT_EQ(stats.top_after_stored, 1u);
  EXPECT_EQ(stats.top_after_met, 0u);
  EXPECT_EQ(stats.top_one_early, 0u);
  EXPECT_EQ(stats.top_unheld, 0u);
}

TEST_F(OrcaReadHoldReplay, AReadMetByItsNoteInAnOldRecordingIsCountedAsSuch)
{
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({CRC_B}, 145, 2));
  // The record is played: the game's player lets the read go.
  g.SetFlags(r, HELD | RELEASED);
  EXPECT_TRUE(Look({}, 190, 3));
  const auto stats = Stats();
  EXPECT_EQ(stats.notes_met, 1u);
  EXPECT_EQ(stats.top_after_met, 1u);
  EXPECT_EQ(stats.top_after_stored, 0u);
  EXPECT_EQ(stats.top_one_early, 0u);
}

// The mark "its note met it" belongs to the read, not to the pool slot.
TEST_F(OrcaReadHoldReplay, AMetMarkIsDroppedWhenItsSlotHoldsAnotherFile)
{
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({CRC_B}, 145, 2));
  // The slot is used again for another file, which a stored note lets go.
  ASSERT_EQ(g.Ask(0, CRC_C, 4096, NOTE, HELD | RELEASED), r);
  EXPECT_TRUE(Look({}, 190, 3));
  const auto stats = Stats();
  EXPECT_EQ(stats.notes_met, 1u);
  EXPECT_EQ(stats.top_after_stored, 1u);
  EXPECT_EQ(stats.top_after_met, 0u);
  EXPECT_EQ(stats.top_one_early, 0u);
}

TEST_F(OrcaReadHoldReplay, AWaitForHeldReadsThatRunsOutIsNotTheOldWaitsTimeout)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  const u32 r = AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  EXPECT_EQ(WaitOut({CRC_B}, 235, 4), 600u);
  EXPECT_FALSE(Region::ReplayIoWaitActive());
  // No new wait before the same record.
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  // The record is played, the read is let go: the loop-top wait is free to take it, and it is
  // one step early there.
  g.SetFlags(r, HELD | RELEASED);
  EXPECT_TRUE(Look({}, 280, 5));
  const auto stats = Stats();
  EXPECT_EQ(stats.waits, 2u);
  EXPECT_EQ(stats.retraces, 600u);
  EXPECT_EQ(stats.finish_retraces, 600u);
  EXPECT_EQ(stats.finish_timeouts, 1u);
  EXPECT_EQ(stats.finish_waits, 0u);
  EXPECT_EQ(stats.timeouts, 0u);
  EXPECT_EQ(stats.top_one_early, 1u);
  EXPECT_EQ(stats.top_after_met, 0u);
}

TEST_F(OrcaReadHoldReplay, TheOldWaitRunningOutIsATimeoutAndWaitsForAnEmptyQueue)
{
  const u32 r = g.Ask(0, CRC_B, 4096, 0);
  // Update and retrace in turn: 600 retraces.
  EXPECT_EQ(WaitOut({}, 100, 1), 1200u);
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_FALSE(Look({}, 145, 2));
  auto stats = Stats();
  EXPECT_EQ(stats.waits, 1u);
  EXPECT_EQ(stats.retraces, 600u);
  EXPECT_EQ(stats.timeouts, 1u);
  EXPECT_EQ(stats.finish_timeouts, 0u);
  // The queue seen empty once: waits again.
  g.Deliver(r);
  EXPECT_FALSE(Look({}, 190, 3));
  g.Ask(1, CRC_C, 4096, 0);
  EXPECT_TRUE(Look({}, 235, 4));
  stats = Stats();
  EXPECT_EQ(stats.waits, 1u);
  EXPECT_EQ(stats.timeouts, 0u);
}

TEST_F(OrcaReadHoldReplay, AMixedWaitWhoseOldPartEndedIsNotATimeout)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  const u32 unheld = g.Ask(1, CRC_C, 4096, 0);
  auto& ppc = g.system.GetPPCState();
  // Begins as the old wait.
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  EXPECT_EQ(ppc.npc, FILE_IO_UPDATE);
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  EXPECT_EQ(ppc.npc, VI_WAIT_FOR_RETRACE);
  // Its part ends; only the held read uses up the rest, with no update call.
  g.Deliver(unheld);
  ppc.npc = 0;
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  EXPECT_EQ(ppc.npc, VI_WAIT_FOR_RETRACE);
  EXPECT_EQ(WaitOut({CRC_B}, 235, 4), 598u);
  EXPECT_FALSE(Region::ReplayIoWaitActive());
  // The old wait is free at the next loop top.
  g.Ask(2, CRC_D, 4096, 0);
  EXPECT_TRUE(Look({}, 280, 5));
  const auto stats = Stats();
  EXPECT_EQ(stats.timeouts, 0u);
  EXPECT_EQ(stats.finish_timeouts, 1u);
  EXPECT_EQ(stats.retraces, 600u);
  EXPECT_EQ(stats.finish_retraces, 599u);
  EXPECT_EQ(stats.waits, 2u);
}

TEST_F(OrcaReadHoldReplay, AMixedWaitStillBusyAtItsEndIsATimeout)
{
  ASSERT_NO_FATAL_FAILURE(Latch());
  AskHeld(0, CRC_B);
  EXPECT_FALSE(Look({}, 190, 3));
  const u32 unheld = g.Ask(1, CRC_C, 4096, 0);
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  EXPECT_TRUE(Look({CRC_B}, 235, 4));
  g.Deliver(unheld);
  for (int i = 0; i < 10; ++i)
    ASSERT_TRUE(Look({CRC_B}, 235, 4));
  // Another read comes and is never done.
  g.Ask(2, CRC_D, 4096, 0);
  // Retraces 11 to 600 are left, 589 of them, update and retrace in turn.
  EXPECT_EQ(WaitOut({CRC_B}, 235, 4), 1178u);
  EXPECT_FALSE(Region::ReplayIoWaitActive());
  // Gave up: no new wait while the queue is busy.
  EXPECT_FALSE(Look({CRC_B}, 235, 4));
  EXPECT_FALSE(Look({}, 280, 5));
  const auto stats = Stats();
  EXPECT_EQ(stats.timeouts, 1u);
  EXPECT_EQ(stats.retraces, 600u);
  EXPECT_EQ(stats.finish_retraces, 10u);
  EXPECT_EQ(stats.waits, 1u);
}

TEST_F(OrcaReadHoldReplay, AWaitWithNoRetraceForHeldReadsIsJudgedByItsRetracesAlone)
{
  // The old wait runs out in the very look in which its queue empties: a timeout, as before.
  const u32 r = g.Ask(0, CRC_B, 4096, 0);
  EXPECT_EQ(WaitOut({}, 100, 1, 1200), 1200u);
  g.Deliver(r);
  EXPECT_FALSE(Look({}, 100, 1));
  EXPECT_EQ(Stats().timeouts, 1u);
}
