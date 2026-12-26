// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

// The signed-in session the launcher keeps between runs: the account's name and the server's
// token, never the password. One file, Config/SubspaceSession.bin, sealed with Windows' data
// protection (DPAPI) for this Windows user. It holds one session, bound to the match server that
// gave it: for any other server address nothing is loaded, so a token is never sent elsewhere.
// Where there is no data protection (not Windows) nothing is written and the session lasts until
// the launcher closes.
namespace Orca::Account
{
struct Session
{
  std::string name;
  std::string token;
};

namespace SessionStore
{
// Config/SubspaceSession.bin in the user folder.
std::string Path();
// The session kept for `site`; nothing when there is none, when it is another server's, or when
// the file cannot be read (another Windows user's, damaged).
std::optional<Session> Load(std::string_view site);
// False: nothing was written (the site is not safe, the session is not usable, or no data
// protection here).
bool Save(std::string_view site, const Session& session);
// Deletes the kept session if it is `site`'s or cannot be read. Another server's is left alone.
void Clear(std::string_view site);

// ---- The parts, for the unit tests ----

// The file's text before it is sealed.
std::string Encode(std::string_view origin, const Session& session);
// Nothing unless it is a session of exactly this origin with a usable name and token.
std::optional<Session> Decode(const std::string& plain, std::string_view origin);
// Whether Seal can work on this system.
bool CanSeal();
bool Seal(const std::string& plain, std::string* sealed);
bool Unseal(const std::string& sealed, std::string* plain);
}  // namespace SessionStore
}  // namespace Orca::Account
