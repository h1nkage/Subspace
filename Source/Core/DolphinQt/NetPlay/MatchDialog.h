// Copyright 2026 Hinkage
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <thread>

#include <QByteArray>
#include <QDialog>

class GameListModel;
class QFile;
class QLabel;
class QLineEdit;
class QProcess;
class QPushButton;
class QSpinBox;
class QTabBar;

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

private:
  void CreateLayout();
  void StartSearch();
  void CancelSearch();
  void StopWorker();
  void Search(std::string server, std::string name, std::string version, int max_ping, bool ranked,
              std::string key);
  bool Ranked() const;
  void TabChanged();
  void ShowRating(int rating, int wins, int losses);
  std::string RankedKey();
  void SetStatus(const QString& text);
  void SearchEnded(const QString& text);
  void Launch(const MatchFound& match);
  void EngineFinished(int code);
  void SendSettings();
  void SetBusy(bool searching, bool playing);

  const GameListModel& m_game_list_model;
  QTabBar* m_tabs;
  QLabel* m_rating;
  QLineEdit* m_name;
  QLineEdit* m_server;
  QSpinBox* m_max_ping;
  QSpinBox* m_buffer;
  QLabel* m_status;
  QPushButton* m_find;
  QPushButton* m_cancel;

  std::thread m_worker;
  std::atomic<bool> m_stop{false};
  QProcess* m_process = nullptr;
  std::unique_ptr<QFile> m_log;
  QByteArray m_output;
  QString m_error;
  QString m_opponent;
  bool m_playing_ranked = false;
};
