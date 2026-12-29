// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Chat/SaveReplay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimeZone>
#include <QTimer>

#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"

namespace
{
using namespace std::chrono_literals;

// How long the server keeps an unsaved replay.
constexpr auto KEEP_TIME = 15min;
// Somebody who asks late still gets more than one try.
constexpr auto LATE_TIME = 30s;
// With no word about this PC's upload, the other player's may have arrived.
constexpr auto NO_WORD_TIME = 30s;
// Z was pressed and the engine never said how the game ended.
constexpr auto BEFORE_TIME = 10s;
// Well under the length of a game: what is stored later than this after the last news of a watched
// room can be its next game.
constexpr auto NEWS_TIME = 30s;
constexpr auto BUSY_WAIT = 60s;
constexpr auto GONE_WAIT = 5s;
constexpr int GONE_TRIES = 3;
constexpr std::array WAITS{2s, 4s, 8s, 15s, 30s, 60s};
constexpr s64 MAX_ANSWER = 64 * 1024;
constexpr qint64 MAX_SERVER_FILE = 8 * 1024;

// Tests only: ORCA_TEST_SAVE_SPEED=<n> makes every wait n times shorter.
int Speed()
{
  static const int s_speed =
      std::clamp(Chat::TestSwitch("ORCA_TEST_SAVE_SPEED").toInt(), 1, 1000);
  return s_speed;
}

template <typename T>
std::chrono::steady_clock::duration Real(T time)
{
  return std::chrono::duration_cast<std::chrono::steady_clock::duration>(time) / Speed();
}

int Seconds(std::chrono::steady_clock::duration time)
{
  return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(time * Speed()).count());
}

struct Request
{
  std::thread thread;
  std::atomic<bool> done{false};
};
std::list<std::unique_ptr<Request>>& Requests()
{
  static std::list<std::unique_ptr<Request>> s_requests;
  return s_requests;
}
std::atomic<bool> s_down{false};

struct WaitingLine
{
  ChatKind kind;
  QString text;
  QString link;
};
std::vector<WaitingLine>& WaitingLines()
{
  static std::vector<WaitingLine> s_lines;
  return s_lines;
}
struct ShownChat
{
  QPointer<ChatModel> chat;
  QPointer<const QWidget> panel;
};
// The chats of the launcher's windows, the one shown last at the end.
std::vector<ShownChat>& ShownChats()
{
  static std::vector<ShownChat> s_chats;
  return s_chats;
}

// The seconds since 1970 in an HTTP answer's Date.
std::optional<qint64> HttpDate(const Common::HttpRequest& http)
{
  std::string date = http.GetHeaderValue("Date");
  if (date.empty())
    date = http.GetHeaderValue("date");
  QDateTime time = QLocale::c().toDateTime(QString::fromStdString(date),
                                           QStringLiteral("ddd, dd MMM yyyy hh:mm:ss 'GMT'"));
  if (!time.isValid())
    return std::nullopt;
  time.setTimeZone(QTimeZone::utc());
  return time.toSecsSinceEpoch();
}

struct ServerFile
{
  QString id;
  QString site;
  qint64 uploaded = 0;
  bool saved = false;
};

// "<replay>.server", written by the engine after an upload. It comes from outside: only the values
// that check out are used, and its link never.
std::optional<ServerFile> ReadServerFile(const QString& replay_path)
{
  QFile file(replay_path + QStringLiteral(".server"));
  if (!file.open(QIODevice::ReadOnly))
    return std::nullopt;
  ServerFile found;
  QString link;
  for (const QByteArray& row : file.read(MAX_SERVER_FILE).split('\n'))
  {
    const qsizetype equals = row.indexOf('=');
    if (equals <= 0)
      continue;
    const QByteArray name = row.left(equals);
    const QString value = QString::fromUtf8(row.mid(equals + 1)).trimmed();
    if (name == "id")
      found.id = value;
    else if (name == "site")
      found.site = value;
    else if (name == "link")
      link = value;
    else if (name == "uploaded")
      found.uploaded = std::max<qint64>(0, value.toLongLong());
    else if (name == "saved")
      found.saved = value == QStringLiteral("1");
  }
  if (!Chat::ValidReplayId(found.id))
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: a .server file has no usable id");
    return std::nullopt;
  }
  // A With Friends game was uploaded through the launcher's own address (Orca/Local/Gateway.h).
  // Its link says whether the known match server has it.
  static const QRegularExpression s_own(
      QRegularExpression::anchoredPattern(QStringLiteral("http://127\\.0\\.0\\.1:[0-9]{1,5}")));
  if (found.site != Chat::KnownSite() && s_own.match(found.site).hasMatch())
  {
    const std::optional<QString> known = Chat::KnownReplayLink(link);
    const bool ours = known && *known == Chat::ReplayLink(found.id);
    if (ours)
      found.site = Chat::KnownSite();
    NOTICE_LOG_FMT(COMMON, "Save replay: a With Friends .server file {}",
                   ours ? "accepted by its link" : "names no replay of the known match server");
  }
  return found;
}

QString PendingPath()
{
  return QString::fromStdString(File::GetUserPath(D_CONFIG_IDX) + "pending-saves.json");
}
}

SaveReplay::SaveReplay(QString name) : m_name(std::move(name)), m_timer(new QTimer(this))
{
  m_timer->setSingleShot(true);
  connect(m_timer, &QTimer::timeout, this, &SaveReplay::Step);
}

std::map<QString, SaveReplay*>& SaveReplay::All()
{
  static std::map<QString, SaveReplay*> s_all;
  return s_all;
}

SaveReplay* SaveReplay::Get(const QString& key)
{
  static QObject* s_owner = nullptr;
  if (!s_owner)
  {
    s_owner = new QObject(qApp);
    QObject::connect(qApp, &QCoreApplication::aboutToQuit, s_owner, [] { Shutdown(); });
    QObject::connect(s_owner, &QObject::destroyed, [] { All().clear(); });
  }
  SaveReplay*& save = All()[key];
  if (!save)
  {
    save = new SaveReplay(key);
    save->setParent(s_owner);
  }
  return save;
}

SaveReplay* SaveReplay::ForGame(const QString& room, const QString& game)
{
  SaveReplay* const save = Get(QStringLiteral("game %1 %2").arg(game, room));
  save->m_room = room;
  save->m_game = game;
  return save;
}

SaveReplay* SaveReplay::ForWatched(const QString& watch, int game)
{
  SaveReplay* const save = Get(QStringLiteral("watched %1 %2").arg(watch).arg(game));
  save->m_watched = true;
  return save;
}

SaveReplay* SaveReplay::FindConfirmed(const QString& id, qint64 uploaded, const SaveReplay* except)
{
  for (const auto& entry : All())
  {
    SaveReplay* const save = entry.second;
    if (save != except && !save->m_lead && save->m_confirmed && save->m_id == id &&
        save->m_uploaded == uploaded)
    {
      return save;
    }
  }
  return nullptr;
}

SaveReplay* SaveReplay::ForFile(const QString& replay_path)
{
  const std::optional<ServerFile> file = ReadServerFile(replay_path);
  if (!file || file->site != Chat::KnownSite())
    return nullptr;
  SaveReplay* save = FindConfirmed(file->id, file->uploaded, nullptr);
  if (!save)
  {
    save = Get(QStringLiteral("file %1 %2").arg(file->id).arg(file->uploaded));
    save->Uploaded(file->id, file->site, file->uploaded, file->saved);
  }
  save->AddFile(replay_path);
  return save;
}

const char* SaveReplay::StateName(State state)
{
  constexpr std::array NAMES{"before",   "idle",  "waiting", "sending",
                             "retrying", "saved", "refused", "gone"};
  return NAMES[static_cast<size_t>(state)];
}

SaveReplay::State SaveReplay::GetState() const
{
  return Lead()->m_state;
}

SaveReplay::Refusal SaveReplay::GetRefusal() const
{
  return Lead()->m_refusal;
}

QString SaveReplay::Link() const
{
  return Chat::ReplayLink(Lead()->m_id);
}

QString SaveReplay::Id() const
{
  return Lead()->m_id;
}

bool SaveReplay::Confirmed() const
{
  return Lead()->m_confirmed;
}

bool SaveReplay::Clickable() const
{
  const State state = GetState();
  return state == State::Idle || state == State::Saved;
}

bool SaveReplay::UploadPending() const
{
  return m_uploads_waited > 0;
}

bool SaveReplay::SiteKnown() const
{
  return m_site == Chat::KnownSite();
}

void SaveReplay::SetState(State state)
{
  if (state == m_state)
    return;
  m_state = state;
  Chat::Dump("save", {{QStringLiteral("state"), QString::fromLatin1(StateName(state))},
                      {QStringLiteral("name"), m_name}});
  emit Changed();
}

void SaveReplay::AddHome(ChatModel* chat)
{
  SaveReplay* const lead = Lead();
  std::erase_if(lead->m_homes, [](const auto& home) { return home.isNull(); });
  if (std::find(lead->m_homes.begin(), lead->m_homes.end(), chat) == lead->m_homes.end())
    lead->m_homes.push_back(chat);
}

// `this` and `lead` turned out to be the same replay: from now on `lead` does the work.
void SaveReplay::Follow(SaveReplay* lead)
{
  NOTICE_LOG_FMT(COMMON, "Save replay: {} joins a save that exists already", m_name.toStdString());
  m_timer->stop();
  m_lead = lead;
  for (const QPointer<ChatModel>& home : m_homes)
  {
    if (home)
      lead->AddHome(home);
  }
  for (const QString& file : m_files)
    lead->AddFile(file);
  connect(lead, &SaveReplay::Changed, this, &SaveReplay::Changed);
  if (m_asked && !lead->m_asked)
    lead->Ask("the game's window");
  emit Changed();
}

void SaveReplay::Ask(const char* from)
{
  if (m_lead)
    return Lead()->Ask(from);
  NOTICE_LOG_FMT(COMMON, "Save replay: asked by {}: {}, state {}", from, m_name.toStdString(),
                 StateName(m_state));
  if (m_state == State::Before && m_watched)
    return;
  if (m_asked && m_state != State::Idle)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: already asked, one save per game",
                   m_name.toStdString());
    return;
  }
  m_asked = true;
  m_asked_at = Clock::now();
  // Saved: the other player was first. Who asks now gets the line too, without a request.
  if (m_state == State::Saved || m_state == State::Refused || m_state == State::Gone)
    return Finish(m_state);
  if (m_state == State::Before)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: remembered until the game's end is known",
                   m_name.toStdString());
    return Step();
  }
  if (!SiteKnown())
    return Refuse(Refusal::OtherSite, "the game isn't on the match server");
  WritePending();
  Step();
}

void SaveReplay::Began(const QString& id)
{
  if (m_lead || m_confirmed)
    return;
  if (Chat::ValidReplayId(id))
    m_id = id;
}

void SaveReplay::Finished(const QString& id, const QString& site, bool upload, const QString& why)
{
  // Counted before anything else: also a game that is saved already has a file on its way.
  if (upload)
    ++m_uploads_waited;
  if (m_lead)
    return;
  NOTICE_LOG_FMT(COMMON, "Save replay: {} ended: upload {}{}, id {}", m_name.toStdString(),
                 upload ? "wanted" : "not wanted: ",
                 upload ? "" : Chat::CleanText(why, 32).toStdString(),
                 Chat::ValidReplayId(id) ? "known" : "not known");
  if (!m_confirmed)
  {
    if (Chat::ValidReplayId(id))
      m_id = id;
    m_site = site;
    m_base = Clock::now();
  }
  m_upload = m_upload || upload;
  // A cut part and the finished game are two files: the second one's upload is waited for anew.
  m_upload_failed = false;
  if (m_confirmed || (m_state != State::Before && m_state != State::Refused))
    return;
  if (!SiteKnown())
    Refuse(Refusal::OtherSite, "the game isn't on the match server");
  else if (!m_upload)
    Refuse(Refusal::NoReplay, "no replay is uploaded");
  else if (m_asked)
  {
    m_timer->stop();
    m_state = State::Idle;
    WritePending();
    Step();
  }
  else
  {
    SetState(State::Idle);
  }
}

void SaveReplay::AddFile(const QString& path)
{
  if (m_lead)
    return Lead()->AddFile(path);
  if (!path.isEmpty() && !m_files.contains(path))
    m_files.push_back(path);
}

void SaveReplay::Uploaded(const QString& id, const QString& site, qint64 uploaded, bool saved,
                          bool unfinished)
{
  m_uploads_waited = std::max(0, m_uploads_waited - 1);
  if (!Chat::ValidReplayId(id))
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: an upload without a usable id is not used",
                   m_name.toStdString());
    return;
  }
  const QString old = m_id;
  const bool was_saved = m_state == State::Saved;
  if (m_lead)
  {
    if (Lead()->m_id == id && Lead()->m_uploaded == uploaded)
      return;
    // The finished game took the place of its cut part: this game goes on by itself.
    disconnect(m_lead, nullptr, this, nullptr);
    m_asked = m_asked || Lead()->m_asked;
    m_lead = nullptr;
  }
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: the upload is on the server: id {}{}, saved {}",
                 m_name.toStdString(), id.toStdString(), id == old ? "" : " (not the announced one)",
                 saved);
  m_id = id;
  m_site = site;
  m_uploaded = std::max<qint64>(0, uploaded);
  m_uploaded_at = QDateTime::currentSecsSinceEpoch();
  m_confirmed = true;
  m_upload_failed = false;
  m_base = Clock::now();
  m_next = {};
  m_tries = 0;
  m_gone_answers = 0;
  if (!SiteKnown())
    return Refuse(Refusal::OtherSite, "the game isn't on the match server");
  if (SaveReplay* const twin = FindConfirmed(m_id, m_uploaded, this))
    return Follow(twin);
  if (saved)
    return SetSaved(m_unfinished || unfinished, "the server had it saved already");
  if (was_saved && id == old)
  {
    UpdateServerFiles();
    return;
  }
  if (!m_asked)
    return SetState(State::Idle);
  if (was_saved || m_state == State::Before || m_state == State::Refused ||
      m_state == State::Gone)
  {
    m_state = State::Waiting;
  }
  WritePending();
  Step();
}

void SaveReplay::UploadFailed(const QString& why)
{
  m_uploads_waited = std::max(0, m_uploads_waited - 1);
  // A cut part that failed says nothing about the finished game's file behind it.
  if (m_lead || m_confirmed || m_uploads_waited > 0)
    return;
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: this PC's upload failed ({}); the other player's may "
                         "still arrive",
                 m_name.toStdString(), Chat::CleanText(why, 32).toStdString());
  m_upload_failed = true;
  Step();
}

void SaveReplay::Superseded(const char* why)
{
  if (m_lead || m_confirmed || m_superseded)
    return;
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: its announced id is not used any more: {}",
                 m_name.toStdString(), why);
  m_superseded = true;
  Step();
}

void SaveReplay::EngineEnded()
{
  if (!UploadPending())
    return;
  // Nothing more will be told.
  m_uploads_waited = 0;
  const SaveReplay* const lead = Lead();
  const QStringList files = lead->m_files;
  // The newest file first: the finished game takes the place of its cut part.
  for (auto path = files.rbegin(); path != files.rend(); ++path)
  {
    const std::optional<ServerFile> file = ReadServerFile(*path);
    if (!file || (lead->m_confirmed && file->id == lead->m_id && file->uploaded == lead->m_uploaded))
    {
      if (!lead->m_confirmed)
        continue;
      NOTICE_LOG_FMT(COMMON, "Save replay: {}: no answer about the newest file; the upload before it "
                             "stays the known one",
                     m_name.toStdString());
      return;
    }
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: the upload's answer was read from the .server file",
                   m_name.toStdString());
    return Uploaded(file->id, file->site, file->uploaded, file->saved);
  }
  UploadFailed(QStringLiteral("the game window closed first"));
}

void SaveReplay::SetWatchedId(const QString& id, bool shared)
{
  if (m_lead || !Chat::ValidReplayId(id) || m_state == State::Saved)
    return;
  m_news_ended.reset();
  if (id == m_id && shared == m_superseded)
    return;
  if (id != m_id)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: id {}", m_name.toStdString(), id.toStdString());
    m_uploaded = 0;
  }
  if (shared != m_superseded)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: {}", m_name.toStdString(),
                   shared ? "a newer game is announced under its id: nothing is sent until that changes" :
                            "its id is its own again");
  }
  m_id = id;
  m_superseded = shared;
  if (m_asked && !m_in_flight)
  {
    m_next = {};
    Step();
  }
}

void SaveReplay::WatchedNewsEnded()
{
  if (m_lead || m_news_ended || m_state == State::Saved)
    return;
  m_news_ended = Clock::now();
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: no more news of the room: only a replay uploaded up to {} s "
                         "from now is taken for this game",
                 m_name.toStdString(), std::chrono::seconds(NEWS_TIME).count());
  Step();
}

// After the last news of the room, its next game can be stored under this game's id. A whole game
// takes longer than NEWS_TIME, so the time of the upload tells them apart.
bool SaveReplay::WatchedGamesUpload(const Reply& reply) const
{
  if (!m_news_ended || (m_uploaded > 0 && reply.uploaded == m_uploaded))
    return true;
  const Clock::time_point at =
      Clock::now() - (reply.age ? Real(*reply.age) : Clock::duration::zero());
  return at <= *m_news_ended + Real(NEWS_TIME);
}

void SaveReplay::SetWatchedSite(const QString& site)
{
  m_site = site;
}

void SaveReplay::WatchedOver()
{
  if (!m_base)
    m_base = Clock::now();
}

void SaveReplay::WatchedShown()
{
  if (m_state != State::Before)
    return;
  if (SiteKnown())
    SetState(State::Idle);
  else
    Refuse(Refusal::OtherSite, "the game isn't on the match server");
}

void SaveReplay::NoReplay()
{
  if (m_state == State::Before)
    Refuse(Refusal::NoReplay, "the game was not saved by its players");
}

SaveReplay::Clock::time_point SaveReplay::End() const
{
  return std::max(m_base.value_or(m_asked_at) + Real(KEEP_TIME), m_asked_at + Real(LATE_TIME));
}

void SaveReplay::Later(Clock::duration wait, const char* why)
{
  const Clock::time_point now = Clock::now();
  const Clock::time_point end = End();
  m_next = now + wait;
  // The last request is made when the time is up.
  if (m_next > end && now < end)
    m_next = end;
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: next try in {} s ({})", m_name.toStdString(),
                 Seconds(m_next - now), why);
  SetState(State::Retrying);
  Step();
}

void SaveReplay::Step()
{
  if (m_lead || !m_asked || m_in_flight || m_state == State::Saved || m_state == State::Refused ||
      m_state == State::Gone)
  {
    return;
  }
  const Clock::time_point now = Clock::now();
  const auto wait_until = [&](Clock::time_point time) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(time - now);
    m_timer->start(static_cast<int>(std::max<s64>(1, left.count() + 1)));
  };
  if (m_state == State::Before)
  {
    if (m_watched)
      return;
    const Clock::time_point end = m_asked_at + Real(BEFORE_TIME);
    if (now >= end)
      return Refuse(Refusal::NoReplay, "no word about the game's end");
    return wait_until(end);
  }
  if (!m_confirmed && !m_watched)
  {
    const Clock::time_point base = m_base.value_or(m_asked_at);
    const Clock::time_point guess = base + Real(NO_WORD_TIME);
    const Clock::time_point end = base + Real(KEEP_TIME);
    if (m_upload_failed && m_superseded)
      return Refuse(Refusal::Failed, "its upload failed and a newer game may have the id");
    if (m_upload_failed && m_id.isEmpty())
      return Refuse(Refusal::Failed, "its upload failed and no id is known");
    if (now >= end && (m_superseded || m_id.isEmpty()))
      return Refuse(Refusal::Failed, "no word about the upload");
    if (!m_upload_failed && (now < guess || m_superseded || m_id.isEmpty()))
    {
      if (m_state != State::Waiting)
      {
        NOTICE_LOG_FMT(COMMON, "Save replay: {}: waiting for the upload", m_name.toStdString());
        SetState(State::Waiting);
      }
      return wait_until(now < guess && !m_superseded && !m_id.isEmpty() ? guess : end);
    }
  }
  // The id can still come, or be this game's alone again, as long as there is news of the room.
  if (m_watched && (m_id.isEmpty() || m_superseded))
  {
    if (m_news_ended || now >= End())
    {
      return Refuse(Refusal::Failed, m_superseded ? "a newer game of the room has its id" :
                                                    "no id is known for this game");
    }
    if (m_state != State::Waiting)
    {
      NOTICE_LOG_FMT(COMMON, "Save replay: {}: waiting for an id of its own", m_name.toStdString());
      SetState(State::Waiting);
    }
    return wait_until(End());
  }
  if (now < m_next)
    return wait_until(m_next);
  Send();
}

void SaveReplay::Send()
{
  if (s_down)
    return;
  std::string url = Chat::KnownSite().toStdString() + "/api/replays/" + m_id.toStdString() + "/save";
  if (m_confirmed && m_uploaded > 0)
    url += "?uploaded=" + std::to_string(m_uploaded);
  // With no news of the room the id may be a later game's by now, and a save can't be undone. So the
  // upload's time is asked for first: no game has the time 1, and the server answers 409 with the
  // real one and saves nothing. The request after that names the real time.
  else if (m_news_ended)
    url += "?uploaded=" + std::to_string(m_uploaded > 0 ? m_uploaded : 1);
  ++m_requests;
  m_in_flight = true;
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: request {} sent (id {}, upload {})",
                 m_name.toStdString(), m_requests, m_id.toStdString(),
                 m_confirmed ? "confirmed" : "not confirmed");
  SetState(State::Sending);

  auto& requests = Requests();
  for (auto it = requests.begin(); it != requests.end();)
  {
    if ((*it)->done)
    {
      (*it)->thread.join();
      it = requests.erase(it);
    }
    else
    {
      ++it;
    }
  }
  Request* const request = requests.emplace_back(std::make_unique<Request>()).get();
  request->thread = std::thread([this, request, url, id = m_id, confirmed = m_confirmed] {
    const auto start = Clock::now();
    Common::HttpRequest http(8s, [](s64, s64 received, s64, s64) {
      return !s_down && received <= MAX_ANSWER;
    });
    const Common::HttpRequest::Response response =
        http.Post(url, std::string_view("{}"), {{"Content-Type", "application/json"}},
                  Common::HttpRequest::AllowedReturnCodes::All);
    Reply reply;
    reply.status = response ? http.GetLastResponseCode() : 0;
    if (reply.status == 200 || reply.status == 409)
    {
      const QJsonObject body =
          QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char*>(response->data()),
                                             static_cast<qsizetype>(response->size())))
              .object();
      reply.saved = reply.status == 200 && body.value(QStringLiteral("saved")).toBool();
      reply.unfinished = body.value(QStringLiteral("unfinished")).toBool();
      reply.uploaded = std::max<qint64>(0, body.value(QStringLiteral("uploaded")).toInteger());
      // Both from the server: this PC's clock may be wrong.
      if (const std::optional<qint64> date = HttpDate(http); date && reply.uploaded > 0)
        reply.age = std::chrono::seconds(std::clamp<qint64>(*date - reply.uploaded, 0, 86400));
    }
    reply.ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
    // The object lives as long as the program; Shutdown waits for this thread before that ends.
    if (!s_down)
    {
      QueueOnObject(this, [this, id, confirmed, reply] { Answer(id, confirmed, reply); });
    }
    request->done = true;
  });
}

void SaveReplay::Answer(const QString& id, bool confirmed, const Reply& reply)
{
  const int status = reply.status;
  const bool saved = reply.saved;
  m_in_flight = false;
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: answer {}: status {}, saved {}, uploaded {} s ago, {} ms",
                 m_name.toStdString(), m_requests, status, saved, reply.age ? reply.age->count() : -1,
                 reply.ms);
  if (m_lead)
  {
    // Another object took over while the request was on its way. It asks for itself.
    return;
  }
  if (id != m_id || confirmed != m_confirmed)
  {
    if (!(id == m_id && status == 200 && saved))
    {
      NOTICE_LOG_FMT(COMMON, "Save replay: {}: the answer is about an older id; asked again",
                     m_name.toStdString());
      m_next = {};
      return Step();
    }
  }
  if (m_watched && (saved || status == 409) && !WatchedGamesUpload(reply))
    return Refuse(Refusal::Failed, "the id belongs to a later game of the room by now");
  if (status == 200 && saved)
    return SetSaved(reply.unfinished, "the server's answer");
  if (m_news_ended && status == 409 && reply.uploaded > 0 && reply.uploaded != m_uploaded)
  {
    const bool first = std::exchange(m_uploaded, reply.uploaded) == 0;
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: the replay with its id is this game's: now it is saved",
                   m_name.toStdString());
    m_next = {};
    if (first)
      return Step();
    // The finished game has just replaced its cut part.
    if (Clock::now() < End())
      return Later(Real(WAITS[0]), "the replay was replaced");
  }
  if (status == 400 || status == 409)
    return Refuse(Refusal::Failed, status == 409 ? "the id is another game's" : "a bad request");

  const Clock::time_point now = Clock::now();
  const Clock::time_point end = End();
  if (status == 404 && m_news_ended && now > *m_news_ended + Real(NEWS_TIME))
    return Refuse(Refusal::Failed, "not stored, and what comes now can be a later game");
  if (status == 404 && m_confirmed && ++m_gone_answers > GONE_TRIES)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: gone: it was stored and isn't any more",
                   m_name.toStdString());
    return Finish(State::Gone);
  }
  if (now >= end)
  {
    if (status == 404)
    {
      NOTICE_LOG_FMT(COMMON, "Save replay: {}: gone: not on the server at the end of the time",
                     m_name.toStdString());
      return Finish(State::Gone);
    }
    return Refuse(Refusal::Failed, "no answer until the end of the time");
  }
  if (status == 404 && m_confirmed)
    return Later(Real(GONE_WAIT), "not found, though it was uploaded");
  if (status == 429)
    return Later(Real(BUSY_WAIT), "too many requests");
  const auto wait = WAITS[std::min<size_t>(m_tries++, WAITS.size() - 1)];
  Later(Real(wait), status == 0   ? "no answer" :
                    status == 200 ? "an answer that doesn't say saved" :
                    status == 404 ? "not on the server yet" :
                                    "the server couldn't");
}

void SaveReplay::SetSaved(bool unfinished, const char* how)
{
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: saved ({})", m_name.toStdString(), how);
  m_unfinished = unfinished;
  Finish(State::Saved);
  UpdateServerFiles();
}

void SaveReplay::Refuse(Refusal refusal, const char* why)
{
  NOTICE_LOG_FMT(COMMON, "Save replay: {}: can't be saved: {}", m_name.toStdString(), why);
  m_refusal = refusal;
  Finish(State::Refused);
}

void SaveReplay::Finish(State state)
{
  m_timer->stop();
  if (state != State::Refused)
    m_refusal = Refusal::None;
  SetState(state);
  if (!m_asked)
    return;
  WritePending();

  const QString link = state == State::Saved ? Link() : QString();
  const QString told = state == State::Saved ? link : QStringLiteral("not saved");
  if (std::exchange(m_told, told) == told)
    return;
  const QString file =
      m_files.isEmpty() ? QString() :
                          QString(QLatin1Char(' ') + tr("The file on this PC is still there."));
  const ChatKind kind = state != State::Saved ? ChatKind::SaveFailed :
                        m_unfinished          ? ChatKind::SavedCut :
                                                ChatKind::Saved;
  const QString text =
      state == State::Gone ?
          QString(tr("The replay is no longer on the server, so it couldn't be saved.") + file) :
      state != State::Saved ? QString(tr("The replay couldn't be saved on the server.") + file) :
      m_unfinished ? tr("Replay saved (the game was cut short). View: %1").arg(link) :
                     tr("Replay saved. View: %1").arg(link);
  bool shown = false;
  for (const QPointer<ChatModel>& home : m_homes)
  {
    if (!home)
      continue;
    home->AddLocal(kind, text, link);
    shown = true;
  }
  if (shown)
    return;
  const auto& chats = ShownChats();
  const auto seen = std::find_if(chats.rbegin(), chats.rend(), [](const ShownChat& candidate) {
    return candidate.chat && candidate.panel && candidate.panel->isVisible();
  });
  if (seen != chats.rend())
    return seen->chat->AddLocal(kind, text, link);
  NOTICE_LOG_FMT(COMMON, "Save replay: no chat is open: its line waits for one");
  WaitingLines().push_back({kind, text, link});
}

void SaveReplay::GiveWaitingLines(ChatModel* chat, const QWidget* panel)
{
  auto& chats = ShownChats();
  std::erase_if(chats, [chat](const ShownChat& other) {
    return !other.chat || !other.panel || other.chat == chat;
  });
  chats.push_back({chat, panel});
  if (!WaitingLines().empty())
    NOTICE_LOG_FMT(COMMON, "Save replay: {} waiting lines go to this chat", WaitingLines().size());
  for (const WaitingLine& line : std::exchange(WaitingLines(), {}))
    chat->AddLocal(line.kind, line.text, line.link);
}

// Marks the files of this game as saved for the replay browser. The replay itself is not opened.
void SaveReplay::UpdateServerFiles()
{
  for (const QString& path : m_files)
  {
    const std::optional<ServerFile> found = ReadServerFile(path);
    if (!found || found->id != m_id)
    {
      NOTICE_LOG_FMT(COMMON, "Save replay: {}: .server file not updated: {}", m_name.toStdString(),
                     found ? "it has another id" : "there is none");
      continue;
    }
    if (found->saved)
      continue;
    QFile old(path + QStringLiteral(".server"));
    if (!old.open(QIODevice::ReadOnly))
      continue;
    const QList<QByteArray> rows = old.read(MAX_SERVER_FILE).split('\n');
    old.close();
    QByteArray text;
    for (const QByteArray& row : rows)
    {
      if (row.trimmed().isEmpty() || row.startsWith("saved=") || row.startsWith("link="))
        continue;
      text += row + '\n';
    }
    text += "link=" + Link().toUtf8() + "\nsaved=1\n";
    QSaveFile file(old.fileName());
    const bool ok = file.open(QIODevice::WriteOnly) && file.write(text) == text.size() &&
                    file.commit();
    NOTICE_LOG_FMT(COMMON, "Save replay: {}: .server file {}", m_name.toStdString(),
                   ok ? "updated" : "not updated: it couldn't be written");
  }
}

void SaveReplay::FileMoved(const QString& from, const QString& to)
{
  for (const auto& entry : All())
  {
    for (QString& path : entry.second->m_files)
    {
      if (path == from)
        path = to;
    }
  }
}

// Saves on their way, for the next start. Only those whose upload is confirmed: an id that was
// only announced can be another game's by then.
void SaveReplay::WritePending()
{
  std::map<QString, QJsonObject> ours;
  bool any = false;
  for (const auto& entry : All())
  {
    const SaveReplay* const save = entry.second;
    if (save->m_lead || !save->m_confirmed || !save->m_asked)
      continue;
    any = true;
    QJsonObject row;
    if (save->m_state != State::Saved && save->m_state != State::Refused &&
        save->m_state != State::Gone)
    {
      row = {{QStringLiteral("id"), save->m_id},
             {QStringLiteral("uploaded"), save->m_uploaded},
             {QStringLiteral("room"), save->m_room},
             {QStringLiteral("g"), save->m_game},
             {QStringLiteral("at"), save->m_uploaded_at}};
    }
    ours[save->m_id] = row;
  }
  if (!any)
    return;
  const QString path = PendingPath();
  QLockFile lock(path + QStringLiteral(".lock"));
  lock.setStaleLockTime(10000);
  if (!lock.tryLock(500))
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: the list of unfinished saves is in use; not written");
    return;
  }
  QJsonArray rows;
  QByteArray before;
  if (QFile file(path); file.open(QIODevice::ReadOnly))
  {
    before = file.read(256 * 1024);
    for (const QJsonValue& row :
         QJsonDocument::fromJson(before).object().value(QStringLiteral("saves")).toArray())
    {
      if (!ours.contains(row.toObject().value(QStringLiteral("id")).toString()))
        rows.push_back(row);
    }
  }
  int waiting = 0;
  for (const auto& entry : ours)
  {
    if (entry.second.isEmpty())
      continue;
    rows.push_back(entry.second);
    ++waiting;
  }
  if (before.isEmpty() && rows.isEmpty())
    return;
  const QByteArray text = QJsonDocument(QJsonObject{{QStringLiteral("v"), 1},
                                                    {QStringLiteral("saves"), rows}})
                              .toJson(QJsonDocument::Compact);
  if (text == before)
    return;
  QSaveFile file(path);
  const bool ok =
      file.open(QIODevice::WriteOnly) && file.write(text) == text.size() && file.commit();
  NOTICE_LOG_FMT(COMMON, "Save replay: list of unfinished saves {}: {} of this launcher",
                 ok ? "written" : "could not be written", waiting);
}

void SaveReplay::ContinuePending()
{
  QJsonArray rows;
  {
    const QString path = PendingPath();
    QFile file(path);
    if (!file.exists())
      return;
    QLockFile lock(path + QStringLiteral(".lock"));
    lock.setStaleLockTime(10000);
    if (!lock.tryLock(500) || !file.open(QIODevice::ReadOnly))
    {
      NOTICE_LOG_FMT(COMMON, "Save replay: the list of unfinished saves couldn't be read");
      return;
    }
    rows = QJsonDocument::fromJson(file.read(256 * 1024))
               .object()
               .value(QStringLiteral("saves"))
               .toArray();
  }
  const qint64 now = QDateTime::currentSecsSinceEpoch();
  constexpr qint64 KEEP = std::chrono::duration_cast<std::chrono::seconds>(KEEP_TIME).count();
  int old = 0;
  for (const QJsonValue& value : rows)
  {
    const QJsonObject row = value.toObject();
    const QString id = row.value(QStringLiteral("id")).toString();
    const qint64 uploaded = row.value(QStringLiteral("uploaded")).toInteger();
    const qint64 at = row.value(QStringLiteral("at")).toInteger();
    if (!Chat::ValidReplayId(id) || uploaded < 0)
      continue;
    const qint64 age = std::max<qint64>(0, now - at);
    SaveReplay* const save = Get(QStringLiteral("pending %1 %2").arg(id).arg(uploaded));
    if (age >= KEEP)
    {
      // Too late. Only its row is removed (it counts as a final one of this launcher).
      ++old;
      save->m_id = id;
      save->m_uploaded = uploaded;
      save->m_confirmed = true;
      save->m_asked = true;
      save->m_state = State::Gone;
      continue;
    }
    NOTICE_LOG_FMT(COMMON, "Save replay: continued from the last start: id {}, {} s old",
                   id.toStdString(), age);
    save->m_room = row.value(QStringLiteral("room")).toString();
    save->m_game = row.value(QStringLiteral("g")).toString();
    save->Uploaded(id, Chat::KnownSite(), uploaded, false);
    save->m_base = Clock::now() - std::chrono::seconds(age) / Speed();
    save->m_uploaded_at = now - age;
    save->Ask("the last start");
  }
  if (old != 0)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: {} unfinished saves are too old and not continued", old);
    WritePending();
  }
}

void SaveReplay::Shutdown()
{
  if (s_down.exchange(true))
    return;
  int waited = 0;
  for (const std::unique_ptr<Request>& request : Requests())
  {
    if (request->thread.joinable())
    {
      waited += request->done ? 0 : 1;
      request->thread.join();
    }
  }
  Requests().clear();
  NOTICE_LOG_FMT(COMMON, "Save replay: the launcher closes; {} requests stopped", waited);
}

// ---------------------------------------------------------------------------------------------

PlayedGames::PlayedGames(ChatModel* chat, QObject* parent) : QObject(parent), m_chat(chat)
{
}

void PlayedGames::Start()
{
  m_rows.clear();
  m_count = 0;
  if (!std::exchange(m_newest_id, QString()).isEmpty())
    emit NewestIdChanged();
}

void PlayedGames::Message(const QJsonObject& message)
{
  const auto text = [&message](const QString& key) { return message.value(key).toString(); };
  const QString ev = text(QStringLiteral("ev"));
  const QString room = text(QStringLiteral("room"));
  const QString game = text(QStringLiteral("g"));
  const QString id = text(QStringLiteral("id"));
  if (game.isEmpty() || game.size() > 64 || room.size() > 128)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: a message that names no game is not used");
    return;
  }
  auto row = std::find_if(m_rows.begin(), m_rows.end(), [&](const Row& candidate) {
    return candidate.room == room && candidate.game == game;
  });
  if (row == m_rows.end())
  {
    SaveReplay* const save = SaveReplay::ForGame(room, game);
    save->AddHome(m_chat);
    m_rows.push_back({room, game, 0, save});
    row = m_rows.end() - 1;
  }
  SaveReplay* const save = row->save;
  if (!id.isEmpty() && id.size() <= 64 && id != m_newest_id)
  {
    m_newest_id = id;
    emit NewestIdChanged();
  }
  const auto supersede = [&](bool all, const char* why) {
    for (auto older = m_rows.begin(); older != row; ++older)
    {
      if (older->room == room && (all || (!id.isEmpty() && older->save->Id() == id)))
        older->save->Superseded(why);
    }
  };
  if (ev == QStringLiteral("began"))
  {
    supersede(false, "a newer game has the same id");
    save->Began(id);
  }
  else if (ev == QStringLiteral("finished"))
  {
    supersede(true, "a newer game of the room ended");
    save->Finished(id, text(QStringLiteral("site")),
                   message.value(QStringLiteral("upload")).toBool(), text(QStringLiteral("why")));
    if (row->number == 0)
      row->number = ++m_count;
    if (row->number >= m_current_number || m_count == 1)
    {
      m_current = save;
      m_current_number = row->number;
      emit CurrentChanged();
    }
  }
  else if (ev == QStringLiteral("written"))
  {
    save->AddFile(text(QStringLiteral("file")));
  }
  else if (ev == QStringLiteral("uploaded"))
  {
    save->Uploaded(id, text(QStringLiteral("site")),
                   message.value(QStringLiteral("uploaded")).toInteger(),
                   message.value(QStringLiteral("saved")).toBool(),
                   message.value(QStringLiteral("unfinished")).toBool());
  }
  else if (ev == QStringLiteral("upload-failed"))
  {
    save->UploadFailed(text(QStringLiteral("why")));
  }
}

void PlayedGames::SaveKey(const QJsonObject& message)
{
  const QString room = message.value(QStringLiteral("room")).toString();
  const QString game = message.value(QStringLiteral("g")).toString();
  if (game.isEmpty() || game.size() > 64 || room.size() > 128)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: a message that names no game is not used");
    return;
  }
  const auto row = std::find_if(m_rows.begin(), m_rows.end(), [&](const Row& candidate) {
    return candidate.room == room && candidate.game == game;
  });
  // Never another game instead: a save can't be undone.
  if (row == m_rows.end() || !row->save)
  {
    NOTICE_LOG_FMT(COMMON, "Save replay: Z for a game that isn't known: nothing is saved");
    return;
  }
  NOTICE_LOG_FMT(COMMON, "Save replay: Z on the results screen, port {}",
                 message.value(QStringLiteral("port")).toInt(-1) + 1);
  row->save->Ask("Z on the results screen");
}

void PlayedGames::EngineEnded()
{
  for (const Row& row : m_rows)
  {
    if (row.save)
      row.save->EngineEnded();
  }
}

bool PlayedGames::UploadPending() const
{
  return std::any_of(m_rows.begin(), m_rows.end(),
                     [](const Row& row) { return row.save && row.save->UploadPending(); });
}

// ---------------------------------------------------------------------------------------------

WatchedGames::WatchedGames(const QString& watch, const QString& site, ChatModel* chat,
                           QObject* parent)
    : QObject(parent), m_watch(watch), m_site(site), m_chat(chat)
{
}

SaveReplay* WatchedGames::Save(int number) const
{
  SaveReplay* const save = SaveReplay::ForWatched(m_watch, number);
  save->AddHome(m_chat);
  save->SetWatchedSite(m_site);
  return save;
}

void WatchedGames::Id(int number, const QString& id)
{
  if (number <= 0 || !Chat::ValidReplayId(id))
    return;
  Game& game = m_games[number];
  if (!game.id.isEmpty() && game.id != id)
    NOTICE_LOG_FMT(COMMON, "Watch: game {}: its id changed", number);
  game.id = id;
  // An unused id goes on to the room's next game. When the older game's replay arrives after all,
  // the older one keeps it and the newer one gets another. So this can change back.
  for (const auto& [other, named] : m_games)
  {
    if (!named.id.isEmpty())
      Save(other)->SetWatchedId(named.id, IdShared(other));
  }
}

bool WatchedGames::IdShared(int number) const
{
  const QString& id = m_games.at(number).id;
  return std::any_of(m_games.upper_bound(number), m_games.end(),
                     [&id](const auto& newer) { return newer.second.id == id; });
}

void WatchedGames::Real(int number, const char* why)
{
  Game& game = m_games[number];
  if (game.real)
    return;
  game.real = true;
  NOTICE_LOG_FMT(COMMON, "Watch: game {} is over ({}); {}", number, why,
                 game.shown ? "its end was shown" : "kept inside until its end is shown");
  Save(number)->WatchedOver();
  Update(number);
}

void WatchedGames::Update(int number)
{
  const Game& game = m_games[number];
  if (!game.shown)
    return;
  SaveReplay* const save = Save(number);
  if (!game.real)
  {
    NOTICE_LOG_FMT(COMMON, "Watch: game {}: the button stays grey: the players may still be playing",
                   number);
  }
  else if (game.reason == static_cast<int>(Orca::UX::ReplayCapture::FEED_END_RESTARTED) ||
           game.reason == static_cast<int>(Orca::UX::ReplayCapture::FEED_END_NOT_SAVED))
  {
    save->NoReplay();
  }
  else
  {
    save->WatchedShown();
    NOTICE_LOG_FMT(COMMON, "Watch: game {}: its end was shown and it is over: the button is on",
                   number);
  }
  if (number >= m_current_number)
  {
    m_current_number = number;
    m_current = save;
    emit CurrentChanged();
  }
}

void WatchedGames::Event(const QJsonObject& event)
{
  const QString e = event.value(QStringLiteral("e")).toString();
  const int number = event.value(QStringLiteral("game")).toInt();
  const QString id = event.value(QStringLiteral("id")).toString();
  const QString ended_by = event.value(QStringLiteral("ended_by")).toString();
  const bool from_players =
      ended_by == QStringLiteral("feed") || ended_by == QStringLiteral("server");
  const auto newer = [&](const char* why) {
    for (auto& [other, game] : m_games)
    {
      if (other < number)
        Real(other, why);
    }
  };

  if (e == QStringLiteral("state"))
  {
    const QString state = Chat::CleanText(event.value(QStringLiteral("state")).toString(), 16);
    NOTICE_LOG_FMT(COMMON, "Watch: the room is {}", state.toStdString());
    Id(number, id);
    Id(event.value(QStringLiteral("last_game")).toInt(),
       event.value(QStringLiteral("last_id")).toString());
    newer("a newer game is named");
    if (state != QStringLiteral("live"))
    {
      for (auto& [other, game] : m_games)
      {
        if (game.over)
          Real(other, "the room isn't live");
      }
    }
    return;
  }
  if (e == QStringLiteral("closed"))
  {
    NOTICE_LOG_FMT(COMMON, "Watch: the room has closed");
    for (auto& [other, game] : m_games)
    {
      if (game.over)
        Real(other, "the room has closed");
    }
    return;
  }
  if (number <= 0)
    return;

  const auto note = [&](bool by_server) {
    const QString key = QStringLiteral("note %1 %2").arg(m_watch).arg(number);
    m_chat->AddOnce(key, by_server ? ChatKind::Disputed : ChatKind::Picture,
                    by_server ? tr("The two players' games did not fully match; what you see may "
                                   "differ slightly.") :
                                tr("This picture may not match the real game"),
                    number);
  };
  if (e == QStringLiteral("game"))
  {
    Id(number, id);
    newer("a newer game is named");
  }
  else if (e == QStringLiteral("begin"))
  {
    NOTICE_LOG_FMT(COMMON, "Watch: game {} began on screen", number);
    m_games[number].begun = true;
    Id(number, id);
  }
  else if (e == QStringLiteral("over") || e == QStringLiteral("end") ||
           e == QStringLiteral("played") || e == QStringLiteral("failed"))
  {
    Id(number, id);
    Game& game = m_games[number];
    if (from_players)
      game.reason = event.value(QStringLiteral("reason")).toInt();
    if (e == QStringLiteral("over"))
    {
      game.over = true;
    }
    else if (e == QStringLiteral("failed") && !game.begun)
    {
      NOTICE_LOG_FMT(COMMON, "Watch: game {} was never shown: it can't be saved here", number);
      return;
    }
    else if (!game.shown)
    {
      game.shown = true;
      NOTICE_LOG_FMT(COMMON, "Watch: the end of game {} was shown ({})", number, e.toStdString());
      Update(number);
    }
    if (from_players)
      Real(number, "the players or the server ended it");
  }
  else if (e == QStringLiteral("note"))
  {
    note(event.value(QStringLiteral("by")).toString() != QStringLiteral("check"));
  }
  else if (e == QStringLiteral("disputed"))
  {
    const auto game = m_games.find(number);
    if (game != m_games.end() && game->second.shown)
      note(true);
    else
      NOTICE_LOG_FMT(COMMON, "Watch: game {} is disputed; its note comes with its picture", number);
  }
}

void WatchedGames::EngineEnded()
{
  for (const auto& [number, game] : m_games)
  {
    Save(number)->WatchedNewsEnded();
    if (game.begun && !game.shown)
    {
      NOTICE_LOG_FMT(COMMON, "Watch: game {}: the window closed before its end was shown; its "
                             "button stays grey",
                     number);
    }
  }
}

// ---------------------------------------------------------------------------------------------

SaveReplayButton::SaveReplayButton(QWidget* parent) : QPushButton(parent)
{
  setAutoDefault(false);
  setDefault(false);
  connect(this, &QPushButton::clicked, this, &SaveReplayButton::Press);
  Update();
}

void SaveReplayButton::SetReplay(SaveReplay* replay, int game)
{
  if (m_replay && m_replay != replay)
    disconnect(m_replay, nullptr, this, nullptr);
  if (replay && m_replay != replay)
    connect(replay, &SaveReplay::Changed, this, &SaveReplayButton::Update);
  m_replay = replay;
  m_game = game;
  Update();
}

void SaveReplayButton::Press()
{
  if (!m_replay)
    return;
  if (m_replay->GetState() == SaveReplay::State::Saved)
    Chat::OpenLink(m_replay->Link());
  else
    m_replay->Ask("the button");
}

void SaveReplayButton::Update()
{
  const SaveReplay::State state =
      m_replay ? m_replay->GetState() : SaveReplay::State::Before;
  QString text;
  switch (state)
  {
  case SaveReplay::State::Before:
    text = tr("Save replay (available when the game ends)");
    break;
  case SaveReplay::State::Idle:
    text = m_game > 0 ? tr("Save replay (game %1)").arg(m_game) : tr("Save replay");
    break;
  case SaveReplay::State::Waiting:
  case SaveReplay::State::Sending:
    text = tr("Saving...");
    break;
  case SaveReplay::State::Retrying:
    text = tr("Saving, trying again");
    break;
  case SaveReplay::State::Saved:
    text = tr("Saved - View");
    break;
  case SaveReplay::State::Refused:
    text = m_replay->GetRefusal() == SaveReplay::Refusal::NoReplay ?
               tr("This game has no replay") :
           m_replay->GetRefusal() == SaveReplay::Refusal::OtherSite ?
               tr("This game isn't kept on the server") :
               tr("Couldn't be saved");
    break;
  case SaveReplay::State::Gone:
    text = tr("No longer on the server");
    break;
  }
  const bool enabled = m_replay && m_replay->Clickable();
  setText(text);
  setEnabled(enabled);
  const QString shown = QStringLiteral("%1 %2 %3")
                            .arg(QString::fromLatin1(SaveReplay::StateName(state)))
                            .arg(enabled ? 1 : 0)
                            .arg(m_game);
  if (shown == m_shown)
    return;
  m_shown = shown;
  NOTICE_LOG_FMT(COMMON, "Save replay: button: {}, {} (game {})", SaveReplay::StateName(state),
                 enabled ? "on" : "grey", m_game);
  Chat::Dump("button", {{QStringLiteral("state"), QString::fromLatin1(SaveReplay::StateName(state))},
                        {QStringLiteral("enabled"), enabled},
                        {QStringLiteral("game"), m_game},
                        {QStringLiteral("text"), text}});
}

// ---------------------------------------------------------------------------------------------

SpectateLinkButton::SpectateLinkButton(PlayedGames* games, QWidget* parent)
    : QPushButton(parent), m_games(games), m_said_timer(new QTimer(this))
{
  setAutoDefault(false);
  setDefault(false);
  m_said_timer->setSingleShot(true);
  connect(m_said_timer, &QTimer::timeout, this, [this] {
    m_said.clear();
    Update();
  });
  connect(this, &QPushButton::clicked, this, &SpectateLinkButton::Press);
  connect(games, &PlayedGames::NewestIdChanged, this, [this] {
    // A new engine: another room, so another link.
    if (m_games->NewestId().isEmpty())
      m_watch.clear();
    Update();
  });
  Update();
}

void SpectateLinkButton::Update()
{
  setText(m_asking ? tr("Getting the link...") : !m_said.isEmpty() ? m_said : tr("Copy spectate link"));
  setEnabled(!m_asking && (!m_watch.isEmpty() || !m_games->NewestId().isEmpty()));
  setToolTip(isEnabled() || m_asking ?
                 tr("Copies a link that opens this match in a spectator's Subspace.") :
                 tr("Available once a game has started."));
}

void SpectateLinkButton::Say(const QString& text)
{
  m_said = text;
  m_said_timer->start(4000);
  Update();
}

void SpectateLinkButton::Press()
{
  if (m_asking)
    return;
  if (!m_watch.isEmpty())
  {
    Answer(200, m_watch);
    return;
  }
  const QString id = m_games->NewestId();
  static const QRegularExpression s_id(QStringLiteral("^[A-Za-z0-9_-]{1,64}$"));
  if (!s_id.match(id).hasMatch() || s_down)
    return;
  m_asking = true;
  Update();
  NOTICE_LOG_FMT(COMMON, "Spectate link: asked");
  const std::string url = Chat::KnownSite().toStdString() + "/v1/live?replay=" + id.toStdString();
  auto& requests = Requests();
  for (auto it = requests.begin(); it != requests.end();)
  {
    if ((*it)->done)
    {
      (*it)->thread.join();
      it = requests.erase(it);
    }
    else
    {
      ++it;
    }
  }
  Request* const request = requests.emplace_back(std::make_unique<Request>()).get();
  // The button may be gone when the answer comes; the program's own object takes it.
  request->thread = std::thread([button = QPointer<SpectateLinkButton>(this), request, url] {
    Common::HttpRequest http(8s, [](s64, s64 received, s64, s64) {
      return !s_down && received <= MAX_ANSWER;
    });
    const Common::HttpRequest::Response response =
        http.Get(url, {}, Common::HttpRequest::AllowedReturnCodes::All);
    const int status = response ? http.GetLastResponseCode() : 0;
    QString watch;
    if (status == 200)
    {
      watch = QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char*>(response->data()),
                                                 static_cast<qsizetype>(response->size())))
                  .object()
                  .value(QStringLiteral("id"))
                  .toString();
    }
    if (!s_down)
    {
      QueueOnObject(QCoreApplication::instance(), [button, status, watch] {
        if (button)
        {
          button->m_asking = false;
          button->Answer(status, watch);
        }
      });
    }
    request->done = true;
  });
}

void SpectateLinkButton::Answer(int status, const QString& watch)
{
  // As WatchLink::IsId: nothing else may become part of a link.
  static const QRegularExpression s_watch(QStringLiteral("^[A-Za-z0-9_-]{1,32}$"));
  const bool good = status == 200 && s_watch.match(watch).hasMatch();
  NOTICE_LOG_FMT(COMMON, "Spectate link: status {}, {}", status,
                 good ? "copied" : status == 200 ? "an answer that is no id" : "no link");
  if (good)
  {
    m_watch = watch;
    QGuiApplication::clipboard()->setText(Chat::KnownSite() + QStringLiteral("/live/") + watch);
    Say(tr("Spectate link copied"));
  }
  else if (status == 404)
  {
    Say(tr("This match can't be spectated"));
  }
  else
  {
    Say(tr("Couldn't get the link"));
  }
}
