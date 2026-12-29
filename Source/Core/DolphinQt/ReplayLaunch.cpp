// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ReplayLaunch.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <map>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/UX/Probe.h"
#include "DolphinQt/Chat/EngineLines.h"
#include "DolphinQt/NetPlay/FolderUse.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "UICommon/GameFile.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#ifdef __linux__
#include <QFile>
#include <QSaveFile>
#include <QStandardPaths>
#endif
#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

namespace ReplayLaunch
{
namespace
{
constexpr int START_MS = 5000;

#ifdef _WIN32
constexpr const wchar_t* PROG_ID = L"Subspace.Replay";

// The engines opened to watch games. Holding them keeps their process ids from being reused.
std::vector<HANDLE> s_watch_engines;

std::optional<std::wstring> ReadDefault(const std::wstring& key)
{
  DWORD size = 0;
  if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, nullptr,
                   &size) != ERROR_SUCCESS ||
      size == 0)
  {
    return std::nullopt;
  }
  std::wstring value(size / sizeof(wchar_t), L'\0');
  if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, value.data(),
                   &size) != ERROR_SUCCESS)
  {
    return std::nullopt;
  }
  value.resize(wcsnlen(value.c_str(), value.size()));
  return value;
}

bool WriteDefault(const std::wstring& key, const std::wstring& value)
{
  return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), nullptr, REG_SZ, value.c_str(),
                         static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) ==
         ERROR_SUCCESS;
}

std::wstring CommandExe(const std::wstring& command)
{
  if (command.size() > 1 && command.front() == L'"')
  {
    const size_t close = command.find(L'"', 1);
    if (close != std::wstring::npos)
      return command.substr(1, close - 1);
  }
  return command.substr(0, command.find(L' '));
}

// Which build opens replay files is settled by this number: a build takes the link from one
// with a lower number. A build without a stamp (1.2.0 and older) counts as 0.
// 2: plays recordings made with gameplay-only rollback.
// Raise it whenever PLAYBACK_COMPAT (ReplayCapture.h) is raised.
constexpr int LINK_LEVEL = 2;

// The stamp is "<level>|<exe path>". The path tells whose level it is: a build that does not
// know the stamp can take the link and leave another build's stamp behind.
struct LinkStamp
{
  int level = 0;
  std::wstring exe;
};

LinkStamp ParseLinkStamp(const std::optional<std::wstring>& value)
{
  LinkStamp stamp;
  if (!value)
    return stamp;
  const size_t bar = value->find(L'|');
  if (bar == std::wstring::npos || bar == 0 || bar > 6)
    return stamp;
  int level = 0;
  for (size_t i = 0; i < bar; ++i)
  {
    const wchar_t c = (*value)[i];
    if (c < L'0' || c > L'9')
      return stamp;
    level = level * 10 + (c - L'0');
  }
  stamp.level = level;
  stamp.exe = value->substr(bar + 1);
  return stamp;
}

bool SamePathText(const std::wstring& a, const std::wstring& b)
{
  return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                              static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
#endif

#ifdef __linux__
// Whether a desktop entry can hold the path as it is. xdg-open on the smaller desktops does not
// read quotes, and GNOME's opener refuses some characters even inside them.
bool PlainPath(const std::string& path)
{
  return !path.empty() && std::all_of(path.begin(), path.end(), [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           std::string_view("/._-+").find(c) != std::string_view::npos;
  });
}

// The desktop entry that opens subspace:// links with `program`.
QByteArray WatchLinkEntry(const std::string& program)
{
  std::string entry = "[Desktop Entry]\n"
                      "Type=Application\n"
                      "Name=Subspace\n"
                      "Comment=Opens the link of a match to spectate\n"
                      "Exec=" +
                      program + " %u\n";
  const std::string icon = File::GetSysDirectory() + "Resources/subspace_logo@2x.png";
  if (icon.find_first_of("\\\n\r") == std::string::npos)
    entry += "Icon=" + icon + "\n";
  entry += "Terminal=false\n"
           "NoDisplay=true\n"
           "MimeType=x-scheme-handler/subspace;\n";
  return QByteArray::fromStdString(entry);
}
#endif

bool DiscExtension(std::string ext)
{
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  constexpr std::array<std::string_view, 7> kinds{".iso", ".rvz", ".wbfs", ".ciso",
                                                  ".gcz", ".wia", ".gcm"};
  return std::find(kinds.begin(), kinds.end(), ext) != kinds.end();
}
}

void LinkReplayFiles()
{
#ifdef _WIN32
  const std::wstring classes = L"Software\\Classes\\";
  const std::wstring ext_key = classes + UTF8ToWString(Orca::UX::ReplayCapture::EXTENSION);
  const std::wstring prog_key = classes + PROG_ID;
  const std::wstring command_key = prog_key + L"\\shell\\open\\command";
  const std::wstring level_key = prog_key + L"\\Level";
  const char* const ext = Orca::UX::ReplayCapture::EXTENSION;
  const std::optional<std::wstring> linked = ReadDefault(ext_key);
  if (linked && *linked != PROG_ID)
  {
    NOTICE_LOG_FMT(COMMON, "Replay files ({}) belong to another program type ({}); left alone",
                   ext, WStringToUTF8(*linked));
    return;
  }
  const std::wstring exe = UTF8ToWString(File::GetExePath());
  if (exe.empty())
  {
    NOTICE_LOG_FMT(COMMON, "Replay files ({}): this build's exe path is unknown; left alone", ext);
    return;
  }
  const std::optional<std::wstring> command = ReadDefault(command_key);
  const std::wstring owner = command ? CommandExe(*command) : std::wstring();
  const LinkStamp stamp = ParseLinkStamp(ReadDefault(level_key));
  // A stamp counts only for the exe it names.
  const bool stamp_is_owners = !owner.empty() && SamePathText(stamp.exe, owner);
  const int owner_level = stamp_is_owners ? stamp.level : 0;
  const char* why = "no program was set";
  if (linked)
  {
    std::error_code ec;
    if (owner.empty() || !std::filesystem::exists(std::filesystem::path(owner), ec))
    {
      why = "the program set is gone";
    }
    else if (std::filesystem::equivalent(std::filesystem::path(owner),
                                         std::filesystem::path(exe), ec) &&
             !ec)
    {
      // Already this build's: only the stamp may need writing. It names the path of the command.
      if (stamp_is_owners && stamp.level == LINK_LEVEL)
      {
        NOTICE_LOG_FMT(COMMON, "Replay files ({}) already open with this build, {} (level {})",
                       ext, WStringToUTF8(owner), LINK_LEVEL);
        return;
      }
      const bool stamped = WriteDefault(level_key, std::to_wstring(LINK_LEVEL) + L"|" + owner);
      NOTICE_LOG_FMT(COMMON,
                     "Replay files ({}) already open with this build, {}; level {} -> {}: {}",
                     ext, WStringToUTF8(owner), owner_level, LINK_LEVEL,
                     stamped ? "written" : "NOT written (registry refused)");
      return;
    }
    else if (owner_level >= LINK_LEVEL)
    {
      NOTICE_LOG_FMT(COMMON,
                     "Replay files ({}) stay with {} (level {}); this build, {}, is level {}",
                     ext, WStringToUTF8(owner), owner_level, File::GetExePath(), LINK_LEVEL);
      return;
    }
    else
    {
      why = "the program set is an older build";
    }
  }
  const bool ok = WriteDefault(ext_key, PROG_ID) &&
                  WriteDefault(prog_key, L"Subspace replay") &&
                  WriteDefault(prog_key + L"\\DefaultIcon", L"\"" + exe + L"\",0") &&
                  WriteDefault(command_key, L"\"" + exe + L"\" \"%1\"") &&
                  WriteDefault(level_key, std::to_wstring(LINK_LEVEL) + L"|" + exe);
  if (ok)
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
  NOTICE_LOG_FMT(COMMON, "Replay files ({}) {} {} (level {}); before: {} (level {}), {}", ext,
                 ok ? "now open with" : "could NOT be set to open with", File::GetExePath(),
                 LINK_LEVEL, owner.empty() ? std::string("nothing") : WStringToUTF8(owner),
                 owner_level, why);
#endif
}

void LinkWatchLinks(bool usual_start)
{
#ifdef _WIN32
  const std::wstring classes = L"Software\\Classes\\";
  const std::wstring scheme_key = classes + L"subspace";
  const std::wstring command_key = scheme_key + L"\\shell\\open\\command";
  const std::wstring exe = UTF8ToWString(File::GetExePath());
  if (exe.empty())
  {
    NOTICE_LOG_FMT(COMMON, "Watch links: this build's exe path is unknown; left alone");
    return;
  }
  const auto same_file = [](const std::wstring& a, const std::wstring& b) {
    std::error_code ec;
    return !a.empty() && !b.empty() &&
           std::filesystem::equivalent(std::filesystem::path(a), std::filesystem::path(b), ec) &&
           !ec;
  };
  const std::wstring wanted = L"\"" + exe + L"\" \"%1\"";
  const std::optional<std::wstring> command = ReadDefault(command_key);
  const std::wstring owner = command ? CommandExe(*command) : std::wstring();
  if (command && *command == wanted)
  {
    NOTICE_LOG_FMT(COMMON, "Watch links already open with this build, {}", File::GetExePath());
    return;
  }
  // A launcher that was given a user folder of its own is a test or a special start: it takes
  // no links.
  if (!usual_start)
  {
    NOTICE_LOG_FMT(COMMON, "Watch links left alone ({}): started with a user folder of its own",
                   owner.empty() ? std::string("no program set") : WStringToUTF8(owner));
    return;
  }
  // Another build that is still there keeps the links, unless replay files open with this one:
  // LinkReplayFiles has settled which build is the newest.
  std::error_code ec;
  const bool owner_there =
      !owner.empty() && std::filesystem::exists(std::filesystem::path(owner), ec);
  const std::optional<std::wstring> replay_command =
      ReadDefault(classes + PROG_ID + L"\\shell\\open\\command");
  const bool replays_are_ours = replay_command && same_file(CommandExe(*replay_command), exe);
  if (owner_there && !same_file(owner, exe) && !replays_are_ours)
  {
    NOTICE_LOG_FMT(COMMON, "Watch links stay with {}; replay files do not open with this build, {}",
                   WStringToUTF8(owner), File::GetExePath());
    return;
  }
  // The empty "URL Protocol" value is what makes the key a link type.
  const wchar_t empty[] = L"";
  const bool ok = WriteDefault(scheme_key, L"URL:Subspace") &&
                  RegSetKeyValueW(HKEY_CURRENT_USER, scheme_key.c_str(), L"URL Protocol", REG_SZ,
                                  empty, sizeof(empty)) == ERROR_SUCCESS &&
                  WriteDefault(scheme_key + L"\\DefaultIcon", L"\"" + exe + L"\",0") &&
                  WriteDefault(command_key, wanted);
  NOTICE_LOG_FMT(COMMON, "Watch links (subspace://) {} {}; before: {}",
                 ok ? "now open with" : "could NOT be set to open with", File::GetExePath(),
                 owner.empty() ? std::string("nothing") : WStringToUTF8(owner));
#elif defined(__linux__)
  // A launcher that was given a user folder of its own is a test or a special start: it takes no
  // links.
  if (!usual_start)
    return;
  const std::string exe = File::GetExePath();
  if (exe.empty())
    return;
  // The entry is this user's own, one for every Subspace: the one started last has the links.
  const QString data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
  const QString folder = data + QStringLiteral("/applications");
  const QString entry = QStringLiteral("subspace-watch.desktop");
  const QString path = folder + QLatin1Char('/') + entry;
  // A program in a folder with a space or the like in its name is reached through a symbolic link.
  // It finds its own files all the same: they are looked for beside the program itself.
  const std::string link = data.toStdString() + "/subspace-watch";
  const bool plain = PlainPath(exe);
  if (!plain && !PlainPath(link))
  {
    NOTICE_LOG_FMT(COMMON, "Watch links: no plain path to this program: {}, {}", exe, link);
    return;
  }
  std::error_code ec;
  if (!plain && std::filesystem::read_symlink(link, ec) != std::filesystem::path(exe))
  {
    std::filesystem::create_directories(data.toStdString(), ec);
    std::filesystem::remove(link + ".new", ec);
    std::filesystem::create_symlink(exe, link + ".new", ec);
    if (!ec)
      std::filesystem::rename(link + ".new", link, ec);
    NOTICE_LOG_FMT(COMMON, "Watch links: {} -> {}: {}", link, exe, ec ? ec.message() : "made");
    if (ec)
      return;
  }
  const QByteArray wanted = WatchLinkEntry(plain ? exe : link);
  QFile now(path);
  if (now.open(QIODevice::ReadOnly) && now.readAll() == wanted)
  {
    NOTICE_LOG_FMT(COMMON, "Watch links already open with this build, {}", exe);
    return;
  }
  now.close();
  QSaveFile file(path);
  if (!QDir().mkpath(folder) || !file.open(QIODevice::WriteOnly) ||
      file.write(wanted) != wanted.size() || !file.commit())
  {
    NOTICE_LOG_FMT(COMMON, "Watch links: {} could NOT be written", path.toStdString());
    return;
  }
  const auto run = [](const QString& program, const QStringList& arguments) {
    QProcess process;
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    process.start(program, arguments);
    return process.waitForFinished(START_MS) && process.exitStatus() == QProcess::NormalExit &&
           process.exitCode() == 0;
  };
  // Either is enough on most desktops; neither is on every one.
  const bool listed = run(QStringLiteral("update-desktop-database"), {folder});
  const bool chosen = run(QStringLiteral("xdg-mime"), {QStringLiteral("default"), entry,
                                                       QStringLiteral("x-scheme-handler/subspace")});
  // Tried again at the next start.
  if (!listed && !chosen)
    QFile::remove(path);
  NOTICE_LOG_FMT(COMMON, "Watch links (subspace://) {} {}; list {}, default {}",
                 listed || chosen ? "now open with" : "could NOT be set to open with", exe,
                 listed ? "written" : "not written", chosen ? "set" : "not set");
#else
  // Mac: the app's Info.plist names the link type.
  static_cast<void>(usual_start);
#endif
}

bool IsReplayPath(const std::string& path)
{
  std::string ext = PathToString(StringToPath(path).extension());
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext == Orca::UX::ReplayCapture::EXTENSION;
}

std::optional<std::string> FindBrawlDisc(int least_revision)
{
  std::vector<std::string> candidates;
  const std::string default_iso = Config::Get(Config::MAIN_DEFAULT_ISO);
  if (!default_iso.empty())
    candidates.push_back(default_iso);
  std::vector<std::string> folders{File::GetExeDirectory() + "/Games"};
  for (const std::string& folder : Config::GetIsoPaths())
    folders.push_back(folder);
  for (const std::string& folder : folders)
  {
    std::error_code ec;
    // UTF-8 names, and no exceptions: this also runs on threads of its own.
    for (auto it = std::filesystem::directory_iterator(StringToPath(folder), ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    {
      std::error_code entry_ec;
      if (it->is_regular_file(entry_ec) && DiscExtension(PathToString(it->path().extension())))
        candidates.push_back(PathToString(it->path()));
    }
  }
  std::optional<std::string> best;
  int best_revision = -1;
  for (const std::string& path : candidates)
  {
    const UICommon::GameFile game(path);
    if (game.IsValid() && game.GetGameID() == Orca::UX::ReplayPlayback::GAME_ID &&
        game.GetRevision() >= least_revision && game.GetRevision() > best_revision)
    {
      best = path;
      best_revision = game.GetRevision();
    }
  }
  return best;
}

namespace
{
Result Start(const std::string& replay, const std::string& disc, std::string* error,
             const std::string& mode, const std::map<std::string, std::string>& extra,
             QProcess* piped = nullptr,
             const std::function<void(QProcessEnvironment*)>& prepare = {}, int place = 1)
{
  QString fake_program;
  QStringList fake_arguments;
  const bool fake = piped && EngineLines::FakeEngine(&fake_program, &fake_arguments);
  // Asks whether the game may start, and keeps the folder for it until it runs. A stand-in uses none.
  const FolderUse::Kind kind = piped ? FolderUse::Kind::Watch : FolderUse::Kind::Replay;
  std::optional<OrcaEngine::GameStart> start;
  if (!fake)
  {
    start.emplace(kind, place);
    if (!start->Refusal().isEmpty())
    {
      *error = start->Refusal().toStdString();
      return Result::Refused;
    }
  }
  const QString engine = fake ? fake_program : OrcaEngine::Find();
  if (engine.isEmpty())
  {
    *error = "the match engine (SubspaceNoGUI) is missing";
    return Result::Failed;
  }
  QString folder_error;
  const QString user =
      fake ? QString() :
             start->PrepareUserFolder(Orca::UX::ReplayPlayback::GAME_ID, &folder_error);
  if (user.isEmpty() && !fake)
  {
    *error = folder_error.toStdString();
    return Result::Failed;
  }
  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  for (const char* name :
       {"YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_TOKEN", "YOUGAME_GAME", "SUBSPACE_BRIDGE",
        "SUBSPACE_TOKEN", "ORCA_TEST_ROOM", "ORCA_LOCAL_ROOM", "ORCA_TEST_DEV_GAME", "ORCA_ROOM",
        "ORCA_JOIN", "ORCA_QUEUED_MATCH", "ORCA_REPLAY_SOURCE", "ORCA_FRIENDS_HOST",
        "ORCA_SITE", "ORCA_WATCH_CATCHUP"})
  {
    env.remove(QString::fromLatin1(name));
  }
  EngineLines::RemoveVariables(&env);
  if (piped)
  {
    // A watching engine is sent nothing.
    env.remove(QStringLiteral("ORCA_SUBSPACE_COMMANDS"));
    if (Orca::UX::ReleaseBuild())
    {
      for (const QString& key : env.keys())
      {
        if (key.startsWith(QStringLiteral("ORCA_TEST_"), Qt::CaseInsensitive) ||
            key.compare(QStringLiteral("ORCA_INPUT"), Qt::CaseInsensitive) == 0 ||
            key.compare(QStringLiteral("ORCA_FIGHT_SNAP"), Qt::CaseInsensitive) == 0 ||
            key.compare(QStringLiteral("ORCA_LATE_INPUT"), Qt::CaseInsensitive) == 0)
        {
          env.remove(key);
        }
      }
    }
  }
  env.insert(QStringLiteral("ORCA_SESSION"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_REPLAY_PLAY"), QString::fromStdString(replay));
  env.insert(QStringLiteral("ORCA_REPLAY_MODE"), QString::fromStdString(mode));
  env.insert(QStringLiteral("ORCA_SUBSPACE_HUD_NAMES"),
             QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4)));
  env.insert(QStringLiteral("ORCA_SUBSPACE_HITBOXES"),
             Config::Get(Config::NETPLAY_SUBSPACE_SHOW_HITBOXES) ? QStringLiteral("1") :
                                                                  QStringLiteral("0"));
  env.insert(QStringLiteral("ORCA_SUBSPACE_HURTBOXES"),
             Config::Get(Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES) ? QStringLiteral("1") :
                                                                   QStringLiteral("0"));
  env.insert(QStringLiteral("ORCA_SUBSPACE_ECB"), Config::Get(Config::NETPLAY_SUBSPACE_SHOW_ECB) ?
                                                      QStringLiteral("1") :
                                                      QStringLiteral("0"));
  env.insert(
      QStringLiteral("ORCA_SUBSPACE_HITBOX_OPACITY"),
      QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HITBOX_OPACITY), 0, 100)));
  env.insert(
      QStringLiteral("ORCA_SUBSPACE_HURTBOX_OPACITY"),
      QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HURTBOX_OPACITY), 0, 100)));
  env.insert(
      QStringLiteral("ORCA_SUBSPACE_ECB_OPACITY"),
      QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_ECB_OPACITY), 0, 100)));
  env.insert(QStringLiteral("ORCA_MUSIC"), Config::Get(Config::MAIN_DISABLE_MUSIC) ?
                                                QStringLiteral("off") :
                                                QStringLiteral("on"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES"),
             Config::Get(Config::MAIN_JP_VOICES) ? QStringLiteral("on") : QStringLiteral("off"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES_FILE"),
             QString::fromStdString(File::GetUserPath(D_USER_IDX) + "jp-voices.brsar"));
  for (const auto& [name, value] : extra)
    env.insert(QString::fromStdString(name), QString::fromStdString(value));
  const QStringList arguments =
      fake ? fake_arguments :
             QStringList{QStringLiteral("-u"), user, QStringLiteral("-e"),
                         QString::fromStdString(disc)};
  if (piped)
  {
    prepare(&env);
    piped->setProcessEnvironment(env);
    piped->setProcessChannelMode(QProcess::MergedChannels);
    piped->start(engine, arguments);
    if (!piped->waitForStarted(START_MS))
    {
      *error = "the game engine didn't start";
      return Result::Failed;
    }
    if (start)
      start->Started(piped->processId());
    return Result::Started;
  }
  QProcess process;
  process.setProcessEnvironment(env);
  process.setProgram(engine);
  process.setArguments(arguments);
  process.setStandardOutputFile(OrcaEngine::NextLogPath(OrcaEngine::PLAYBACK_LOG),
                                QIODevice::Append);
  qint64 pid = 0;
  if (!process.startDetached(&pid))
  {
    *error = "the game engine didn't start";
    return Result::Failed;
  }
  start->Started(pid);
  return Result::Started;
}
}

Result StartEngine(const std::string& replay, const std::string& disc, std::string* error,
                   const std::string& mode)
{
  return Start(replay, disc, error, mode, {});
}

Result StartWatching(const std::string& watch_id, const std::string& site, bool catch_up,
                     const std::string& disc, std::string* error, const std::string& mode,
                     QProcess* process, const std::function<void(QProcessEnvironment*)>& prepare,
                     int place)
{
  const Result result =
      Start("watch:@" + watch_id, disc, error, mode,
            {{"ORCA_SITE", site}, {"ORCA_WATCH_CATCHUP", catch_up ? "1" : "0"}}, process, prepare,
            place);
  if (result != Result::Started)
    return result;
#ifdef _WIN32
  if (const HANDLE engine =
          OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(process->processId())))
  {
    s_watch_engines.push_back(engine);
  }
#endif
  return Result::Started;
}

int WatchCount()
{
#ifdef _WIN32
  // Those that ended are let go here.
  std::erase_if(s_watch_engines, [](HANDLE engine) {
    if (WaitForSingleObject(engine, 0) == WAIT_TIMEOUT)
      return false;
    CloseHandle(engine);
    return true;
  });
  return static_cast<int>(s_watch_engines.size());
#else
  return 0;
#endif
}

QString CloseWatchersFirst()
{
  const int games = WatchCount();
  return games > 1 ?
             QObject::tr("You are spectating %1 games. Close their windows first.").arg(games) :
             QObject::tr("You are spectating a game. Close its window first.");
}
}
