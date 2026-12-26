// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Core/Orca/Mod.h"

namespace PowerPC
{
enum class CPUCore;
}
enum class ShaderCompilationMode : int;

struct Sram;
namespace Core
{
class CPUThreadGuard;
}

namespace Orca
{
namespace BootAudit
{
class Audit;
}
struct Profile
{
  std::string game_id;
  std::string title;
  u16 revision = 0;
  std::optional<u32> frame_hook;
  std::optional<u32> frame_hook_word;
  std::optional<u32> boot_nand_frame;
  std::optional<u32> jit_clear_frame;
  struct KeptCode
  {
    u32 address = 0;
    u32 game = 0;
    u32 loader = 0;
    bool operator==(const KeptCode&) const = default;
  };
  std::vector<KeptCode> kept_code;
  std::vector<std::pair<Config::Location, std::string>> forced;

  std::string launcher_hash;
  std::optional<u64> launcher_size;
  std::string disc;
  std::string sd_image;
  std::string sd_image_hash;
  std::optional<u64> sd_image_size;
  std::string sd_image_path;
  std::shared_ptr<BootAudit::Audit> boot_audit;
  std::optional<u64> save_title;
  std::string boot_game_id;
  std::optional<Mod::ModInfo> mod;

  bool IsLauncher() const { return !launcher_hash.empty(); }
};

std::string GetEnv(const char* name);

bool SessionActive();

enum class LatencyThread
{
  Cpu,
  Room,
  Controllers,
  Video,
};
void PrioritizeThread(LatencyThread thread);

bool HarnessInputActive();
std::string HarnessReport(std::string json);
int TestPads();
bool TestSkipRender();
bool TestSingleCore();
bool TestNoAccurateNans();
bool TestResimHide();
// Scene hiding in unseen re-run frames (on by default): in gameplay-only
// rollback's region mode, in a match, re-run frames that another re-run follows skip the scene
// layers, the shadow pass and the EFB-copy slots (OrcaResimHide). ORCA_RESIM_HIDE=0 turns it off
// (A/B runs). TestResimHide also hides outside region mode (test only: the full-RAM checksum sees it).
bool ResimHideOn();
// A guest cache invalidation (icbi/dcbi/dcbf/dcbst, e.g. Brawl's module loader) keeps compiled
// blocks whose code bytes are unchanged since they were compiled, as rollback loads already do
// (InvalidateRestoredCode). Host-only: emulated time is the same either way. On by default in
// gameplay-rollback sessions; ORCA_KEEP_CODE=0 erases every block in range (Dolphin's behaviour).
bool KeepUnchangedCodeOn();
// Brawl's memcpy (0x80004338) and __fill_mem (0x80004388) run as host code (HLE Replace hooks).
// On by default in gameplay-rollback sessions; ORCA_HOST_MEMCPY=0 turns it off. It changes
// emulated timing (the functions' instructions are no longer counted), so EVERY peer must use the
// same setting and the same build, or the match desyncs.
bool HostMemOn();
// Sound rollback: the sound engine (sndSystem's Sound heap, nw4r snd, AX voices, MIX channels)
// joins the gameplay set, so a rollback rewinds the sounds with the match instead of starting
// them again (no doubled sound effects). Needs host music in host mode (ORCA_HOST_MUSIC=1): with
// the game's own stream the disc reads would be rolled back too. On by default; ORCA_SOUND_ROLLBACK=0
// turns it off; in the room key, since what the game reads back from the sound engine follows it.
bool SoundRollbackOn();
// Read hold (2026-12-23), ON by default since 2026-12-26 (ORCA_READ_HOLD=0 turns it off): each
// mid-fight disc read that leaves a replay note (fighter changes, stage parts) is held for a
// console-length number of frames before the game sees it, while the game goes on
// (Rollback::Region::ReadHold*). N is 86 for every event (READ_HOLD_FRAMES_DEFAULT below), or
// ORCA_READ_HOLD_FRAMES=<1..600> for every event, or from the files' size with
// ORCA_READ_HOLD_FRAMES=size. Gameplay rollback only. In the compatibility key and SettingsText
// when on ("rdhold=rec.size" or "rdhold=rec.<frames>";
// "rec": the hold counts records, so a pause moves the release on): every peer needs the same
// values. A set value below the size rule gives a recording only this build plays back exactly.
// Read once.
bool ReadHoldOn();
int ReadHoldFrames();  // 0: from the size
std::string ReadHoldKeyTag();  // "" when off
// "" unless the hold was refused (idle-rollback test switch) or ORCA_READ_HOLD_FRAMES was
// ignored: the reason, for a log line at a fight's start.
std::string ReadHoldSwitchNote();
// ORCA_PREFIGHT_LOAD=console, OFF by default: the file IO waits from a fight scene's entry until
// game frame 120 run at console speed with the audio running (Region::RunIoWait), so the load
// after the stage pick takes console time. In the key and SettingsText when on. Read once.
bool PrefightConsoleOn();
// The rules of the four above as functions of plain values (2026-12-24, for the unit tests in
// UnitTests/Core/Orca/ReadHoldTest.cpp; the functions above, SettingsText and the pairing key in
// Online.cpp call them, so their results are what they were).
// READ_HOLD_FRAMES_DEFAULT: N when the hold is on and ORCA_READ_HOLD_FRAMES is not set (or is
// ignored). 86 since 2026-12-26 (108 before): every held load gives a 92-frame Zelda/Sheik
// change (the game's own 6 follow the hold), a 93-frame Pokemon Trainer switch. One fixed
// value, no range, no size rule by default. In the pairing key as "rdhold=rec.86" when the hold
// is on, so a build with the hold on at 108 ("rec.108") and this one refuse each other.
inline constexpr int READ_HOLD_FRAMES_DEFAULT = 86;
// ParseReadHoldFrames: what a value of ORCA_READ_HOLD_FRAMES means: "" gives 86, "size" gives 0
// (from the size), "1".."600" the number; anything else gives 86 with `bad` set.
struct ReadHoldFramesSetting
{
  int frames = 0;
  bool bad = false;
};
ReadHoldFramesSetting ParseReadHoldFrames(const std::string& value);
// ReadHoldOn's rule: `switch_text` is the value of ORCA_READ_HOLD ("" when not set):
// only "0" turns it off. `idle_rollback`: whether ORCA_TEST_IDLE_ROLLBACK is 1. The one place the
// on/off rule is written.
bool ReadHoldOnFor(bool gameplay_rollback, const std::string& switch_text, bool idle_rollback);
// ReadHoldSwitchNote's text; `frames_text` is the value of ORCA_READ_HOLD_FRAMES.
std::string ReadHoldSwitchNoteFor(bool gameplay_rollback, const std::string& switch_text,
                                  bool idle_rollback, const std::string& frames_text);
// "" when off, else "rec.size" (frames 0) or "rec.<frames>".
std::string ReadHoldKeyTagFor(bool on, int frames);
// SettingsText's part between "iowait=..." and " lm=...": "", " rdhold=<tag>", " prefight=console"
// or both.
std::string ReadHoldSettingsExtra(bool hold_on, const std::string& hold_tag, bool prefight_console);
// The pairing key's text so far with "rdhold=<tag>|" and "prefight=console|" added when on, one
// bar between parts; `key` itself when both are off.
std::string AppendHoldKeyParts(std::string key, bool hold_on, const std::string& hold_tag,
                               bool prefight_console);
// ORCA_MENU_IO_WAIT, ON by default with gameplay rollback, "0" turns it off (2026-12-26): stage
// select's file loads finish between two frames (Region::RunMenuIoWait). It changes the frame at
// which a fight is entered, so every peer needs the same value AND a build without it can not be
// let in: with gameplay rollback on the key always gets "menuio=held|" or "menuio=off|", which no
// older build has. Without gameplay rollback the key's text is what it was. Read once.
// MenuIoWaitOnFor, AppendMenuIoKeyPart, MenuIoSettingsExtra: the rules as functions of plain
// values, for the unit tests.
bool MenuIoWaitOn();
bool MenuIoWaitOnFor(bool gameplay_rollback, const std::string& switch_text);
std::string AppendMenuIoKeyPart(std::string key, bool gameplay_rollback, bool on);
std::string MenuIoSettingsExtra(bool gameplay_rollback, bool on);
// The owner's wait after a stage is picked (2026-12-26, Region::StagePickHold): at least this many
// session frames pass between the pick ("Ready to fight!") and the end of stage select, in a session
// with shared menus. 120; ORCA_STAGE_PICK_HOLD=<0 to 600> changes it, 0 is off (the old behaviour).
constexpr int STAGE_PICK_HOLD_DEFAULT = 120;
int StagePickHoldFrames();
int StagePickHoldFramesFor(bool gameplay_rollback, const std::string& switch_text);
// The random numbers' shared start (2026-12-26, Region::MenuRandom): after a session's first fight,
// at a stage's pick and in the pass before each scene, every PC writes the same three words. ON by
// default with gameplay rollback, ORCA_FIGHT_RESEED=0 turns it off.
bool FightReseedOn();
bool FightReseedOnFor(bool gameplay_rollback, const std::string& switch_text);
// Both decide what the game does, so both are always in the pairing key with gameplay rollback
// ("stagehold=120|fightseed=shared|", "stagehold=0|fightseed=own|") and in SettingsText.
std::string AppendStagePickKeyParts(std::string key, bool gameplay_rollback, int hold, bool reseed);
std::string StagePickSettingsExtra(bool gameplay_rollback, int hold, bool reseed);
// The performance switches a run uses, for logs and the room's hello ("gprb=1 hide=1 keepcode=1
// hostmem=1 ... lm=1"). hostmem must match between peers (it is also in the compatibility key);
// so must lm, the last field (LocalMenus below): a room whose PCs differ in it never starts.
std::string SettingsText();
std::optional<int> TestPadSampleAfterPoll();
int PadSampleAfterPollUs();
bool TestNoPadAnchor();
bool PadAnchorOn();
// Gameplay-only rollback mode (port guide G1.1): on by default in online games of
// unmodified Brawl, off in replays, spectating, offline play and mods; ORCA_GAMEPLAY_ROLLBACK=1 or
// =0 forces it (every player of a room needs the same). The frame boundary
// moves to the top of Brawl's main loop and every pass runs one logic step. Read once.
bool GameplayRollback();
// The menu mode, decided once per process: local menus (each PC runs its own menus, a session
// only inside fights) or shared menus (one session from the main menu on). ORCA_LOCAL_MENUS=1
// forces local and =0 forces shared; otherwise local exactly when ORCA_REPLAY_KIND is "ranked"
// (the launcher sets the kind from the server's match message, the same on every PC of a room:
// ranked / casual / friends). The only place the rule lives; logged once when first asked.
bool LocalMenus();
// True when ORCA_LOCAL_MENUS (1 or 0) chose the mode, false when the room kind did.
bool LocalMenusForced();
bool TestRumbleEveryFrame();
bool TestOldHostFaults();
std::optional<int> TestNetDelayMs();
int TestNetJitterMs();
struct TestBlackout
{
  int from_s = 0;
  int to_s = 0;
  int room_before_s = 0;
  bool DirectBlocked(std::chrono::steady_clock::duration elapsed) const
  {
    return elapsed >= std::chrono::seconds(from_s) && elapsed < std::chrono::seconds(to_s);
  }
  bool RoomBlocked(std::chrono::steady_clock::duration elapsed) const
  {
    return elapsed >= std::chrono::seconds(from_s) &&
           elapsed < std::chrono::seconds(to_s - room_before_s);
  }
};
std::optional<TestBlackout> TestBlackoutConfig();
struct TestNetSpikes
{
  int gap_min_ms = 0;
  int gap_max_ms = 0;
  int length_min_ms = 0;
  int length_max_ms = 0;
  int from_s = 0;
  int to_s = 0x3fffffff;
  bool poisson = false;
};
std::optional<TestNetSpikes> TestNetSpikesConfig();
struct TestNetUplink
{
  int delay_ms = 0;
  int jitter_ms = 0;
  int from_s = 0;
  int to_s = 0x3fffffff;
};
std::optional<TestNetUplink> TestNetUplinkConfig();
int TestSnapshotEvery();
bool TestFullSnapshots();
bool TestNoAfp();
std::optional<PowerPC::CPUCore> TestCpuCore();
std::optional<int> TestShaderWaitMs();
std::string TestGateSpec();
std::string TestQueueSpec();
std::string TestQueuePickSpec();
std::string TestCharOrderSpec();
std::optional<int> ShaderWaitLimitS();
std::optional<u32> TestFxcFlags();
// The one-copy rollback benchmark (2026-12-24; Rollback/BenchLog.h, Rollback/BenchRollback.h).
// TEST ONLY, replay playback only, OFF unless set: ORCA_TEST_BENCH_ROLLBACK=<depth>[,<every>]
// (depth 0..7; 0 is the plain run) forces a rollback of <depth> frames at every <every>th frame of
// a played-back fight and prints "S5 bench ... v1:" lines; ORCA_TEST_BENCH_RECORDS=<n> stops the
// run at record n (0 or not set: the file's end). Both return the switch's text as set ("" when
// not set or outside a session). TestBenchRollback is in TestOverridesActive (any text, also one
// that does not parse), so the pairing key carries test= when it is set; ORCA_TEST_BENCH_RECORDS
// alone does nothing and is not.
std::string TestBenchRollback();
std::string TestBenchRecords();
// ORCA_TEST_BENCH_HOST_MUSIC=1 (2026-12-25; TEST ONLY, OFF unless set): the benchmark's playback
// gets its match music from the app, as a live fight does (Orca/HostMusic.h, MenuMusicSkipped).
// True only inside a session, with ORCA_TEST_BENCH_ROLLBACK set too and the text "1". The switch
// is in TestOverridesActive by itself as well (any text), so the pairing key carries test=.
bool TestBenchHostMusic();
bool TestOverridesActive();

std::optional<Profile> LoadProfile(const std::string& game_id, std::optional<u16> revision,
                                   std::string* error);
std::optional<Profile> LoadProfileFrom(const std::string& sys_directory, const std::string& game_id,
                                       std::optional<u16> revision, std::string* error);

std::optional<Profile> LoadModProfile(const std::string& dir, std::string* error);
std::optional<Profile> LoadFlatProfile(const Mod::FlatBundle& bundle, std::string* error);
bool PrepareModBoot(Profile* profile, const std::string* executable_path,
                    const std::string& default_disc, const std::string& boot_game_id,
                    u16 boot_revision, std::string* error, bool* wrong_disc);

std::string LauncherProfileName();

std::string HashFile(const std::string& path, const std::atomic<bool>* stop = nullptr,
                     std::string* reason = nullptr);

std::string DiscOpenProblem(const std::string& disc_path);

bool PrepareLauncherBoot(Profile* profile, const std::string& executable_path,
                         const std::string& disc_path, std::string* error);

bool FrameHookLive(const Core::CPUThreadGuard& guard, const Profile& profile);

void SetActiveProfile(std::optional<Profile> profile);
const Profile* ActiveProfile();
bool JitClearDue();
u32 KeptInstruction(u32 physical_address, u32 hex);

std::unique_ptr<Config::ConfigLayerLoader> GenerateConfigLoader(const Profile& profile);

const Sram* SessionSram();

u64 HashSessionSave(u64 title_id);
void SetSeedSaveHash(u64 hash);
u64 GetSeedSaveHash();

void SetSeedSessionSave(bool seed);
bool SeedSessionSave();

std::optional<std::string> VerifyForcedSettings(const Profile& profile);

std::string DescribeForcedSettings(const Profile& profile);

bool SessionShaderModeAllowed(ShaderCompilationMode mode);
bool SessionShaderThreadsAllowed(int threads);
std::vector<Config::Location> UniversalForcedLocations();
std::string DescribeGraphics();
}
