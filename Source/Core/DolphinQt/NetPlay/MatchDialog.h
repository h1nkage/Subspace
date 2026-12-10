// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <QByteArray>
#include <QDialog>

class GameListModel;
class QCheckBox;
class QComboBox;
class QDialog;
class QFile;
class QLabel;
class QLineEdit;
class QProcess;
class QPushButton;
class QShowEvent;
class QSpinBox;
class QTabBar;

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
  void ShowRating(int rating, int wins, int losses);
  void FetchRecord();
  std::string RankedKey();
  void SetStatus(const QString& text);
  void SearchEnded(const QString& text);
  void Launch(const MatchFound& match);
  void EngineFinished(int code);
  void SendSettings();
  void SetBusy(bool searching, bool playing);
  void UpdateOverrideWidgets();

  const GameListModel& m_game_list_model;
  QTabBar* m_tabs;
  QLabel* m_rating;
  QLineEdit* m_name;
  QLineEdit* m_server;
  QSpinBox* m_max_ping;
  QComboBox* m_players;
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
  QProcess* m_process = nullptr;
  std::unique_ptr<QFile> m_log;
  QByteArray m_output;
  QString m_error;
  QString m_opponent;
  bool m_playing_ranked = false;
  bool m_closing_set = false;
  std::optional<int> m_rating_before;
  std::optional<int> m_rating_delta;
  bool m_await_delta = false;
};
