// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/AccountHooks.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QThreadPool>
#include <QTimer>
#include <QVBoxLayout>

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Common/TraversalClient.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Core.h"
#include "Core/NetPlayClient.h"
#include "Core/NetPlayServer.h"
#include "Core/System.h"

// ---- The seam to W2 (Core/Orca/Account). Of the windows' files only this one calls it (the
// ---- settings header reads its numbers). Written against W2's staged headers as they stood on
// ---- 2026-12-24 18:22 (Account.h 7672 bytes, Social.h 6799 bytes). What is used:
//   Account.h: ValidName, ValidGuestName, ValidPassword, SafeSite; RefreshGate::WaitSeconds(s64)
//     and ::Used(s64); Result{ok, status, code, error}; Friend{name, state, watch_id};
//     Client(std::string site) with Supported(), Enter(name, password), Register(name, password),
//     SignOut(), Friends(vector<Friend>*, vector<string>*, vector<string>*), Add, Accept, Decline,
//     Remove(name), Search(q, vector<string>*, bool*), Name(), SignedIn(), Token(). A Client keeps
//     its session itself (SessionStore) and may be called from several threads.
//   Social.h: Online(Friend), WatchIds(vector<Friend>), WatchInvite(int), ResultMessage(to, r),
//     ValidHostCode(code); struct Callbacks{OnInvited, OnResult, OnJoin, OnChanged, OnLink};
//     Live(std::string site, std::string token, Callbacks) with bool Invite(names, watch),
//     bool Answer(id, accept), bool HostCode(id, code), void SetState(state, room). The callbacks
//     come on the connection's thread; ~Live waits for that thread (about 2 s at most).
#include "Core/Orca/Account/Account.h"
#include "Core/Orca/Account/Social.h"

#include "DolphinQt/Account/AccountBadge.h"
#include "DolphinQt/Account/AccountLook.h"
#include "DolphinQt/Account/AccountSettings.h"
#include "DolphinQt/Account/AvatarPicker.h"
#include "DolphinQt/Account/FriendChatDialog.h"
#include "DolphinQt/Account/FriendsListDialog.h"
#include "DolphinQt/Account/GameProgram.h"
#include "DolphinQt/Account/InvitePopup.h"
#include "DolphinQt/Account/OnlineNowTab.h"
#include "DolphinQt/Account/SignInDialog.h"
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/NetPlay/MatchDialog.h"
#include "DolphinQt/NetPlay/NetPlaySetupDialog.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"
#include "DolphinQt/Settings.h"

namespace OA = Orca::Account;

struct AccountHooks::Live
{
  Live(const std::string& site, const std::string& token, OA::Callbacks callbacks)
      : live(site, token, std::move(callbacks))
  {
  }

  OA::Live live;
};

namespace
{
constexpr int POLL_MS = 2000;
constexpr int CODE_POLL_MS = 250;
// A server that gave no answer is asked again this long after; one without accounts, this long.
constexpr qint64 CHECK_AGAIN_MS = 30000;
constexpr qint64 CHECK_OLD_AGAIN_MS = 300000;
// One with accounts is asked again this often (review C3): it may have been put back to a server
// without them, which must get the ranked key again and no token.
constexpr qint64 CHECK_READY_AGAIN_MS = 60000;
// The friends list is asked at most this often without the player's own press of Refresh. With
// that button's ten seconds this stays under the server's 12 a minute.
constexpr qint64 QUIET_FETCH_MS = 10000;
// The names of invited friends are kept for the note line this long after the last invitation.
constexpr qint64 INVITED_KEPT_MS = 90000;
// The server is told this launcher's state again this often, changed or not.
constexpr qint64 STATE_AGAIN_MS = 30000;
// A name without a password that is kept from before may have 24 characters (the queue's rule
// until 2026-12-25) and goes on working. A new one has 20 at most: DoEnter refuses a longer one.
constexpr int GUEST_NAME_MOST = 24;
constexpr int ERROR_MOST = 200;
// Chat: how often what waits is looked at while something does; the most lines kept for the end of
// a game; the most lines of senders who are not on the list yet, and how long those are kept.
constexpr int CHAT_TICK_MS = 1000;
constexpr qsizetype CHAT_HELD_MOST = 500;
// Lines that were on their way when the server was told that CHAT_HELD_MOST wait are still taken:
// it passes on at most 30 in 10 seconds.
constexpr qsizetype CHAT_HELD_LATE = 40;
constexpr qsizetype CHAT_PARKED_MOST = 20;
constexpr qint64 CHAT_PARKED_MS = 60000;

// What MatchDialog's search thread reads (TokenFor, SendKey).
std::mutex s_shared_lock;
std::string s_shared_site;
std::string s_shared_token;
bool s_shared_ready = false;
// The server answered the question at all (review C6).
bool s_shared_known = false;

// The Refresh button's counting. Main thread only.
OA::RefreshGate s_gate;
// The chat lines this player sends, to all friends together. Main thread only.
OA::ChatGate s_chat_gate;
// Callbacks of a live connection that was closed since are dropped by this number.
int s_live_serial = 0;

qint64 NowMs()
{
  return QDateTime::currentMSecsSinceEpoch();
}

bool CodeOk(const QString& code)
{
  return OA::ValidHostCode(code.toStdString());
}

// The sentence for a refused call. `guest`: it was a try to play as a guest.
QString Sentence(const OA::Result& result, bool guest = false)
{
  if (result.ok)
    return QString();
  if (result.code == "no-answer")
    return AccountHooks::tr("Couldn't reach the match server.");
  if (result.code == "unsupported" || result.code == "unsafe-site")
    return AccountHooks::tr("Not available on this server.");
  if (result.code == "bad-name")
  {
    // The server's sentence, or the core's, when there is one.
    if (!result.error.empty())
      return QString::fromStdString(result.error).left(ERROR_MOST);
    return AccountHooks::tr("A name has 1 to 20 letters and digits. Letters with accents are "
                            "fine; spaces and signs are not.");
  }
  if (result.code == "bad-password")
  {
    // The server's own sentence when it gave one. The length is the only rule.
    if (result.status != 0 && !result.error.empty())
      return QString::fromStdString(result.error).left(ERROR_MOST);
    return AccountHooks::tr("A password has %1 to %2 characters.")
        .arg(AccountSettings::PASSWORD_LEAST)
        .arg(AccountSettings::PASSWORD_MOST);
  }
  if (result.code == "password")
  {
    // The owner's words (2026-12-25).
    return guest ? AccountHooks::tr("The name you chose is registered. If this is your account, "
                                    "log in using your password. If this is someone else's "
                                    "account, choose another name.") :
                   AccountHooks::tr("Wrong name or password.");
  }
  if (result.code == "taken")
  {
    // The server's sentence when it gave one (a reserved word).
    if (!result.error.empty())
      return QString::fromStdString(result.error).left(ERROR_MOST);
    return AccountHooks::tr("That name is taken.");
  }
  if (result.code == "exact")
    return AccountHooks::tr("Type the name exactly as on the ladder.");
  if (result.code == "signin")
    return AccountHooks::tr("Sign in first.");
  if (result.code == "no-account")
    return AccountHooks::tr("There is no account with that name.");
  if (result.code == "full")
    return AccountHooks::tr("The list is full.");
  if (result.code == "short")
  {
    return AccountHooks::tr("Type at least %1 letters.").arg(AccountSettings::SEARCH_LEAST_LETTERS);
  }
  if (result.status == 429)
    return AccountHooks::tr("Too many tries. Wait a little, then try again.");
  if (result.status == 503)
    return AccountHooks::tr("The match server is busy. Try again in a moment.");
  // The core's own sentence (English; never empty for a refusal).
  if (!result.error.empty())
    return QString::fromStdString(result.error).left(ERROR_MOST);
  return AccountHooks::tr("The match server refused (%1).").arg(result.status);
}

// A message that does not stop the window under it.
void Popup(QWidget* parent, const QString& text)
{
  auto* const box = new QMessageBox(QMessageBox::Information, AccountHooks::tr("Invitation"), text,
                                    QMessageBox::Ok, parent);
  box->setTextFormat(Qt::PlainText);
  // A check mark in front of "OK", as on the account windows' own OK button.
  HomeLook::MarkOk(box, parent, true);
  box->setAttribute(Qt::WA_DeleteOnClose);
  box->setModal(false);
  box->show();
  box->raise();
}

bool SameName(const QString& a, const QString& b)
{
  return a.compare(b, Qt::CaseInsensitive) == 0;
}

// How many chat lines wait for a game's end before the server is told that there is no room for
// more. A test's switch makes it smaller.
qsizetype ChatHeldMost()
{
  static const int asked = Chat::TestSwitch("ORCA_TEST_CHAT_HELD_MOST").toInt();
  return asked > 0 ? asked : CHAT_HELD_MOST;
}

// The avatar that `account` chose while its server kept none; -1: none waits for it. It is that
// account's alone: never a guest's choice, and never another account's, nor that of an account
// with the same name on another server (`site`).
int AvatarWaiting(const std::string& site, const QString& account)
{
  const int number = Config::Get(AccountSettings::AVATAR_WAITING);
  if (account.isEmpty() || !OA::ValidAvatar(number) ||
      Config::Get(AccountSettings::AVATAR_WAITS_ON) != site ||
      !SameName(QString::fromStdString(Config::Get(AccountSettings::AVATAR_WAITS_FOR)), account))
  {
    return -1;
  }
  return number;
}

void AvatarWaits(const std::string& site, const QString& account, int number)
{
  Config::SetBaseOrCurrent(AccountSettings::AVATAR_WAITS_ON, site);
  Config::SetBaseOrCurrent(AccountSettings::AVATAR_WAITS_FOR, account.toStdString());
  Config::SetBaseOrCurrent(AccountSettings::AVATAR_WAITING, number);
  Config::Save();
}

// A choice of `account` waits no more. One that waits for another account stays.
void AvatarWaitsNoMore(const std::string& site, const QString& account)
{
  if (AvatarWaiting(site, account) >= 0)
    AvatarWaits(std::string(), QString(), -1);
}

void RemoveName(QStringList* names, const QString& name)
{
  names->erase(std::remove_if(names->begin(), names->end(),
                              [&name](const QString& other) { return SameName(other, name); }),
               names->end());
}
}  // namespace

AccountHooks* AccountHooks::Instance()
{
  // Made by the first call, which the main window's tool bar makes on the main thread. It goes
  // with the application object.
  static AccountHooks* const instance = new AccountHooks;
  return instance;
}

AccountHooks::AccountHooks() : QObject(qApp)
{
  m_pool = new QThreadPool(this);
  m_pool->setMaxThreadCount(1);
  m_poll = new QTimer(this);
  m_poll->setInterval(POLL_MS);
  connect(m_poll, &QTimer::timeout, this, &AccountHooks::Poll);
  m_code_timer = new QTimer(this);
  m_code_timer->setInterval(CODE_POLL_MS);
  connect(m_code_timer, &QTimer::timeout, this, &AccountHooks::SendCodes);
  m_fetch_timer = new QTimer(this);
  m_fetch_timer->setSingleShot(true);
  connect(m_fetch_timer, &QTimer::timeout, this, &AccountHooks::FetchFriends);
  m_chat_timer = new QTimer(this);
  m_chat_timer->setInterval(CHAT_TICK_MS);
  connect(m_chat_timer, &QTimer::timeout, this, &AccountHooks::ChatTick);
  m_site = Site();
  m_poll->start();
  // Not from within the constructor: the first caller is still being made itself.
  QTimer::singleShot(0, this, &AccountHooks::CheckServer);
}

AccountHooks::~AccountHooks()
{
  StopLive();
  m_pool->waitForDone();
}

std::string AccountHooks::Site()
{
  return MatchServerSite(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER));
}

std::string AccountHooks::TokenFor(const std::string& site)
{
  const std::lock_guard lock(s_shared_lock);
  return s_shared_ready && site == s_shared_site ? s_shared_token : std::string();
}

bool AccountHooks::SendKey(const std::string& site)
{
  const std::lock_guard lock(s_shared_lock);
  return !(s_shared_ready && site == s_shared_site);
}

bool AccountHooks::ServerKnown(const std::string& site)
{
  const std::lock_guard lock(s_shared_lock);
  return s_shared_known && site == s_shared_site;
}

void AccountHooks::ServerDoubted(const std::string& site)
{
  {
    const std::lock_guard lock(s_shared_lock);
    if (site != s_shared_site)
      return;
    // At once, for the search thread: the key is sent again, no token is.
    s_shared_ready = false;
    s_shared_token.clear();
  }
  AccountHooks* const hooks = Instance();
  QueueOnObject(hooks, [hooks, site] {
    if (site != hooks->m_site || hooks->m_server != Server::Ready)
      return;
    NOTICE_LOG_FMT(COMMON, "Account: the match server refused a search without the ranked key; it "
                           "is taken to have no accounts and is asked again");
    hooks->StopLive();
    hooks->m_server = Server::Old;
    hooks->Share();
    emit hooks->Changed();
    hooks->CheckSoon();
  });
}

void AccountHooks::CheckSoon()
{
  CheckServer();
}

void AccountHooks::Share()
{
  const std::lock_guard lock(s_shared_lock);
  s_shared_site = m_site;
  s_shared_ready = Available();
  s_shared_known = m_server != Server::Unknown;
  s_shared_token = SignedIn() ? m_token : std::string();
}

int AccountHooks::Avatar() const
{
  if (SignedIn() && m_account_avatar >= 0)
    return OA::AvatarOrDefault(m_account_avatar);
  // This account's own choice that its server does not keep; otherwise the one of this PC.
  if (const int waiting = SignedIn() ? AvatarWaiting(m_site, m_name) : -1; waiting >= 0)
    return waiting;
  return OA::AvatarOrDefault(Config::Get(AccountSettings::AVATAR));
}

int AccountHooks::RequestAvatar(const QString& name) const
{
  return OA::AvatarOrDefault(m_request_avatars.value(name, OA::AVATAR_DEFAULT));
}

void AccountHooks::SetAvatar(int number)
{
  if (!OA::ValidAvatar(number) || number == Avatar())
    return;
  if (!SignedIn() || !m_client)
  {
    // A guest's choice is kept on this PC only.
    Config::SetBaseOrCurrent(AccountSettings::AVATAR, number);
    Config::Save();
    NOTICE_LOG_FMT(COMMON, "Account: avatar {} kept on this PC (not signed in)", number);
    emit Changed();
    return;
  }
  // Shown at once; the server is asked to keep it with the account.
  const int before = m_account_avatar;
  m_account_avatar = number;
  ++m_avatar_calls;
  emit Changed();
  const std::string site = m_site;
  const std::shared_ptr<OA::Client> client = m_client;
  // The choice belongs to this sign-in: if another account has signed in by the time the call's
  // turn comes, nothing is sent for it.
  const std::string token = m_token;
  m_pool->start([this, site, client, number, before, token] {
    const bool same = client->Token() == token;
    const OA::Result result = same ? client->SetAvatar(number) : OA::Result{};
    QueueOnObject(this, [this, site, client, number, before, token, same, result] {
      --m_avatar_calls;
      if (!same || site != m_site || client != m_client || !SignedIn() || m_token != token)
        return;
      if (result.ok)
      {
        NOTICE_LOG_FMT(COMMON, "Account: avatar {} kept by the server", number);
        m_account_avatar = number;
        // This is the newest choice: no older one of this account waits any more.
        AvatarWaitsNoMore(m_site, m_name);
      }
      else if (result.status == 404)
      {
        // A server of before avatars: the choice is kept on this PC, and nothing is said.
        NOTICE_LOG_FMT(COMMON, "Account: avatar {} kept on this PC (this server keeps no avatars)",
                       number);
        m_account_avatar = -1;
        // It is sent up once a server takes it (FetchFriends). Kept apart from the choice a guest
        // makes on this PC, which must not go to an account.
        AvatarWaits(m_site, m_name, number);
      }
      else if (!client->SignedIn())
      {
        SessionEnded(tr("Your sign-in ended. Sign in again."));
        return;
      }
      else
      {
        // Not kept (no answer, or refused): the picture friends see stays, and is shown again.
        NOTICE_LOG_FMT(COMMON, "Account: the avatar was not kept by the server ({} {})",
                       result.status, result.code);
        if (m_account_avatar == number)
          m_account_avatar = before;
      }
      emit Changed();
    });
  });
}

QString AccountHooks::PlayName() const
{
  if (!m_name.isEmpty())
    return m_name;
  std::string kept = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_NAME);
  if (kept.empty())
    kept = Config::Get(Config::NETPLAY_NICKNAME);
  const QString name = FirstCharacters(QString::fromStdString(kept).trimmed(), GUEST_NAME_MOST);
  return name.isEmpty() ? QStringLiteral("Player") : name;
}

bool AccountHooks::HasName()
{
  return Instance()->SignedIn() || !Config::Get(Config::NETPLAY_SUBSPACE_MATCH_NAME).empty() ||
         !Config::IsDefaultValue(Config::NETPLAY_NICKNAME);
}

QString AccountHooks::NameShown() const
{
  if (!HasName())
    return tr("Choose name");
  // A name without a password is a guest's (owner's wording).
  return SignedIn() ? m_name : tr("%1 (guest)").arg(PlayName());
}

QString AccountHooks::WhyNoFriends() const
{
  switch (m_server)
  {
  case Server::Unknown:
    return tr("The match server did not answer yet.");
  case Server::Old:
    return tr("Not available on this server.");
  case Server::Unsafe:
    return tr("Not available on this server: accounts need a secure (https) match server.");
  case Server::Ready:
    break;
  }
  return SignedIn() ? QString() : tr("Sign in to see your friends.");
}

bool AccountHooks::ValidName(const QString& name)
{
  return OA::ValidName(name.toStdString());
}

QString AccountHooks::Shown(const QString& name)
{
  const QString shown = FirstCharacters(name, GUEST_NAME_MOST);
  return shown.isEmpty() ? QStringLiteral("?") : shown;
}

QString AccountHooks::FirstCharacters(const QString& text, int most)
{
  qsizetype end = 0;
  for (int count = 0; end < text.size() && count < most; ++count)
  {
    const bool pair = text[end].isHighSurrogate() && end + 1 < text.size() &&
                      text[end + 1].isLowSurrogate();
    end += pair ? 2 : 1;
  }
  return text.left(end);
}

// ---- The server and the session ----

void AccountHooks::Poll()
{
  const std::string site = Site();
  const qint64 since_check = NowMs() - m_checked_ms;
  if (site != m_site)
  {
    NOTICE_LOG_FMT(COMMON, "Account: the match server changed");
    StopLive();
    m_client.reset();
    m_site = site;
    m_server = Server::Unknown;
    m_token.clear();
    m_name.clear();
    m_friends.clear();
    m_requests_in.clear();
    m_requests_out.clear();
    m_request_avatars.clear();
    m_account_avatar = -1;
    m_code_wanted.clear();
    m_accepted_id.clear();
    ClearChats();
    if (!m_watch_ids.isEmpty())
    {
      m_watch_ids.clear();
      emit FriendWatchIdsChanged(m_watch_ids);
    }
    m_checked_ms = 0;
    Share();
    emit Changed();
    emit FriendsChanged();
    CheckServer();
  }
  else if (!m_checking && ((m_server == Server::Unknown && since_check > CHECK_AGAIN_MS) ||
                           (m_server == Server::Old && since_check > CHECK_OLD_AGAIN_MS) ||
                           (m_server == Server::Ready && since_check > CHECK_READY_AGAIN_MS)))
  {
    CheckServer();
  }

  // A guest's name is whatever the name fields hold.
  if (m_token.empty())
  {
    std::string typed = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_NAME);
    if (typed.empty())
      typed = Config::Get(Config::NETPLAY_NICKNAME);
    const QString name = FirstCharacters(QString::fromStdString(typed).trimmed(), GUEST_NAME_MOST);
    if (name != m_name)
    {
      m_name = name;
      emit Changed();
    }
  }

  // The code of a room joined by hand, for inviting friends into it.
  const bool in_room = InRoom();
  if (!in_room)
  {
    m_room_code.clear();
  }
  else if (!m_was_in_room && m_room_code.isEmpty() && !Settings::Instance().GetNetPlayServer() &&
           Config::Get(Config::NETPLAY_TRAVERSAL_CHOICE) == "traversal")
  {
    const QString code = QString::fromStdString(Config::Get(Config::NETPLAY_HOST_CODE));
    if (CodeOk(code))
      m_room_code = code;
  }
  m_was_in_room = in_room;

  TellState(false);
}

void AccountHooks::CheckServer()
{
  if (m_checking)
    return;
  m_checking = true;
  m_checked_ms = NowMs();
  const std::string site = m_site;
  if (!OA::SafeSite(site))
  {
    ServerChecked(site, Server::Unsafe, nullptr);
    return;
  }
  // The client of a server that was asked before is kept: it holds the session.
  std::shared_ptr<OA::Client> client = m_client;
  m_pool->start([this, site, client]() mutable {
    // Made here, off the main thread: it reads the kept session from the disk.
    if (!client)
      client = std::make_shared<OA::Client>(site);
    const OA::Result result = client->Supported();
    const Server state = result.ok                     ? Server::Ready :
                         result.code == "unsupported"  ? Server::Old :
                         result.code == "unsafe-site"  ? Server::Unsafe :
                                                         Server::Unknown;
    QueueOnObject(this, [this, site, state, client] { ServerChecked(site, state, client); });
  });
}

void AccountHooks::ServerChecked(const std::string& site, Server state,
                                 std::shared_ptr<OA::Client> client)
{
  m_checking = false;
  if (site != m_site)
    return;
  const bool was_ready = m_server == Server::Ready;
  // Asked again while it has accounts (review C3): no answer this once changes nothing (it is
  // asked again in a minute); "no accounts" does.
  if (was_ready && state == Server::Unknown)
    return;
  const bool changed = m_server != state;
  m_server = state;
  if (client)
    m_client = std::move(client);
  static const char* const WORDS[] = {"gave no answer", "has no accounts", "is not https",
                                      "has accounts"};
  const bool kept = state == Server::Ready && m_client && m_client->SignedIn();
  if (changed)
  {
    NOTICE_LOG_FMT(COMMON, "Account: the match server {}; {}", WORDS[static_cast<int>(state)],
                   kept ? "signed in" : "not signed in");
  }
  if (!changed && state == Server::Ready)
  {
    // The same answer as a minute ago: nothing to do or to tell.
    return;
  }
  if (kept && m_token.empty())
  {
    // The session kept from the last run.
    m_token = m_client->Token();
    m_name = Shown(QString::fromStdString(m_client->Name()));
    // The account's avatar comes with the friends list asked for below.
    m_account_avatar = m_client->Avatar();
    Share();
    StartLive();
    FetchFriends();
  }
  else
  {
    if (state != Server::Ready && was_ready)
      StopLive();
    Share();
    // Back to a server with accounts while the sign-in is still held (review C3).
    if (state == Server::Ready && SignedIn() && !m_live)
    {
      StartLive();
      FetchFriends();
    }
  }
  emit Changed();
}

void AccountHooks::Enter(const QString& name, const QString& password)
{
  DoEnter(name, password, false);
}

void AccountHooks::Register(const QString& name, const QString& password)
{
  DoEnter(name, password, true);
}

void AccountHooks::DoEnter(const QString& name_typed, const QString& password, bool to_register)
{
  const QString name = name_typed.trimmed();
  const bool guest = password.isEmpty() && !to_register;
  if (name.isEmpty())
  {
    emit EnterDone(false, tr("Type a name first."));
    return;
  }
  std::string name_bytes = name.toStdString();
  std::string password_bytes = password.toStdString();
  // The core and the server check again; this saves a request and gives the sentence at once.
  // Which letters it may have the server says (a name of before may have others). One without
  // accounts is not asked: there the rule is applied here, but for the name played under now.
  if (!OA::ValidNewGuestName(name_bytes) || (!Available() && !OA::ValidName(name_bytes) && !SameName(name, PlayName())))
  {
    OA::Result bad;
    bad.code = "bad-name";
    emit EnterDone(false, Sentence(bad));
    return;
  }
  if (!guest && !OA::ValidPassword(password_bytes))
  {
    std::fill(password_bytes.begin(), password_bytes.end(), '\0');
    OA::Result bad;
    bad.code = to_register ? "bad-password" : "password";
    emit EnterDone(false, Sentence(bad), !to_register);
    return;
  }

  const auto take_name = [this](const QString& taken) {
    m_name = taken;
    ++m_name_serial;
    Config::SetBaseOrCurrent(Config::NETPLAY_NICKNAME, taken.toStdString());
    Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_NAME, taken.toStdString());
    Config::Save();
  };

  if (!Available() || !m_client)
  {
    // A server without accounts: a guest plays as before, under the typed name.
    std::fill(password_bytes.begin(), password_bytes.end(), '\0');
    if (!guest)
    {
      emit EnterDone(false, WhyNoFriends());
      return;
    }
    take_name(name);
    NOTICE_LOG_FMT(COMMON, "Account: playing as a guest (the server has no accounts to ask)");
    emit Changed();
    emit EnterDone(true, QString());
    return;
  }

  const std::string site = m_site;
  const std::shared_ptr<OA::Client> client = m_client;
  // Its invitations and state belong to the session that ends with this call.
  StopLive();
  const int guest_avatar = OA::AvatarOrDefault(Config::Get(AccountSettings::AVATAR));
  m_pool->start(
      [this, site, client, name_bytes, password_bytes = std::move(password_bytes), to_register,
       guest, take_name, guest_avatar]() mutable {
        const OA::Result result = to_register ? client->Register(name_bytes, password_bytes) :
                                                client->Enter(name_bytes, password_bytes);
        // A guest who registers takes the avatar chosen on this PC along (the new account has
        // .000). A server of before avatars does not take it: it stays on this PC.
        const bool avatar_waits = to_register && result.ok &&
                                  guest_avatar != OA::AVATAR_DEFAULT &&
                                  client->SetAvatar(guest_avatar).status == 404;
        // The password is not kept longer than the call.
        std::fill(password_bytes.begin(), password_bytes.end(), '\0');
        QueueOnObject(this, [this, site, client, result, name_bytes, to_register, guest,
                             take_name, avatar_waits, guest_avatar] {
          if (site != m_site || client != m_client)
          {
            emit EnterDone(false, tr("The match server changed. Try again."));
            return;
          }
          // The core ends a session it had when the new name is taken, not when it is refused.
          const bool signed_in = client->SignedIn();
          m_token = signed_in ? client->Token() : std::string();
          m_account_avatar = signed_in ? client->Avatar() : -1;
          if (!result.ok)
          {
            NOTICE_LOG_FMT(COMMON, "Account: {} refused ({} {})",
                           to_register ? "register" : guest ? "guest" : "sign-in", result.status,
                           result.code);
            if (!signed_in)
            {
              // Clears the lists and tells the windows.
              SessionEnded(QString());
            }
            else
            {
              // Refused before the core touched the session: it goes on as it was.
              if (!m_live)
                StartLive();
              Share();
              emit Changed();
            }
            emit EnterDone(false, Sentence(result, guest), result.code == "password",
                           result.code == "taken");
            return;
          }
          const std::string said = client->Name();
          take_name(signed_in ? Shown(QString::fromStdString(said)) :
                                FirstCharacters(
                                    QString::fromStdString(said.empty() ? name_bytes : said),
                                    GUEST_NAME_MOST));
          Share();
          NOTICE_LOG_FMT(COMMON, "Account: {}",
                         to_register ? "registered and signed in" :
                         signed_in   ? "signed in" :
                                       "playing as a guest");
          m_friends.clear();
          m_requests_in.clear();
          m_requests_out.clear();
          m_request_avatars.clear();
          ClearChats();
          if (avatar_waits)
            AvatarWaits(m_site, m_name, guest_avatar);
          if (signed_in)
          {
            StartLive();
            FetchFriends();
          }
          emit Changed();
          emit FriendsChanged();
          emit EnterDone(true, QString());
        });
      });
}

void AccountHooks::SignOut()
{
  if (!SignedIn() || !m_client)
  {
    emit EnterDone(true, QString());
    return;
  }
  // The avatar stays and the name goes (the owner, 2026-12-26). Before SessionEnded, which forgets
  // the account's avatar and has the name shown anew.
  Config::SetBaseOrCurrent(AccountSettings::AVATAR, Avatar());
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_NAME, std::string());
  Config::SetBaseOrCurrent(Config::NETPLAY_NICKNAME, Config::NETPLAY_NICKNAME.GetDefaultValue());
  Config::Save();
  // The server forgets the token, and this PC does (Client::SignOut does both).
  const std::shared_ptr<OA::Client> client = m_client;
  m_pool->start([client] { client->SignOut(); });
  NOTICE_LOG_FMT(COMMON, "Account: signed out; the name is gone from this PC, the avatar stays");
  SessionEnded(QString());
  emit EnterDone(true, QString());
}

void AccountHooks::SessionEnded(const QString& why)
{
  StopLive();
  m_token.clear();
  m_name.clear();
  m_friends.clear();
  m_requests_in.clear();
  m_requests_out.clear();
  m_request_avatars.clear();
  m_account_avatar = -1;
  m_code_wanted.clear();
  m_accepted_id.clear();
  m_invited.clear();
  m_invited_watch.clear();
  ClearChats();
  m_fetch_timer->stop();
  if (!m_watch_ids.isEmpty())
  {
    m_watch_ids.clear();
    emit FriendWatchIdsChanged(m_watch_ids);
  }
  Share();
  emit Changed();
  emit FriendsChanged();
  if (!why.isEmpty())
    Tell(why);
}

void AccountHooks::StartLive()
{
  StopLive();
  if (!SignedIn())
    return;
  const int serial = ++s_live_serial;
  // Each callback comes on the connection's thread: it is handed to the main thread, and dropped
  // there if this connection was closed in between. None of them waits for anything.
  OA::Callbacks calls;
  calls.OnInvited = [this, serial](const std::string& id, const std::string& from, bool watch,
                                   int seconds) {
    QueueOnObject(this, [this, serial, id = QString::fromStdString(id),
                         from = QString::fromStdString(from), watch, seconds] {
      if (serial == s_live_serial && m_live)
        Invited(id, from, watch, seconds);
    });
  };
  calls.OnResult = [this, serial](const std::string& id, const std::string& to,
                                  const std::string& word) {
    QueueOnObject(this, [this, serial, id = QString::fromStdString(id),
                         to = QString::fromStdString(to), word = QString::fromStdString(word)] {
      if (serial == s_live_serial && m_live)
        InviteResult(id, to, word);
    });
  };
  calls.OnJoin = [this, serial](const std::string& id, const std::string& code, bool watch) {
    QueueOnObject(this, [this, serial, id = QString::fromStdString(id),
                         code = QString::fromStdString(code), watch] {
      if (serial == s_live_serial && m_live)
        Join(id, code, watch);
    });
  };
  calls.OnChanged = [this, serial] {
    QueueOnObject(this, [this, serial] {
      if (serial == s_live_serial && m_live)
        RefreshQuietly();
    });
  };
  calls.OnLink = [this, serial](bool up) {
    QueueOnObject(this, [this, serial, up] {
      if (serial != s_live_serial || !m_live)
        return;
      NOTICE_LOG_FMT(COMMON, "Account: the live connection is {}", up ? "up" : "lost");
      // What changed while it was down is not told again: the list is asked.
      if (up)
        RefreshQuietly();
      else
        ChatNotSent();
      emit ChatLinkChanged();
    });
  };
  calls.OnChat = [this, serial](const std::string& from, const std::string& text) {
    QueueOnObject(this, [this, serial, from = QString::fromStdString(from),
                         text = QString::fromStdString(text)] {
      if (serial == s_live_serial && m_live)
        ChatArrived(from, text);
    });
  };
  calls.OnChatResult = [this, serial](u32 number, const std::string& word) {
    QueueOnObject(this, [this, serial, number, word = QString::fromStdString(word)] {
      if (serial == s_live_serial && m_live)
        ChatResult(number, word);
    });
  };
  // The server refused something over the live connection (review F3). After "signin" the core
  // makes no connection again: the session is over here too, and the player is told.
  calls.OnRefused = [this, serial](const std::string& code, const std::string& error) {
    QueueOnObject(this, [this, serial, code, text = QString::fromStdString(error)] {
      if (serial != s_live_serial || !m_live)
        return;
      const bool signin = code == "signin", rate = code == "rate";
      NOTICE_LOG_FMT(COMMON, "Account: the live connection was refused: {}",
                     signin ? "the sign-in has ended" : rate ? "too many invitations" :
                                                               "another reason");
      if (signin)
      {
        // This PC forgets the token the server no longer takes.
        if (const std::shared_ptr<OA::Client> client = m_client)
          m_pool->start([client] { client->SignOut(); });
        SessionEnded(tr("Your sign-in ended. Sign in again."));
      }
      else if (rate)
      {
        Tell(tr("Too many invitations. Wait a little, then try again."));
      }
      else
      {
        Tell(text.isEmpty() ? tr("The match server refused that.") : text.left(ERROR_MOST));
      }
    });
  };
  m_live = std::make_unique<Live>(m_site, m_token, std::move(calls));
  m_state_told.clear();
  TellState(true);
}

void AccountHooks::StopLive()
{
  ++s_live_serial;
  m_state_told.clear();
  if (!m_live)
    return;
  ChatNotSent();
  // Closing waits for the connection's thread (about 2 s at most), so it is done on the worker
  // thread, never on the window's (review F4). Its callbacks are dropped from now by the number
  // above. The box makes sure the closing happens there whoever lets go of it last; the
  // destructor of this object waits for the worker.
  const auto box = std::make_shared<std::unique_ptr<Live>>(std::move(m_live));
  m_live.reset();
  m_pool->start([box] { box->reset(); });
  emit ChatLinkChanged();
}

// ---- Friends ----

int AccountHooks::RefreshWait() const
{
  return std::max(0, s_gate.WaitSeconds(static_cast<s64>(NowMs())));
}

void AccountHooks::RefreshByUser()
{
  if (!SignedIn() || RefreshWait() > 0)
    return;
  s_gate.Used(static_cast<s64>(NowMs()));
  m_fetch_timer->stop();
  FetchFriends();
}

void AccountHooks::RefreshQuietly(qint64 every_ms)
{
  if (!SignedIn())
    return;
  const qint64 since = NowMs() - m_fetched_ms;
  // A caller that comes again and again by itself (the Spectate window's own refresh) asks less
  // often, and sets no timer: it comes again anyway.
  if (every_ms > QUIET_FETCH_MS)
  {
    if (since >= every_ms)
      FetchFriends();
    return;
  }
  if (since >= QUIET_FETCH_MS)
    FetchFriends();
  else if (!m_fetch_timer->isActive())
    m_fetch_timer->start(static_cast<int>(QUIET_FETCH_MS - since));
}

void AccountHooks::FetchFriends()
{
  if (!SignedIn() || !m_client)
    return;
  if (m_fetching)
  {
    m_fetch_again = true;
    return;
  }
  m_fetching = true;
  m_fetch_again = false;
  m_fetched_ms = NowMs();
  const qint64 asked_ms = m_fetched_ms;
  const std::string site = m_site;
  const std::shared_ptr<OA::Client> client = m_client;
  m_pool->start([this, site, client, asked_ms] {
    std::vector<OA::Friend> friends;
    std::vector<std::string> in, out;
    OA::FriendsExtra extra;
    const OA::Result result = client->Friends(&friends, &in, &out, &extra);
    QueueOnObject(this, [this, site, client, result, friends, in, out, extra, asked_ms] {
      m_fetching = false;
      if (site != m_site || client != m_client || !SignedIn())
        return;
      if (!result.ok)
      {
        NOTICE_LOG_FMT(COMMON, "Account: the friends list was refused ({} {})", result.status,
                       result.code);
        // The core drops a token the server no longer takes.
        if (!client->SignedIn())
          SessionEnded(tr("Your sign-in ended. Sign in again."));
        else
          Tell(Sentence(result));
        return;
      }
      m_friends.clear();
      for (const OA::Friend& one : friends)
      {
        AccountFriend row;
        row.name = Shown(QString::fromStdString(one.name));
        row.state = QString::fromStdString(one.state);
        row.watch_id = QString::fromStdString(one.watch_id);
        row.online = OA::Online(one);
        row.avatar = OA::AvatarOrDefault(one.avatar);
        m_friends.push_back(row);
      }
      // Those who are online first, then by name.
      std::stable_sort(m_friends.begin(), m_friends.end(),
                       [](const AccountFriend& a, const AccountFriend& b) {
                         if (a.online != b.online)
                           return a.online;
                         return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
                       });
      QSet<QString> ids;
      for (const std::string& id : OA::WatchIds(friends))
        ids.insert(QString::fromStdString(id));
      m_requests_in.clear();
      m_request_avatars.clear();
      for (size_t i = 0; i < in.size(); ++i)
      {
        m_requests_in.push_back(Shown(QString::fromStdString(in[i])));
        if (i < extra.in_avatars.size())
          m_request_avatars.insert(m_requests_in.back(), extra.in_avatars[i]);
      }
      m_requests_out.clear();
      for (size_t i = 0; i < out.size(); ++i)
      {
        m_requests_out.push_back(Shown(QString::fromStdString(out[i])));
        if (i < extra.out_avatars.size())
          m_request_avatars.insert(m_requests_out.back(), extra.out_avatars[i]);
      }
      // This account's own avatar as the server keeps it (a kept session learns it here). Not
      // while a choice is on its way to the server: this answer may be older than that.
      if (extra.own_avatar >= 0 && m_avatar_calls == 0 && extra.own_avatar != m_account_avatar)
      {
        m_account_avatar = extra.own_avatar;
        emit Changed();
      }
      // A choice this account made while its server kept no avatars goes up now that one does.
      if (extra.own_avatar >= 0 && m_avatar_calls == 0 &&
          AvatarWaiting(m_site, m_name) >= 0)
      {
        const int chosen = AvatarWaiting(m_site, m_name);
        if (chosen == m_account_avatar)
        {
          AvatarWaitsNoMore(m_site, m_name);
        }
        else
        {
          NOTICE_LOG_FMT(COMMON, "Account: avatar {} that waited on this PC is sent up", chosen);
          SetAvatar(chosen);
        }
      }
      NOTICE_LOG_FMT(COMMON, "Account: {} friends, {} requests to answer, {} asked",
                     m_friends.size(), m_requests_in.size(), m_requests_out.size());
      emit FriendsChanged();
      if (ids != m_watch_ids)
      {
        m_watch_ids = ids;
        emit FriendWatchIdsChanged(m_watch_ids);
      }
      ChatListCame(asked_ms);
      if (m_fetch_again)
        RefreshQuietly();
    });
  });
}

void AccountHooks::Social(const QString& what, const QString& name)
{
  if (!SignedIn() || !m_client)
  {
    emit SocialDone(what, name, false, WhyNoFriends());
    return;
  }
  const std::string site = m_site;
  const std::shared_ptr<OA::Client> client = m_client;
  const std::string name_bytes = name.toStdString();
  m_pool->start([this, site, client, what, name, name_bytes] {
    OA::Result result;
    if (what == QStringLiteral("add"))
      result = client->Add(name_bytes);
    else if (what == QStringLiteral("accept"))
      result = client->Accept(name_bytes);
    else if (what == QStringLiteral("decline"))
      result = client->Decline(name_bytes);
    else if (what == QStringLiteral("remove"))
      result = client->Remove(name_bytes);
    QueueOnObject(this, [this, site, client, what, name, result] {
      if (site != m_site || client != m_client)
        return;
      NOTICE_LOG_FMT(COMMON, "Account: {} a friend: {} ({} {})", what.toStdString(),
                     result.ok ? "done" : "refused", result.status, result.code);
      if (result.ok)
      {
        // What is sure is shown at once; the rest comes with the list.
        if (what == QStringLiteral("remove"))
        {
          m_friends.erase(std::remove_if(m_friends.begin(), m_friends.end(),
                                         [&name](const AccountFriend& one) {
                                           return SameName(one.name, name);
                                         }),
                          m_friends.end());
          RemoveName(&m_requests_out, name);
        }
        else if (what == QStringLiteral("accept") || what == QStringLiteral("decline"))
        {
          RemoveName(&m_requests_in, name);
        }
        emit FriendsChanged();
        // Soon, not at once: the list has a limit of its own at the server.
        m_fetched_ms = std::min(m_fetched_ms, NowMs() - QUIET_FETCH_MS + 2000);
        RefreshQuietly();
      }
      else if (SignedIn() && !client->SignedIn())
      {
        SessionEnded(tr("Your sign-in ended. Sign in again."));
      }
      emit SocialDone(what, name, result.ok, Sentence(result));
    });
  });
}

void AccountHooks::Search(const QString& text_typed)
{
  const QString text = text_typed.trimmed();
  if (!SignedIn() || !m_client)
  {
    emit SearchDone(text, {}, false, WhyNoFriends());
    return;
  }
  if (text.size() < AccountSettings::SEARCH_LEAST_LETTERS)
  {
    OA::Result bad;
    bad.code = "short";
    emit SearchDone(text, {}, false, Sentence(bad));
    return;
  }
  const std::string site = m_site;
  const std::shared_ptr<OA::Client> client = m_client;
  const std::string wanted = FirstCharacters(text, AccountSettings::NAME_MOST).toStdString();
  m_pool->start([this, site, client, text, wanted] {
    std::vector<std::string> names;
    bool more = false;
    const OA::Result result = client->Search(wanted, &names, &more);
    QueueOnObject(this, [this, site, client, text, result, names, more] {
      if (site != m_site || client != m_client)
      {
        emit SearchDone(text, {}, false, tr("The match server changed. Try again."));
        return;
      }
      QStringList found;
      for (const std::string& name : names)
        found.push_back(Shown(QString::fromStdString(name)));
      NOTICE_LOG_FMT(COMMON, "Account: a search of {} letters: {} names{} ({} {})", text.size(),
                     found.size(), more ? ", and more" : "", result.status, result.code);
      emit SearchDone(text, found, result.ok && more, Sentence(result));
    });
  });
}

// ---- This launcher's state, and its room ----

bool AccountHooks::InRoom() const
{
  return Settings::Instance().GetNetPlayClient() != nullptr;
}

int AccountHooks::PlayersInRoom(const QStringList& invited) const
{
  const auto client = Settings::Instance().GetNetPlayClient();
  if (!client)
    return 0;
  // Those with a controller port; a spectator has none.
  const NetPlay::PadMappingArray ports = client->GetPadMapping();
  std::vector<std::pair<u8, std::string>> lobby;
  for (const NetPlay::Player& player : client->GetPlayersCopy())
    lobby.emplace_back(player.pid, player.name);
  std::vector<std::string> names;
  for (const QString& name : invited)
    names.push_back(name.toStdString());
  const int players = OA::CountPlayers(ports, lobby, names);
  NOTICE_LOG_FMT(COMMON,
                 "Account: inviting into a room: ports {} {} {} {}, {} in the lobby, counted as {} "
                 "players: {}",
                 ports[0], ports[1], ports[2], ports[3], lobby.size(), players,
                 OA::WatchInvite(players) ? "to watch" : "to play");
  return players;
}

QString AccountHooks::RoomCode() const
{
  if (Settings::Instance().GetNetPlayServer())
  {
    // The host's own code, once the traversal server gave it (as the room window shows it).
    if (!Common::g_TraversalClient || !Common::g_TraversalClient->IsConnected())
      return QString();
    const auto id = Common::g_TraversalClient->GetHostID();
    const QString code =
        QString::fromLatin1(id.data(), static_cast<qsizetype>(qstrnlen(id.data(), id.size())));
    return CodeOk(code) ? code : QString();
  }
  if (Settings::Instance().GetNetPlayClient())
    return m_room_code;
  return QString();
}

void AccountHooks::SetPlaying(bool playing, const std::string& room)
{
  m_playing = playing;
  m_play_room = playing ? room : std::string();
  NOTICE_LOG_FMT(COMMON, "Account: a game {} here", playing ? "began" : "ended");
  TellState(false);
}

void AccountHooks::TellState(bool force)
{
  if (!m_live)
    return;
  // "In a match" is: a game is running (the contract's owner's call 8).
  const bool game = m_playing || !Core::IsUninitialized(Core::System::GetInstance());
  const QString state =
      game ? QStringLiteral("match") : InRoom() ? QStringLiteral("room") : QStringLiteral("idle");
  // A replay or a watched game is no match (invitations go on as they did), but a friend who
  // writes is told that a game runs here.
  const bool other_game = !game && GameProgramRuns();
  const qint64 now = NowMs();
  // As many chat lines as can be held wait for the game's end: the next friend who writes is told
  // that the line was not sent, not that it waits.
  const bool full = m_chat_held.size() >= ChatHeldMost();
  if (!force && state == m_state_told && other_game == m_game_told && full == m_full_told &&
      now - m_state_told_ms < STATE_AGAIN_MS)
  {
    return;
  }
  if (state != m_state_told || other_game != m_game_told || full != m_full_told)
  {
    NOTICE_LOG_FMT(COMMON, "Account: state told to the server: {}{}{}", state.toStdString(),
                   other_game ? ", a game program runs" : "",
                   full ? ", no more chat lines can wait" : "");
  }
  m_state_told = state;
  m_game_told = other_game;
  m_full_told = full;
  m_state_told_ms = now;
  m_live->live.SetState(state.toStdString(), game ? m_play_room : std::string(), other_game,
                         full);
}

// ---- Chat with a friend ----

bool AccountHooks::GameRunning() const
{
  return m_playing || !Core::IsUninitialized(Core::System::GetInstance()) || GameProgramRuns();
}

QString AccountHooks::ChatKey(const QString& name)
{
  return name.toLower();
}

bool AccountHooks::IsFriend(const QString& name) const
{
  return std::any_of(m_friends.begin(), m_friends.end(),
                     [&name](const AccountFriend& one) { return SameName(one.name, name); });
}

AccountHooks::Chat& AccountHooks::ChatOf(const QString& name)
{
  Chat& chat = m_chats[ChatKey(name)];
  if (!chat.model)
  {
    chat.name = name;
    chat.model = new ChatModel(ChatModel::Mode::Friend, this);
    connect(chat.model, &ChatModel::UnreadChanged, this, &AccountHooks::ChatsChanged);
  }
  return chat;
}

int AccountHooks::ChatUnread(const QString& name) const
{
  const auto chat = m_chats.find(ChatKey(name));
  return chat == m_chats.end() ? 0 : chat->second.model->Unread();
}

QString AccountHooks::WhyNoChat(const QString& name) const
{
  if (const QString why = WhyNoFriends(); !why.isEmpty())
    return why;
  if (!IsFriend(name))
    return tr("%1 is not on your friends list.").arg(Shown(name));
  if (!m_live || !m_live->live.Connected())
    return tr("Not connected to the match server right now.");
  if (!m_live->live.HasChat())
    return tr("The server does not have chat yet.");
  return QString();
}

void AccountHooks::ShowChat(const QString& name)
{
  if (!SignedIn() || !IsFriend(name))
    return;
  Chat& chat = ChatOf(name);
  if (!chat.window)
  {
    // Over the main window, not over the list it was opened from: it stays when that is closed.
    QWidget* const parent = m_main;
    chat.window = new FriendChatDialog(chat.name, chat.model, parent);
    if (parent)
    {
      // Each a little further, so that a second friend's window does not hide the first one's.
      const int step = 28 * static_cast<int>((m_chats.size() - 1) % 6);
      const QRect over = parent->frameGeometry();
      const QSize size = chat.window->size();
      chat.window->move(over.center() - QPoint(size.width() / 2, size.height() / 2) +
                        QPoint(step, step));
    }
  }
  chat.window->Open();
}

bool AccountHooks::SendChat(const QString& name, const QString& text, QString* problem)
{
  const QString clean = ::Chat::CleanText(text, ::Chat::MAX_BYTES);
  if (clean.isEmpty())
    return true;
  *problem = WhyNoChat(name);
  if (!problem->isEmpty())
    return false;
  if (clean.toUcs4().size() > static_cast<qsizetype>(OA::CHAT_CHARACTERS) ||
      clean.toUtf8().size() > static_cast<qsizetype>(OA::CHAT_BYTES))
  {
    *problem = tr("That message is too long.");
    return false;
  }
  if (!s_chat_gate.Take(static_cast<s64>(NowMs())))
  {
    *problem = tr("You are sending too fast.");
    return false;
  }
  const quint32 number = ++m_chat_number;
  if (!m_live->live.Chat(name.toStdString(), number, clean.toStdString()))
  {
    *problem = tr("Not connected to the match server right now.");
    return false;
  }
  m_chat_sent[number] = {ChatKey(name), NowMs()};
  m_chat_timer->start();
  ChatOf(name).model->AddOwn(m_name, clean);
  return true;
}

void AccountHooks::ChatResult(quint32 number, const QString& word)
{
  const auto sent = m_chat_sent.find(number);
  if (sent == m_chat_sent.end())
    return;
  const auto chat = m_chats.find(sent->second.first);
  m_chat_sent.erase(sent);
  NOTICE_LOG_FMT(COMMON, "Account: a chat line sent from here: {}", word.toStdString());
  if (chat == m_chats.end())
    return;
  const std::string line = OA::ChatSentence(chat->second.name.toStdString(), word.toStdString());
  if (!line.empty())
    chat->second.model->AddLocal(ChatKind::System, QString::fromStdString(line));
}

void AccountHooks::ChatNotSent()
{
  // The connection is gone: no answer comes for these any more.
  while (!m_chat_sent.empty())
    ChatResult(m_chat_sent.begin()->first, QStringLiteral("no-answer"));
}

void AccountHooks::ChatArrived(const QString& from, const QString& text)
{
  const ChatLineIn line{Shown(from), text, NowMs()};
  // While a game runs nothing is shown, counted or flashed. Behind lines that wait already, too:
  // they keep their order.
  if (!m_chat_held.isEmpty() || GameRunning())
  {
    if (m_chat_held.size() >= ChatHeldMost() + CHAT_HELD_LATE)
    {
      NOTICE_LOG_FMT(COMMON, "Account: a chat line dropped: {} wait already", m_chat_held.size());
      return;
    }
    m_chat_held.push_back(line);
    NOTICE_LOG_FMT(COMMON, "Account: a chat line waits for the game's end ({} wait)",
                   m_chat_held.size());
    if (m_chat_held.size() >= ChatHeldMost())
      TellState(false);
    m_chat_timer->start();
    return;
  }
  if (ChatDeliver(line))
    ChatFlash();
  else
    ChatPark(line);
}

bool AccountHooks::ChatDeliver(const ChatLineIn& line)
{
  if (!IsFriend(line.from))
    return false;
  Chat& chat = ChatOf(line.from);
  chat.model->AddPlayer(ChatKey(line.from), chat.name, line.text);
  return true;
}

void AccountHooks::ChatPark(const ChatLineIn& line)
{
  // Not on this PC's list: a new friend whose list is on its way, or nobody who may write here.
  // The list decides (ChatListCame).
  if (m_chat_parked.size() >= CHAT_PARKED_MOST)
  {
    NOTICE_LOG_FMT(COMMON, "Account: a chat line dropped: its sender is not on the friends list");
    return;
  }
  m_chat_parked.push_back(line);
  m_chat_timer->start();
  RefreshQuietly();
}

void AccountHooks::ChatListCame(qint64 asked_ms)
{
  const QList<ChatLineIn> parked = std::exchange(m_chat_parked, {});
  bool any = false;
  for (const ChatLineIn& line : parked)
  {
    if (ChatDeliver(line))
      any = true;
    else if (asked_ms > line.at_ms)
      NOTICE_LOG_FMT(COMMON, "Account: a chat line dropped: its sender is not on the friends list");
    else
      m_chat_parked.push_back(line);
  }
  if (!m_chat_parked.isEmpty())
    RefreshQuietly();
  if (any)
    ChatFlash();
  // Of somebody who is no friend any more nothing is unread: there is no cell to open it from.
  for (auto& [key, chat] : m_chats)
  {
    if (!IsFriend(chat.name))
      chat.model->MarkRead();
  }
}

void AccountHooks::ChatFlash()
{
  // The taskbar button only: no sound, and no window takes the keyboard. Not for what the player
  // reads as it comes.
  const bool unread = std::any_of(m_chats.begin(), m_chats.end(),
                                  [](const auto& chat) { return chat.second.model->Unread() > 0; });
  if (!unread || !m_main)
    return;
  NOTICE_LOG_FMT(COMMON, "Account: a new chat line: the taskbar button flashes");
  QApplication::alert(m_main);
}

void AccountHooks::ChatTick()
{
  const qint64 now = NowMs();
  // Sent lines the server did not answer.
  std::vector<quint32> late;
  for (const auto& [number, sent] : m_chat_sent)
  {
    if (now - sent.second >= OA::CHAT_ANSWER_MS || now < sent.second)
      late.push_back(number);
  }
  for (const quint32 number : late)
    ChatResult(number, QStringLiteral("no-answer"));
  // The game has ended: all that waited comes at once, and is told once.
  if (!m_chat_held.isEmpty() && !GameRunning())
  {
    const QList<ChatLineIn> held = std::exchange(m_chat_held, {});
    NOTICE_LOG_FMT(COMMON, "Account: the game ended: {} chat lines that waited are shown",
                   held.size());
    bool any = false;
    for (const ChatLineIn& line : held)
    {
      if (ChatDeliver(line))
        any = true;
      else
        ChatPark(line);
    }
    if (any)
      ChatFlash();
    // There is room again.
    TellState(false);
  }
  m_chat_parked.removeIf([now](const ChatLineIn& line) {
    return now - line.at_ms >= CHAT_PARKED_MS || now < line.at_ms;
  });
  if (m_chat_sent.empty() && m_chat_held.isEmpty() && m_chat_parked.isEmpty())
    m_chat_timer->stop();
}

void AccountHooks::ClearChats()
{
  m_chat_timer->stop();
  m_chat_sent.clear();
  m_chat_held.clear();
  m_chat_parked.clear();
  if (m_chats.empty())
    return;
  NOTICE_LOG_FMT(COMMON, "Account: {} chats cleared", m_chats.size());
  const std::map<QString, Chat> chats = std::exchange(m_chats, {});
  for (const auto& [key, chat] : chats)
  {
    if (chat.window)
    {
      chat.window->hide();
      chat.window->deleteLater();
    }
    chat.model->disconnect(this);
    chat.model->deleteLater();
  }
  emit ChatsChanged();
}

// ---- Invitations ----

void AccountHooks::Tell(const QString& text)
{
  emit InviteNote(text);
}

QWidget* AccountHooks::Asker() const
{
  if (m_asker && m_asker->isVisible())
    return m_asker->window();
  return QApplication::activeWindow();
}

QString AccountHooks::WhyNoInvite() const
{
  if (!SignedIn() || !m_live)
  {
    const QString why = WhyNoFriends();
    if (!why.isEmpty())
      return why;
    return tr("Not connected to the match server right now. Try again in a moment.");
  }
  if (InRoom())
  {
    const bool hosting = Settings::Instance().GetNetPlayServer() != nullptr;
    if (hosting && !Common::g_TraversalClient)
    {
      return tr("Your room uses a direct connection. Friends can only be invited into a room that "
                "has a host code.");
    }
    if (!hosting && m_room_code.isEmpty())
      return tr("You joined this room without a host code, so you can't invite friends into it.");
  }
  else if (m_playing || !Core::IsUninitialized(Core::System::GetInstance()))
  {
    return tr("You are in a match.");
  }
  return QString();
}

void AccountHooks::Invite(const QStringList& names, QWidget* asker)
{
  m_asker = asker;
  // Signed out or no live connection first, as before: then the number of names.
  // More than INVITE_MOST may be selected (the owner, 2026-12-25): the first INVITE_MOST in the
  // order of `names` (the order they were clicked in) are asked to play, the others to watch.
  const bool connected = SignedIn() && m_live;
  if (connected && (names.isEmpty() || names.size() > AccountSettings::INVITE_AT_ONCE_MOST))
  {
    Tell(tr("Select 1 to %1 friends.").arg(AccountSettings::INVITE_AT_ONCE_MOST));
    return;
  }
  if (const QString why = WhyNoInvite(); !why.isEmpty())
  {
    Tell(why);
    return;
  }
  // A full room takes every friend as a spectator; otherwise the first INVITE_MOST play.
  const bool in_room = InRoom();
  const qsizetype play = static_cast<qsizetype>(OA::PlayInvites(
      static_cast<size_t>(names.size()), in_room, in_room ? PlayersInRoom(names) : 0));
  if (!in_room)
  {
    // Asked before anybody is invited: a room can be hosted. If not, the list's own note line
    // says why (no Error box).
    QString why_not;
    if (!m_setup || !m_setup->HostForInvite(true, &why_not))
    {
      NOTICE_LOG_FMT(COMMON, "Account: nobody was invited: no room can be hosted yet ({})",
                     why_not.isEmpty() ? "no With Friends window" : "no game is chosen");
      Tell(why_not.isEmpty() ? tr("Open With Friends first, then invite your friend.") : why_not);
      return;
    }
  }
  // One message for those asked to play, and one for every INVITE_MOST of those asked to watch:
  // the way a fifth person is asked to watch a full room, and the server's limit of names in a
  // message is kept.
  std::vector<std::string> to_play;
  std::vector<std::vector<std::string>> to_watch;
  QStringList shown_play;
  QStringList shown_watch;
  for (qsizetype i = 0; i < names.size(); ++i)
  {
    const QString& name = names[i];
    if (i < play)
    {
      to_play.push_back(name.toStdString());
      shown_play.push_back(Shown(name));
      continue;
    }
    if (to_watch.empty() || to_watch.back().size() >= OA::MOST_INVITED)
      to_watch.emplace_back();
    to_watch.back().push_back(name.toStdString());
    shown_watch.push_back(Shown(name));
  }
  bool sent = to_play.empty() || m_live->live.Invite(to_play, false);
  const bool play_sent = sent && !to_play.empty();
  qsizetype watch_sent = 0;
  for (const std::vector<std::string>& some : to_watch)
  {
    sent = sent && m_live->live.Invite(some, true);
    if (sent)
      watch_sent += static_cast<qsizetype>(some.size());
  }
  // Some of the messages went out and a later one did not: those who were asked are named as
  // asked (it said nobody was invited though three were), and the note says the others were not.
  const bool some_sent = !sent && (play_sent || watch_sent > 0);
  if (some_sent)
    shown_watch = shown_watch.mid(0, watch_sent);
  if (!sent && !some_sent)
  {
    NOTICE_LOG_FMT(COMMON, "Account: the invitation was not sent (no live connection)");
    Tell(tr("Not connected to the match server right now. Try again in a moment."));
    return;
  }
  NOTICE_LOG_FMT(COMMON, "Account: {} friends invited to play, {} to watch", shown_play.size(),
                 shown_watch.size());
  // The note line names every friend who has not answered yet, not only the last one. An
  // invitation is answered within 60 s (the server's "timeout"): older names are not waited for.
  if (NowMs() - m_invited_ms > INVITED_KEPT_MS)
  {
    m_invited.clear();
    m_invited_watch.clear();
  }
  m_invited_ms = NowMs();
  for (const QString& name : shown_play + shown_watch)
  {
    RemoveName(&m_invited, name);
    RemoveName(&m_invited_watch, name);
    m_invited.push_back(name);
  }
  m_invited_watch += shown_watch;
  const QString comma = QStringLiteral(", ");
  const QString note =
      shown_watch.isEmpty() ? tr("Inviting %1...").arg(shown_play.join(comma)) :
      shown_play.isEmpty()  ? tr("Inviting %1 to watch...").arg(shown_watch.join(comma)) :
                              tr("Inviting %1 to play and %2 to watch...")
                                  .arg(shown_play.join(comma), shown_watch.join(comma));
  Tell(some_sent ? note + QLatin1Char(' ') +
                       tr("The others could not be asked: not connected to the match server right "
                          "now.") :
                   note);
}

QString AccountHooks::AskedLine() const
{
  // Who was asked to play and who to watch, of those who have not answered yet.
  QStringList play;
  QStringList watch;
  for (const QString& name : m_invited)
  {
    const bool watches =
        std::any_of(m_invited_watch.begin(), m_invited_watch.end(),
                    [&name](const QString& other) { return SameName(other, name); });
    (watches ? watch : play).push_back(name);
  }
  const QString comma = QStringLiteral(", ");
  if (watch.isEmpty())
    return tr("Asked: %1. Waiting for the answer...").arg(play.join(comma));
  if (play.isEmpty())
    return tr("Asked to watch: %1. Waiting for the answer...").arg(watch.join(comma));
  return tr("Asked to play: %1. Asked to watch: %2. Waiting for the answer...")
      .arg(play.join(comma), watch.join(comma));
}

QString AccountHooks::StillAsked() const
{
  if (m_invited.isEmpty())
    return QString();
  return QLatin1Char(' ') +
         tr("Still waiting for: %1.").arg(m_invited.join(QStringLiteral(", ")));
}

void AccountHooks::InviteResult(const QString& id, const QString& to, const QString& word)
{
  const QString name = Shown(to);
  static const char* const KNOWN[] = {"sent",     "in-match", "offline", "busy",
                                      "accepted", "declined", "timeout"};
  const std::string said = word.toStdString();
  const bool known = std::any_of(std::begin(KNOWN), std::end(KNOWN),
                                 [&said](const char* one) { return said == one; });
  NOTICE_LOG_FMT(COMMON, "Account: an invitation's answer: {}", known ? said : "(another word)");
  if (word == QStringLiteral("sent"))
  {
    // All who were invited and have not answered, in the order they were invited.
    if (!m_invited.contains(name))
      m_invited.push_back(name);
    Tell(AskedLine());
    return;
  }
  // Every other word is this friend's last: no longer waited for.
  RemoveName(&m_invited, name);
  RemoveName(&m_invited_watch, name);
  if (word == QStringLiteral("accepted"))
  {
    Tell(tr("%1 accepted.").arg(name) + StillAsked());
    Accepted(id);
    return;
  }
  // The sentences are the core's, kept once (for "in-match" the owner's words: "<player> is
  // already in a match."). That one is a popup, as the owner asked.
  QString text = QString::fromStdString(OA::ResultMessage(name.toStdString(), said));
  if (text.isEmpty())
    text = tr("The invitation to %1 did not work.").arg(name);
  Tell(text + StillAsked());
  if (word == QStringLiteral("in-match"))
    Popup(Asker(), text);
}

void AccountHooks::Accepted(const QString& id)
{
  if (m_code_wanted.isEmpty())
    m_code_wanted_ms = NowMs();
  m_code_wanted.insert(id);
  // The first friend who accepts opens the room: hosted through the traversal server, as the
  // Host tab does it.
  if (!InRoom() && (!m_setup || !m_setup->HostForInvite(false)))
  {
    m_code_wanted.clear();
    NOTICE_LOG_FMT(COMMON, "Account: the room for an invitation could not be hosted");
    Tell(tr("Your room could not be hosted, so nobody can join it."));
    return;
  }
  SendCodes();
  if (!m_code_wanted.isEmpty())
    m_code_timer->start();
}

void AccountHooks::SendCodes()
{
  if (m_code_wanted.isEmpty() || !m_live)
  {
    m_code_wanted.clear();
    m_code_timer->stop();
    return;
  }
  const QString code = RoomCode();
  if (!code.isEmpty())
  {
    // Only the server carries the code on, and only to those who accepted. Never logged.
    const std::string code_bytes = code.toStdString();
    QSet<QString> left;
    for (const QString& id : m_code_wanted)
    {
      if (!m_live->live.HostCode(id.toStdString(), code_bytes))
        left.insert(id);
    }
    NOTICE_LOG_FMT(COMMON, "Account: the room's code was given for {} invitations, {} not yet",
                   m_code_wanted.size() - left.size(), left.size());
    m_code_wanted = left;
    if (m_code_wanted.isEmpty())
    {
      m_code_timer->stop();
      return;
    }
  }
  if (!InRoom() || NowMs() - m_code_wanted_ms > AccountSettings::HOST_CODE_WAIT_SECONDS * 1000)
  {
    m_code_wanted.clear();
    m_code_timer->stop();
    NOTICE_LOG_FMT(COMMON, "Account: no room code could be given in time for an invitation");
    const QString text = tr("Your room's host code could not be given, so your friend can't "
                            "join it.");
    Tell(text);
    Popup(Asker(), text);
  }
}

void AccountHooks::Invited(const QString& id, const QString& from, bool watch, int seconds)
{
  // One at a time (the server answers "busy" for this player meanwhile), and none during a game.
  if (m_popup || m_playing || !m_live)
  {
    NOTICE_LOG_FMT(COMMON, "Account: an invitation came and was declined: {}",
                   m_popup ? "another one is open" : "a game is running");
    if (m_live)
      m_live->live.Answer(id.toStdString(), false);
    return;
  }
  NOTICE_LOG_FMT(COMMON, "Account: an invitation came, {}", watch ? "to watch" : "to play");
  QWidget* const over = QApplication::activeWindow();
  m_popup = new InvitePopup(id, Shown(from), watch, seconds, over);
  m_popup->show();
  m_popup->raise();
  m_popup->activateWindow();
  QApplication::alert(m_popup);
}

void AccountHooks::Answer(const QString& id, bool accept)
{
  NOTICE_LOG_FMT(COMMON, "Account: an invitation was {}", accept ? "accepted" : "declined");
  if (accept)
    m_accepted_id = id;
  else if (m_accepted_id == id)
    m_accepted_id.clear();
  if (m_live)
    m_live->live.Answer(id.toStdString(), accept);
}

void AccountHooks::Join(const QString& id, const QString& code, bool watch)
{
  // Only the code of the invitation this player accepted is used.
  if (id.isEmpty() || id != m_accepted_id)
  {
    NOTICE_LOG_FMT(COMMON, "Account: a room code came for no accepted invitation; not used");
    return;
  }
  m_accepted_id.clear();
  if (m_popup)
    m_popup->Finish();
  QWidget* const over = QApplication::activeWindow();
  if (!CodeOk(code))
  {
    NOTICE_LOG_FMT(COMMON, "Account: the room code that came has a wrong shape; not used");
    Popup(over, tr("The room could not be joined: its code was not usable."));
    return;
  }
  if (InRoom() || m_playing || !Core::IsUninitialized(Core::System::GetInstance()))
  {
    NOTICE_LOG_FMT(COMMON, "Account: not joined: already in a room or a game");
    Popup(over, tr("You are already in a room or a game, so the invitation was not joined."));
    return;
  }
  if (!m_setup)
    return;
  // As the Connect tab joins by a host code, with the Spectate box on for a full room. A
  // failure is said by that code's own messages.
  const bool joined = m_setup->JoinByCode(code.toStdString(), watch);
  NOTICE_LOG_FMT(COMMON, "Account: a friend's room was {}, {}", joined ? "joined" : "not joined",
                 watch ? "to watch" : "to play");
  if (joined)
  {
    m_room_code = code;
    m_was_in_room = true;
    TellState(false);
  }
}

// ---- What the existing windows call ----

void AccountHooks::SetSetupDialog(NetPlaySetupDialog* dialog)
{
  m_setup = dialog;
}

QCheckBox* AccountHooks::NewDisallowBox(bool with_friends, QWidget* parent)
{
  auto* const box = new QCheckBox(tr("Disallow Spectators"), parent);
  box->setChecked(AccountSettings::DisallowSpectators());
  box->setToolTip(
      with_friends ?
          tr("On: Your room isn't shown in the Spectate list. Someone who has the room's link can "
             "still spectate, and so can the players in the room. Replays can only be opened "
             "with their link.\nOff: Your room can be picked from the Spectate list.\nThe same "
             "box as in With Anyone.") :
          tr("On: Your casual games aren't shown in the Spectate list. Someone who has a game's "
             "link can still spectate.\nOff: Your casual games can be picked from the Spectate "
             "list.\nRanked games can always be spectated. The same box as in With Friends."));
  connect(box, &QCheckBox::toggled, this, [this](bool on) {
    if (on == AccountSettings::DisallowSpectators())
      return;
    AccountSettings::SetDisallowSpectators(on);
    NOTICE_LOG_FMT(COMMON, "Account: Disallow Spectators {}", on ? "on" : "off");
    emit DisallowChanged(on);
  });
  connect(this, &AccountHooks::DisallowChanged, box, [box](bool on) {
    const QSignalBlocker blocker(box);
    box->setChecked(on);
  });
  return box;
}

void AccountHooks::ShowFriendsList(QWidget* parent)
{
  if (!m_friends_window)
    m_friends_window = new FriendsListDialog(parent);
  m_friends_window->show();
  m_friends_window->raise();
  m_friends_window->activateWindow();
}

SignInDialog* AccountHooks::SignInWindow(QWidget* parent)
{
  if (!m_sign_in)
  {
    // The main window's, whoever asks first: another asker may be hidden at the next use.
    m_sign_in = new SignInDialog(m_main ? m_main.data() : parent);
    connect(m_sign_in.data(), &QDialog::finished, this, [this](int result) {
      const std::function<void()> then = std::exchange(m_after_name, nullptr);
      // Not from within the window's own closing.
      if (result == QDialog::Accepted && then && m_after_name_asker)
        QTimer::singleShot(0, m_after_name_asker.data(), [then] { then(); });
    });
  }
  return m_sign_in;
}

void AccountHooks::AskName(QWidget* asker, std::function<void()> then)
{
  if (HasName())
  {
    then();
    return;
  }
  NOTICE_LOG_FMT(COMMON, "Account: no name was chosen yet, asking for one");
  SignInDialog* const window = SignInWindow(asker);
  m_after_name = std::move(then);
  m_after_name_asker = asker;
  window->Open(SignInDialog::Mode::First);
}

void AccountHooks::ShowSignIn(QWidget* parent, bool to_register)
{
  m_after_name = nullptr;
  SignInWindow(parent)->Open(to_register ? SignInDialog::Mode::Register :
                                           SignInDialog::Mode::Name);
}

void AccountHooks::ShowAccountWindow(QWidget* parent)
{
  // The small window behind the home screen's name button (owner's layout): Change name,
  // Register (adds a password to secure the name), Sign out.
  if (!m_account_window)
  {
    auto* const window = new AccountLook::Window(parent);
    HomeLook::MarkOwnWindow(window);
    // "Profile" (the owner, 2026-12-25: "rename Choose Name window to Profile").
    window->setWindowTitle(tr("Profile"));
    auto* const panel = new HomeLook::Panel(true);
    auto* const name = AccountLook::NewLine(QStringLiteral("account_name"));
    auto* const words = AccountLook::NewLine(QStringLiteral("account_words"));
    auto* const panel_layout = new QVBoxLayout(panel);
    panel_layout->setContentsMargins(12, 10, 12, 10);
    panel_layout->setSpacing(6);
    panel_layout->addWidget(name);
    panel_layout->addWidget(words);
    auto* const buttons = new QVBoxLayout;
    buttons->setSpacing(6);
    QAction* const change = AccountLook::AddButton(buttons, window, tr("Change name"));
    QAction* const add_password = AccountLook::AddButton(buttons, window, tr("Register"));
    QAction* const sign_out = AccountLook::AddButton(buttons, window, tr("Sign out"));
    QAction* const close = AccountLook::AddButton(buttons, window, tr("Close"));
    // The X in front, as every other Close button has it (the owner, 2026-12-25).
    close->setIcon(HomeLook::CloseIcon(window));
    change->setToolTip(tr("Play under another name. A name that has a password asks for it."));
    add_password->setToolTip(tr("Add a password to secure your name. From then on only you can "
                                "play under it, and you get a friends list."));
    auto* const layout = new QVBoxLayout(window);
    layout->setContentsMargins(14, 10, 14, 10);
    layout->setSpacing(8);
    layout->addWidget(AccountLook::NewTitle(tr("Profile")));
    layout->addWidget(panel);
    // The buttons are as wide as the window. The avatar stands below them at the bottom left, at
    // its picture's own size; a click on it opens the avatar window.
    layout->addLayout(buttons);
    layout->addWidget(new AvatarButton(window), 0, Qt::AlignLeft | Qt::AlignBottom);
    // The keyboard starts on the first button, as before the avatar stood here.
    if (QLayoutItem* const first = buttons->itemAt(0); first && first->widget())
      first->widget()->setFocus();
    window->setMinimumWidth(320);
    connect(change, &QAction::triggered, window, [this, window] { ShowSignIn(window, false); });
    connect(add_password, &QAction::triggered, window,
            [this, window] { ShowSignIn(window, true); });
    connect(sign_out, &QAction::triggered, window, [this] { SignOut(); });
    connect(close, &QAction::triggered, window, &QDialog::reject);
    const auto update = [this, window, name, words, add_password, sign_out] {
      const bool signed_in = SignedIn();
      const bool has_name = HasName();
      name->setText(NameShown());
      name->setVisible(has_name);
      // Nothing to say to a player who is signed in (the owner, 2026-12-26).
      words->setText(signed_in   ? QString() :
                     // The owner's words (2026-12-26). They stand alone: no name to show yet.
                     !has_name   ? tr("Click \"Change name\" to pick a username and get started.") :
                     Available() ?
                                 // The owner's words (2026-12-25).
                                 tr("Register to secure your account, add friends, and more.") :
                                 tr("Register and friends: %1").arg(WhyNoFriends()));
      // An empty line takes no room in the panel.
      words->setVisible(!words->text().isEmpty());
      add_password->setEnabled(!signed_in && Available() && HasName());
      sign_out->setEnabled(signed_in);
      // Other words can take another line: the window grows for it, its buttons are not squeezed.
      if (window->isVisible())
      {
        // As high as it had to be, not made higher by the player: it gets lower again.
        const bool snug = window->height() <= window->minimumHeight();
        AccountLook::FitHeight(window);
        // Once more when the lines that were shown or hidden just now are laid out.
        QTimer::singleShot(0, window, [window, snug] {
          if (!window->isVisible())
            return;
          AccountLook::FitHeight(window);
          if (snug)
            window->resize(window->width(), window->minimumHeight());
        });
      }
    };
    connect(this, &AccountHooks::Changed, window, update);
    update();
    m_account_window = window;
  }
  m_account_window->show();
  m_account_window->raise();
  m_account_window->activateWindow();
}

void AccountHooks::ShowInviteWindow(QWidget* parent)
{
  if (!m_invite_window)
  {
    auto* const dialog = new QDialog(parent);
    dialog->setWindowTitle(tr("Invite friends"));
    auto* const layout = new QVBoxLayout(dialog);
    layout->addWidget(new OnlineNowTab(true));
    auto* const buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog->resize(360, 420);
    m_invite_window = dialog;
  }
  m_invite_window->show();
  m_invite_window->raise();
  m_invite_window->activateWindow();
}

void AccountHooks::PlaceBadge(QWidget* main_window)
{
  if (!main_window)
    return;
  m_main = main_window;
  static QPointer<QWidget> s_badge;
  if (s_badge)
    return;
  // The home screen. The button keeps itself in its corner (bottom left).
  if (auto* const home = main_window->findChild<ButtonGrid*>())
  {
    // One name for With Anyone and With Friends (owner's rule: their name boxes are gone). A
    // player of before who had two keeps the With Anyone one for both.
    const std::string match_name = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_NAME);
    if (!match_name.empty() && Config::Get(Config::NETPLAY_NICKNAME) != match_name)
    {
      Config::SetBaseOrCurrent(Config::NETPLAY_NICKNAME, match_name);
      Config::Save();
      NOTICE_LOG_FMT(COMMON, "Account: the With Friends name was set to the With Anyone name");
    }
    s_badge = new AccountBadge(home);
    s_badge->show();
    // The dot on the Friends List button while a friend's message is unread.
    connect(this, &AccountHooks::ChatsChanged, home, [this, home] {
      const bool unread =
          std::any_of(m_chats.begin(), m_chats.end(),
                      [](const auto& chat) { return chat.second.model->Unread() > 0; });
      home->SetFriendsDot(unread ? tr("Unread messages") : QString());
    });
  }
  else
  {
    NOTICE_LOG_FMT(COMMON, "Account: the home screen was not found; no name is shown on it");
  }
}
