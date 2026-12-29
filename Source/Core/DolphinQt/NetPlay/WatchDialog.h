// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <QDialog>
#include <QImage>
#include <QPixmap>
#include <QString>

class ChatModel;
class ChatPanel;
class EngineLines;
class GameChatWindow;
class QAction;
class QCheckBox;
class QComboBox;
class QJsonObject;
class QLabel;
class QLineEdit;
class QListView;
class QProcess;
class QTimer;
class QVBoxLayout;
class SaveReplayButton;
class WatchArt;
class WatchedGames;
class WatchListModel;

namespace Orca::WatchList
{
struct Game;
}
namespace HomeLook
{
class Note;
}

// The match server's public list of games that can be watched (GET /v1/watch), in the look of the
// home screen: its background picture, a row for each game with the stage, the fighters, the set's
// score and a running clock, and above them a search box, the modes and the order.
class WatchDialog final : public QDialog
{
  Q_OBJECT
public:
  // `allowed`: false while this launcher runs a game or an online session.
  WatchDialog(std::function<bool()> allowed, QWidget* parent);
  ~WatchDialog() override;

  void Refresh();
  // A clicked subspace://watch/<id> link: the list is asked for, and that game of it is watched as
  // if it had been picked. The window says so when the list does not have it.
  void WatchLinked(const std::string& id);

protected:
  void showEvent(QShowEvent* event) override;
  void hideEvent(QHideEvent* event) override;
  void paintEvent(QPaintEvent* event) override;
  void changeEvent(QEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  void Fetch(std::string site);
  void Done(const std::string& site, int status, const std::string& body, int ms);
  void Failed(int status, const std::string& why);
  // The chosen game's row is selected again after the rows were made anew; a game that is no
  // longer shown is no longer chosen.
  void Reselect();
  // The search, the mode or the order was changed by the user.
  void Narrowed();
  // The status line's sentence for the list as it is shown.
  QString ListSentence() const;
  // Says `text` (nothing, when empty): in the list's middle while it has no rows, otherwise on
  // the line under it.
  void Say(const QString& text);
  // Puts what was said last where it belongs now.
  void PlaceSentence();
  void SetIcons();
  // A key typed outside of the search box goes into it. True when it was taken.
  bool TypeIntoSearch(QKeyEvent* event);
  void UpdateButtons();
  // The selected games that are shown, in the order in which they were selected.
  std::vector<const Orca::WatchList::Game*> Chosen() const;

  // One watched game: its engine, its chat and its games. It stays after the engine ended (its
  // chat can be read and its last game saved) until another game is started, which takes it over.
  struct Watcher
  {
    // The server and the game's id there.
    std::string key;
    // The players' names.
    QString title;
    // The engine's user folder and log (OrcaEngine::GameStart), 1 and up. Two that run
    // never have the same.
    int place = 0;
    // Null when the engine has ended.
    QProcess* process = nullptr;
    // The engine's game window; 0 until the engine told it.
    quint64 window = 0;
    // The engine has said that a game is on screen.
    bool begun = false;
    // Which of the ended ones ended first.
    unsigned ended = 0;
    std::unique_ptr<EngineLines> lines;
    QString error;
    ChatModel* chat = nullptr;
    ChatPanel* chat_panel = nullptr;
    SaveReplayButton* save = nullptr;
    std::unique_ptr<GameChatWindow> game_chat;
    WatchedGames* watched = nullptr;
  };
  // Spectate, Enter: every selected game. A double click: that one.
  void WatchChosen();
  void Watch(std::vector<Orca::WatchList::Game> games);
  // False with `error` when the engine didn't start.
  // refused: *error is the whole sentence to show, and nothing was started.
  bool StartOne(const Orca::WatchList::Game& game, const std::string& disc, QString* error,
                bool* refused);
  // The watcher that a new game gets: the one that ended first, or a new one.
  Watcher* FreeWatcher();
  // The chat and the Save replay button of this one are shown below the list.
  void ShowWatcher(Watcher* watcher);
  void UpdateWatcherNames();
  // Puts the players' names into the title bars of the games' windows.
  void NameGameWindows();
  void GrowForChat();
  // Says it and keeps it for a few seconds: the list's next answer would take it away at once.
  void SayForAWhile(const QString& text);
  void EngineLine(Watcher* watcher, const QString& line);
  void EngineMessage(Watcher* watcher, const QString& name, const QJsonObject& message);
  void EngineFinished(Watcher* watcher, int code);
  void ReadLastOutput(Watcher* watcher);

  std::function<bool()> m_allowed;
  WatchListModel* m_model = nullptr;
  WatchArt* m_art = nullptr;
  QListView* m_list = nullptr;
  QLineEdit* m_search = nullptr;
  QComboBox* m_sort = nullptr;
  // What the window says: m_status always holds it; it is shown by m_empty (no rows) or by
  // m_status itself on m_status_panel (rows).
  QLabel* m_status = nullptr;
  QWidget* m_status_panel = nullptr;
  HomeLook::Note* m_empty = nullptr;
  QCheckBox* m_catchup = nullptr;
  QAction* m_watch = nullptr;
  QAction* m_refresh = nullptr;
  QAction* m_close = nullptr;
  QVBoxLayout* m_layout = nullptr;
  QWidget* m_lower = nullptr;
  QVBoxLayout* m_lower_layout = nullptr;
  // Which watched game the chat below the list belongs to; shown with more than one.
  QWidget* m_which_row = nullptr;
  QComboBox* m_which = nullptr;
  // The list is asked for again; the running games' clocks are drawn again; the shown rows are
  // noted in the log a moment after the last change.
  QTimer* m_timer = nullptr;
  QTimer* m_tick = nullptr;
  QTimer* m_note = nullptr;
  // Runs while games are watched: NameGameWindows.
  QTimer* m_names = nullptr;
  // Runs while a sentence of SayForAWhile stays.
  QTimer* m_hold = nullptr;

  // The app's own background picture, and the background at this size.
  QImage m_light;
  QPixmap m_back;
  bool m_back_warm = false;

  // The selected games' ids in the order in which they were selected, and the keyboard's row.
  std::vector<std::string> m_chosen;
  std::string m_current;
  // The server the shown list came from: a watch id means nothing to another one.
  std::string m_site;
  // The id of a clicked link, until the list that was asked for after the click has come.
  std::string m_linked;
  // A list was on its way when the link was clicked: it may be older than the link's game, so
  // the next one is waited for when it does not have the game.
  bool m_linked_ask_again = false;
  bool m_selecting = false;
  // A list has come from m_site and is shown; and the sentence it put into the status line.
  bool m_listed = false;
  QString m_sentence;
  // The chosen mode, as the log names it.
  const char* m_mode_word = "all";
  bool m_loading = false;
  int m_failures = 0;
  std::string m_logged;
  std::string m_noted;
  std::thread m_worker;
  std::atomic<bool> m_closing{false};

  // The watched games, in the order in which they were started. Never more than are watched at once.
  std::vector<std::unique_ptr<Watcher>> m_watchers;
  Watcher* m_shown_watcher = nullptr;
  unsigned m_ended = 0;
  // "Starting the game...", until every started game is on screen.
  QString m_starting;
};
