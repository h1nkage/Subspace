// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Account/Account.h"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <optional>
#include <utility>

#include <picojson.h>

#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/Account/SessionStore.h"
#include "Core/Orca/Account/Social.h"
#include "Core/Orca/SafeJson.h"

// macOS and Linux define NAME_MAX as a macro (the longest file name); the constant below is ours.
#ifdef NAME_MAX
#undef NAME_MAX
#endif

namespace Orca::Account
{
namespace
{
constexpr size_t NAME_MIN = 2;
constexpr size_t NAME_MAX = 20;
// A guest's name that exists already may have 24 (the rule until 2026-12-25); a new one has 20, as
// a registered one.
constexpr size_t GUEST_NAME_MAX = 24;
constexpr size_t GUEST_NAME_NEW_MAX = 20;
// The owner, 2026-12-24: 5 or more characters is the only rule.
constexpr size_t PASSWORD_MIN = 5;
constexpr size_t PASSWORD_MAX = 128;
constexpr size_t TOKEN_MIN = 20;
constexpr size_t TOKEN_MAX = 128;
constexpr size_t MAX_SITE = 256;
// An answer over this counts as none. The longest real one is 200 friends.
constexpr s64 MAX_ANSWER = 64 * 1024;
constexpr auto REQUEST_TIME = std::chrono::seconds(10);
// A server without accounts is asked again after this long, not at every call.
constexpr s64 UNSUPPORTED_RECHECK_MS = 60'000;
// ... and one with accounts is asked again after this long (review C3).
constexpr s64 SUPPORTED_RECHECK_MS = 60'000;

constexpr std::string_view RESERVED[] = {"admin",  "mod",      "moderator", "server",
                                         "system", "subspace", "guest",     "player"};

bool IsDigit(char c)
{
  return c >= '0' && c <= '9';
}

bool IsLetter(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

s64 SteadyMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Best effort: the bytes of a body that held a password, or of a token, do not stay in freed
// memory.
void Wipe(std::string* text)
{
  volatile char* const bytes = text->data();
  for (size_t i = 0; i < text->size(); ++i)
    bytes[i] = 0;
  text->clear();
}

Result MadeHere(const char* code, const char* error)
{
  Result result;
  result.code = code;
  result.error = error;
  return result;
}

Result UnsafeSite()
{
  return MadeHere("unsafe-site", "Accounts need a secure (https) match server.");
}

Result BadAnswer(int status)
{
  Result result = MadeHere("bad-answer", "The server's answer could not be read.");
  result.status = status;
  return result;
}

std::string StatusText(int status)
{
  if (status == 429)
    return "Too many tries. Wait a little and try again.";
  if (status == 503)
    return "The server is busy. Try again in a moment.";
  return "The server answered " + std::to_string(status) + ".";
}

const picojson::value* ReplyFind(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() ? &it->second : nullptr;
}

std::string ReplyText(const picojson::object& object, const char* key, size_t most)
{
  const picojson::value* const value = ReplyFind(object, key);
  return value && value->is<std::string>() ? Detail::CleanText(value->get<std::string>(), most) :
                                             std::string();
}

// A code word of the server: lower-case letters, digits and "-", at most 32. Anything else: "".
std::string ReplyWord(const picojson::object& object, const char* key)
{
  const picojson::value* const value = ReplyFind(object, key);
  if (!value || !value->is<std::string>())
    return {};
  const std::string& word = value->get<std::string>();
  const bool fine = !word.empty() && word.size() <= 32 &&
                    std::all_of(word.begin(), word.end(), [](char c) {
                      return (c >= 'a' && c <= 'z') || IsDigit(c) || c == '-';
                    });
  return fine ? word : std::string();
}

bool ReplyFlag(const picojson::object& object, const char* key)
{
  const picojson::value* const value = ReplyFind(object, key);
  if (!value)
    return false;
  if (value->is<bool>())
    return value->get<bool>();
  return value->is<double>() && value->get<double>() == 1.0;
}

// The "avatar" of an answer: -1 when there is none, or it is no avatar's number.
int ReplyAvatar(const picojson::object& object)
{
  const picojson::value* const value = ReplyFind(object, "avatar");
  return value && value->is<double>() ? Detail::AvatarNumber(value->get<double>()) : -1;
}

// The real network. No redirect is followed (the token stays with the server it was sent to), and
// nothing of the request or the answer is logged here.
Reply NetworkTransport(const Request& request)
{
  Reply reply;
  bool too_long = false;
  Common::HttpRequest http(REQUEST_TIME, [&too_long](s64, s64 received, s64, s64) {
    too_long = received > MAX_ANSWER;
    return !too_long;
  });
  if (!http.IsValid())
    return reply;
  Common::HttpRequest::Headers headers;
  headers["Expect"] = std::nullopt;
  if (!request.bearer.empty())
    headers["Authorization"] = "Bearer " + request.bearer;
  Common::HttpRequest::Response response;
  if (request.method == "GET")
  {
    response = http.Get(request.url, headers, Common::HttpRequest::AllowedReturnCodes::All);
  }
  else
  {
    headers["Content-Type"] = std::string("application/json");
    response = http.Post(request.url, std::string_view(request.body), headers,
                         Common::HttpRequest::AllowedReturnCodes::All);
  }
  if (auto bearer = headers.find("Authorization"); bearer != headers.end() && bearer->second)
    Wipe(&*bearer->second);
  if (!response || too_long || static_cast<s64>(response->size()) > MAX_ANSWER)
    return reply;
  reply.status = http.GetLastResponseCode();
  reply.body.assign(response->begin(), response->end());
  return reply;
}
}  // namespace

namespace Detail
{
int AvatarNumber(double value)
{
  // A whole number only: 22.5 is no avatar.
  if (!(value >= 0.0 && value <= static_cast<double>(AVATAR_EXTRA)))
    return -1;
  const int number = static_cast<int>(value);
  return static_cast<double>(number) == value && ValidAvatar(number) ? number : -1;
}

char LowerAscii(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

std::optional<size_t> Characters(std::string_view text, bool control_allowed)
{
  size_t count = 0;
  for (size_t i = 0; i < text.size();)
  {
    const u8 c = static_cast<u8>(text[i]);
    const size_t size = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : (c & 0xF0) == 0xE0 ? 3 :
                                                   c >= 0xF0 && c < 0xF5             ? 4 :
                                                                                       0;
    if (size == 0 || i + size > text.size())
      return std::nullopt;
    for (size_t k = 1; k < size; ++k)
    {
      if ((static_cast<u8>(text[i + k]) & 0xC0) != 0x80)
        return std::nullopt;
    }
    // Too long a form of a smaller number, or half of a surrogate pair.
    if (size >= 3)
    {
      const u8 next = static_cast<u8>(text[i + 1]);
      if ((c == 0xE0 && next < 0xA0) || (c == 0xED && next >= 0xA0) || (c == 0xF0 && next < 0x90) ||
          (c == 0xF4 && next >= 0x90))
      {
        return std::nullopt;
      }
    }
    if (size == 1 && !control_allowed && (c < 0x20 || c == 0x7F))
      return std::nullopt;
    i += size;
    ++count;
  }
  return count;
}

std::string CleanText(std::string_view text, size_t most)
{
  std::string out;
  out.reserve(std::min(text.size(), most));
  for (const char c : text)
  {
    const u8 byte = static_cast<u8>(c);
    if (byte >= 0x20 && byte != 0x7F)
      out.push_back(c);
  }
  if (out.size() > most)
  {
    size_t cut = most;
    while (cut > 0 && (static_cast<u8>(out[cut]) & 0xC0) == 0x80)
      --cut;
    out.resize(cut);
  }
  return out;
}

void AppendQuoted(std::string* out, std::string_view text)
{
  static constexpr char HEX[] = "0123456789abcdef";
  out->push_back('"');
  for (const char c : text)
  {
    const u8 byte = static_cast<u8>(c);
    if (c == '"' || c == '\\')
    {
      out->push_back('\\');
      out->push_back(c);
    }
    else if (byte < 0x20 || byte == 0x7F)
    {
      out->append("\\u00");
      out->push_back(HEX[byte >> 4]);
      out->push_back(HEX[byte & 15]);
    }
    else
    {
      out->push_back(c);
    }
  }
  out->push_back('"');
}

bool ContainsNoCase(std::string_view text, std::string_view part)
{
  return std::search(text.begin(), text.end(), part.begin(), part.end(), [](char a, char b) {
           return LowerAscii(a) == LowerAscii(b);
         }) != text.end();
}
}  // namespace Detail

// ---------------------------------------------------------------------------------------------

std::string IdKey(std::string_view name)
{
  // The server's rule (review C1): a name with a letter or digit that is not ASCII has no key,
  // so it is never taken for the ASCII letters it also holds ("Ünal" is not "Nal"). Here every
  // byte that is not ASCII counts as such a letter; the server decides in the end.
  if (std::any_of(name.begin(), name.end(), [](char c) { return static_cast<u8>(c) >= 0x80; }))
    return {};
  std::string key;
  key.reserve(name.size());
  for (const char c : name)
  {
    if (IsLetter(c) || IsDigit(c))
      key.push_back(Detail::LowerAscii(c));
  }
  return key;
}

bool ValidName(std::string_view name)
{
  if (name.size() < NAME_MIN || name.size() > NAME_MAX)
    return false;
  const auto allowed = [](char c) {
    return IsLetter(c) || IsDigit(c) || c == ' ' || c == '_' || c == '-' || c == '.';
  };
  if (!std::all_of(name.begin(), name.end(), allowed))
    return false;
  const auto edge = [](char c) { return IsLetter(c) || IsDigit(c); };
  if (!edge(name.front()) || !edge(name.back()))
    return false;
  const std::string key = IdKey(name);
  if (key.size() < NAME_MIN)
    return false;
  // Not a reserved word (the server's rule). A look-alike of one ("adm1n") is a name like any
  // other: the owner allows look-alike names.
  for (const std::string_view word : RESERVED)
  {
    if (key == word)
      return false;
  }
  return true;
}

bool ValidGuestName(std::string_view name)
{
  const std::optional<size_t> count = Detail::Characters(name, false);
  return count && *count >= 1 && *count <= GUEST_NAME_MAX;
}

bool ValidNewGuestName(std::string_view name)
{
  const std::optional<size_t> count = Detail::Characters(name, false);
  return count && *count >= 1 && *count <= GUEST_NAME_NEW_MAX;
}

bool ValidPassword(std::string_view password)
{
  const std::optional<size_t> count = Detail::Characters(password, true);
  return count && *count >= PASSWORD_MIN && *count <= PASSWORD_MAX;
}

bool ValidToken(std::string_view token)
{
  return token.size() >= TOKEN_MIN && token.size() <= TOKEN_MAX &&
         std::all_of(token.begin(), token.end(),
                     [](char c) { return IsLetter(c) || IsDigit(c) || c == '-' || c == '_'; });
}

bool SafeSite(std::string_view site)
{
  constexpr std::string_view SECURE = "https://";
  constexpr std::string_view PLAIN = "http://";
  constexpr std::string_view LOOPBACK = "127.0.0.1";
  if (site.size() > MAX_SITE)
    return false;
  const bool secure = site.starts_with(SECURE);
  if (!secure && !site.starts_with(PLAIN))
    return false;
  std::string_view rest = site.substr(secure ? SECURE.size() : PLAIN.size());
  if (!std::all_of(rest.begin(), rest.end(), [](char c) {
        const u8 byte = static_cast<u8>(c);
        return byte > 0x20 && byte < 0x7F && c != '/' && c != '?' && c != '#' && c != '@' &&
               c != '\\' && c != '%';
      }))
  {
    return false;
  }
  // "[...]" is an IPv6 address: its colons are not the port's.
  const size_t colon = rest.rfind(':');
  const size_t bracket = rest.rfind(']');
  std::string_view host = rest;
  if (colon != std::string_view::npos && (bracket == std::string_view::npos || colon > bracket))
  {
    const std::string_view port = rest.substr(colon + 1);
    if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), IsDigit))
      return false;
    host = rest.substr(0, colon);
  }
  if (host.empty())
    return false;
  return secure || host == LOOPBACK;
}

std::string Origin(std::string_view site)
{
  std::string origin(site);
  std::transform(origin.begin(), origin.end(), origin.begin(), Detail::LowerAscii);
  for (const auto& [scheme, port] :
       {std::pair<std::string_view, std::string_view>{"https://", ":443"},
        std::pair<std::string_view, std::string_view>{"http://", ":80"}})
  {
    if (origin.starts_with(scheme) && origin.ends_with(port) &&
        origin.size() > scheme.size() + port.size())
    {
      origin.resize(origin.size() - port.size());
    }
  }
  return origin;
}

int ParseAvatar(const std::string& body)
{
  picojson::value parsed;
  if (!Json::ParseJson(body, &parsed) || !parsed.is<picojson::object>())
    return -1;
  return ReplyAvatar(parsed.get<picojson::object>());
}

// ---------------------------------------------------------------------------------------------

int RefreshGate::WaitSeconds(s64 now_ms) const
{
  if (!m_used)
    return 0;
  // Never longer than the wait that was set, whatever the clock did.
  const s64 left = std::min(m_ready_ms - now_ms, m_wait_ms);
  return left <= 0 ? 0 : static_cast<int>((left + 999) / 1000);
}

void RefreshGate::Used(s64 now_ms)
{
  std::erase_if(m_times, [now_ms](s64 time) {
    return time > now_ms || now_ms - time >= REFRESH_BURST_WINDOW_MS;
  });
  m_times.push_back(now_ms);
  while (m_times.size() > REFRESH_BURST)
    m_times.pop_front();
  m_wait_ms = m_times.size() >= REFRESH_BURST ? REFRESH_LONG_WAIT_MS : REFRESH_WAIT_MS;
  m_ready_ms = now_ms + m_wait_ms;
  m_used = true;
}

// ---------------------------------------------------------------------------------------------

Client::Client(std::string site)
    : m_site(std::move(site)), m_transport(&NetworkTransport), m_stored(true)
{
  if (!SafeSite(m_site))
    return;
  if (const std::optional<Session> kept = SessionStore::Load(m_site))
  {
    m_name = kept->name;
    m_token = kept->token;
    NOTICE_LOG_FMT(NETPLAY, "Account: a kept session was found for this match server");
  }
}

Client::Client(std::string site, Transport transport)
    : m_site(std::move(site)), m_transport(std::move(transport)), m_stored(false)
{
}

std::string Client::Name() const
{
  std::lock_guard lock(m_mutex);
  return m_name;
}

bool Client::SignedIn() const
{
  std::lock_guard lock(m_mutex);
  return !m_token.empty();
}

std::string Client::Token() const
{
  std::lock_guard lock(m_mutex);
  return m_token;
}

void Client::Keep(const std::string& name, const std::string& token)
{
  {
    std::lock_guard lock(m_mutex);
    m_name = name;
    m_token = token;
  }
  if (!m_stored)
    return;
  if (token.empty())
    SessionStore::Clear(m_site);
  else if (!SessionStore::Save(m_site, Session{name, token}))
    NOTICE_LOG_FMT(NETPLAY, "Account: the session could not be kept on disk; it lasts until the "
                            "launcher closes");
}

void Client::Forget(bool keep_name)
{
  {
    std::lock_guard lock(m_mutex);
    Wipe(&m_token);
    m_avatar = -1;
    if (!keep_name)
      m_name.clear();
  }
  if (m_stored)
    SessionStore::Clear(m_site);
}

Result Client::Supported()
{
  if (!SafeSite(m_site))
    return UnsafeSite();
  const Request request{"GET", m_site + "/v1/status", {}, {}};
  const Reply reply = m_transport ? m_transport(request) : Reply{};
  if (reply.status == 0)
    return MadeHere("no-answer", "The server did not answer.");
  picojson::value parsed;
  const bool has = reply.status == 200 && Json::ParseJson(reply.body, &parsed) &&
                   parsed.is<picojson::object>() &&
                   ReplyFlag(parsed.get<picojson::object>(), "accounts");
  bool changed = false;
  {
    std::lock_guard lock(m_mutex);
    changed = std::exchange(m_supported, has ? 1 : -1) != (has ? 1 : -1);
    m_asked_ms = SteadyMs();
  }
  if (changed)
  {
    NOTICE_LOG_FMT(NETPLAY, "Account: this match server {} (status answered {})",
                   has ? "has accounts" : "has no accounts: sign-in and friends are off",
                   reply.status);
  }
  Result result;
  result.status = reply.status;
  result.ok = has;
  if (!has)
  {
    result.code = "unsupported";
    result.error = "Accounts are not available on this server.";
  }
  return result;
}

bool Client::AskSupported(Result* why)
{
  {
    std::lock_guard lock(m_mutex);
    // A "yes" is believed for a minute, like a "no" (review C3): the server may have been put
    // back to one without accounts, which must get no password and no token.
    if (m_supported == 1 && SteadyMs() - m_asked_ms < SUPPORTED_RECHECK_MS)
      return true;
    if (m_supported == -1 && SteadyMs() - m_asked_ms < UNSUPPORTED_RECHECK_MS)
    {
      *why = MadeHere("unsupported", "Accounts are not available on this server.");
      return false;
    }
  }
  *why = Supported();
  return why->ok;
}

Result Client::Call(const char* method, const char* path, std::string body, bool with_token,
                    std::string* answer)
{
  Result result;
  // An older server is sent no password and no token.
  if (!AskSupported(&result))
  {
    Wipe(&body);
    return result;
  }
  Request request{method, m_site + path, {}, std::move(body)};
  if (with_token)
  {
    request.bearer = Token();
    if (request.bearer.empty())
      return MadeHere("signin", "Sign in first.");
  }
  Reply reply = m_transport ? m_transport(request) : Reply{};
  Wipe(&request.body);
  Wipe(&request.bearer);

  result = {};
  result.status = reply.status;
  if (reply.status == 0)
  {
    NOTICE_LOG_FMT(NETPLAY, "Account: {} {}: no answer", method, path);
    return MadeHere("no-answer", "The server did not answer.");
  }
  picojson::value parsed;
  const bool object = Json::ParseJson(reply.body, &parsed) && parsed.is<picojson::object>();
  if (reply.status != 200 && reply.status != 201)
  {
    if (object)
    {
      result.code = ReplyWord(parsed.get<picojson::object>(), "code");
      result.error = ReplyText(parsed.get<picojson::object>(), "error", 200);
    }
    if (result.error.empty())
      result.error = StatusText(reply.status);
    NOTICE_LOG_FMT(NETPLAY, "Account: {} {}: answered {} ({})", method, path, reply.status,
                   result.code.empty() ? "no code" : result.code);
    // The token is no longer good (30 days without use, or signed out elsewhere).
    if (with_token && reply.status == 401 && result.code == "signin")
      Forget(true);
    return result;
  }
  if (!object)
  {
    NOTICE_LOG_FMT(NETPLAY, "Account: {} {}: answered {} with something that is not an object",
                   method, path, reply.status);
    return BadAnswer(reply.status);
  }
  result.ok = true;
  if (answer)
    *answer = std::move(reply.body);
  else
    Wipe(&reply.body);
  return result;
}

Result Client::SignIn(const char* path, const std::string& name, const std::string& password,
                      bool registering)
{
  if (!SafeSite(m_site))
    return UnsafeSite();
  // Entering is choosing a name: a new one, of 20 at most. (A name of 21 to 24 kept from before
  // is not entered again; it goes on playing as it is.)
  if (registering ? !ValidName(name) : !ValidNewGuestName(name))
  {
    return MadeHere("bad-name",
                 registering ? "A name with a password has 2 to 20 letters, digits, spaces or "
                               "_ - . and starts and ends with a letter or a digit." :
                               "A name has 1 to 20 characters.");
  }
  if ((registering || !password.empty()) && !ValidPassword(password))
    return MadeHere("bad-password", "A password has 5 to 128 characters.");

  // Reserved once, so that the password is not left behind in a smaller buffer.
  std::string body;
  body.reserve(32 + 6 * (name.size() + password.size()));
  body += "{\"name\":";
  Detail::AppendQuoted(&body, name);
  if (!password.empty())
  {
    body += ",\"password\":";
    Detail::AppendQuoted(&body, password);
  }
  body += '}';

  // Another session of this launcher ends first: no token is left alive on the server.
  if (SignedIn())
    SignOut();

  std::string answer;
  Result result = Call("POST", path, std::move(body), false, &answer);
  if (!result.ok)
    return result;
  picojson::value parsed;
  if (!Json::ParseJson(answer, &parsed) || !parsed.is<picojson::object>())
    return BadAnswer(result.status);
  const picojson::object& root = parsed.get<picojson::object>();
  // The server's spelling of the name (the account's, when it has one).
  std::string said = ReplyText(root, "name", 96);
  if (!ValidGuestName(said))
    said = name;
  std::string token;
  if (const picojson::value* const value = ReplyFind(root, "token");
      value && value->is<std::string>())
  {
    token = value->get<std::string>();
  }
  Wipe(&answer);
  const bool registered = registering || ReplyFlag(root, "registered");
  if (registered && !ValidToken(token))
  {
    NOTICE_LOG_FMT(NETPLAY, "Account: POST {}: a registered name came without a usable token",
                   path);
    return BadAnswer(result.status);
  }
  Keep(said, registered ? token : std::string());
  Wipe(&token);
  {
    // The account's avatar, when this server keeps them. A guest has none here.
    std::lock_guard lock(m_mutex);
    m_avatar = registered ? ReplyAvatar(root) : -1;
  }
  NOTICE_LOG_FMT(NETPLAY, "Account: {}: {}", registering ? "registered" : "entered",
                 registered ? "signed in, the name has a password" : "a guest name, no password");
  return result;
}

Result Client::Enter(const std::string& name, const std::string& password)
{
  return SignIn("/v1/account/enter", name, password, false);
}

Result Client::Register(const std::string& name, const std::string& password)
{
  return SignIn("/v1/account/register", name, password, true);
}

Result Client::SignOut()
{
  Result result;
  result.ok = true;
  if (SignedIn())
  {
    const Result told = Call("POST", "/v1/account/signout", "{}", true, nullptr);
    result.status = told.status;
    NOTICE_LOG_FMT(NETPLAY, "Account: signed out; the server {}",
                   told.ok ? "dropped the token" : "could not be told (the token ends by itself)");
  }
  Forget(false);
  return result;
}

Result Client::SetAvatar(int number)
{
  if (!ValidAvatar(number))
    return MadeHere("bad-avatar", "That picture cannot be chosen.");
  const Result result = Call("POST", "/v1/account/avatar",
                             "{\"avatar\":" + std::to_string(number) + "}", true, nullptr);
  if (result.ok)
  {
    std::lock_guard lock(m_mutex);
    if (!m_token.empty())
      m_avatar = number;
  }
  NOTICE_LOG_FMT(NETPLAY, "Account: the avatar was {} ({})",
                 result.ok ? "kept by the server" : "not kept by the server", result.status);
  return result;
}

int Client::Avatar() const
{
  std::lock_guard lock(m_mutex);
  return m_token.empty() ? -1 : m_avatar;
}

Result Client::Friends(std::vector<Friend>* friends, std::vector<std::string>* in,
                       std::vector<std::string>* out, FriendsExtra* extra)
{
  std::string answer;
  const Result result = Call("GET", "/v1/social/friends", {}, true, &answer);
  if (!result.ok)
    return result;
  std::vector<Friend> read_friends;
  std::vector<std::string> read_in, read_out;
  FriendsExtra read_extra;
  if (!ParseFriends(answer, &read_friends, &read_in, &read_out, &read_extra))
    return BadAnswer(result.status);
  if (read_extra.own_avatar >= 0)
  {
    // The server's word of this account's avatar (a kept session learns it here).
    std::lock_guard lock(m_mutex);
    if (!m_token.empty())
      m_avatar = read_extra.own_avatar;
  }
  if (extra)
    *extra = std::move(read_extra);
  if (friends)
    *friends = std::move(read_friends);
  if (in)
    *in = std::move(read_in);
  if (out)
    *out = std::move(read_out);
  return result;
}

Result Client::Named(const char* path, const std::string& name)
{
  if (!ValidGuestName(name))
    return MadeHere("bad-name", "That is not a name.");
  std::string body = "{\"name\":";
  Detail::AppendQuoted(&body, name);
  body += '}';
  return Call("POST", path, std::move(body), true, nullptr);
}

Result Client::Add(const std::string& name)
{
  return Named("/v1/social/add", name);
}

Result Client::Accept(const std::string& name)
{
  return Named("/v1/social/accept", name);
}

Result Client::Decline(const std::string& name)
{
  return Named("/v1/social/decline", name);
}

Result Client::Remove(const std::string& name)
{
  return Named("/v1/social/remove", name);
}

Result Client::Search(const std::string& q, std::vector<std::string>* names, bool* more)
{
  std::string_view text = q;
  while (!text.empty() && text.front() == ' ')
    text.remove_prefix(1);
  while (!text.empty() && text.back() == ' ')
    text.remove_suffix(1);
  const std::optional<size_t> count = Detail::Characters(text, false);
  if (!count || *count < SEARCH_MIN || *count > SEARCH_MAX)
    return MadeHere("short", "Type 2 to 20 characters of the name.");
  std::string body = "{\"q\":";
  Detail::AppendQuoted(&body, text);
  body += '}';
  std::string answer;
  const Result result = Call("POST", "/v1/social/search", std::move(body), true, &answer);
  if (!result.ok)
    return result;
  std::vector<std::string> read_names;
  bool read_more = false;
  if (!ParseSearch(answer, &read_names, &read_more))
    return BadAnswer(result.status);
  if (names)
    *names = std::move(read_names);
  if (more)
    *more = read_more;
  return result;
}
}  // namespace Orca::Account
