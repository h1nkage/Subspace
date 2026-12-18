// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Session/WifiStreaming.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <vector>
#endif

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/Probe.h"

namespace Orca::Net
{
#ifdef _WIN32
namespace
{
using SetModeFunction = HRESULT(WINAPI*)(BOOL);

SetModeFunction SetMode()
{
  static const SetModeFunction s_set_mode = [] {
    const HMODULE library =
        LoadLibraryExW(L"Windows.Networking.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library)
      return SetModeFunction{};
    return reinterpret_cast<SetModeFunction>(
        reinterpret_cast<void*>(GetProcAddress(library, "SetSocketMediaStreamingMode")));
  }();
  return s_set_mode;
}

enum class Connection
{
  Wifi,
  Other,
  Unknown,
};

Connection RouteConnection()
{
  constexpr u32 PUBLIC_ADDRESS = 0x08080808;
  constexpr int MOST_TRIES = 3;
  DWORD index = 0;
  if (GetBestInterface(htonl(PUBLIC_ADDRESS), &index) != NO_ERROR)
    return Connection::Unknown;
  ULONG size = 16 * 1024;
  std::vector<u8> buffer;
  ULONG result = ERROR_BUFFER_OVERFLOW;
  for (int tries = 0; tries < MOST_TRIES && result == ERROR_BUFFER_OVERFLOW; ++tries)
  {
    buffer.resize(size);
    result = GetAdaptersAddresses(
        AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  if (result != NO_ERROR)
    return Connection::Unknown;
  for (const IP_ADAPTER_ADDRESSES* adapter =
           reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data());
       adapter; adapter = adapter->Next)
  {
    if (adapter->IfIndex == index)
      return adapter->IfType == IF_TYPE_IEEE80211 ? Connection::Wifi : Connection::Other;
  }
  return Connection::Unknown;
}
}
#endif

WifiStreaming::WifiStreaming()
{
#ifdef _WIN32
  if (Orca::GetEnv("ORCA_TEST_NO_WIFI_STREAMING") == "1" && !UX::TestSwitchesBlocked())
  {
    NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: media streaming mode left off (test switch)");
    return;
  }
  const Connection connection = RouteConnection();
  if (connection == Connection::Other)
  {
    NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: wired connection, nothing to do");
    return;
  }
  if (connection == Connection::Unknown)
    NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: connection type unknown, pausing background scans anyway");
  const SetModeFunction set_mode = SetMode();
  if (!set_mode)
  {
    NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: media streaming mode unavailable on this Windows");
    return;
  }
  const HRESULT result = set_mode(TRUE);
  if (FAILED(result))
  {
    NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: media streaming mode unavailable ({:08x})",
                   static_cast<u32>(result));
    return;
  }
  m_on = true;
  NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: background scans paused for this session");
#endif
}

WifiStreaming::~WifiStreaming()
{
  if (!m_on)
    return;
#ifdef _WIN32
  if (const SetModeFunction set_mode = SetMode())
    set_mode(FALSE);
  NOTICE_LOG_FMT(NETPLAY, "Wi-Fi: background scans back on");
#endif
}
}
