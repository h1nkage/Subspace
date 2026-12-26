// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Account/SessionStore.h"

#include <mutex>

#include <picojson.h>

#ifdef _WIN32
#include <windows.h>

#include <wincrypt.h>
#endif

#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Core/Orca/Account/Account.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::Account::SessionStore
{
namespace
{
// The file: these four bytes, then what the data protection made.
constexpr std::string_view MAGIC = "SSN1";
constexpr u64 MAX_FILE = 16 * 1024;
constexpr size_t MAX_PLAIN = 4 * 1024;
#ifdef _WIN32
// Mixed into the seal, so that another program's blob is not taken for a session.
constexpr char ENTROPY[] = "Subspace session v1";
#endif

std::mutex s_mutex;

std::string StoredText(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                               std::string();
}

// The session in the file, whatever its origin; `*origin` says whose it is.
std::optional<Session> ReadKept(std::string* origin)
{
  const std::string path = Path();
  if (!File::Exists(path) || File::GetSize(path) > MAX_FILE)
    return std::nullopt;
  std::string text;
  if (!File::ReadFileToString(path, text) || !text.starts_with(MAGIC))
    return std::nullopt;
  std::string plain;
  if (!Unseal(text.substr(MAGIC.size()), &plain))
    return std::nullopt;
  picojson::value parsed;
  if (plain.size() > MAX_PLAIN || !Json::ParseJson(plain, &parsed) ||
      !parsed.is<picojson::object>())
  {
    return std::nullopt;
  }
  *origin = StoredText(parsed.get<picojson::object>(), "origin");
  return Decode(plain, *origin);
}
}  // namespace

std::string Path()
{
  return File::GetUserPath(D_CONFIG_IDX) + "SubspaceSession.bin";
}

std::string Encode(std::string_view origin, const Session& session)
{
  std::string out = "{\"v\":1,\"origin\":";
  Detail::AppendQuoted(&out, origin);
  out += ",\"name\":";
  Detail::AppendQuoted(&out, session.name);
  out += ",\"token\":";
  Detail::AppendQuoted(&out, session.token);
  out += '}';
  return out;
}

std::optional<Session> Decode(const std::string& plain, std::string_view origin)
{
  picojson::value parsed;
  if (plain.size() > MAX_PLAIN || !Json::ParseJson(plain, &parsed) ||
      !parsed.is<picojson::object>())
  {
    return std::nullopt;
  }
  const picojson::object& root = parsed.get<picojson::object>();
  const auto version = root.find("v");
  if (version == root.end() || !version->second.is<double>() ||
      version->second.get<double>() != 1.0)
  {
    return std::nullopt;
  }
  Session session{StoredText(root, "name"), StoredText(root, "token")};
  const std::string stored_origin = StoredText(root, "origin");
  if (origin.empty() || stored_origin != origin || !SafeSite(stored_origin) ||
      !ValidGuestName(session.name) || !ValidToken(session.token))
  {
    return std::nullopt;
  }
  return session;
}

bool CanSeal()
{
#ifdef _WIN32
  return true;
#else
  return false;
#endif
}

bool Seal(const std::string& plain, std::string* sealed)
{
#ifdef _WIN32
  DATA_BLOB in{static_cast<DWORD>(plain.size()),
               reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
  DATA_BLOB entropy{static_cast<DWORD>(sizeof(ENTROPY) - 1),
                    reinterpret_cast<BYTE*>(const_cast<char*>(ENTROPY))};
  DATA_BLOB out{};
  if (!CryptProtectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    return false;
  sealed->assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
  LocalFree(out.pbData);
  return true;
#else
  (void)plain;
  (void)sealed;
  return false;
#endif
}

bool Unseal(const std::string& sealed, std::string* plain)
{
#ifdef _WIN32
  if (sealed.empty())
    return false;
  DATA_BLOB in{static_cast<DWORD>(sealed.size()),
               reinterpret_cast<BYTE*>(const_cast<char*>(sealed.data()))};
  DATA_BLOB entropy{static_cast<DWORD>(sizeof(ENTROPY) - 1),
                    reinterpret_cast<BYTE*>(const_cast<char*>(ENTROPY))};
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                          &out))
  {
    return false;
  }
  plain->assign(reinterpret_cast<const char*>(out.pbData), out.cbData);
  SecureZeroMemory(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return true;
#else
  (void)sealed;
  (void)plain;
  return false;
#endif
}

std::optional<Session> Load(std::string_view site)
{
  if (!SafeSite(site))
    return std::nullopt;
  std::lock_guard lock(s_mutex);
  std::string origin;
  std::optional<Session> session = ReadKept(&origin);
  if (!session || origin != Origin(site))
    return std::nullopt;
  return session;
}

bool Save(std::string_view site, const Session& session)
{
  if (!SafeSite(site) || !ValidGuestName(session.name) || !ValidToken(session.token))
    return false;
  std::string sealed;
  if (!Seal(Encode(Origin(site), session), &sealed))
    return false;
  std::lock_guard lock(s_mutex);
  const std::string path = Path();
  File::CreateFullPath(path);
  return File::WriteStringToFile(path, std::string(MAGIC) + sealed);
}

void Clear(std::string_view site)
{
  std::lock_guard lock(s_mutex);
  const std::string path = Path();
  if (!File::Exists(path))
    return;
  std::string origin;
  const std::optional<Session> session = ReadKept(&origin);
  if (!session || origin == Origin(site))
    File::Delete(path);
}
}  // namespace Orca::Account::SessionStore
