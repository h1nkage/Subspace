// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ReplayLaunch.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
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
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "UICommon/GameFile.h"

#include <QProcess>
#include <QProcessEnvironment>
#include <QString>

namespace ReplayLaunch
{
namespace
{
#ifdef _WIN32
constexpr const wchar_t* PROG_ID = L"Subspace.Replay";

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
  const std::optional<std::wstring> linked = ReadDefault(ext_key);
  if (linked && *linked != PROG_ID)
    return;
  if (linked)
  {
    const std::optional<std::wstring> command = ReadDefault(command_key);
    std::error_code ec;
    if (command && std::filesystem::exists(std::filesystem::path(CommandExe(*command)), ec))
      return;
  }
  const std::wstring exe = UTF8ToWString(File::GetExePath());
  const bool ok = WriteDefault(ext_key, PROG_ID) &&
                  WriteDefault(prog_key, L"Subspace replay") &&
                  WriteDefault(prog_key + L"\\DefaultIcon", L"\"" + exe + L"\",0") &&
                  WriteDefault(command_key, L"\"" + exe + L"\" \"%1\"");
  if (ok)
  {
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    NOTICE_LOG_FMT(COMMON, "Replay files ({}) now open with {}",
                   Orca::UX::ReplayCapture::EXTENSION, File::GetExePath());
  }
#endif
}

bool IsReplayPath(const std::string& path)
{
  std::string ext = std::filesystem::path(path).extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext == Orca::UX::ReplayCapture::EXTENSION;
}

std::optional<std::string> FindBrawlDisc()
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
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec))
    {
      if (entry.is_regular_file(ec) && DiscExtension(entry.path().extension().string()))
        candidates.push_back(entry.path().string());
    }
  }
  std::optional<std::string> best;
  int best_revision = 0;
  for (const std::string& path : candidates)
  {
    const UICommon::GameFile game(path);
    if (game.IsValid() && game.GetGameID() == Orca::UX::ReplayPlayback::GAME_ID &&
        game.GetRevision() >= 1 && game.GetRevision() > best_revision)
    {
      best = path;
      best_revision = game.GetRevision();
    }
  }
  return best;
}

bool StartEngine(const std::string& replay, const std::string& disc, std::string* error,
                 const std::string& mode)
{
  const QString engine = OrcaEngine::Find();
  if (engine.isEmpty())
  {
    *error = "the match engine (SubspaceNoGUI) is missing";
    return false;
  }
  QString folder_error;
  const QString user =
      OrcaEngine::PrepareUserFolder(Orca::UX::ReplayPlayback::GAME_ID, &folder_error);
  if (user.isEmpty())
  {
    *error = folder_error.toStdString();
    return false;
  }
  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  for (const char* name :
       {"YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_TOKEN", "YOUGAME_GAME", "SUBSPACE_BRIDGE",
        "SUBSPACE_TOKEN", "ORCA_TEST_ROOM", "ORCA_LOCAL_ROOM", "ORCA_TEST_DEV_GAME", "ORCA_ROOM",
        "ORCA_JOIN", "ORCA_QUEUED_MATCH", "ORCA_REPLAY_SOURCE", "ORCA_FRIENDS_HOST"})
  {
    env.remove(QString::fromLatin1(name));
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
  QProcess process;
  process.setProcessEnvironment(env);
  process.setProgram(engine);
  process.setArguments({QStringLiteral("-u"), user, QStringLiteral("-e"),
                        QString::fromStdString(disc)});
  process.setStandardOutputFile(OrcaEngine::NextLogPath(OrcaEngine::PLAYBACK_LOG),
                                QIODevice::Append);
  if (!process.startDetached())
  {
    *error = "the game engine didn't start";
    return false;
  }
  return true;
}
}
