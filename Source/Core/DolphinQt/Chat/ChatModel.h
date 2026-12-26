// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include <QDateTime>
#include <QJsonObject>
#include <QObject>
#include <QString>

enum class ChatKind
{
  Player,
  Own,
  System,
  Saved,
  SavedCut,
  SaveFailed,
  Disputed,
  Picture,
};

struct ChatLine
{
  quint64 seq = 0;
  QDateTime time;
  ChatKind kind = ChatKind::System;
  QString sender;
  QString text;
  QString link;
  int game = 0;
  // A colour name for a system line, empty for the usual one. Never from outside.
  QString color;
};

namespace Chat
{
constexpr int MAX_CHARACTERS = 200;
constexpr int MAX_BYTES = 800;
constexpr int MAX_NAME = 32;
constexpr int MAX_LINES = 500;
constexpr int RATE_LINES = 5;
constexpr std::chrono::seconds RATE_TIME{5};

// One line of plain text: no control characters, line breaks, direction marks or invisible
// characters. Longer than `most` characters: cut, with "..." at the end.
QString CleanText(const QString& text, int most = MAX_CHARACTERS);
QString CleanName(const QString& name);

// A line of the With Friends lobby, where the client joins the sender's name and id with the text
// ("name[2]: text"). `players`: id and name of everybody seen in the lobby. Nothing for a line that
// isn't a player's.
struct Received
{
  QString peer;
  QString name;
  QString text;
};
std::optional<Received> SplitReceived(const QString& line,
                                      const std::set<std::pair<int, QString>>& players);

// The launcher's own match server. Never a site named by an engine, a room, a peer or a file.
QString KnownSite();
bool ValidReplayId(const QString& id);
QString ReplayLink(const QString& id);
// The replay page `text` is the address of, rebuilt from the known site; nothing for any other text.
std::optional<QString> KnownReplayLink(const QString& text);
void OpenLink(const QString& link);

// Test switches: read only in builds that are not releases.
QString TestSwitch(const char* name);
// Writes one JSON line to ORCA_TEST_UI_DUMP and tells the listeners (the test script).
void Dump(const char* what, QJsonObject object = {});
void SetDumpListener(QObject* owner, std::function<void(const QString& what)> listener);
}

// The lines of one launcher window's chat. Every view shows this one list.
class ChatModel final : public QObject
{
  Q_OBJECT
public:
  enum class Mode
  {
    Anyone,
    Friends,
    Watch,
    // The chat with one friend of the friends list (Account/FriendChatDialog). AccountHooks sends
    // its lines and counts them; "Hide messages from others" is a setting of the rooms' chats and
    // hides nothing here.
    Friend,
  };
  // Hands a checked line to the transport. False: it can't be sent now.
  using Sender = std::function<bool(quint32 counter, const QString& text)>;

  ChatModel(Mode mode, QObject* parent);
  ~ChatModel() override;

  Mode GetMode() const { return m_mode; }
  const std::deque<ChatLine>& Lines() const { return m_lines; }
  // False for another player's line while "Hide messages from others" is on.
  static bool Shown(const ChatLine& line);
  // Whether this chat's views show the line.
  bool Shows(const ChatLine& line) const { return m_mode == Mode::Friend || Shown(line); }

  void SetSender(Sender sender) { m_sender = std::move(sender); }
  void SetOwnName(const QString& name) { m_own_name = name; }

  // `peer` tells the senders apart for the limit of lines a person may send.
  void AddPlayer(const QString& peer, const QString& name, const QString& text);
  void AddOwn(const QString& name, const QString& text);
  // This PC's own lines. They are never sent.
  void AddLocal(ChatKind kind, const QString& text, const QString& link = {}, int game = 0,
                const QString& color = {});
  // As AddLocal, but only the first time `key` is used.
  bool AddOnce(const QString& key, ChatKind kind, const QString& text, int game);

  // False with `problem` when the line wasn't sent; the text stays in the box then.
  bool Send(const QString& text, QString* problem);
  // The engine's answer to a sent line.
  void Sent(quint32 counter, bool ok, const QString& why);

  void SetOpen(bool open, const QString& why);
  bool CanSend() const { return m_open && m_mode != Mode::Watch; }
  // What the text box says while nothing can be sent.
  QString ClosedText() const;

  void Clear(const char* why);

  int Unread() const { return m_unread; }
  void MarkRead();

  void SetTyping(QObject* who, bool typing);
  bool Typing() const { return !m_typing.empty(); }
  void SetGameRunning(bool running) { m_game_running = running; }
  bool GameRunning() const { return m_game_running; }
  // Tells the views to draw every line again (a setting changed).
  void Redraw();

signals:
  void LineAdded(const ChatLine& line);
  void Reset();
  void OpenChanged();
  void UnreadChanged();
  void TypingChanged(bool typing);
  // A mode for the window over the game was picked in the Options menu, also the one already set.
  void OverGameChosen();
  // A state line of the chat's windows for the engine's log. Never a chat line or a typed word.
  void Note(const QString& text);

private:
  using Clock = std::chrono::steady_clock;

  void Add(ChatLine line);
  static bool TooFast(std::deque<Clock::time_point>* times);

  const Mode m_mode;
  std::deque<ChatLine> m_lines;
  std::set<QString> m_once;
  std::map<QString, std::deque<Clock::time_point>> m_peer_times;
  std::deque<Clock::time_point> m_own_times;
  std::set<QObject*> m_typing;
  Sender m_sender;
  QString m_own_name;
  quint64 m_seq = 0;
  quint32 m_counter = 0;
  int m_unread = 0;
  int m_dropped = 0;
  int m_removed = 0;
  bool m_open = false;
  bool m_game_running = false;
};
