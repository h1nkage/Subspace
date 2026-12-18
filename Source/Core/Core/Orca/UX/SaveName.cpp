// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/SaveName.h"

#include <filesystem>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>

extern char** environ;
#endif

#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"

namespace Orca::UX::SaveName
{
namespace
{
constexpr const char* RESULT_FILE = "SaveName.txt";
constexpr std::string_view CHOSEN_LINE = "ok\n";

#ifdef _WIN32
constexpr const char* LAUNCHER = "Subspace.exe";
HANDLE s_helper = nullptr;
#else
constexpr const char* LAUNCHER = "Subspace";
pid_t s_helper = 0;
#endif

std::string ResultPath()
{
  return File::GetUserPath(D_CONFIG_IDX) + RESULT_FILE;
}

void RemoveResult()
{
  std::error_code ec;
  std::filesystem::remove(StringToPath(ResultPath()), ec);
}

bool HelperRunning()
{
#ifdef _WIN32
  return s_helper && WaitForSingleObject(s_helper, 0) == WAIT_TIMEOUT;
#else
  if (s_helper <= 0)
    return false;
  int status = 0;
  return waitpid(s_helper, &status, WNOHANG) == 0;
#endif
}

void ReleaseHelper()
{
#ifdef _WIN32
  if (s_helper)
    CloseHandle(s_helper);
  s_helper = nullptr;
#else
  s_helper = 0;
#endif
}
}

bool Ask(const std::string& title, const std::string& folder, const std::string& name)
{
  Forget();
  const std::string launcher =
      PathToString(StringToPath(File::GetExeDirectory()) / StringToPath(LAUNCHER));
  const std::vector<std::string> arguments{"--save-name", "--title", title, "--folder", folder,
                                           "--name",      name,      "--result", ResultPath()};
#ifdef _WIN32
  std::wstring command = L"\"" + UTF8ToWString(launcher) + L"\"";
  for (const std::string& argument : arguments)
  {
    std::string clean = argument;
    while (!clean.empty() && clean.back() == '\\')
      clean.pop_back();
    command += L" \"" + UTF8ToWString(clean) + L"\"";
  }
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::vector<wchar_t> line(command.begin(), command.end());
  line.push_back(L'\0');
  if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                      &process))
  {
    return false;
  }
  CloseHandle(process.hThread);
  s_helper = process.hProcess;
  return true;
#else
  std::vector<std::string> owned{launcher};
  owned.insert(owned.end(), arguments.begin(), arguments.end());
  std::vector<char*> argv;
  for (std::string& argument : owned)
    argv.push_back(argument.data());
  argv.push_back(nullptr);
  pid_t child = 0;
  if (posix_spawn(&child, launcher.c_str(), nullptr, nullptr, argv.data(), environ) != 0)
    return false;
  s_helper = child;
  return true;
#endif
}

Answer Poll(std::string* path)
{
  std::string text;
  if (File::ReadFileToString(ResultPath(), text))
  {
    RemoveResult();
    ReleaseHelper();
    if (!text.starts_with(CHOSEN_LINE))
      return Answer::Cancelled;
    text.erase(0, CHOSEN_LINE.size());
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.pop_back();
    if (text.empty())
      return Answer::Cancelled;
    if (path)
      *path = text;
    return Answer::Chosen;
  }
  if (HelperRunning())
    return Answer::Waiting;
  ReleaseHelper();
  return File::Exists(ResultPath()) ? Answer::Waiting : Answer::Cancelled;
}

void Forget()
{
  if (HelperRunning())
  {
#ifdef _WIN32
    TerminateProcess(s_helper, 0);
#else
    kill(s_helper, SIGTERM);
#endif
  }
  ReleaseHelper();
  RemoveResult();
}
}
