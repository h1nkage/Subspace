// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Gameplay-only rollback (port guide G2, G1.6, G5.1): which guest memory a gameplay snapshot
// covers (the region set, resolved per match from Brawl's heap table and module list), the 64-byte
// granule mask copy-on-write restores through, the gameplay checksum that replaces the whole-RAM
// one in a match, and the loop-top wait for file and sound loads.

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}
namespace Memory
{
class MemoryManager;
}

namespace Rollback::Region
{
// Host-side reads of guest memory (effective addresses in MEM1 0x80.. or MEM2 0x90..), no CPU
// interaction and no write marks.
class GuestRead
{
public:
  explicit GuestRead(const Memory::MemoryManager& memory) : m_memory(memory) {}
  const u8* Ptr(u32 address, u32 size) const;
  std::optional<u32> U32(u32 address) const;
  // A u32 that must itself be a MEM1/MEM2 address.
  std::optional<u32> Ptr32(u32 address) const;
  std::optional<std::string> CStr(u32 address, u32 max_length) const;

private:
  const Memory::MemoryManager& m_memory;
};

bool IsMemAddr(u32 address, u32 size = 1);

struct Range
{
  u32 address;  // effective
  u32 size;
  std::string label;
};

struct Resolved
{
  std::vector<Range> ranges;   // sorted, merged
  std::vector<Range> exclude;  // bytes a load never writes, even inside a granule of the set
  u64 bytes = 0;
  std::string name;
  std::vector<std::string> notes;  // what could not be resolved
};

// The vanilla Brawl (rev 2) set: gp-v29 without its five P+ entries (port guide G2.1), the two
// GPU-owned excludes resolved from the live heap table and gfApplication, and the framebuffer.
Resolved ResolveVanilla(const Memory::MemoryManager& memory);
// Sound rollback (Orca::SoundRollbackOn): adds the sound engine to a resolved set: the Sound heap
// (sndSystem, nw4r's players and sounds, the effect buffers), nw4r snd's statics, AX's voice
// memory and voice stacks, MIX's channels. Left out, byte-exact: every blocked thread's OSThread,
// stack and wait queue, the SoundThread's message queue, the music stream buffer, the AX output
// and AI/DSP hand-offs, the Wii Remote speakers. Returns a line for the log.
// sound_ranges, when given, receives the added ranges (before the excludes), for the cost split.
std::string AddSoundEngine(const Memory::MemoryManager& memory, Resolved& resolved,
                           std::vector<Range>* sound_ranges = nullptr,
                           std::vector<Range>* effect_ranges = nullptr);
class Mask;
// How many bytes of [address, address + size) the set keeps (a partly kept granule by its bits).
u64 BytesInSet(const Mask& mask, u32 address, u32 size);
// Sound rollback check 4, once per match: the active AX voices (AxVoice objects and their
// AXVPBs) and the SoundThread's players inside the set, its message queue outside.
struct Coverage
{
  u32 voices = 0;
  u32 outside = 0;  // pieces outside the set (or the queue inside, or a singleton not found)
  std::string text;
};
Coverage CheckSoundCoverage(const Memory::MemoryManager& memory, const Mask& mask);
// Sound rollback check 5: every thread's wait (state, queue, saved pc), taken before and after a
// load (a load must not change them), and mutexes a load could rewind: one a thread holds or
// waits for inside the set, or the SoundThread's mutex held. Empty when none.
struct ThreadWait
{
  u32 thread = 0;
  u16 state = 0;
  u32 queue = 0;
  u32 pc = 0;
  bool operator==(const ThreadWait&) const = default;
};
std::vector<ThreadWait> ReadThreadWaits(const Memory::MemoryManager& memory);
std::string CheckLocks(const Memory::MemoryManager& memory, const Mask& mask);

// A hash of Brawl's heap table (g_HeapInfos) and the OS module list head: it changes when a heap
// is created or removed or a module loads, i.e. when the set must be resolved again. Heaps such as
// WeaponInstance are made after the match scene starts (run 091524: not found at the switch).
u64 LayoutSignature(const Memory::MemoryManager& memory);

// One byte per 64-byte granule of MEM1, then MEM2: 0 outside the set, 1 inside, 2 partly inside
// (only the bytes in its keep mask belong to the set; bit b = byte b of the granule). A range that
// starts or ends inside a granule takes the whole granule (gp-v29 relies on that: the dolw-g1
// neighbours); excludes are byte-exact.
class Mask
{
public:
  static constexpr u32 GRANULE = 64;
  static constexpr u32 MEM2_PHYSICAL = 0x10000000;

  void Build(const Resolved& resolved, u32 mem1_size, u32 mem2_size);
  u8 Granule(u32 physical) const;
  u64 Keep(u32 physical) const;
  // Any granule of [physical, physical + size) in the set.
  bool AnyInSet(u32 physical, u32 size) const;
  u64 GranulesInSet() const { return m_in_set; }
  u64 PartialGranules() const { return m_keep.size(); }

private:
  std::optional<std::size_t> Index(u32 physical) const;

  u32 m_mem1_size = 0;
  u32 m_mem2_size = 0;
  std::vector<u8> m_granules;
  std::unordered_map<std::size_t, u64> m_keep;
  u64 m_in_set = 0;
};

// Diagnostic (run 091524: a crash in hkWorld's destructor at game set after rollbacks): where
// Havok's allocator state lives and whether the set covers it: the hkMemory and hkThreadMemory
// singletons (their objects hold the free lists) and g_hkRevolutionAllocator.
std::string DescribeHavokCoverage(const Memory::MemoryManager& memory, const Mask& mask);

// Brawl's per-frame gameplay checksum (port guide G5.1): the game
// frame counter, the three RNG words, and six fields per in-match port (active instance, damage,
// stocks, X, Y, status kind). Not all RAM: outside the set, and even inside it, first runs and
// re-runs differ in bytes no gameplay reads (tick-derived values, dead stack).
u64 GameplayChecksum(const Memory::MemoryManager& memory);

// Match end (port guide G3 step 6). Brawl's teardown at the end of a fight frees heaps, unloads
// modules and destroys the Havok world, mostly outside the set; a rollback across it hangs the
// copy inside a frame for good (runs 091524 and 094239). The session goes on to the results screen,
// so it plays on confirmed input only from that frame: by the teardown nothing can be rolled back.
// Signals, only while the scene is scMelee:
// game_set: scMelee+0xD8 bit 0x80, from the game set frame until the scene goes on (to its end, or
//   to a sudden death's stage, which then clears it).
// quit: scMelee+0x68 -> stOperatorInfoMelee +0x11B bits 0x30 (Brawl tears down 4 frames later).
// next_scene: the scene manager has another scene queued (a backstop).
// countdown: g_GameFrame.frameCounter (0x901812A4) below COUNTDOWN_LOADS_DONE. Until then the
// loader thread writes the set (fighters created at game frames 2/32/62/92, their HUD portraits,
// item, Pokemon and Assist Trophy preloads; done by about 95), and a rollback would restore
// those heaps under it: corrupted loads, then crashes, in the countdown. Confirmed input keeps
// every press, entrance hotkeys included.
constexpr u32 COUNTDOWN_LOADS_DONE = 120;
struct MatchEndSignals
{
  bool countdown = false;
  u32 game_frame = 0;
  bool game_set = false;
  bool quit = false;
  bool next_scene = false;
  // The current scene is scMelee. game_frame is read only then, and is the fight's own count
  // only once the scene has reset it: at the scene's first boundaries it still holds the count
  // the menus left (seen: 1759 at the scene's entry, 0 on the black screen after it).
  bool in_fight_scene = false;
  bool Ending() const { return game_set || quit || next_scene; }
  bool Hold() const { return countdown || Ending(); }
};
MatchEndSignals ReadMatchEnd(const Memory::MemoryManager& memory);

// The scene manager's current scene (object address and name) and whether another is queued.
// Saved with each region slot so a load across a scene change is logged (diagnostic).
struct SceneState
{
  u32 current = 0;
  bool next_queued = false;
  std::string name;
};
SceneState ReadSceneState(const Memory::MemoryManager& memory);
// Diagnostic for a sound design (port guide, "Sound: rolling back the sound engine"): at the loop
// top the main thread runs, so every runnable thread of higher priority (a lower number) should
// be blocked; nw4r's sound thread defaults to priority 4 and its DVD thread to 3. ready_higher
// counts threads that are READY, not suspended, with a higher priority than the current one.
struct ThreadCheck
{
  u32 threads = 0;
  u32 ready_higher = 0;
  s32 current_priority = 0;
  std::string text;  // every thread, when asked
};
ThreadCheck CheckThreadsAtLoopTop(const Memory::MemoryManager& memory, bool describe);
// Sound diagnostics for rolling back sound effects (port guide, "Decomp research for the next
// logs"; humboldt123 decomp, RSBE01_02). Brawl's nw4r singletons are function-local statics, so
// each is found by decoding the lis/addi pair in its GetInstance and checking the object's layout.
struct SoundCheck
{
  // __AXOutDspReady (AXOut.c, 0x805A0AC8): 1 = the DSP finished the last mix and is idle;
  // 0 = a mix is in flight; 2 = the audio interrupt asked for a frame while the DSP was busy.
  u32 dsp_ready = 0;
  u32 dsp_done = 0;  // __AXDSPDoneFlag (0x805A0ABC)
  // nw4r::snd::detail::SoundThread (snd_SoundThread.h); 0 until found.
  u32 instance = 0;
  u32 expected_queue = 0;  // instance + 0x320 (mMsgQueue) + 8 (its receive queue)
  u32 queue = 0;           // the thread's OSThread +0x2DC
  u32 pc = 0;              // its saved srr0
  u16 state = 0;           // OSThread state: 4 = waiting
  s32 priority = 0;
};
SoundCheck ReadSoundAtLoopTop(const Memory::MemoryManager& memory);
// Which AX voices the music stream owns and which are sound effects, once per match:
// SoundThread.mPlayerCallbackList -> StrmPlayer (by its PlayerCallback thunk) -> mVoice ->
// mAxVoice[ch][0] -> AXVPB, against AxVoiceManager.mActiveVoiceList.
std::string DescribeMusicVoices(const Memory::MemoryManager& memory);
// Test switch: ORCA_TEST_NO_MATCH_END_GUARD=1 leaves the match-end guard off (A/B runs).
bool MatchEndGuardEnabled();
// What a loop top does to the guard flag (Session::SetConfirmedOnly), as a function of plain
// values (2026-12-26, for the unit tests; Rollback.cpp OnGameplayLoopTop is the caller). The
// session reads the flag only when it runs a frame live, and the last loop top before that frame
// is a re-run pass whenever a rollback has just ended: so outside region mode the flag follows the
// scene the frame about to run starts in, on every pass. Before that date a re-run pass always
// cleared it, a guess could run in the one pass of scMemoryChange, and the rollback for it went
// back past the fight's start. In a fight a re-run pass only ever turns the guard on: the next
// live pass turns it off.
enum class GuardSet
{
  Leave,
  On,
  Off,
};
struct GuardPass
{
  bool enabled = true;        // MatchEndGuardEnabled()
  bool region_mode = false;
  bool live = true;           // not a rollback's re-run, not catching up
  bool in_match = false;
  bool scene_change = false;  // the scene is scMemoryChange
  bool ending = false;        // the fight's first pass, its countdown's loads or its end
};
GuardSet GuardFor(const GuardPass& pass);
// TEST ONLY, off unless set: ORCA_TEST_OLD_FIGHT_START=<bits> brings back what the 2026-12-26 fix
// changed: 1 the old guard rule (a re-run pass clears the scene-change guard), 2 no second set-up
// of the read hold's schedule (ReadHoldRestore). In the pairing key as test=.
int TestOldFightStart();
// The input delay used in the guard windows (Session::SetGuardDelay). Every frame there waits
// for confirmed input; at a 2-frame delay a 30 ms link waited 4.1-4.5 s per match there and a
// 60 ms link 11.4-11.8 s (run 122027). It rises at the countdown's start (game frame 0) and at
// game set or a quit, and drops back to the match's delay when the window closes: at game frame
// COUNTDOWN_LOADS_DONE, or when region mode ends. Dropping it discards the local presses for the
// frames already sent at the higher delay, at most GUARD_DELAY_DEFAULT game frames after the
// drop (game frames never run faster than frames: stOperatorRuleMelee::updateFrameCounter adds
// 60 / frame rate). After the countdown those are game frames 120-150, before GO:
// stOperatorReadyGo calls ftManager::readyGo 182 game frames after the music is ready (humboldt123
// decomp, st_operator_ready_go.cpp), about game frame 214. At the match's
// end they are the first frames after region mode (the results screen).
// ORCA_GUARD_DELAY=<frames> sets it (1 to MAX_GUARD_DELAY), 0 turns it off.
constexpr int GUARD_DELAY_DEFAULT = 30;
int GuardDelayFrames();

// G1.6: in a match, while Brawl's file IO manager has a queued or in-flight request, or the sound
// loader or a music stream is busy, the main thread runs the manager's update and waits one
// retrace, both as guest calls that return to the loop top, before the frame runs. A load
// requested in a frame is then complete before the next frame on every peer and in every pass,
// and no load writes the set under a save or a load. True while waiting: the loop-top hook must
// then do nothing else (npc is set). At most IO_WAIT_MAX retraces at a time.
// Since 2026-12-23 the wait runs unthrottled with the audio DMA held (Rollback::SetLoadWait), for
// at most 120 retraces, then at console speed with the audio running. ORCA_IO_WAIT=throttled
// keeps console speed throughout. The emulated time and the game frames are the same either way.
bool RunIoWait(const Core::CPUThreadGuard& guard);
// Where region mode starts and ends: drops a wait that was cut short (logged), so its saved
// registers are never restored into a later fight. The totals are kept.
void ResetIoWait(const char* when);
// At a fight's end: logs the fight's waits (count, retraces, host ms) and starts the totals again.
void LogIoWaitTotals();

// The menus' counterpart of RunIoWait (2026-12-26). Online, stage select lists and loads the custom
// stages from the NAND on a thread of its own (gfCollectionIO), and it does not let the scene go
// before that is done (muSelectStageFileTask::isDropReady). Outside a fight nothing waited for
// such a load, so a stage picked early sent the two PCs into the fight at different frames, by how
// far each PC's reads were: a desync. On scSelStage and scMemoryChange, in an online session with
// shared menus that has had a fight, every loop top now waits until file IO and that loader are done, in the same steps
// as RunIoWait, on live passes and on re-runs. On unless ORCA_MENU_IO_WAIT=0, which every peer
// needs alike (in the pairing key and SettingsText as menuio=held / menuio=off).
struct MenuIoPass
{
  bool on = false;           // Orca::MenuIoWaitOn()
  // An online session steps the frames, and the boot is over (OnlineMatch::PastOrigin): the boot's
  // own passes of scMemoryChange stay as they were, every PC has to come out of it with the same
  // memory at the same frame.
  bool drives_loop = false;
  // A fight of the session is behind (RingPort::AfterFirstFight). Before the first one the PCs run
  // the same emulated time with whole-machine snapshots, so the loads end at the same frame by
  // themselves, and every frame is checked by all of its memory: a wait of another length on one PC
  // would itself be the difference. A fight ends that (region snapshots, IO waits), and the first
  // stage select after it is where the PCs came apart (session of 2026-12-25: 51048 and 51050).
  bool after_fight = false;
  bool region_mode = false;
  bool in_match = false;
  bool live = true;
  int frame = 0;             // the session frame just run
  // Each PC has menus of its own (ranked): no PC's stage select has to keep step with another's, so
  // RunMenuIoWait does nothing, as the stage pick hold and the reseed.
  bool local_menus = false;
};
bool MenuIoWaitScene(std::string_view scene);
bool MenuIoWaitRuns(const MenuIoPass& pass, std::string_view scene);
// The custom stage loaders (gfCollectionIO) with a request not done or a thread still running, and
// that plus the file IO queues' counts.
u32 CollectionIoPendingFor(const GuestRead& g);
u32 MenuIoPendingFor(const GuestRead& g);
// True while waiting, as RunIoWait. A wait ends after IO_WAIT_MAX retraces even if its loads never do.
// What was still busy then is not waited for again until it was seen done or another visit begins:
// stage select entered anew, or any scMemoryChange that does not directly follow stage select
// (NoteMenuPass), so a load still stuck there costs one more wait. Everything else is waited for as
// before (but no file request behind a stuck one). The rule uses the session frames and guest memory
// alone, so PCs that all gave up on the same loads go on alike. A PC that gave up on a load
// another PC finished can leave stage select at another frame: giving up cannot be made
// safe for that, with this rule or without it.
bool RunMenuIoWait(const Core::CPUThreadGuard& guard, const MenuIoPass& pass);
// The session ended under a wait: puts the main thread back where it was. Nothing without one.
void EndMenuIoWait(const Core::CPUThreadGuard& guard, const char* when);
// A new game boots: forgets everything.
void ResetMenuIoWait();
// TEST ONLY, off unless set: ORCA_TEST_SLOW_NAND=<microseconds>[,<seat mask>] makes each NAND read
// of the copies in those seats take that much longer in emulated time on stage select in an online
// session after its first fight. In the pairing key as test=, so both copies get the same text.
u32 TestSlowNandUs();
// TEST ONLY, off unless set: ORCA_TEST_STUCK_LOADER=<seat mask>: for the menu load wait of the copies
// in those seats one stage loader more is busy and never ends, from stage select to the fight (with 16
// added: on every scMemoryChange too). The game itself sees nothing of it. In
// the pairing key as test=.

// The stage pick hold (2026-12-26, the owner's idea): once a stage is picked, at least `hold` session
// frames pass before stage select is left. By then the custom stages' reads are long over, so the
// frame of leaving no longer depends on when they end (muSelectStageFileTask::isDropReady, asked in
// step 10). muSelectStageTask (scSelStage +0x3AC): step 2 is "Ready to fight!", its end writes step
// 10 and decision 1, and step 10's code first runs in the next frame: at the loop top between the
// two, step goes back to 2 until the frames are over. In step 2 (mode 0) the game only asks whether
// the banner has ended, so it writes the same two words again each frame. Loads go on meanwhile.
// The session frame the hold began at is kept in the task's own word +0x6140 (the countdown of step
// 5, not used in steps 2 and 10; cleared by the constructor), marked: guest memory, so a rollback
// brings it back, and a loop top run twice changes nothing.
struct StagePick
{
  u32 mode = 0;      // +0x40: 0 the versus screen
  u32 step = 0;      // +0x224
  u32 decision = 0;  // +0x274: 1 a stage, 2 and 3 back
  u32 count = 0;     // +0x6140
};
struct StagePickStep
{
  bool picked = false;   // a stage is taken
  bool began = false;    // this loop top is the first to see it
  bool held = false;     // step 10 goes back to 2
  bool leaving = false;  // a stage is taken and nothing holds it (any more)
  u32 count = 0;         // +0x6140 from now on
  u32 elapsed = 0;       // frames since the pick was first seen
};
constexpr u32 STAGE_PICK_MARK = 0x5A000000;
StagePickStep StagePickStepFor(const StagePick& pick, u32 frame, u32 hold);
// At a loop top that waits for nothing, before that frame's snapshot, on every pass. For sessions
// with shared menus. True while the picked stage's screen is about to be left.
bool StagePickHold(const Core::CPUThreadGuard& guard, const MenuIoPass& pass, u32 hold);

// The random numbers of the menus between two fights (2026-12-26). They were seen to split once by
// one draw (run 030656-dfix-m-new5), which nothing notices before the next fight: after the first
// fight menu frames are not compared. Two things, right after StagePickHold:
// - Log: the three words at every scene change and every 60 frames of the results screen.
// - `reseed` (Orca::FightReseedOn): after the session's first fight, in every pass of scMemoryChange
//   and while a picked stage's screen is left (so before the stage's song is drawn), the three words
//   become MatchSync::MatchSeeds(the history's number, the session frame). Frame and number are the
//   same on every PC and in a re-run, so nothing needs counting.
bool FightReseedDue(const MenuIoPass& pass, std::string_view scene, bool leaving_stage_select);
void MenuRandom(const Core::CPUThreadGuard& guard, const MenuIoPass& pass, bool leaving_stage_select,
                bool reseed, u32 history_seed);

// IO probe (2026-12-23), log only: before the plan to hold finished mid-fight disc reads is
// built. It reads guest memory and keeps host-side notes; it writes nothing to the game, calls
// nothing in it and changes no wait. Called at every loop top of a region-mode fight, before
// RunIoWait (`after_wait` false) and once more when RunIoWait has returned false there (true).
// For every Read request in gfFileIOManager's two queues it logs one "IO probe: read #N first
// seen" line and one "DELIVERED" or "GONE" line, at most 400 of each a fight, and it counts the
// logic steps (OrcaLogicStep) of each pass. EndIoProbe logs the fight's summary and forgets
// everything: at a fight's start and end. ORCA_IO_PROBE=0 turns it off.
struct IoProbeTop
{
  int frame = 0;       // the frame just run: the last one the session gave pads for
  u32 game_frame = 0;  // Brawl's own counter
  bool live = true;    // false: the pass that ended here was a rollback's re-run (or a catch-up)
  u64 loads = 0;       // snapshot loads so far (RingPort::Loads)
  const Mask* mask = nullptr;  // the rollback set now, if any
};
void ProbeIoReads(const Core::CPUThreadGuard& guard, const IoProbeTop& top, bool after_wait);
void NoteIoProbeLogicStep();
void EndIoProbe(const char* when);

// Read hold (2026-12-23), on unless ORCA_READ_HOLD=0 (Orca::ReadHoldOn; none of these is called
// when it is off). A mid-fight disc read that leaves a replay note (request +0x18 bit 0x20, not
// 0x80: fighter changes, stage parts) is still finished by RunIoWait between two frames, but the
// game sees it N frames later, so a change takes console time without a pause. The request's own
// hold bit (+0x17 bit 0x02) is set at first sight; the logic-step hook of the release frame
// clears it and calls nothing: the game's own update in that step delivers the file and writes
// the replay note. The schedule (request, crc16, request frame, release frame) lives in guest
// memory inside the rollback set (FreeSpace::kReadHoldTable), so a load restores it together
// with the requests; nothing on the host decides anything.
// Begin: at a fight's start, after region mode is on (clears the schedule; logs).
// LoopTop: at every loop top of a region-mode fight, before RunIoWait, so before each update
//   call the wait makes. `frame` is the session frame just run.
// AfterWait: at a loop top where RunIoWait returned false: the event's size is final, N and the
//   release frame are written.
// LogicStep: in OrcaLogicStep, before the game's record and update calls of pass `frame`:
//   releases what is due (7 a pass at most), everything at game set or a quit. In a step that
//   finds the game recording with the recorder's pause status (+0x3C) at 1, no game set and no
//   quit, every scheduled release frame moves on by one and nothing scheduled is let go: the
//   step before wrote no record, and the hold counts records. Two reads of one file are never
//   let go in one step (the second waits for the next).
// End: where region mode or the session ends: releases anything still held (a backstop), logs
//   the fight's totals.
void ReadHoldBegin(const Core::CPUThreadGuard& guard, const Mask* mask);
// Restore (2026-12-26): right before LoopTop. A rollback that went back past the fight's start loaded
//   a state from before Begin, and the re-run enters the fight again without it: the schedule is
//   set up again, as Begin does, at that same loop top. Only over the game's own code word, and
//   only before the fight can be armed (`before_arming`: its first loop top or its countdown).
//   True if it wrote.
struct HoldSetupLook
{
  bool running = false;  // between Begin and End, not switched off
  bool readable = false;
  bool valid = false;    // the schedule's magic is there
  u32 first_word = 0;
  bool in_fight = false;
  bool before_arming = false;
};
bool HoldTableNeedsSetup(const HoldSetupLook& look);
bool ReadHoldRestore(const Core::CPUThreadGuard& guard, int frame, bool live, bool before_arming);
void ReadHoldLoopTop(const Core::CPUThreadGuard& guard, int frame, u32 game_frame, bool live,
                     const Mask* mask);
void ReadHoldAfterWait(const Core::CPUThreadGuard& guard, int frame, u32 game_frame, bool live);
void ReadHoldLogicStep(const Core::CPUThreadGuard& guard, int frame, bool live);
void ReadHoldEnd(const Core::CPUThreadGuard& guard, const char* when);
// HOME-menu ban for a fight (rep1223 pc-x-final.md section 5, "Fix 2"; hardening beside the
// RSBE01.patches line that removes the HOME file's load at unpause). The game's HOME-menu object
// (*0x805A0090) is outside the rollback set while its file request is inside, so a HOME file load
// inside the rollback window can leave the two apart. on = true: sets ban bit 6 (0x00040000) in the
// word at (*0x805A0090) + 0xB0 when that pointer is not 0; the game's load then returns at once
// and a HOME press shows the banned icon. Idempotent: called at every loop top of a region-mode
// fight in play. on = false: clears the bit again if this code set it (does nothing otherwise),
// called where the match-end guard is on (so the game's own load at the fight's end still runs),
// at a fight's end and at the session's end. Live fights only; replay playback never calls it.
// Logs one NOTICE line ("HOME menu: ...") each time the ban goes on and each time it is lifted.
// No pairing-key part of its own: this pack's RSBE01.patches change already changes the key.
void BanHomeMenu(const Core::CPUThreadGuard& guard, bool on);
// N for an event whose files have `total_bytes` in all: Orca::ReadHoldFrames() when it is above
// 0 (86 by default, Orca::READ_HOLD_FRAMES_DEFAULT, or ORCA_READ_HOLD_FRAMES=<1..600>), else
// (ORCA_READ_HOLD_FRAMES=size) 10 + 9 per MiB rounded up (1 to 600). From the switch and the
// size only, so every PC computes the same.
// A fixed value below the size rule gives a recording only this build plays back exactly; with
// the default 86 that is an event of more than 8,854,641 bytes (8.44 MiB) in all, which is
// still held 86 frames, counted and logged once a fight (see Profile.cpp ParseReadHoldFrames).
int ReadHoldFramesForBytes(u64 total_bytes);
// The two parts of ReadHoldFramesForBytes as functions of plain values (for the unit tests; the
// function above calls them): the size rule alone, and the choice between a set value
// (`fixed_frames` above 0) and the size rule.
int ReadHoldSizeFrames(u64 total_bytes);
int ReadHoldFramesFor(int fixed_frames, u64 total_bytes);
// Two more pieces of existing logic with the switch as a plain value (2026-12-24, for the unit
// tests; RunIoWait's count and ResolveVanilla call them with Orca::ReadHoldOn()).
// FileIoPendingFor: how many requests RunIoWait still waits for: both queues' counts, and with
// the hold on a read in the done queue that is held and not released by the game is taken off
// (it waits for its release frame, not for the disc). Everything in the pending queue counts.
u32 FileIoPendingFor(const GuestRead& g, bool hold_on);
// The sound loads and music stream prepares RunIoWait waits for, as a count. For the one-copy
// rollback benchmark's guard (TEST ONLY, Rollback/BenchRollback.cpp): playback's own disc read
// wait does not wait for them, and a region load must not land under one. Reads guest memory only.
u32 SoundIoPending(const GuestRead& g);
// AddReadHoldRange: the schedule's memory (FreeSpace::kReadHoldTable) is added to the rollback
// set's ranges exactly when the hold is on.
void AddReadHoldRange(std::vector<Range>& ranges, bool hold_on);

// Replay playback's counterpart (2026-12-21). A fight recorded under RunIoWait has each disc
// read's "finished" note (Brawl's sync command 0, value = CRC16 of the path) on the record right
// after the frame that asked for it, because the live fight waited there. Brawl's replay holds
// a read until the record carrying its note is played, then needs the read to be physically
// done; in playback it is not, and the fight parts (every Zelda/Sheik change in run 211120).
// Called at the loop top while a replay plays its fight: un-holds the reads whose notes are on
// the record about to be played (`releases`; only with ORCA_REPLAY_IO_RELEASE=1), then waits, as
// RunIoWait does, until no read that is not held is still pending. Reads still held for a later
// record are not waited for.
// Since 2026-12-23 also, for recordings made with the read hold (their notes come N records
// after the request, and the recording's game got the file inside a step): when the record at
// the cursor carries a note that will let go a read that is still held and not physically read,
// the loop top waits with retrace calls only (no update, no flag written) until it is read; the
// game's own player then lets it go and the game's own update delivers it inside that step, as
// the live hold did. This acts only when all of these hold, none of them a switch:
//   - the file has shown it was made under the loop-top wait: a queued held read whose crc16 is
//     among the notes the game stored since the loop top before (a note played just before its
//     read was asked for; a note that has lain in the list longer does not count);
//   - the read was asked for in play (fight scene, game frame 120 or later, no game set, no
//     quit) and had no stored note of its crc16 at the first loop top that saw it; game set or a
//     quit after that changes nothing, as the live hold lets such a read go inside a step too;
//   - the note meets a held, unreleased note-bit read and no stored note has that crc16;
//   - that read is not physically done.
// A 1.2.0 or mode-off recording never has a stored note waiting for a later read, so the first
// is never true. A build 10 style recording has every in-play note on the record of the request
// step, so the game stores it and the third is false while the read is held. A hold recording
// whose reads were done at their notes fails the fourth. With any one false the calls and counts
// are what they were before. `record_key` is the stream offset of the record at the cursor + 1
// (0: not in the pad stream), `record` its number (log only).
// ORCA_REPLAY_READ_FIRST=0 (test) turns the new wait off and leaves the counting on.
// `playing` false ends a wait in progress. True while waiting (npc is set).
bool RunReplayIoWait(const Core::CPUThreadGuard& guard, bool playing,
                     const std::vector<u16>& releases, u32 record_key, int record);
struct ReplayIoWaitStats
{
  u64 waits = 0, retraces = 0, released = 0, notes_without_read = 0, timeouts = 0;
  // Read notes of the records at the cursor: with no held read yet; whose read waits for its own
  // stored note; that met a held read (and how many of those reads were not physically done).
  u64 notes_early = 0, notes_stored_first = 0, notes_met = 0, met_not_read = 0;
  // Waits that read such reads to the end before the note's record.
  u64 finish_waits = 0, finish_reads = 0, finish_retraces = 0, finish_timeouts = 0;
  // Note-bit reads a loop-top wait gave to the game: after a note stored before the request;
  // after a note that met them in a recording not made under the loop-top wait; after a note
  // that met them in one that was (one step early: a drift); with no note played, in play (a
  // warning) and outside it (before game frame 120, after game set or a quit: no warning).
  u64 top_after_stored = 0, top_after_met = 0, top_one_early = 0, top_unheld = 0;
  u64 top_unheld_out = 0;
  bool wait_style = false;  // the file showed it was made under the loop-top wait
  int wait_style_record = 0;
  u32 wait_style_game_frame = 0;
};
ReplayIoWaitStats TakeReplayIoWaitStats();
// At a replay file's start: forgets what the file before showed (the loop-top-wait latch, the
// reads its notes met).
void ResetReplayIoNotes();
// Forget a wait in progress: at boot (HLE installs the hooks), and when playback loads a state.
void ResetReplayIoWait();
bool ReplayIoWaitActive();
// Spectating (2026-12-21): while `hold`, keeps the game at the loop top one retrace at a time
// (registers saved once, restored when `hold` ends). Never while RunReplayIoWait is active.
// True while holding (npc is set).
bool RunReplayHold(const Core::CPUThreadGuard& guard, bool hold);
}  // namespace Rollback::Region
