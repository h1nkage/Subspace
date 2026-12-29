// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <map>
#include <optional>
#include <vector>

#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QPushButton>
#include <QString>
#include <QStringList>

class ChatModel;
class QTimer;

// Asks the match server to keep one replay, and tries again until there is a final answer. One
// object per replay, whoever asks for it (a game window's button or the replay browser): one game
// is saved once. "Saved" is only ever what the server answered.
class SaveReplay final : public QObject
{
  Q_OBJECT
public:
  enum class State
  {
    Before,    // the game has not ended
    Idle,      // can be saved
    Waiting,   // asked; the upload isn't there yet
    Sending,   // a request is on its way
    Retrying,  // the next request waits for its time
    Saved,
    Refused,
    Gone,
  };
  enum class Refusal
  {
    None,
    NoReplay,
    OtherSite,
    Failed,
  };

  static SaveReplay* ForGame(const QString& room, const QString& game);
  static SaveReplay* ForWatched(const QString& watch, int game);
  // A replay file with a .server file beside it. Null when that can't be read or used.
  static SaveReplay* ForFile(const QString& replay_path);
  // Saves an earlier launcher didn't finish.
  static void ContinuePending();
  // Stops the requests that are on their way. Later ones are not sent.
  static void Shutdown();
  static void FileMoved(const QString& from, const QString& to);
  // Lines of saves that no open chat asked for go to a chat that can be seen, now or later.
  // `chat` has just been shown in `panel`.
  static void GiveWaitingLines(ChatModel* chat, const QWidget* panel);

  // What the button and the browser show.
  State GetState() const;
  Refusal GetRefusal() const;
  QString Link() const;
  bool Clickable() const;

  // The chat that gets the result, if somebody asked.
  void AddHome(ChatModel* chat);
  void Ask(const char* from);

  // A player's game (the engine's "replay" messages).
  void Began(const QString& id);
  void Finished(const QString& id, const QString& site, bool upload, const QString& why);
  void AddFile(const QString& path);
  void Uploaded(const QString& id, const QString& site, qint64 uploaded, bool saved,
                bool unfinished = false);
  void UploadFailed(const QString& why);
  // A newer game of the same room ended or has the same id: an id that was only announced may be
  // the newer game's by now.
  void Superseded(const char* why);
  void EngineEnded();
  bool UploadPending() const;
  bool Confirmed() const;
  QString Id() const;

  // A watched game.
  // `shared`: a newer game of the room is announced under the same id at the moment. The server
  // gives that game another id when this one's replay arrives after all.
  void SetWatchedId(const QString& id, bool shared);
  // The watch window closed: nobody tells any more when a newer game gets the id.
  void WatchedNewsEnded();
  void SetWatchedSite(const QString& site);
  void WatchedOver();
  void WatchedShown();
  void NoReplay();

  static const char* StateName(State state);

signals:
  void Changed();

private:
  using Clock = std::chrono::steady_clock;

  // The server's answer to one request.
  struct Reply
  {
    int status = 0;
    bool saved = false;
    bool unfinished = false;
    qint64 uploaded = 0;
    // How long ago the replay was uploaded, by the server's own clock alone.
    std::optional<std::chrono::seconds> age;
    int ms = 0;
  };

  explicit SaveReplay(QString name);
  SaveReplay* Lead() { return m_lead ? m_lead->Lead() : this; }
  const SaveReplay* Lead() const { return m_lead ? m_lead->Lead() : this; }
  void Follow(SaveReplay* lead);
  void SetState(State state);
  void Step();
  void Later(Clock::duration wait, const char* why);
  void Send();
  void Answer(const QString& id, bool confirmed, const Reply& reply);
  // When the last request is made.
  Clock::time_point End() const;
  bool WatchedGamesUpload(const Reply& reply) const;
  void SetSaved(bool unfinished, const char* how);
  void Refuse(Refusal refusal, const char* why);
  void Finish(State state);
  void UpdateServerFiles();
  bool SiteKnown() const;

  static std::map<QString, SaveReplay*>& All();
  static SaveReplay* Get(const QString& key);
  static SaveReplay* FindConfirmed(const QString& id, qint64 uploaded, const SaveReplay* except);
  static void WritePending();

  const QString m_name;
  QPointer<SaveReplay> m_lead;
  std::vector<QPointer<ChatModel>> m_homes;
  State m_state = State::Before;
  Refusal m_refusal = Refusal::None;
  bool m_asked = false;
  bool m_watched = false;
  bool m_upload = false;
  bool m_upload_failed = false;
  // Files of this game whose upload has no answer yet (a cut part and the finished game are two).
  int m_uploads_waited = 0;
  bool m_confirmed = false;
  bool m_superseded = false;
  bool m_unfinished = false;
  bool m_in_flight = false;
  QString m_room;
  QString m_game;
  QString m_id;
  QString m_site;
  qint64 m_uploaded = 0;
  // This PC's local time of the upload: only for the file of unfinished saves.
  qint64 m_uploaded_at = 0;
  QStringList m_files;
  std::optional<Clock::time_point> m_base;
  // A watched game's id could be another game's soon after this.
  std::optional<Clock::time_point> m_news_ended;
  Clock::time_point m_asked_at{};
  Clock::time_point m_next{};
  int m_tries = 0;
  int m_requests = 0;
  int m_gone_answers = 0;
  QTimer* m_timer;
  // The link or the state the last line in the chat was about.
  QString m_told;
};

// The games of one engine this PC plays in: turns the "replay" messages into SaveReplay calls.
class PlayedGames final : public QObject
{
  Q_OBJECT
public:
  PlayedGames(ChatModel* chat, QObject* parent);

  // A new engine starts.
  void Start();
  void Message(const QJsonObject& message);
  // The engine's "save-key" message: this PC's player pressed Z on the results screen of a game.
  void SaveKey(const QJsonObject& message);
  void EngineEnded();
  // An ended game's upload has no answer yet.
  bool UploadPending() const;
  // The newest ended game.
  SaveReplay* Current() const { return m_current; }
  int CurrentNumber() const { return m_current_number; }
  // The replay id the engine named last for a game of this room; empty before the first game.
  QString NewestId() const { return m_newest_id; }

signals:
  void CurrentChanged();
  void NewestIdChanged();

private:
  struct Row
  {
    QString room;
    QString game;
    int number = 0;
    QPointer<SaveReplay> save;
  };
  ChatModel* const m_chat;
  std::vector<Row> m_rows;
  QPointer<SaveReplay> m_current;
  int m_current_number = 0;
  int m_count = 0;
  QString m_newest_id;
};

// The games of one watched room. Nothing here changes on screen before the end of a game was
// shown: what the server knows earlier is only written to the log.
class WatchedGames final : public QObject
{
  Q_OBJECT
public:
  WatchedGames(const QString& watch, const QString& site, ChatModel* chat, QObject* parent);

  void Event(const QJsonObject& event);
  void EngineEnded();
  // The newest game whose end was shown.
  SaveReplay* Current() const { return m_current; }
  int CurrentNumber() const { return m_current_number; }

signals:
  void CurrentChanged();

private:
  struct Game
  {
    bool begun = false;
    bool shown = false;
    bool over = false;
    bool real = false;
    int reason = 0;
    bool told = false;
    QString id;
  };
  void Real(int number, const char* why);
  void Id(int number, const QString& id);
  bool IdShared(int number) const;
  void Update(int number);
  SaveReplay* Save(int number) const;

  const QString m_watch;
  const QString m_site;
  ChatModel* const m_chat;
  std::map<int, Game> m_games;
  QPointer<SaveReplay> m_current;
  int m_current_number = 0;
};

// "Save replay": shows a SaveReplay's state; a click asks for the save, or opens the saved replay.
class SaveReplayButton final : public QPushButton
{
  Q_OBJECT
public:
  explicit SaveReplayButton(QWidget* parent = nullptr);
  void SetReplay(SaveReplay* replay, int game);
  void Press();

private:
  void Update();

  QPointer<SaveReplay> m_replay;
  int m_game = 0;
  QString m_shown;
};

// "Copy spectate link": for a player, the web link of their own match (<match server>/live/<id>),
// which opens the match in a viewer's Subspace. The server is asked at the click, by the replay id
// of the room's newest game; the link is put on the clipboard. Grey until a game has begun.
class SpectateLinkButton final : public QPushButton
{
  Q_OBJECT
public:
  explicit SpectateLinkButton(PlayedGames* games, QWidget* parent = nullptr);

private:
  void Press();
  void Answer(int status, const QString& watch);
  void Update();
  void Say(const QString& text);

  PlayedGames* const m_games;
  // The room's public id, once the server gave it: the same for all games of the room.
  QString m_watch;
  QString m_said;
  bool m_asking = false;
  QTimer* m_said_timer;
};
