// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>  // [accounts W3]

#include <QDialog>

#include "DolphinQt/GameList/GameListModel.h"

class QAction;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QGridLayout;
class QPushButton;
class QSpinBox;
class QTabWidget;

namespace UICommon
{
class GameFile;
}

class NetPlaySetupDialog : public QDialog
{
  Q_OBJECT
public:
  explicit NetPlaySetupDialog(const GameListModel& game_list_model, QWidget* parent);

  void accept() override;
  void show();

  static bool Spectate();

  // [accounts W3] For an invitation (DolphinQt/Account/AccountHooks): joins the room with this
  // host code through the traversal server, as a spectator with `watch`; hosts the chosen game
  // through the traversal server. `only_check`: only says whether a game is chosen to host.
  bool JoinByCode(const std::string& code, bool watch);
  // Without a chosen game it returns false and gives `why_not` a sentence for the player; it
  // shows no box of its own.
  bool HostForInvite(bool only_check = false, QString* why_not = nullptr);

signals:
  bool Join();
  bool Host(const UICommon::GameFile& game);

private:
  void CreateMainLayout();
  void ConnectWidgets();
  void PopulateGameList();
  void ResetTraversalHost();

  void SaveSettings();

  void OnConnectionTypeChanged(int index);
  void OnTabChanged(int index);
  void UpdatePrivateRoom();

  // Main Widget
  // The window's Close button follows this (it was a QDialogButtonBox with "Cancel").
  QAction* m_close;
  // Of the Online Now tab, and shown with it only.
  QWidget* m_refresh_button;
  QComboBox* m_connection_type;
  QGridLayout* m_main_layout;
  QTabWidget* m_tab_widget;
  QPushButton* m_reset_traversal_button;
  QPushButton* m_tournament_button;
  QCheckBox* m_spectate_check;

  // Connection Widget
  QLabel* m_ip_label;
  QLineEdit* m_ip_edit;
  QLabel* m_connect_port_label;
  QSpinBox* m_connect_port_box;
  QPushButton* m_connect_button;

  // Host Widget
  QLabel* m_host_port_label;
  QSpinBox* m_host_port_box;
  QListWidget* m_host_games;
  QPushButton* m_host_button;
  QCheckBox* m_host_force_port_check;
  QSpinBox* m_host_force_port_box;
  QCheckBox* m_host_chunked_upload_limit_check;
  QSpinBox* m_host_chunked_upload_limit_box;
  QCheckBox* m_host_server_browser;
  QLineEdit* m_host_server_name;
  QLineEdit* m_host_server_password;
  QComboBox* m_host_server_region;
  QCheckBox* m_host_private;
  QLabel* m_host_private_note;

#ifdef USE_UPNP
  QCheckBox* m_host_upnp;
#endif

  const GameListModel& m_game_list_model;
};
