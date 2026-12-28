// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Session/Online.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>
#include <string>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>
#include <xxh3.h>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/ConfigLoaders/GameConfigLoader.h"
#include "Core/ConfigManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Core.h"
#include "Core/Config/SessionSettings.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Engine/Module.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Voices.h"
#include "Core/Orca/HostMusic.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Status.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/RelayRoom.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/SetEnd.h"
#include "Core/Rollback/ReplayStream.h"

namespace Orca::Online
{
namespace
{
constexpr auto TEARDOWN_WAIT = std::chrono::seconds(2);
std::mutex s_mutex;
std::shared_ptr<Net::RelayRoom> s_room;

std::string Env(const char* name)
{
  return GetEnv(name);
}

std::shared_ptr<Net::RelayRoom> Room()
{
  std::lock_guard lock(s_mutex);
  return s_room;
}

// A process whose ORCA_REPLAY_PLAY is a room's feed socket ("ws://", "wss://", "watch:<room>",
// ReplayPlayback.cpp) only watches: it is never online and never opens a room as a player,
// whatever else its environment holds. A replay file (.sse, .sslf) does not count.
bool WatchingFeedSocket()
{
  static const bool watching = [] {
    const std::string play = Env("ORCA_REPLAY_PLAY");
    const bool socket =
        play.starts_with("ws://") || play.starts_with("wss://") || play.starts_with("watch:");
    if (socket)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Orca: this process watches a room's feed socket (ORCA_REPLAY_PLAY): online "
                     "play is off in it and it joins no room as a player; of the switches that "
                     "would have turned it on: ORCA_TEST_DEV_GAME {}, ORCA_LOCAL_ROOM {}, "
                     "ORCA_ROOM {}, ORCA_JOIN {}, ORCA_REPLAY_SOURCE {}, the app's bridge {}",
                     Env("ORCA_TEST_DEV_GAME").empty() ? "not set" : "SET (ignored)",
                     Env("ORCA_LOCAL_ROOM").empty() ? "not set" : "SET (ignored)",
                     Env("ORCA_ROOM").empty() ? "not set" : "SET (ignored)",
                     Env("ORCA_JOIN").empty() ? "not set" : "SET (ignored)",
                     Env("ORCA_REPLAY_SOURCE").empty() ? "not set" : "SET (ignored)",
                     Env("SUBSPACE_BRIDGE").empty() ? "not set" : "SET (ignored)");
    }
    return socket;
  }();
  return watching;
}
}

bool LocalRoom()
{
  return Env("ORCA_LOCAL_ROOM") == "1";
}

bool Enabled()
{
  if (WatchingFeedSocket())
    return false;
  if (Mod::LocalPackRequested())
    return false;
  if (!SessionActive())
    return false;
  if (Rollback::ReplayStream::ProductMode())
    return true;
  return Bridge::Ready() || (!Env("SUBSPACE_BRIDGE").empty() && !Env("SUBSPACE_TOKEN").empty()) ||
         !Env("ORCA_TEST_DEV_GAME").empty() || LocalRoom();
}

namespace
{
std::string RunningUxKeyPart()
{
  Engine::Module* module = Engine::ActiveModule();
  return UxKeyPart(Events::UXCompatVersion(), module ? module->Describe().compat : 0);
}

std::string UniversalKeyParts()
{
  // Gameplay mode installs different hooks, which change JIT blocks and cycle counts: both peers
  // must have it on or off (G1 pitfalls). Only added when on, so other builds' keys don't change.
  // Host memory functions (Orca::HostMemOn) change cycle counts too: in the key when on, so a
  // build or setup without them can't share a room with one that has them.
  // Host music (Orca::HostMusic) replaces Brawl's music functions: in the key when on, by mode.
  std::string gameplay = Orca::GameplayRollback() ?
                             (Orca::HostMemOn() ? "|gprb=1|hostmem=1" : "|gprb=1") :
                             "";
  if (Orca::HostMusic::On())
    gameplay += fmt::format("|hostmusic={}", Orca::HostMusic::ModeText());
  // Sound rollback: what the game reads back from the sound engine follows it.
  if (Orca::SoundRollbackOn())
    gameplay += "|soundrb=1";
  // Z on the results screen (ResultsSave) skips code of the game: in the key when on.
  if (UX::ResultsSave::KeyOn())
    gameplay += "|resultsz=1";
  // The in-fight load wait (Region::RunIoWait) runs with the audio output held unless
  // ORCA_IO_WAIT=throttled: the game's sound state after a load follows it, so both sides must
  // wait the same way (and a build without it can't share a room with one that has it).
  // The older parts above run into "thread=" with no separator: left as they are, so the key
  // without this part (ORCA_IO_WAIT=throttled) stays what it was. This part closes itself.
  if (Orca::GameplayRollback() && Env("ORCA_IO_WAIT") != "throttled")
    gameplay += "|iowait=held|";
  // The read hold (Orca::ReadHoldOn, on unless ORCA_READ_HOLD=0) and the console-speed pre-fight
  // load (PrefightConsoleOn, off unless its switch is set): off, no byte is added. On, they
  // change when the game sees a file (rdhold: "rec.size" or "rec.<frames>"; "rec": the
  // hold counts records, so a pause moves the release, which the first hold build's
  // "size" / "<frames>" did not) and the sound state after the pre-fight waits.
  // One bar between parts: only put in front when the text does not already end in one (it does
  // after "|iowait=held|", not with ORCA_IO_WAIT=throttled). Nothing is added with both off.
  // The text rule is Orca::AppendHoldKeyParts (Profile.cpp, 2026-12-24: moved there unchanged for
  // the unit tests); the switches are read here, in the order they always were.
  const bool hold_on = Orca::ReadHoldOn();
  const std::string hold_tag = hold_on ? Orca::ReadHoldKeyTag() : std::string();
  const bool prefight_console = Orca::PrefightConsoleOn();
  gameplay = Orca::AppendHoldKeyParts(std::move(gameplay), hold_on, hold_tag, prefight_console);
  // The menu load wait (2026-12-26) decides the frame a fight is entered at. With gameplay rollback
  // this part is always there, on or off: builds without the wait never share a room with this one.
  gameplay = Orca::AppendMenuIoKeyPart(std::move(gameplay), Orca::GameplayRollback(),
                                       Orca::MenuIoWaitOn());
  // The frames a picked stage is held and the shared random numbers (2026-12-26): always there too.
  gameplay = Orca::AppendStagePickKeyParts(std::move(gameplay), Orca::GameplayRollback(),
                                           Orca::StagePickHoldFrames(), Orca::FightReseedOn());
  return gameplay + fmt::format(
      "thread={}|fma={}|rtc={}:{}|si={},{},{},{}|efb={}|xfb={}|access={}|bbox={}|save={:016x}|test={}"
      "|sdcard={}:{}",
      Config::Get(Config::MAIN_CPU_THREAD), Config::Get(Config::SESSION_USE_FMA),
      Config::Get(Config::MAIN_CUSTOM_RTC_ENABLE), Config::Get(Config::MAIN_CUSTOM_RTC_VALUE),
      static_cast<int>(Config::Get(Config::GetInfoForSIDevice(0))),
      static_cast<int>(Config::Get(Config::GetInfoForSIDevice(1))),
      static_cast<int>(Config::Get(Config::GetInfoForSIDevice(2))),
      static_cast<int>(Config::Get(Config::GetInfoForSIDevice(3))),
      Config::Get(Config::GFX_HACK_SKIP_EFB_COPY_TO_RAM),
      Config::Get(Config::GFX_HACK_SKIP_XFB_COPY_TO_RAM),
      Config::Get(Config::GFX_HACK_EFB_ACCESS_ENABLE), Config::Get(Config::GFX_HACK_BBOX_ENABLE),
      GetSeedSaveHash(), TestOverridesActive(), Config::Get(Config::MAIN_WII_SD_CARD),
      Config::Get(Config::MAIN_ALLOW_SD_WRITES));
}

std::string ModKeyParts(const Profile& profile)
{
  const Mod::ModInfo& mod = *profile.mod;
  const std::string disc = Env("ORCA_DISC_SHA1");
  std::string parts = fmt::format("orca2|{}|{}|api={}|tree={}|sd={}|disc={}|sys=",
                                  Common::GetScmRevGitStr(), Common::GetScmDescStr(),
                                  Mod::ENGINE_API, mod.tree.hash,
                                  mod.sd_image_hash.empty() ? "-" : mod.sd_image_hash,
                                  disc.empty() ? "-" : disc);
  std::vector<std::pair<std::string, u16>> ini_games{{profile.game_id, profile.revision}};
  if (profile.IsLauncher())
  {
    const SConfig& running = SConfig::GetInstance();
    ini_games = {{profile.boot_game_id, 0},
                 {profile.disc, profile.revision},
                 {running.GetGameID(), running.GetRevision()}};
  }
  for (const auto& [ini_game, ini_revision] : ini_games)
  {
    for (const std::string& name : ConfigLoaders::GetGameIniFilenames(ini_game, ini_revision))
    {
      std::string contents;
      if (File::ReadFileToString(File::GetSysDirectory() + GAMESETTINGS_DIR DIR_SEP + name,
                                 contents))
      {
        parts += fmt::format("{:016x},", XXH3_64bits(contents.data(), contents.size()));
      }
      else
      {
        parts += "-,";
      }
    }
  }
  parts += '|';
  for (const auto& [location, value] : profile.forced)
    parts += fmt::format("{}.{}.{}={}|", static_cast<int>(location.system), location.section,
                         location.key, value);
  parts += UniversalKeyParts();
  parts += RunningUxKeyPart();
  parts += fmt::format("|hostport={}", HostPort());
  parts += Env("ORCA_VI_BOUNDARY") == "0" ? "|boundary=loop" : "|boundary=refresh";
  parts += fmt::format("|padsample={}", PadSampleAfterPollUs());
  parts += Env("ORCA_TEST_NO_PAD_ANCHOR") == "1" ? "|pads=pass" : "|pads=anchor";
  parts += Env("ORCA_STAGE_DISC") == "fast" ? "|stagedisc=fast" : "|stagedisc=real";
  return parts;
}
}

std::string UxKeyPart(int engine, int game)
{
  return game > 0 ? fmt::format("|ux={}.{}", engine, game) : fmt::format("|ux={}", engine);
}

std::string CompatibilityKeyParts()
{
  if (const Profile* profile = ActiveProfile(); profile && profile->mod)
    return ModKeyParts(*profile);
  std::string parts =
      fmt::format("orca|{}|{}|", Common::GetScmRevGitStr(), Common::GetScmDescStr());
  if (const Profile* profile = ActiveProfile())
  {
    parts += fmt::format("{}|{}|", profile->game_id, profile->revision);
    const std::string sys = File::GetSysDirectory() + "Subspace/";
    std::vector<std::string> files{sys + profile->game_id + ".ini",
                                   sys + profile->game_id + ".patches"};
    std::vector<std::pair<std::string, u16>> ini_games{{profile->game_id, profile->revision}};
    if (profile->IsLauncher())
    {
      const SConfig& running = SConfig::GetInstance();
      ini_games = {{profile->boot_game_id, 0},
                   {profile->disc, profile->revision},
                   {running.GetGameID(), running.GetRevision()}};
    }
    for (const auto& [ini_game, ini_revision] : ini_games)
    {
      for (const std::string& name : ConfigLoaders::GetGameIniFilenames(ini_game, ini_revision))
      {
        files.push_back(File::GetSysDirectory() + GAMESETTINGS_DIR DIR_SEP + name);
        files.push_back(File::GetUserPath(D_GAMESETTINGS_IDX) + name);
      }
    }
    if (profile->IsLauncher())
    {
      parts += fmt::format("launcher={}|disc={}|sd={}|", profile->launcher_hash, profile->disc,
                           profile->sd_image_hash);
    }
    for (const std::string& path : files)
    {
      std::string contents;
      if (File::ReadFileToString(path, contents))
        parts += fmt::format("{:016x}|", XXH3_64bits(contents.data(), contents.size()));
      else
        parts += "-|";
    }
    for (const auto& [location, value] : profile->forced)
      parts += fmt::format("{}.{}.{}={}|", static_cast<int>(location.system), location.section,
                           location.key, value);
  }
  parts += UniversalKeyParts();
  parts += "|disc=" + Env("ORCA_DISC_SHA1");
  parts += RunningUxKeyPart();
  parts += fmt::format("|hostport={}", HostPort());
  parts += Env("ORCA_VI_BOUNDARY") == "0" ? "|boundary=loop" : "|boundary=refresh";
  parts += fmt::format("|padsample={}", PadSampleAfterPollUs());
  parts += Env("ORCA_TEST_NO_PAD_ANCHOR") == "1" ? "|pads=pass" : "|pads=anchor";
  parts += Env("ORCA_STAGE_DISC") == "fast" ? "|stagedisc=fast" : "|stagedisc=real";
  return parts;
}

std::string CompatibilityKey()
{
  const std::string parts = CompatibilityKeyParts();
  const std::string key = fmt::format("orca2:{:016x}", XXH3_64bits(parts.data(), parts.size()));
  {
    static std::mutex logged_mutex;
    static std::string logged;
    std::lock_guard lock(logged_mutex);
    if (parts != logged)
    {
      logged = parts;
      NOTICE_LOG_FMT(NETPLAY, "Orca: compatibility {} from {}", key, parts);
    }
  }
  return key;
}

namespace
{
void StartLocked(Net::RoomOptions options)
{
  if (WatchingFeedSocket())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Orca: room refused: this process watches a room's feed socket "
                             "(ORCA_REPLAY_PLAY) and never joins a room as a player");
    return;
  }
  if (Mod::LocalPackRequested())
  {
    NOTICE_LOG_FMT(NETPLAY, "Orca: local packs are offline only; room refused");
    Status::Line("orca pack refused online (local packs are offline only)");
    return;
  }
  if (Rollback::ReplayStream::ProductMode())
    return;
  options.compatibility = CompatibilityKey();
  if (const Profile* profile = ActiveProfile())
  {
    std::string game = profile->game_id;
    Common::ToLower(&game);
    options.mode = "orca-" + game;
  }
  if (std::string name = Env("ORCA_NAME"); !name.empty())
  {
    // 24 characters of up to 4 bytes; never cut inside of one.
    constexpr size_t MOST_BYTES = 96;
    if (name.size() > MOST_BYTES)
    {
      size_t end = MOST_BYTES;
      while (end > 0 && (static_cast<u8>(name[end]) & 0xC0) == 0x80)
        --end;
      name.resize(end);
    }
    options.player_name = std::move(name);
  }
  if (options.joining || options.join_if_taken)
  {
    options.controls = Events::OwnControls();
    options.queue = Events::OwnQueue();
  }
  NOTICE_LOG_FMT(NETPLAY, "Orca: joining an online room ({}), compatibility {}",
                 options.joining ? "to join a friend's game" : "as the host",
                 options.compatibility);
  s_room = std::make_shared<Net::RelayRoom>(std::move(options));
}
}

void Start()
{
  if (!BootAudit::WaitForOnline(BootAudit::SessionAudit()))
    return;
  std::lock_guard lock(s_mutex);
  if (s_room)
    return;
  Net::RoomOptions options;
  options.room_code = Env("ORCA_ROOM");
  options.joining = Env("ORCA_JOIN") == "1";
  StartLocked(std::move(options));
}

void StartRoom(const std::string& code, bool joining, bool friends_room, bool join_if_taken)
{
  if (!BootAudit::WaitForOnline(BootAudit::SessionAudit()))
    return;
  std::lock_guard lock(s_mutex);
  if (s_room)
    return;
  Net::RoomOptions options;
  options.room_code = code;
  options.joining = joining;
  options.friends_room = friends_room;
  options.join_if_taken = join_if_taken;
  options.ask_app_for_room = false;
  StartLocked(std::move(options));
}

std::vector<u8> HelloControls()
{
  const auto room = Room();
  return room ? room->HelloControls() : std::vector<u8>{};
}

std::vector<u8> HelloQueue()
{
  const auto room = Room();
  return room ? room->HelloQueue() : std::vector<u8>{};
}

std::string SeatName(int seat)
{
  const auto room = Room();
  return room ? room->SeatName(seat) : "";
}

std::string Code()
{
  const auto room = Room();
  return room ? room->Code() : "";
}

namespace
{
std::mutex s_request_mutex;
std::optional<std::string> s_join_request;
std::optional<std::string> s_host_request;
bool s_leave_request = false;
std::optional<int> s_chosen_delay;
bool s_chosen_delay_automatic = false;
std::atomic<bool> s_direct_wanted{true};
std::atomic<RecordChoice> s_record_choice{RecordChoice::Auto};
}

void RequestJoin(const std::string& code)
{
  std::lock_guard lock(s_request_mutex);
  s_join_request = code;
}

std::optional<std::string> TakeJoinRequest()
{
  std::lock_guard lock(s_request_mutex);
  return std::exchange(s_join_request, std::nullopt);
}

void RequestHost(const std::string& code)
{
  std::lock_guard lock(s_request_mutex);
  s_host_request = code;
}

std::optional<std::string> TakeHostRequest()
{
  std::lock_guard lock(s_request_mutex);
  return std::exchange(s_host_request, std::nullopt);
}

std::string RoomQueue()
{
  const auto room = Room();
  return room ? room->PlayQueue() : "private";
}

bool RoomQueueKnown()
{
  const auto room = Room();
  return room && room->QueueKnown();
}

bool RoomDoubles()
{
  const auto room = Room();
  return room && room->Doubles();
}

std::map<int, int> RoomTeams()
{
  const auto room = Room();
  return room ? room->Teams() : std::map<int, int>{};
}

bool MatchLive()
{
  const auto room = Room();
  return room && room->MatchLive();
}

bool SetOver()
{
  const auto room = Room();
  return room && room->GetState() != Net::RoomState::Ended && room->SetOver();
}

void SetOpponentPlugged(bool plugged)
{
  if (const auto room = Room())
    room->SetOpponentPlugged(plugged);
}

void ReportGame(const Net::GameReport& report)
{
  if (const auto room = Room())
    room->ReportGame(report);
}

void ReportGameStart(int start)
{
  if (const auto room = Room())
    room->ReportGameStart(start);
}

void ReportSetEnd(int start, int set_done, int set_winner_seat)
{
  if (const auto room = Room())
    room->ReportSetEnd(start, set_done, set_winner_seat);
}

int KnownSetGames()
{
  const auto room = Room();
  return room ? room->KnownSetGames() : 0;
}

void ReportPeerFault()
{
  if (const auto room = Room())
    room->ReportFault();
}

void KeepAlive()
{
  if (const auto room = Room())
    room->KeepAlive();
}

void SendReplayStream(const std::vector<u8>& bytes)
{
  if (const auto room = Room())
    room->SendReplayStream(bytes);
}

bool SendFeedBlock(const std::vector<u8>& block)
{
  const auto room = Room();
  return room && room->SendFeedBlock(block);
}

bool FeedAccept()
{
  const auto room = Room();
  return room && room->FeedAccept();
}

bool FeedV2()
{
  const auto room = Room();
  return room && room->FeedV2();
}

void FeedOpen(const std::string& u, int n, const std::string& key, const std::vector<u8>& head)
{
  if (const auto room = Room())
    room->FeedOpen(u, n, key, head);
}

void FeedClosed(const std::string& u, int n)
{
  if (const auto room = Room())
    room->FeedClosed(u, n);
}

void SendReplayPacked(const std::vector<std::vector<u8>>& pieces, int frames, u64 generation)
{
  if (const auto room = Room(); room && room->Generation() == generation)
    room->SendReplayPacked(pieces, frames);
}

u64 RoomGeneration()
{
  const auto room = Room();
  return room ? room->Generation() : 0;
}

void ReportDesync()
{
  if (const auto room = Room())
    room->ReportDesync();
}

void ReportStall()
{
  if (const auto room = Room(); room && room->Queue() == "ranked" && room->MatchLive())
    room->ReportStall();
}

void RequestLeave()
{
  std::lock_guard lock(s_request_mutex);
  s_leave_request = true;
}

bool TakeLeaveRequest()
{
  std::lock_guard lock(s_request_mutex);
  return std::exchange(s_leave_request, false);
}

void SetDirectWanted(bool on)
{
  s_direct_wanted = on;
}

bool DirectWanted()
{
  return s_direct_wanted;
}

void SetRecordChoice(RecordChoice choice)
{
  s_record_choice = choice;
}

bool RecordWanted()
{
  if (LocalRoom())
    return Seat() == 0;
  const RecordChoice choice = s_record_choice;
  if (choice == RecordChoice::Off || !Status::Cap(Status::RECORD_CAP))
    return false;
  const auto room = Room();
  if (!room)
    return false;
  return choice == RecordChoice::On || room->Queue() == "ranked";
}

void SetChosenDelay(std::optional<int> frames, bool automatic)
{
  std::lock_guard lock(s_request_mutex);
  s_chosen_delay = frames;
  s_chosen_delay_automatic = frames && automatic;
}

std::optional<int> ChosenDelay()
{
  std::lock_guard lock(s_request_mutex);
  return s_chosen_delay;
}

bool ChosenDelayIsAutomatic()
{
  std::lock_guard lock(s_request_mutex);
  return s_chosen_delay_automatic;
}

namespace
{
std::mutex s_delay_request_mutex;
std::optional<DelayRequest> s_delay_request;
std::optional<int> s_volume_request;
std::optional<int> s_rollback_request;
bool s_rollback_request_chosen = false;
std::optional<AutoDelayRequest> s_auto_delay_request;
std::atomic<int> s_ping_display{0};
std::atomic<int> s_hud_names{-1};
std::atomic<bool> s_corner_sprite{true};
std::atomic<bool> s_corner_fps{true};
std::atomic<bool> s_corner_ping{true};
std::atomic<bool> s_stall_raise{true};
std::atomic<int> s_start_ping{-1};
std::atomic<bool> s_frame_ms{false};
std::atomic<int> s_show_hitboxes{-1};
std::atomic<int> s_show_hurtboxes{-1};
std::atomic<int> s_show_ecb{-1};
std::atomic<int> s_show_hitbox_angles{-1};
std::atomic<int> s_hitbox_opacity{-1};
std::atomic<int> s_hurtbox_opacity{-1};
std::atomic<int> s_ecb_opacity{-1};

// "chat-typing": a chat box of the launcher has the keyboard, and when it last lost it.
std::atomic<bool> s_typing{false};
std::atomic<s64> s_typing_until_ns{std::numeric_limits<s64>::min()};

s64 SteadyNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

void SetTyping(bool on, const char* why)
{
  if (s_typing.load() == on)
    return;
  // The time first: a reader who sees "off" finds when.
  if (!on)
    s_typing_until_ns.store(SteadyNs());
  s_typing.store(on);
  NOTICE_LOG_FMT(NETPLAY, "Chat: the launcher's chat box {} the keyboard ({})",
                 on ? "has" : "no longer has", why);
}

// "chat <c> <base64 of the UTF-8 text>". The words are never logged.
void TakeChatLine(std::istringstream& in)
{
  int counter = -1;
  std::string packed;
  if (!(in >> counter) || counter < 0)
  {
    NOTICE_LOG_FMT(NETPLAY, "Chat: a line from the launcher without a counter was ignored");
    return;
  }
  in >> packed;
  std::string why;
  std::string text;
  if (packed.size() < 4 || packed.size() % 4 != 0)
  {
    why = "not-text";
  }
  else
  {
    const std::size_t pad = packed.ends_with("==") ? 2 : packed.ends_with("=") ? 1 : 0;
    const auto bytes = Net::DecodeInlineKeyframe(packed, packed.size() / 4 * 3 - pad);
    if (bytes)
      text.assign(bytes->begin(), bytes->end());
    else
      why = "not-text";
  }
  NOTICE_LOG_FMT(NETPLAY, "Chat: line {} from the launcher: {} byte(s) of text{}", counter,
                 text.size(), why.empty() ? "" : ", not valid base64");
  if (why.empty())
  {
    // With Friends rooms have their own chat in the launcher.
    const auto room = LocalRoom() ? nullptr : Room();
    why = room ? room->QueueChat(counter, text) : "no-room";
  }
  if (why.empty())
    return;
  NOTICE_LOG_FMT(NETPLAY, "Chat: line {} from the launcher refused: {}", counter, why);
  Status::Ui("chat-sent", picojson::value(picojson::object{
                              {"c", picojson::value(static_cast<double>(counter))},
                              {"ok", picojson::value(false)},
                              {"why", picojson::value(why)}}).serialize());
}

void TakeLobbyLine(const std::string& line)
{
  std::istringstream in(line);
  std::string cmd;
  if (in >> cmd && cmd == "ping")
  {
    int on = -1;
    if (in >> on && on >= 0 && on <= 2)
      s_ping_display.store(on, std::memory_order_relaxed);
    return;
  }
  if (cmd == "chat")
  {
    TakeChatLine(in);
    return;
  }
  if (cmd == "chat-typing")
  {
    int on = -1;
    if (in >> on && (on == 0 || on == 1))
      SetTyping(on == 1, "said by the launcher");
    return;
  }
  if (cmd == "cornersprite" || cmd == "cornerfps" || cmd == "framems" || cmd == "cornerping" ||
      cmd == "stallraise")
  {
    std::atomic<bool>& flag = cmd == "cornersprite" ? s_corner_sprite :
                              cmd == "cornerfps"    ? s_corner_fps :
                              cmd == "framems"      ? s_frame_ms :
                              cmd == "stallraise"   ? s_stall_raise :
                                                      s_corner_ping;
    int on = -1;
    if (in >> on && (on == 0 || on == 1))
      flag.store(on == 1, std::memory_order_relaxed);
    return;
  }
  if (cmd == "leavechat")
  {
    int on = -1;
    if (in >> on && (on == 0 || on == 1))
      Orca::UX::SetEnd::SetLeaveInChat(on == 1);
    return;
  }
  if (cmd == "registered")
  {
    // "registered 1|0|-": whether this player's name has a password (the launcher knows; "-":
    // it does not). Only the register line of the end-of-set panel reads it: drawing.
    std::string word;
    if (in >> word && (word == "1" || word == "0" || word == "-"))
    {
      Orca::UX::SetEnd::SetRegistered(word == "-" ? std::nullopt :
                                                    std::optional<bool>(word == "1"));
    }
    return;
  }
  if (cmd == "hitboxes" || cmd == "hurtboxes" || cmd == "ecb" || cmd == "angles")
  {
    std::atomic<int>& flag = cmd == "hitboxes"  ? s_show_hitboxes :
                             cmd == "hurtboxes" ? s_show_hurtboxes :
                             cmd == "angles"    ? s_show_hitbox_angles :
                                                  s_show_ecb;
    int on = -1;
    if (in >> on && (on == 0 || on == 1) && flag.exchange(on, std::memory_order_relaxed) != on)
      NOTICE_LOG_FMT(NETPLAY, "Training: the launcher set {} to {}", cmd, on);
    return;
  }
  if (cmd == "hitboxopacity" || cmd == "hurtboxopacity" || cmd == "ecbopacity")
  {
    std::atomic<int>& level = cmd == "hitboxopacity"  ? s_hitbox_opacity :
                              cmd == "hurtboxopacity" ? s_hurtbox_opacity :
                                                        s_ecb_opacity;
    int percent = -1;
    if (in >> percent && percent >= 0 && percent <= 100)
      level.store(percent, std::memory_order_relaxed);
    return;
  }
  if (cmd == "startping")
  {
    int ms = -1;
    if (in >> ms && ms > 0 && ms < 5000)
      s_start_ping.store(ms, std::memory_order_relaxed);
    return;
  }
  if (cmd == "names")
  {
    int mode = -1;
    if (in >> mode && mode >= 0 && mode <= 4)
      s_hud_names.store(mode, std::memory_order_relaxed);
    return;
  }
  if (cmd == "music" || cmd == "voices")
  {
    std::string value;
    if (in >> value && (value == "on" || value == "off"))
    {
      if (cmd == "music")
        Orca::Music::SetOn(value == "on");
      else
        Orca::Voices::SetOn(value == "on");
    }
    return;
  }
  if (cmd == "volume")
  {
    int volume = -1;
    if (in >> volume && volume >= 0 && volume <= 100)
    {
      std::lock_guard lock(s_delay_request_mutex);
      s_volume_request = volume;
    }
    return;
  }
  if (cmd == "autodelay")
  {
    int floor = 0;
    if (in >> floor && floor >= 1 && floor <= Net::Config{}.max_delay)
    {
      int reduction = 3;
      if (!(in >> reduction) || reduction < 2 || reduction > 4)
        reduction = 3;
      std::lock_guard lock(s_delay_request_mutex);
      s_auto_delay_request = AutoDelayRequest{floor, reduction};
    }
    return;
  }
  if (cmd == "rollback")
  {
    int frames = 0;
    if (in >> frames && frames >= 1 && frames <= 10)
    {
      std::string tag;
      const bool chosen = (in >> tag) && tag == "chosen";
      std::lock_guard lock(s_delay_request_mutex);
      s_rollback_request = frames;
      s_rollback_request_chosen = chosen;
    }
    return;
  }
  DelayRequest request;
  if (cmd != "delay" || !(in >> request.frames) || request.frames < 1 ||
      request.frames > Net::Config{}.max_delay)
  {
    return;
  }
  int at = -1;
  if (in >> at && at >= 0)
    request.at = at;
  std::lock_guard lock(s_delay_request_mutex);
  s_delay_request = request;
}

void StartLobbyReader()
{
  if (Orca::GetEnv("ORCA_SUBSPACE_COMMANDS") != "1")
    return;
  std::thread([] {
    std::string pending;
    char buffer[4096];
    while (true)
    {
#ifdef _WIN32
      const int got = _read(0, buffer, sizeof(buffer));
#else
      const ssize_t got = read(STDIN_FILENO, buffer, sizeof(buffer));
#endif
      if (got <= 0)
      {
        SetTyping(false, "the launcher's line is closed");
        return;
      }
      pending.append(buffer, static_cast<size_t>(got));
      size_t end;
      while ((end = pending.find('\n')) != std::string::npos)
      {
        std::string line = pending.substr(0, end);
        pending.erase(0, end + 1);
        if (!line.empty() && line.back() == '\r')
          line.pop_back();
        TakeLobbyLine(line);
      }
      if (pending.size() > 4096)
        pending.clear();
    }
  }).detach();
}

void EnsureLobbyReader()
{
  static std::once_flag started;
  std::call_once(started, StartLobbyReader);
}
}

void StartLauncherReader()
{
  EnsureLobbyReader();
}

void TestLauncherLine(const std::string& line)
{
  TakeLobbyLine(line);
}

bool LauncherTyping(std::chrono::milliseconds within)
{
  if (s_typing.load())
    return true;
  const s64 until = s_typing_until_ns.load();
  return until != std::numeric_limits<s64>::min() &&
         SteadyNs() - until <= std::chrono::duration_cast<std::chrono::nanoseconds>(within).count();
}

void TestChatFrame(int frame)
{
  struct Plan
  {
    int at = -1, count = 0, every = 2;
  };
  static const Plan s_plan = [] {
    Plan plan;
    const std::string value = Env("ORCA_TEST_CHAT_AT");
    if (value.empty() || UX::ReleaseBuild())
      return plan;
    int every = 2;
    const int read = std::sscanf(value.c_str(), "%d:%d:%d", &plan.at, &plan.count, &every);
    if (read < 2 || plan.at < 0 || plan.count <= 0 || every <= 0)
      plan = Plan{};
    else
      plan.every = every;
    NOTICE_LOG_FMT(NETPLAY, "Chat: TEST switch ORCA_TEST_CHAT_AT='{}': {}", value,
                   plan.at < 0 ? std::string("not understood, ignored") :
                                 fmt::format("{} line(s) from match frame {}, one every {} frame(s)",
                                             plan.count, plan.at, plan.every));
    return plan;
  }();
  static int s_sent = 0, s_last = -1, s_refused = 0;
  if (s_plan.at < 0 || s_sent >= s_plan.count || frame < s_plan.at)
    return;
  if (s_last >= 0 && frame >= s_last && frame - s_last < s_plan.every)
    return;
  const auto room = LocalRoom() ? nullptr : Room();
  if (!room)
    return;
  s_last = frame;
  // `chattestword` is what a test looks for in the logs, where it must never be.
  const std::string why =
      room->QueueChat(0, fmt::format("chattestword line {} of {}", s_sent + 1, s_plan.count), true);
  if (why.empty())
    ++s_sent;
  else if (++s_refused <= 5)
    NOTICE_LOG_FMT(NETPLAY, "Chat: TEST line {} at frame {} not taken: {}", s_sent + 1, frame, why);
}

std::optional<DelayRequest> TakeDelayRequest()
{
  EnsureLobbyReader();
  std::lock_guard lock(s_delay_request_mutex);
  return std::exchange(s_delay_request, std::nullopt);
}

std::optional<AutoDelayRequest> TakeAutoDelayRequest()
{
  EnsureLobbyReader();
  std::lock_guard lock(s_delay_request_mutex);
  return std::exchange(s_auto_delay_request, std::nullopt);
}

std::optional<int> TakeStartPing()
{
  EnsureLobbyReader();
  static bool s_env_read = false;
  if (!s_env_read)
  {
    s_env_read = true;
    if (const char* env = std::getenv("ORCA_START_PING"); env && *env)
    {
      const int ms = std::atoi(env);
      // A value the launcher already sent on stdin is newer than the environment's.
      int none = -1;
      if (ms > 0 && ms < 5000)
        s_start_ping.compare_exchange_strong(none, ms, std::memory_order_relaxed);
    }
  }
  const int ms = s_start_ping.exchange(-1, std::memory_order_relaxed);
  return ms > 0 ? std::optional<int>(ms) : std::nullopt;
}

int TournamentBestOf()
{
  static const int best_of = [] {
    const char* env = std::getenv("ORCA_TOURNAMENT");
    const std::string value = env ? env : "";
    return value == "3" ? 3 : value == "5" ? 5 : 0;
  }();
  return best_of;
}

bool Watching()
{
  static const bool watching = [] {
    const char* env = std::getenv("ORCA_REPLAY_SOURCE");
    const std::string value = env ? env : "";
    return value.starts_with("ws://") || value.starts_with("wss://");
  }();
  return watching;
}

std::optional<int> TakeRollbackRequest()
{
  EnsureLobbyReader();
  std::lock_guard lock(s_delay_request_mutex);
  return std::exchange(s_rollback_request, std::nullopt);
}

bool RollbackRequestChosen()
{
  std::lock_guard lock(s_delay_request_mutex);
  return s_rollback_request_chosen;
}

std::optional<int> TakeVolumeRequest()
{
  EnsureLobbyReader();
  std::lock_guard lock(s_delay_request_mutex);
  return std::exchange(s_volume_request, std::nullopt);
}

bool ShowPing()
{
  EnsureLobbyReader();
  return s_ping_display.load(std::memory_order_relaxed) == 1;
}

bool HidePing()
{
  EnsureLobbyReader();
  return s_ping_display.load(std::memory_order_relaxed) == 2;
}

bool ShowCornerSprite()
{
  EnsureLobbyReader();
  return s_corner_sprite.load(std::memory_order_relaxed);
}

bool ShowCornerFps()
{
  EnsureLobbyReader();
  return s_corner_fps.load(std::memory_order_relaxed);
}

bool ShowCornerPing()
{
  EnsureLobbyReader();
  return s_corner_ping.load(std::memory_order_relaxed);
}

bool StallRaise()
{
  return false;
}

bool ShowFrameMs()
{
  EnsureLobbyReader();
  return s_frame_ms.load(std::memory_order_relaxed);
}

namespace
{
constexpr int DEFAULT_SHAPE_OPACITY = 40;

int LaunchPercent(const char* name)
{
  const std::string value = Orca::GetEnv(name);
  const int percent = value.empty() ? -1 : std::atoi(value.c_str());
  return percent >= 0 && percent <= 100 ? percent : DEFAULT_SHAPE_OPACITY;
}

bool TrainingFlag(const std::atomic<int>& lobby, bool launch, const Config::Info<bool>& setting)
{
  if (!SessionActive())
    return Config::Get(setting);
  EnsureLobbyReader();
  const int on = lobby.load(std::memory_order_relaxed);
  return on >= 0 ? on == 1 : launch;
}

int TrainingPercent(const std::atomic<int>& lobby, int launch, const Config::Info<int>& setting)
{
  if (!SessionActive())
    return std::clamp(Config::Get(setting), 0, 100);
  EnsureLobbyReader();
  const int percent = lobby.load(std::memory_order_relaxed);
  return percent >= 0 ? percent : launch;
}
}

bool ShowHitboxes()
{
  static const bool s_launch = Orca::GetEnv("ORCA_SUBSPACE_HITBOXES") == "1";
  return TrainingFlag(s_show_hitboxes, s_launch, Config::NETPLAY_SUBSPACE_SHOW_HITBOXES);
}

bool ShowHurtboxes()
{
  static const bool s_launch = Orca::GetEnv("ORCA_SUBSPACE_HURTBOXES") == "1";
  return TrainingFlag(s_show_hurtboxes, s_launch, Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES);
}

bool ShowEcb()
{
  static const bool s_launch = Orca::GetEnv("ORCA_SUBSPACE_ECB") == "1";
  return TrainingFlag(s_show_ecb, s_launch, Config::NETPLAY_SUBSPACE_SHOW_ECB);
}

bool ShowHitboxAngles()
{
  static const bool s_launch = Orca::GetEnv("ORCA_SUBSPACE_HITBOX_ANGLES") == "1";
  return TrainingFlag(s_show_hitbox_angles, s_launch,
                      Config::NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES);
}

std::optional<bool> ToggleTrainingShape(std::string_view name)
{
  std::atomic<int>* const flag = name == "hitboxes"  ? &s_show_hitboxes :
                                 name == "hurtboxes" ? &s_show_hurtboxes :
                                 name == "ecb"       ? &s_show_ecb :
                                 name == "angles"    ? &s_show_hitbox_angles :
                                                       nullptr;
  if (!flag)
    return std::nullopt;
  const bool was = name == "hitboxes"  ? ShowHitboxes() :
                   name == "hurtboxes" ? ShowHurtboxes() :
                   name == "angles"    ? ShowHitboxAngles() :
                                         ShowEcb();
  flag->store(was ? 0 : 1, std::memory_order_relaxed);
  return !was;
}

void SetTrainingShape(std::string_view name, bool on)
{
  std::atomic<int>* const flag = name == "hitboxes"  ? &s_show_hitboxes :
                                 name == "hurtboxes" ? &s_show_hurtboxes :
                                 name == "ecb"       ? &s_show_ecb :
                                 name == "angles"    ? &s_show_hitbox_angles :
                                                       nullptr;
  if (flag)
    flag->store(on ? 1 : 0, std::memory_order_relaxed);
}

bool SaveTrainingLine(std::string_view line)
{
  constexpr std::string_view PREFIX = "orca training ";
  if (!line.starts_with(PREFIX))
    return false;
  line.remove_prefix(PREFIX.size());
  const size_t space = line.find(' ');
  if (space == std::string_view::npos)
    return true;
  const std::string_view name = line.substr(0, space);
  const std::string_view value = line.substr(space + 1);
  if (value != "0" && value != "1")
    return true;
  const Config::Info<bool>* const setting =
      name == "hitboxes"  ? &Config::NETPLAY_SUBSPACE_SHOW_HITBOXES :
      name == "hurtboxes" ? &Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES :
      name == "ecb"       ? &Config::NETPLAY_SUBSPACE_SHOW_ECB :
      name == "angles"    ? &Config::NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES :
                            nullptr;
  if (setting)
    Config::SetBaseOrCurrent(*setting, value == "1");
  return true;
}

int HitboxOpacity()
{
  static const int s_launch = LaunchPercent("ORCA_SUBSPACE_HITBOX_OPACITY");
  return TrainingPercent(s_hitbox_opacity, s_launch, Config::NETPLAY_SUBSPACE_HITBOX_OPACITY);
}

int HurtboxOpacity()
{
  static const int s_launch = LaunchPercent("ORCA_SUBSPACE_HURTBOX_OPACITY");
  return TrainingPercent(s_hurtbox_opacity, s_launch, Config::NETPLAY_SUBSPACE_HURTBOX_OPACITY);
}

int EcbOpacity()
{
  static const int s_launch = LaunchPercent("ORCA_SUBSPACE_ECB_OPACITY");
  return TrainingPercent(s_ecb_opacity, s_launch, Config::NETPLAY_SUBSPACE_ECB_OPACITY);
}

int HudNames()
{
  EnsureLobbyReader();
  if (const int mode = s_hud_names.load(std::memory_order_relaxed); mode >= 0)
    return mode;
  const std::string launch = Orca::GetEnv("ORCA_SUBSPACE_HUD_NAMES");
  return launch == "0" ? 0 : launch == "1" ? 1 : launch == "2" ? 2 : launch == "4" ? 4 : 3;
}

bool ToggleHudNames()
{
  constexpr int HIDDEN = 4;
  constexpr int USUAL = 3;
  static std::atomic<int> s_shown_mode{USUAL};
  const int now = HudNames();
  if (now != HIDDEN)
  {
    s_shown_mode.store(now, std::memory_order_relaxed);
    s_hud_names.store(HIDDEN, std::memory_order_relaxed);
    return false;
  }
  s_hud_names.store(s_shown_mode.load(std::memory_order_relaxed), std::memory_order_relaxed);
  return true;
}

void SetHudNamesShown(bool shown)
{
  constexpr int HIDDEN = 4;
  if ((HudNames() != HIDDEN) != shown)
    ToggleHudNames();
}

std::optional<bool> Joining()
{
  const auto room = Room();
  return room ? room->Joining() : std::nullopt;
}

Net::Transport* Transport()
{
  const auto room = Room();
  return room.get();
}

int Seat()
{
  const auto room = Room();
  return room ? room->Seat() : -1;
}

int HostPort()
{
  static const int port = [] {
    const std::string value = Env("ORCA_HOST_PORT");
    return value.size() == 1 && value[0] >= '0' && value[0] <= '3' ? value[0] - '0' : 0;
  }();
  return port;
}

int SeatPort(int seat)
{
  const int host = HostPort();
  if (seat == 0)
    return host;
  if (seat == host)
    return 0;
  return seat;
}

int PortSeat(int port)
{
  return SeatPort(port);
}

std::vector<int> CoSeats()
{
  const auto room = Room();
  return room ? room->CoSeats() : std::vector<int>{};
}

std::optional<std::vector<int>> CoSeatsForSolo()
{
  const auto room = Room();
  return room ? room->CoSeatsForSolo() : std::optional(std::vector<int>{});
}

int LocalIndex(int seat)
{
  const auto room = Room();
  if (!room || seat < 0)
    return -1;
  if (seat == room->Seat())
    return 0;
  const auto co_seats = room->CoSeats();
  const auto co = std::ranges::find(co_seats, seat);
  return co == co_seats.end() ? -1 : static_cast<int>(co - co_seats.begin()) + 1;
}

void SetSessionActive(bool active)
{
  if (const auto room = Room())
    room->SetSessionActive(active);
}

bool TryStartSession(const std::vector<int>& co_seats)
{
  const auto room = Room();
  return room ? room->TryStartSession(co_seats) : co_seats.empty();
}

std::vector<int> GroupOf(int seat)
{
  const auto room = Room();
  return room ? room->GroupOf(seat) : std::vector<int>{};
}

std::vector<Net::PeerEvent> TakePeerEvents()
{
  const auto room = Room();
  return room ? room->TakePeerEvents() : std::vector<Net::PeerEvent>{};
}

bool HostLeftPending()
{
  const auto room = Room();
  return room && room->HostLeftPending();
}

std::vector<int> LeftSeatsPending()
{
  const auto room = Room();
  return room ? room->LeftSeatsPending() : std::vector<int>{};
}

std::optional<std::chrono::steady_clock::time_point> HostAwayDeadline()
{
  const auto room = Room();
  return room ? room->HostAwayDeadline() : std::nullopt;
}

void RetryPeer(int seat)
{
  if (const auto room = Room())
    room->RetryPeer(seat);
}

bool HoldInputSilence(std::chrono::steady_clock::time_point since,
                       std::chrono::steady_clock::time_point now,
                       std::optional<std::vector<int>> missing)
{
  const auto room = Room();
  return room && room->HoldInputSilence(since, now, std::move(missing));
}

bool RoomRecovery()
{
  const auto room = Room();
  return room && room->RoomRecovery();
}

bool RoomRecovering(std::chrono::steady_clock::time_point now)
{
  const auto room = Room();
  return room && room->RoomRecovering(now);
}

bool RoomEnded()
{
  const auto room = Room();
  return !room || room->GetState() == Net::RoomState::Ended;
}

bool InRoom()
{
  const auto room = Room();
  return room && room->Connected();
}

bool FreshTicket(bool fresh, std::string* ticket, std::string* store_url, std::string* error)
{
  const auto room = Room();
  if (!room)
  {
    *error = "not in a room";
    return false;
  }
  return room->FreshTicket(fresh, ticket, store_url, error);
}

namespace
{
std::mutex s_held_mutex;
std::vector<HeldRoom> s_held_rooms;

// Keeps what `room` holds now (when it has a code and a ticket) and returns it.
HeldRoom RememberHeld(const std::shared_ptr<Net::RelayRoom>& room)
{
  HeldRoom held;
  if (!room)
    return held;
  held.code = room->Code();
  held.site = room->Site();
  held.match = room->MatchId();
  held.ticket = room->HeldTicket();
  held.live = true;
  if (held.code.empty() || held.ticket.empty())
    return held;
  std::lock_guard lock(s_held_mutex);
  std::erase_if(s_held_rooms, [&](const HeldRoom& h) { return h.code == held.code; });
  s_held_rooms.push_back(held);
  s_held_rooms.back().live = false;
  if (s_held_rooms.size() > 8)
    s_held_rooms.erase(s_held_rooms.begin());
  return held;
}
}

HeldRoom ReplayRoomHeld(const std::string& code)
{
  const HeldRoom now = RememberHeld(Room());
  if (now.live && !now.ticket.empty() && (code.empty() || now.code == code))
    return now;
  std::lock_guard lock(s_held_mutex);
  for (auto it = s_held_rooms.rbegin(); it != s_held_rooms.rend(); ++it)
  {
    if (code.empty() || it->code == code)
      return *it;
  }
  return code.empty() || now.code == code ? now : HeldRoom{};
}

std::string RoomMatchId()
{
  const auto room = Room();
  return room ? room->MatchId() : "";
}

std::string RoomSite()
{
  const auto room = Room();
  return room ? room->Site() : "";
}

std::string RoomReplayId()
{
  const auto room = Room();
  return room ? room->ReplayId() : "";
}

std::string RoomReplayLink()
{
  const auto room = Room();
  return room ? room->ReplayLink() : "";
}

std::string RoomReplayIdBefore()
{
  const auto room = Room();
  return room ? room->ReplayIdBefore() : "";
}

void DropPeer(int seat, const std::string& reason)
{
  if (const auto room = Room())
    room->DropPeer(seat, reason);
}

void HoldJoins(bool holding, bool fight)
{
  if (const auto room = Room())
    room->HoldJoins(holding, fight);
}

bool SendSync(const Net::SyncMessage& message)
{
  const auto room = Room();
  return room && room->SendSync(message);
}

std::vector<Net::SyncMessage> TakeSyncMessages()
{
  const auto room = Room();
  return room ? room->TakeSyncMessages() : std::vector<Net::SyncMessage>{};
}

bool IsDesync(const std::string& session_error)
{
  return session_error.starts_with("Desync") ||
         session_error.find("changed its input") != std::string::npos ||
         session_error.find("arrived after") != std::string::npos ||
         session_error.find("history changed") != std::string::npos ||
         session_error.starts_with("No local input");
}

bool IsRollbackFailure(const std::string& session_error)
{
  return session_error.starts_with("No snapshot to roll back") ||
         session_error.find("exceeds the limit") != std::string::npos;
}

void BroadcastNames(const std::vector<Net::KeyframeInfo::Name>& names, int version)
{
  if (const auto room = Room())
    room->BroadcastNames(names, version);
}

namespace
{
struct Teardowns
{
  std::mutex mutex;
  std::condition_variable done;
  int running = 0;
};
Teardowns& TheTeardowns()
{
  static Teardowns* const teardowns = new Teardowns;
  return *teardowns;
}
}

bool RoomsLeaving()
{
  Teardowns& teardowns = TheTeardowns();
  std::lock_guard lock(teardowns.mutex);
  return teardowns.running > 0;
}

void ShutdownInBackground()
{
  std::shared_ptr<Net::RelayRoom> room;
  {
    std::lock_guard lock(s_mutex);
    room = std::move(s_room);
  }
  if (!room)
    return;
  RememberHeld(room);
  Teardowns& teardowns = TheTeardowns();
  {
    std::lock_guard lock(teardowns.mutex);
    ++teardowns.running;
  }
  std::thread([leaving_room = std::move(room), &teardowns]() mutable {
    leaving_room->Leave();
    leaving_room.reset();
    std::lock_guard lock(teardowns.mutex);
    --teardowns.running;
    teardowns.done.notify_all();
  }).detach();
}

void OfferKeyframe(int seat, const Net::KeyframeInfo& info)
{
  if (const auto room = Room())
    room->OfferKeyframe(seat, info);
}

namespace
{
std::atomic<bool> s_prepare_join{false};
std::atomic<bool> s_let_in{false};
}

void PrepareJoin()
{
  s_prepare_join.store(true, std::memory_order_relaxed);
}

bool TakePrepareJoin()
{
  return s_prepare_join.exchange(false, std::memory_order_relaxed);
}

void LetIn()
{
  s_let_in.store(true, std::memory_order_relaxed);
}

bool TakeLetIn()
{
  return s_let_in.exchange(false, std::memory_order_relaxed);
}

bool DropInPending()
{
  {
    std::lock_guard lock(s_request_mutex);
    if ((s_join_request && Status::Cap("join")) || (s_leave_request && Status::Cap("leave")) ||
        (s_host_request && Status::Cap("host")))
    {
      return true;
    }
  }
  const auto room = Room();
  if (!room || room->GetState() == Net::RoomState::Ended)
    return false;
  return s_prepare_join.load(std::memory_order_relaxed) ||
         s_let_in.load(std::memory_order_relaxed) || room->ArrivalPending();
}

bool ArrivalPending()
{
  const auto room = Room();
  return room && room->GetState() != Net::RoomState::Ended && room->ArrivalPending();
}

int RoundTripMs(u32* sequence)
{
  const auto room = Room();
  return room ? room->RoundTripMs(sequence) : -1;
}

Net::DirectSummary Direct()
{
  const auto room = Room();
  return room ? room->Direct() : Net::DirectSummary{};
}

std::vector<int> RecentRoundTrips(u32* sequence)
{
  const auto room = Room();
  return room ? room->RecentRoundTrips(sequence) : std::vector<int>{};
}

namespace
{
std::string AppCode(std::string code)
{
  return code == "taken" ? "network" : code;
}
}

std::string RoomErrorCode()
{
  const auto room = Room();
  return room ? AppCode(room->ErrorCode()) : "";
}

bool RoomTaken()
{
  const auto room = Room();
  return room && room->ErrorCode() == "taken";
}

std::string StatusLine()
{
  const auto room = Room();
  return room ? room->Status() : "";
}

bool ReportSessionEnd(const std::string& session_error, bool from_peer)
{
  const auto room = Room();
  if (IsDesync(session_error))
  {
    if (room)
    {
      room->ReportDesync();
      room->SetLeaveReason("desync");
    }
    Status::Report("desync", "Your games went out of sync, so the match ended");
    return true;
  }
  if (IsRollbackFailure(session_error))
  {
    Status::Report(
        "network",
        fmt::format("Your game couldn't roll back ({}), so you left the match", session_error));
    return true;
  }
  if (room && room->GetState() == Net::RoomState::Ended)
  {
    if (room->ErrorCode() == "room-unstable")
    {
      if (room->Joining().value_or(false))
        Status::Report("network", room->Status());
      return true;
    }
    if (const std::string code = AppCode(room->ErrorCode()); !code.empty() && code != "match-over")
      Status::Report(code, room->Status());
    return true;
  }
  if (session_error.empty())
    return true;
  if (from_peer || session_error.find("sent an invalid packet") != std::string::npos)
  {
    if (room)
      room->ReportFault();
    Status::Report("network", session_error);
    return true;
  }
  Status::Error("internal", session_error);
  return false;
}

void SetLeaveReason(const std::string& reason)
{
  if (const auto room = Room())
    room->SetLeaveReason(reason);
}

void ReportPeerStalled(std::string_view sentence)
{
  if (const auto room = Room())
    room->SetLeaveReason("stalled");
  Status::Report("peer_left", sentence);
}

void TestDropRoom()
{
  if (const auto room = Room())
  {
    if (!room->RoomRecovery() && Env("ORCA_TEST_DROP_SILENT") == "1")
    {
      static std::vector<std::shared_ptr<Net::RelayRoom>> s_kept;
      s_kept.push_back(room);
    }
    room->TestDropConnection();
  }
}

void TestDirect(const std::string& command)
{
  if (const auto room = Room())
    room->TestDirect(command);
}

void Shutdown()
{
  std::shared_ptr<Net::RelayRoom> room;
  {
    std::lock_guard lock(s_mutex);
    room = std::move(s_room);
  }
  RememberHeld(room);
  if (room)
    room->Leave();
  Teardowns& teardowns = TheTeardowns();
  std::unique_lock lock(teardowns.mutex);
  if (!teardowns.done.wait_for(lock, TEARDOWN_WAIT, [&] { return teardowns.running == 0; }))
    NOTICE_LOG_FMT(NETPLAY, "Orca: {} room(s) still leaving at shutdown", teardowns.running);
}
}
