// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <QDialog>
#include <QElapsedTimer>
#include <QString>

class ChatModel;
class ChatPanel;
class EngineLines;
class GameChatWindow;
class GameListModel;
class PlayedGames;
class QCheckBox;
class QComboBox;
class QDialog;
class QJsonObject;
class QLabel;
class QLineEdit;
class QProcess;
class QPushButton;
class QShowEvent;
class QSpinBox;
class QTabBar;
class SaveReplayButton;

std::string MatchServerSite(const std::string& server);

struct MatchFound
{
  std::string server;
  std::string room;
  std::string player;
  std::string opponent;
  bool host = false;
  bool ranked = false;
  int ping = -1;
  int rating = -1;
  int opponent_rating = -1;
};

class MatchDialog final : public QDialog
{
  Q_OBJECT
public:
  MatchDialog(const GameListModel& game_list_model, QWidget* parent);
  ~MatchDialog() override;

  void reject() override;
  // Searching for a match or playing one.
  bool Busy() const;

protected:
  void showEvent(QShowEvent* event) override;

private:
  void CreateLayout();
  void StartSearch();
  void CancelSearch();
  void StopWorker();
  void Search(std::string server, std::string name, std::string version, int max_ping, bool ranked,
              std::string key, int players);
  bool Ranked() const;
  void TabChanged();
  // `of_name`: the name the match server gave this rating for; empty when it is not the
  // server's word for the name played under (the start value, or a rating asked by key).
  void ShowRating(int rating, int wins, int losses, const QString& of_name = QString());
  // The line "Register your account to protect your ladder rating!" under the rating.
  void UpdateRegisterHint();
  // "1", "0" or "-": whether this player is registered, as far as it is known.
  QString RegisteredWord() const;
  // Whether the name played under now has a password, as the match server answered
  // (FetchRecord asks it for a player who is not signed in and has 1100 or more); nothing while
  // that is not known.
  std::optional<bool> NameRegistered() const;
  // The register line would show but for that answer: it is asked.
  bool RegisteredWordMissing() const;
  void SendRegistered(bool force);
  void FetchRecord();
  std::string RankedKey();
  void SetStatus(const QString& text);
  void SearchEnded(const QString& text);
  // Whether a possible match may still become one. When another game took the user folder since the
  // search began, the search ends as if it had been canceled, with the rule's sentence.
  bool MayTakeMatch();
  void Launch(const MatchFound& match);
  void EngineFinished(int code);
  void EngineLine(const QString& line);
  void EngineMessage(const QString& name, const QJsonObject& message);
  void CloseSet();
  void ReadLastOutput(QProcess* process);
  void SendSettings();
  // The overrides and the chat's leave option, told to a running game when they change.
  void SendOverridesSoon();
  void SendBuffer();
  void SendRollback();
  void SendLeaveChat(bool force);
  void SetBusy(bool searching, bool playing);
  void UpdateOverrideWidgets();

  const GameListModel& m_game_list_model;
  QTabBar* m_tabs;
  QLabel* m_rating;
  QLabel* m_register_hint;
  QLineEdit* m_server;
  QSpinBox* m_max_ping;
  QComboBox* m_players;
  QCheckBox* m_allow_watch;
  QPushButton* m_overrides_button;
  QDialog* m_overrides_dialog;
  QCheckBox* m_overrides_check;
  QLabel* m_auto_mode_label;
  QComboBox* m_auto_mode_box;
  QLabel* m_rollback_label;
  QSpinBox* m_rollback_box;
  QLabel* m_buffer_label;
  QSpinBox* m_buffer;
  QLabel* m_status;
  QPushButton* m_find;
  QPushButton* m_cancel;

  std::thread m_worker;
  std::thread m_record_worker;
  std::atomic<bool> m_record_busy{false};
  std::atomic<bool> m_stop{false};
  // The name the search was made with: the match it finds is played and chatted under it.
  QString m_search_name;
  // Why the search was ended by MayTakeMatch; else empty.
  QString m_search_refusal;
  QProcess* m_process = nullptr;
  // What the running game was last told: at its start by its environment, later on stdin.
  QString m_buffer_sent;
  int m_override_turn = 0;
  QString m_rollback_sent;
  int m_leavechat_sent = -1;
  std::unique_ptr<EngineLines> m_lines;
  ChatModel* m_chat;
  ChatPanel* m_chat_panel;
  std::unique_ptr<GameChatWindow> m_game_chat;
  PlayedGames* m_games;
  SaveReplayButton* m_save;
  QElapsedTimer m_set_over;
  QString m_error;
  QString m_opponent;
  bool m_playing_ranked = false;
  bool m_closing_set = false;
  // Tests only: a file of lines is played in the engine's place.
  bool m_fake_engine = false;
  std::optional<int> m_rating_before;
  std::optional<int> m_rating_delta;
  bool m_await_delta = false;
  // The rating the label shows when the match server said it for m_rating_name; else nothing.
  std::optional<int> m_rating_known;
  QString m_rating_name;
  // The server's word on whether m_registered_name has a password; nothing while not known.
  std::optional<bool> m_name_registered;
  QString m_registered_name;
  QString m_registered_sent;
};
