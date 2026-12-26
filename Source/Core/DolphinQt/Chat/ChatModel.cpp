// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Chat/ChatModel.h"

#include <algorithm>
#include <utility>
#include <vector>

#include <QDesktopServices>
#include <QFile>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QUrl>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/UX/Probe.h"
#include "DolphinQt/Chat/ChatSettings.h"
#include "DolphinQt/NetPlay/MatchDialog.h"

namespace
{
const char* KindName(ChatKind kind)
{
  switch (kind)
  {
  case ChatKind::Player:
    return "player";
  case ChatKind::Own:
    return "own";
  case ChatKind::System:
    return "system";
  case ChatKind::Saved:
    return "saved";
  case ChatKind::SavedCut:
    return "saved-cut";
  case ChatKind::SaveFailed:
    return "save-failed";
  case ChatKind::Disputed:
    return "disputed";
  case ChatKind::Picture:
    return "picture";
  }
  return "?";
}

const char* ModeName(ChatModel::Mode mode)
{
  return mode == ChatModel::Mode::Anyone  ? "with anyone" :
         mode == ChatModel::Mode::Friends ? "with friends" :
         mode == ChatModel::Mode::Friend  ? "with a friend of the list" :
                                            "watching";
}

struct DumpListener
{
  QPointer<QObject> owner;
  std::function<void(const QString&)> tell;
};

std::vector<DumpListener>& Listeners()
{
  static std::vector<DumpListener> s_listeners;
  return s_listeners;
}
}

namespace Chat
{
QString CleanText(const QString& text, int most)
{
  QList<uint> kept;
  for (const uint c : text.toUcs4())
  {
    const bool space = c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0x2028 || c == 0x2029;
    const bool invisible = (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) ||
                           (c >= 0x2060 && c <= 0x206F) || c == 0x061C || c == 0x180E ||
                           c == 0xFEFF || (c >= 0xE0000 && c <= 0xE007F) ||
                           (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF;
    // Qt's text document starts a new block at U+FDD0 and U+FDD1, its own marks: a player could
    // make a line of ours with them. No text needs any of these.
    const bool no_character = (c >= 0xFDD0 && c <= 0xFDEF) || (c & 0xFFFE) == 0xFFFE || c == 0xFFFC;
    if (invisible || no_character)
      continue;
    kept.push_back(space ? 0x20 : c);
  }
  const auto make = [](const QList<uint>& points) {
    return QString::fromUcs4(reinterpret_cast<const char32_t*>(points.constData()), points.size());
  };
  QString clean = make(kept).trimmed();
  kept = clean.toUcs4();
  if (kept.size() > most)
  {
    kept.resize(std::max(0, most - 3));
    clean = make(kept) + QStringLiteral("...");
  }
  return clean;
}

QString CleanName(const QString& name)
{
  const QString clean = CleanText(name, MAX_NAME);
  return clean.isEmpty() ? QStringLiteral("?") : clean;
}

std::optional<Received> SplitReceived(const QString& line,
                                      const std::set<std::pair<int, QString>>& players)
{
  // A name may itself look like "name[1]: text". The longest start that fits a player is the
  // sender's: the client puts the real name and id in front of everything.
  std::optional<Received> found;
  qsizetype longest = 0;
  for (const auto& [pid, name] : players)
  {
    const QString start = QStringLiteral("%1[%2]: ").arg(name, QString::number(pid));
    if (start.size() > longest && line.startsWith(start))
    {
      longest = start.size();
      found = Received{QString::number(pid), name, line.mid(start.size())};
    }
  }
  if (found)
    return found;

  // From nobody who is known. With more than one "[id]: " it can't be told whose name it starts
  // with: then the line is shown whole and nobody is named for it.
  static const QRegularExpression s_mark(QStringLiteral("\\[(\\d{1,3})\\]: "));
  const QRegularExpressionMatch mark = s_mark.match(line);
  if (!mark.hasMatch() || mark.capturedStart() > 64)
    return std::nullopt;
  if (s_mark.match(line, mark.capturedEnd()).hasMatch())
  {
    NOTICE_LOG_FMT(COMMON, "Chat: a line's sender isn't known: shown without a name");
    return Received{QStringLiteral("unknown"), QStringLiteral("?"), line};
  }
  return Received{mark.captured(1), line.left(mark.capturedStart()), line.mid(mark.capturedEnd())};
}

QString KnownSite()
{
  return QString::fromStdString(
      MatchServerSite(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER)));
}

bool ValidReplayId(const QString& id)
{
  static const QRegularExpression s_id(QRegularExpression::anchoredPattern(
      QStringLiteral("[23456789abcdefghjkmnpqrstuvwxyz]{8}|[0-9a-f]{32}")));
  return s_id.match(id).hasMatch();
}

QString ReplayLink(const QString& id)
{
  return ValidReplayId(id) ? QString(KnownSite() + QStringLiteral("/replay/") + id) : QString();
}

std::optional<QString> KnownReplayLink(const QString& text)
{
  if (text.size() > 512)
    return std::nullopt;
  const QUrl site(KnownSite(), QUrl::StrictMode);
  const QUrl url(text, QUrl::StrictMode);
  if (!site.isValid() || !url.isValid() || site.host().isEmpty())
    return std::nullopt;
  const auto port = [](const QUrl& u) {
    return u.port(u.scheme() == QStringLiteral("https") ? 443 : 80);
  };
  if (url.scheme() != site.scheme() || url.host() != site.host() || port(url) != port(site) ||
      text.contains(QLatin1Char('@')) || text.contains(QLatin1Char('%')) || !url.userInfo().isEmpty() || url.hasQuery() ||
      url.hasFragment())
  {
    return std::nullopt;
  }
  const QString start = QStringLiteral("/replay/");
  const QString path = url.path(QUrl::FullyEncoded);
  if (!path.startsWith(start) || !ValidReplayId(path.mid(start.size())))
    return std::nullopt;
  return ReplayLink(path.mid(start.size()));
}

void OpenLink(const QString& link)
{
  const std::optional<QString> known = KnownReplayLink(link);
  if (!known)
  {
    NOTICE_LOG_FMT(COMMON, "Chat: link not opened: not a replay page of the match server");
    return;
  }
  const bool blocked = TestSwitch("ORCA_TEST_UI_NO_BROWSER") == QStringLiteral("1");
  NOTICE_LOG_FMT(COMMON, "Chat: link opened{}", blocked ? " (test: only written down)" : "");
  Dump("link", {{QStringLiteral("link"), *known}});
  if (!blocked)
    QDesktopServices::openUrl(QUrl(*known));
}

QString TestSwitch(const char* name)
{
  return Orca::UX::ReleaseBuild() ? QString() : qEnvironmentVariable(name);
}

void Dump(const char* what, QJsonObject object)
{
  static const QString s_path = TestSwitch("ORCA_TEST_UI_DUMP");
  const QString name = QString::fromLatin1(what);
  if (!s_path.isEmpty())
  {
    object[QStringLiteral("what")] = name;
    object[QStringLiteral("at")] = QDateTime::currentMSecsSinceEpoch();
    QFile file(s_path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Append))
      file.write(QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n');
  }
  const std::vector<DumpListener> listeners = Listeners();
  for (const DumpListener& listener : listeners)
  {
    if (listener.owner)
      listener.tell(name);
  }
}

void SetDumpListener(QObject* owner, std::function<void(const QString&)> listener)
{
  std::erase_if(Listeners(), [](const DumpListener& l) { return l.owner.isNull(); });
  Listeners().push_back({owner, std::move(listener)});
}
}

ChatModel::ChatModel(Mode mode, QObject* parent) : QObject(parent), m_mode(mode)
{
  NOTICE_LOG_FMT(COMMON, "Chat: made: {}", ModeName(mode));
}

ChatModel::~ChatModel()
{
  NOTICE_LOG_FMT(COMMON, "Chat: ended: {}: {} lines added, {} dropped, {} old ones removed",
                 ModeName(m_mode), m_seq, m_dropped, m_removed);
}

bool ChatModel::Shown(const ChatLine& line)
{
  return line.kind != ChatKind::Player || !Config::Get(ChatSettings::HIDE_OTHERS);
}

bool ChatModel::TooFast(std::deque<Clock::time_point>* times)
{
  const Clock::time_point now = Clock::now();
  while (!times->empty() && now - times->front() >= Chat::RATE_TIME)
    times->pop_front();
  if (times->size() >= Chat::RATE_LINES)
    return true;
  times->push_back(now);
  return false;
}

void ChatModel::Add(ChatLine line)
{
  line.seq = ++m_seq;
  line.time = QDateTime::currentDateTime();
  if (!line.link.isEmpty())
    NOTICE_LOG_FMT(COMMON, "Chat: line {} has a link to the match server", line.seq);
  NOTICE_LOG_FMT(COMMON, "Chat: line {} added: {}, {} characters", line.seq, KindName(line.kind),
                 line.text.size());
  m_lines.push_back(line);
  if (m_lines.size() > Chat::MAX_LINES)
  {
    m_lines.pop_front();
    if (m_removed++ == 0)
      NOTICE_LOG_FMT(COMMON, "Chat: over {} lines: the oldest are removed", Chat::MAX_LINES);
  }
  const bool shown = Shows(line);
  // With a friend only his lines are news: the red ones answer what was just sent from here.
  if (shown && line.kind != ChatKind::Own &&
      (m_mode != Mode::Friend || line.kind == ChatKind::Player))
  {
    ++m_unread;
  }
  Chat::Dump("line", {{QStringLiteral("kind"), QString::fromLatin1(KindName(line.kind))},
                      {QStringLiteral("count"), static_cast<int>(m_lines.size())},
                      {QStringLiteral("length"), static_cast<int>(line.text.size())},
                      {QStringLiteral("link"), line.link},
                      {QStringLiteral("game"), line.game}});
  if (shown)
    emit LineAdded(line);
  emit UnreadChanged();
}

void ChatModel::AddPlayer(const QString& peer, const QString& name, const QString& text)
{
  const QString clean = Chat::CleanText(text);
  if (clean.isEmpty())
  {
    ++m_dropped;
    NOTICE_LOG_FMT(COMMON, "Chat: line dropped: nothing left to show");
    return;
  }
  // The server limits the friends list's chat, and lines that waited for a game's end come at once.
  if (m_mode != Mode::Friend && TooFast(&m_peer_times[peer]))
  {
    ++m_dropped;
    NOTICE_LOG_FMT(COMMON, "Chat: line dropped: too fast ({} dropped so far)", m_dropped);
    return;
  }
  ChatLine line;
  line.kind = ChatKind::Player;
  line.sender = Chat::CleanName(name);
  line.text = clean;
  Add(std::move(line));
}

void ChatModel::AddOwn(const QString& name, const QString& text)
{
  ChatLine line;
  line.kind = ChatKind::Own;
  line.sender = Chat::CleanName(name);
  line.text = Chat::CleanText(text);
  if (!line.text.isEmpty())
    Add(std::move(line));
}

void ChatModel::AddLocal(ChatKind kind, const QString& text, const QString& link, int game,
                         const QString& color)
{
  ChatLine line;
  line.kind = kind;
  // Our own sentences may be longer than a player's; names inside them are cleaned with them.
  line.text = Chat::CleanText(text, 1000);
  line.link = link;
  line.game = game;
  line.color = color;
  Add(std::move(line));
}

bool ChatModel::AddOnce(const QString& key, ChatKind kind, const QString& text, int game)
{
  if (!m_once.insert(key).second)
  {
    NOTICE_LOG_FMT(COMMON, "Chat: note not added: this game has one already (game {})", game);
    return false;
  }
  AddLocal(kind, text, {}, game);
  return true;
}

bool ChatModel::Send(const QString& text, QString* problem)
{
  const QString clean = Chat::CleanText(text, Chat::MAX_BYTES);
  if (clean.isEmpty())
    return true;
  if (!CanSend() || !m_sender)
  {
    *problem = ClosedText();
    NOTICE_LOG_FMT(COMMON, "Chat: not sent: the chat isn't open");
    return false;
  }
  if (clean.toUcs4().size() > Chat::MAX_CHARACTERS || clean.toUtf8().size() > Chat::MAX_BYTES)
  {
    *problem = tr("That message is too long.");
    NOTICE_LOG_FMT(COMMON, "Chat: not sent: too long ({} characters)", clean.size());
    return false;
  }
  if (TooFast(&m_own_times))
  {
    *problem = tr("You are sending too fast.");
    NOTICE_LOG_FMT(COMMON, "Chat: not sent: too fast");
    return false;
  }
  if (!m_sender(++m_counter, clean))
  {
    *problem = tr("The message couldn't be sent.");
    NOTICE_LOG_FMT(COMMON, "Chat: not sent: the game doesn't take it");
    return false;
  }
  NOTICE_LOG_FMT(COMMON, "Chat: line {} given to the game: {} characters", m_counter, clean.size());
  AddOwn(m_own_name, clean);
  return true;
}

void ChatModel::Sent(quint32 counter, bool ok, const QString& why)
{
  if (ok)
    return;
  NOTICE_LOG_FMT(COMMON, "Chat: line {} was refused by the game: {}", counter,
                 Chat::CleanText(why, 32).toStdString());
  AddLocal(ChatKind::System, why == QStringLiteral("too-fast") ?
                                 tr("You are sending too fast. Your last message wasn't sent.") :
                                 tr("Your last message wasn't sent."));
}

void ChatModel::SetOpen(bool open, const QString& why)
{
  if (open == m_open)
    return;
  m_open = open;
  NOTICE_LOG_FMT(COMMON, "Chat: sending {} ({})", open ? "on" : "off",
                 Chat::CleanText(why, 64).toStdString());
  if (!open && m_mode == Mode::Anyone)
    AddLocal(ChatKind::System, tr("Chat is closed."));
  emit OpenChanged();
}

QString ChatModel::ClosedText() const
{
  if (m_mode == Mode::Watch)
    return tr("Watchers can't chat in this room");
  if (m_mode == Mode::Friends)
    return tr("Chat is closed");
  return m_game_running ? tr("Waiting for the other players...") : tr("Chat opens during a match");
}

void ChatModel::Clear(const char* why)
{
  NOTICE_LOG_FMT(COMMON, "Chat: cleared: {} ({} lines)", why, m_lines.size());
  m_lines.clear();
  m_once.clear();
  m_peer_times.clear();
  m_unread = 0;
  emit Reset();
  emit UnreadChanged();
}

void ChatModel::MarkRead()
{
  if (m_unread == 0)
    return;
  NOTICE_LOG_FMT(COMMON, "Chat: {} unread lines seen", m_unread);
  m_unread = 0;
  emit UnreadChanged();
}

void ChatModel::SetTyping(QObject* who, bool typing)
{
  const bool before = Typing();
  if (typing)
    m_typing.insert(who);
  else
    m_typing.erase(who);
  if (before != Typing())
    emit TypingChanged(Typing());
}

void ChatModel::Redraw()
{
  emit Reset();
}
