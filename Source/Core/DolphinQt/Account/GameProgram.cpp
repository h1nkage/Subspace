// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/GameProgram.h"

#ifdef _WIN32

#include <Windows.h>

#include <TlHelp32.h>

namespace
{
// A process's own start time, 0 when it cannot be asked.
ULONGLONG StartOf(HANDLE process)
{
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!process || !GetProcessTimes(process, &created, &exited, &kernel, &user))
    return 0;
  return (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
}  // namespace

bool GameProgramRuns()
{
  const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (all == INVALID_HANDLE_VALUE)
    return false;
  const DWORD own = GetCurrentProcessId();
  bool found = false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Process32FirstW(all, &entry); more && !found; more = Process32NextW(all, &entry))
  {
    // The names the launcher looks for (NetPlay/OrcaEngine.cpp).
    if (entry.th32ParentProcessID != own ||
        (_wcsicmp(entry.szExeFile, L"SubspaceNoGUI.exe") != 0 &&
         _wcsicmp(entry.szExeFile, L"DolphinNoGUI.exe") != 0))
    {
      continue;
    }
    // Windows uses a number again: a game of a launcher that is gone may name this one's as its
    // parent. A game started here is younger than this launcher.
    const HANDLE child =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
    const ULONGLONG started = StartOf(child);
    if (child)
      CloseHandle(child);
    found = started == 0 || started >= StartOf(GetCurrentProcess());
  }
  CloseHandle(all);
  return found;
}

#else

bool GameProgramRuns()
{
  return false;
}

#endif
