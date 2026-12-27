// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <QDialog>

#include "Core/Orca/Games/Brawl/LadderList.h"

class QLabel;
class QPushButton;
class QTimer;
class QTableWidget;
class WatchArt;

class LadderDialog final : public QDialog
{
  Q_OBJECT
public:
  explicit LadderDialog(QWidget* parent);
  ~LadderDialog() override;

  void Refresh();

protected:
  void showEvent(QShowEvent* event) override;

private:
  void Fetch(std::string site);
  void Show(const std::string& site, const std::string& body);
  void Failed(const std::string& site);
  void Tick();

  QLabel* m_title;
  QLabel* m_season;
  QTableWidget* m_table;
  WatchArt* m_art;
  // The table's rows, in its order; the "Most Used" cells are drawn from them.
  std::vector<Orca::UX::LadderList::Player> m_players;
  QLabel* m_status;
  QPushButton* m_refresh;
  QPushButton* m_browser;
  std::thread m_worker;
  std::atomic<bool> m_closing{false};
  bool m_loading = false;
  bool m_loaded_once = false;
  std::chrono::steady_clock::time_point m_last_load;
  QTimer* m_cooldown;
  int m_cooldown_left = 0;
  std::string m_site;
};
