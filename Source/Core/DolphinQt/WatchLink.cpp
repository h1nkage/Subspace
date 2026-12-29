// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/WatchLink.h"

#include <algorithm>
#include <map>

#ifdef _WIN32
#include <windows.h>
#endif

namespace WatchLink
{
namespace
{
constexpr std::string_view SCHEME = "subspace:";
constexpr std::string_view WATCH = "watch/";

char Lower(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// Whether `text` begins with `start`, which is in small letters; capitals in `text` count as small.
bool StartsWith(std::string_view text, std::string_view start)
{
  return text.size() >= start.size() &&
         std::equal(start.begin(), start.end(), text.begin(),
                    [](char wanted, char given) { return wanted == Lower(given); });
}

#ifdef _WIN32
// "SWL1": what marks the message, and the answer of the launcher that took it.
constexpr ULONG_PTR MESSAGE_MARK = 0x53574C31;
constexpr UINT ANSWER_MS = 2000;

std::wstring ExeOfProcess(DWORD pid)
{
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process)
    return {};
  std::wstring path(32768, L'\0');
  DWORD size = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(process, 0, path.data(), &size))
    size = 0;
  CloseHandle(process);
  path.resize(size);
  return path;
}

struct Search
{
  std::wstring exe;
  DWORD self = 0;
  const std::string* id = nullptr;
  // Whether a process is a launcher of this exe: asked once for each.
  std::map<DWORD, bool> same;
  bool given = false;
};

BOOL CALLBACK Offer(HWND window, LPARAM parameter)
{
  auto* const search = reinterpret_cast<Search*>(parameter);
  DWORD pid = 0;
  if (!GetWindowThreadProcessId(window, &pid) || pid == search->self)
    return TRUE;
  auto known = search->same.find(pid);
  if (known == search->same.end())
  {
    const std::wstring exe = ExeOfProcess(pid);
    known = search->same
                .emplace(pid, !exe.empty() &&
                                  CompareStringOrdinal(exe.c_str(), static_cast<int>(exe.size()),
                                                       search->exe.c_str(),
                                                       static_cast<int>(search->exe.size()),
                                                       TRUE) == CSTR_EQUAL)
                .first;
  }
  if (!known->second)
    return TRUE;
  // The click was this process's: it may let the other one come to the front.
  AllowSetForegroundWindow(pid);
  COPYDATASTRUCT data{};
  data.dwData = MESSAGE_MARK;
  data.cbData = static_cast<DWORD>(search->id->size());
  data.lpData = const_cast<char*>(search->id->data());
  DWORD_PTR answer = 0;
  // Only the launcher's main window answers with the mark; every other window answers 0.
  if (SendMessageTimeoutW(window, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data),
                          SMTO_ABORTIFHUNG, ANSWER_MS, &answer) &&
      answer == MESSAGE_MARK)
  {
    search->given = true;
    return FALSE;
  }
  return TRUE;
}
#endif
}  // namespace

bool IsLink(std::string_view argument)
{
  return StartsWith(argument, SCHEME);
}

bool IsId(std::string_view id)
{
  return !id.empty() && id.size() <= ID_LENGTH_MOST && std::all_of(id.begin(), id.end(), [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-';
  });
}

std::optional<std::string> Parse(std::string_view link)
{
  if (!StartsWith(link, SCHEME))
    return std::nullopt;
  link.remove_prefix(SCHEME.size());
  if (link.starts_with("//"))
    link.remove_prefix(2);
  if (!StartsWith(link, WATCH))
    return std::nullopt;
  link.remove_prefix(WATCH.size());
  if (link.ends_with('/'))
    link.remove_suffix(1);
  if (!IsId(link))
    return std::nullopt;
  return std::string(link);
}

// Linux: in WatchLinkReceiver.cpp.
#ifndef __linux__
bool GiveToRunningLauncher(const std::string& id)
{
#ifdef _WIN32
  if (!IsId(id))
    return false;
  Search search;
  search.exe.resize(32768);
  search.exe.resize(
      GetModuleFileNameW(nullptr, search.exe.data(), static_cast<DWORD>(search.exe.size())));
  if (search.exe.empty())
    return false;
  search.self = GetCurrentProcessId();
  search.id = &id;
  EnumWindows(Offer, reinterpret_cast<LPARAM>(&search));
  return search.given;
#else
  static_cast<void>(id);
  return false;
#endif
}
#endif

std::optional<std::string> FromNativeMessage(void* message, long long* answer)
{
#ifdef _WIN32
  const MSG* const msg = static_cast<const MSG*>(message);
  if (!msg || msg->message != WM_COPYDATA)
    return std::nullopt;
  const auto* const data = reinterpret_cast<const COPYDATASTRUCT*>(msg->lParam);
  if (!data || data->dwData != MESSAGE_MARK || !data->lpData || data->cbData > ID_LENGTH_MOST)
    return std::nullopt;
  std::string id(static_cast<const char*>(data->lpData), data->cbData);
  if (!IsId(id))
    return std::nullopt;
  *answer = static_cast<long long>(MESSAGE_MARK);
  return id;
#else
  static_cast<void>(message);
  static_cast<void>(answer);
  return std::nullopt;
#endif
}
}  // namespace WatchLink
