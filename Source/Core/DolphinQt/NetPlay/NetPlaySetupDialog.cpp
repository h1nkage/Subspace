// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/NetPlaySetupDialog.h"

#include <memory>

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>

#include "Common/Logging/Log.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/NetPlayProto.h"

#include "DolphinQt/Account/AccountHooks.h"   // [accounts W3]
#include "DolphinQt/Account/OnlineNowTab.h"   // [accounts W3]
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/NetPlay/TournamentDialog.h"
#include "DolphinQt/NetPlay/WatchSettings.h"
#include "DolphinQt/QtUtils/ModalMessageBox.h"
#include "DolphinQt/QtUtils/NonDefaultQPushButton.h"
#include "DolphinQt/QtUtils/UTF8CodePointCountValidator.h"
#include "DolphinQt/Settings.h"

#include "UICommon/GameFile.h"
#include "UICommon/NetPlayIndex.h"

namespace
{
bool s_spectate = false;
// [accounts W3] The tabs, in their order: "Online Now" stands first.
constexpr int ONLINE_TAB = 0;
constexpr int CONNECT_TAB = 1;
constexpr int HOST_TAB = 2;
}

bool NetPlaySetupDialog::Spectate()
{
  return s_spectate;
}

NetPlaySetupDialog::NetPlaySetupDialog(const GameListModel& game_list_model, QWidget* parent)
    : QDialog(parent), m_game_list_model(game_list_model)
{
  setWindowTitle(tr("With Friends"));

  CreateMainLayout();

  const bool use_index = Config::Get(Config::NETPLAY_USE_INDEX);
  const std::string index_region = Config::Get(Config::NETPLAY_INDEX_REGION);
  const std::string index_name = Config::Get(Config::NETPLAY_INDEX_NAME);
  const std::string index_password = Config::Get(Config::NETPLAY_INDEX_PASSWORD);

  const std::string traversal_choice = Config::Get(Config::NETPLAY_TRAVERSAL_CHOICE);
  const int connect_port = Config::Get(Config::NETPLAY_CONNECT_PORT);
  const int host_port = Config::Get(Config::NETPLAY_HOST_PORT);
  const int host_listen_port = Config::Get(Config::NETPLAY_LISTEN_PORT);
  const bool enable_chunked_upload_limit = Config::Get(Config::NETPLAY_ENABLE_CHUNKED_UPLOAD_LIMIT);
  const u32 chunked_upload_limit = Config::Get(Config::NETPLAY_CHUNKED_UPLOAD_LIMIT);
#ifdef USE_UPNP
  const bool use_upnp = Config::Get(Config::NETPLAY_USE_UPNP);

  m_host_upnp->setChecked(use_upnp);
#endif


  m_connection_type->setCurrentIndex(traversal_choice == "direct" ? 0 : 1);
  m_connect_port_box->setValue(connect_port);
  m_host_port_box->setValue(host_port);

  m_host_force_port_box->setValue(host_listen_port);
  m_host_force_port_box->setEnabled(false);

  m_host_server_browser->setChecked(use_index);

  m_host_server_region->setEnabled(use_index);
  m_host_server_region->setCurrentIndex(
      m_host_server_region->findData(QString::fromStdString(index_region)));

  m_host_server_name->setEnabled(use_index);
  m_host_server_name->setText(QString::fromStdString(index_name));

  m_host_server_password->setEnabled(use_index);
  m_host_server_password->setText(QString::fromStdString(index_password));

  m_host_chunked_upload_limit_check->setChecked(enable_chunked_upload_limit);
  m_host_chunked_upload_limit_box->setValue(chunked_upload_limit);
  m_host_chunked_upload_limit_box->setEnabled(enable_chunked_upload_limit);

  OnConnectionTypeChanged(m_connection_type->currentIndex());

  ConnectWidgets();

  // [accounts W3] This window hosts and joins for an invitation. It has no name box (owner's
  // rule, review F6): the name is the one of the home screen's name button, which keeps the
  // Nickname setting that hosting and joining read (MainWindow.cpp).
  AccountHooks::Instance()->SetSetupDialog(this);
}

void NetPlaySetupDialog::CreateMainLayout()
{
  m_main_layout = new QGridLayout;
  // "Close" with the X in front, in the home screen's style, as the Spectate and Replays windows'
  // Close button (the owner, 2026-12-25; it was a plain "Cancel").
  m_close = new QAction(tr("Close"), this);
  m_close->setIcon(HomeLook::CloseIcon(this));
  auto* const close_row = new QHBoxLayout;
  close_row->addStretch();
  close_row->addWidget(new RaisedButton(m_close, true));
  // The message boxes this window opens get the check mark in front of "OK".
  HomeLook::MarkOwnWindow(this);

  m_connection_type = new QComboBox;
  m_reset_traversal_button = new NonDefaultQPushButton(tr("Reset Traversal Settings"));
  m_tournament_button = new NonDefaultQPushButton(tr("Tournament Mode"));
  m_spectate_check = new QCheckBox(tr("Spectate"));
  m_spectate_check->setChecked(s_spectate);
  m_spectate_check->setToolTip(
      tr("When you join a room, you get no controller port and can watch the game."));
  m_tab_widget = new QTabWidget;


  // Connection widget
  auto* connection_widget = new QWidget;
  auto* connection_layout = new QGridLayout;

  m_ip_label = new QLabel;
  m_ip_edit = new QLineEdit;
  m_connect_port_label = new QLabel(tr("Port:"));
  m_connect_port_box = new QSpinBox;
  m_connect_button = new NonDefaultQPushButton(tr("Connect"));

  m_connect_port_box->setMaximum(65535);

  connection_layout->addWidget(m_ip_label, 0, 0);
  connection_layout->addWidget(m_ip_edit, 0, 1);
  connection_layout->addWidget(m_connect_port_label, 0, 2);
  connection_layout->addWidget(m_connect_port_box, 0, 3);
  auto* const alert_label = new QLabel(
      tr("ALERT:\n\n"
         "All players must use the same Dolphin version.\n"
         "If enabled, SD cards must be identical between players.\n"
         "If DSP LLE is used, DSP ROMs must be identical between players.\n"
         "If a game is hanging on boot, it may not support Dual Core Netplay."
         " Disable Dual Core.\n"
         "If connecting directly, the host must have the chosen UDP port open/forwarded!\n"
         "\n"
         "Wii Remote support in netplay is experimental and may not work correctly.\n"
         "Use at your own risk.\n"));

  // Prevent the label from stretching vertically so the spacer gets all the extra space
  alert_label->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);

  connection_layout->addWidget(alert_label, 1, 0, 1, -1);
  connection_layout->addItem(new QSpacerItem(1, 1), 2, 0, -1, -1);
  connection_layout->addWidget(m_connect_button, 3, 3, Qt::AlignRight);

  connection_widget->setLayout(connection_layout);

  // Host widget
  auto* host_widget = new QWidget;
  auto* host_layout = new QGridLayout;
  m_host_port_label = new QLabel(tr("Port:"));
  m_host_port_box = new QSpinBox;
  m_host_force_port_check = new QCheckBox(tr("Force Listen Port:"));
  m_host_force_port_box = new QSpinBox;
  m_host_chunked_upload_limit_check = new QCheckBox(tr("Limit Chunked Upload Speed:"));
  m_host_chunked_upload_limit_box = new QSpinBox;
  m_host_server_browser = new QCheckBox(tr("Show in server browser"));
  m_host_server_name = new QLineEdit;
  m_host_server_password = new QLineEdit;
  m_host_server_region = new QComboBox;

#ifdef USE_UPNP
  m_host_upnp = new QCheckBox(tr("Forward port (UPnP)"));
#endif
  m_host_games = new QListWidget;
  m_host_button = new NonDefaultQPushButton(tr("Host"));

  m_host_port_box->setMaximum(65535);
  m_host_force_port_box->setMaximum(65535);
  m_host_chunked_upload_limit_box->setRange(1, 1000000);
  m_host_chunked_upload_limit_box->setSingleStep(100);
  m_host_chunked_upload_limit_box->setSuffix(QStringLiteral(" kbps"));

  m_host_chunked_upload_limit_check->setToolTip(tr(
      "This will limit the speed of chunked uploading per client, which is used for save sync."));

  m_host_server_name->setToolTip(tr("Name of your session shown in the server browser"));
  m_host_server_name->setPlaceholderText(tr("Name"));
  m_host_server_password->setToolTip(tr("Password for joining your game (leave empty for none)"));
  m_host_server_password->setPlaceholderText(tr("Password"));

  for (const auto& region : NetPlayIndex::GetRegions())
  {
    m_host_server_region->addItem(
        tr("%1 (%2)").arg(tr(region.second.c_str())).arg(QString::fromStdString(region.first)),
        QString::fromStdString(region.first));
  }

  host_layout->addWidget(m_host_port_label, 0, 0);
  host_layout->addWidget(m_host_port_box, 0, 1);
#ifdef USE_UPNP
  host_layout->addWidget(m_host_upnp, 0, 2);
#endif
  host_layout->addWidget(m_host_server_browser, 1, 0);
  host_layout->addWidget(m_host_server_region, 1, 1);
  host_layout->addWidget(m_host_server_name, 1, 2);
  host_layout->addWidget(m_host_server_password, 1, 3);
  host_layout->addWidget(m_host_games, 2, 0, 1, -1);
  host_layout->addWidget(m_host_force_port_check, 3, 0);
  host_layout->addWidget(m_host_force_port_box, 3, 1, Qt::AlignLeft);
  host_layout->addWidget(m_host_chunked_upload_limit_check, 4, 0);
  host_layout->addWidget(m_host_chunked_upload_limit_box, 4, 1, Qt::AlignLeft);
  // [accounts W3] The one "Disallow Spectators" box, the same setting as With Anyone's. It saves
  // itself; the old handler in ConnectWidgets still writes the old key, which does no harm.
  m_host_private = AccountHooks::Instance()->NewDisallowBox(true);
  m_host_private_note = new QLabel(tr("Tournament games are always listed"));
  host_layout->addWidget(m_host_private, 5, 0);
  host_layout->addWidget(m_host_private_note, 5, 1, 1, 2);
  host_layout->addWidget(m_host_button, 4, 3, 2, 1, Qt::AlignRight);

  host_widget->setLayout(host_layout);

  m_connection_type->addItem(tr("Direct Connection"));
  m_connection_type->addItem(tr("Traversal Server"));

  m_main_layout->addWidget(new QLabel(tr("Connection Type:")), 0, 0);
  m_main_layout->addWidget(m_connection_type, 0, 1);
  m_main_layout->addWidget(m_reset_traversal_button, 0, 2);

  m_main_layout->addWidget(m_tournament_button, 1, 2);
  m_main_layout->addWidget(m_spectate_check, 1, 2);
  m_main_layout->addWidget(m_tab_widget, 2, 0, 1, -1);
  m_main_layout->addLayout(close_row, 3, 0, 1, -1);

  // Tabs
  // [accounts W3] "Online Now" first, in front of Connect and Host.
  auto* const online = new OnlineNowTab(false);
  m_tab_widget->addTab(online, tr("Online Now"));
  // Its Refresh stands directly left of Close (the owner, 2026-12-25), as in Spectate and Replays.
  m_refresh_button = online->RefreshButton();
  close_row->insertWidget(1, m_refresh_button);
  m_tab_widget->addTab(connection_widget, tr("Connect"));
  m_tab_widget->addTab(host_widget, tr("Host"));
  OnTabChanged(m_tab_widget->currentIndex());

  setLayout(m_main_layout);
}

void NetPlaySetupDialog::ConnectWidgets()
{
  connect(m_connection_type, &QComboBox::currentIndexChanged, this,
          &NetPlaySetupDialog::OnConnectionTypeChanged);


  // Connect widget
  connect(m_ip_edit, &QLineEdit::textChanged, this, &NetPlaySetupDialog::SaveSettings);
  connect(m_connect_port_box, &QSpinBox::valueChanged, this, &NetPlaySetupDialog::SaveSettings);
  // Host widget
  connect(m_host_port_box, &QSpinBox::valueChanged, this, &NetPlaySetupDialog::SaveSettings);
  connect(m_host_games, &QListWidget::currentRowChanged, [this](int index) {
    Settings::GetQSettings().setValue(QStringLiteral("netplay/hostgame"),
                                      m_host_games->item(index)->text());
  });

  connect(m_host_games, &QListWidget::itemDoubleClicked, this, &NetPlaySetupDialog::accept);

  connect(m_host_force_port_check, &QCheckBox::toggled,
          [this](bool value) { m_host_force_port_box->setEnabled(value); });
  connect(m_host_chunked_upload_limit_check, &QCheckBox::toggled, this, [this](bool value) {
    m_host_chunked_upload_limit_box->setEnabled(value);
    SaveSettings();
  });
  connect(m_host_chunked_upload_limit_box, &QSpinBox::valueChanged, this,
          &NetPlaySetupDialog::SaveSettings);

  connect(m_host_server_browser, &QCheckBox::toggled, this, &NetPlaySetupDialog::SaveSettings);
  connect(m_host_server_name, &QLineEdit::textChanged, this, &NetPlaySetupDialog::SaveSettings);
  connect(m_host_server_password, &QLineEdit::textChanged, this, &NetPlaySetupDialog::SaveSettings);
  connect(m_host_server_region,
          static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this,
          &NetPlaySetupDialog::SaveSettings);

#ifdef USE_UPNP
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0)
  connect(m_host_upnp, &QCheckBox::checkStateChanged, this, &NetPlaySetupDialog::SaveSettings);
#else
  connect(m_host_upnp, &QCheckBox::stateChanged, this, &NetPlaySetupDialog::SaveSettings);
#endif
#endif

  connect(m_connect_button, &QPushButton::clicked, this, &QDialog::accept);
  connect(m_host_button, &QPushButton::clicked, this, &QDialog::accept);
  connect(m_close, &QAction::triggered, this, &QDialog::reject);
  connect(m_reset_traversal_button, &QPushButton::clicked, this,
          &NetPlaySetupDialog::ResetTraversalHost);
  connect(m_spectate_check, &QCheckBox::toggled, this, [](bool checked) { s_spectate = checked; });
  connect(m_tab_widget, &QTabWidget::currentChanged, this, &NetPlaySetupDialog::OnTabChanged);
  connect(m_tournament_button, &QPushButton::clicked, this, [this] {
    TournamentDialog dialog(this);
    dialog.exec();
    UpdatePrivateRoom();
  });
  connect(m_host_private, &QCheckBox::toggled, this, [](bool on) {
    Config::SetBaseOrCurrent(WatchSettings::FRIENDS_PRIVATE, on);
    Config::Save();
    NOTICE_LOG_FMT(NETPLAY, "With Friends: private room {}", on ? "on" : "off");
  });
  connect(m_host_server_browser, &QCheckBox::toggled, this, [this](bool value) {
    m_host_server_region->setEnabled(value);
    m_host_server_name->setEnabled(value);
    m_host_server_password->setEnabled(value);
  });
}

void NetPlaySetupDialog::SaveSettings()
{
  Config::ConfigChangeCallbackGuard config_guard;


  Config::SetBaseOrCurrent(m_connection_type->currentIndex() == 0 ? Config::NETPLAY_ADDRESS :
                                                                    Config::NETPLAY_HOST_CODE,
                           m_ip_edit->text().toStdString());
  Config::SetBaseOrCurrent(Config::NETPLAY_CONNECT_PORT,
                           static_cast<u16>(m_connect_port_box->value()));
  Config::SetBaseOrCurrent(Config::NETPLAY_HOST_PORT, static_cast<u16>(m_host_port_box->value()));
#ifdef USE_UPNP
  Config::SetBaseOrCurrent(Config::NETPLAY_USE_UPNP, m_host_upnp->isChecked());
#endif

  if (m_host_force_port_check->isChecked())
    Config::SetBaseOrCurrent(Config::NETPLAY_LISTEN_PORT,
                             static_cast<u16>(m_host_force_port_box->value()));

  Config::SetBaseOrCurrent(Config::NETPLAY_ENABLE_CHUNKED_UPLOAD_LIMIT,
                           m_host_chunked_upload_limit_check->isChecked());
  Config::SetBaseOrCurrent(Config::NETPLAY_CHUNKED_UPLOAD_LIMIT,
                           m_host_chunked_upload_limit_box->value());

  Config::SetBaseOrCurrent(Config::NETPLAY_USE_INDEX, m_host_server_browser->isChecked());
  Config::SetBaseOrCurrent(Config::NETPLAY_INDEX_REGION,
                           m_host_server_region->currentData().toString().toStdString());
  Config::SetBaseOrCurrent(Config::NETPLAY_INDEX_NAME, m_host_server_name->text().toStdString());
  Config::SetBaseOrCurrent(Config::NETPLAY_INDEX_PASSWORD,
                           m_host_server_password->text().toStdString());
}

void NetPlaySetupDialog::OnTabChanged(int index)
{
  // [accounts W3] The tabs' numbers stand at the top of this file: Host is the third now, and
  // the Spectate box belongs to the Connect tab only.
  m_tournament_button->setVisible(index == HOST_TAB);
  m_spectate_check->setVisible(index == CONNECT_TAB);
  m_refresh_button->setVisible(index == ONLINE_TAB);
  UpdatePrivateRoom();
}

void NetPlaySetupDialog::UpdatePrivateRoom()
{
  const bool tournament = TournamentDialog::BestOf() != 0;
  m_host_private->setEnabled(!tournament);
  m_host_private->setVisible(WatchSettings::FRIENDS_LISTED);
  m_host_private_note->setVisible(WatchSettings::FRIENDS_LISTED && tournament);
}

void NetPlaySetupDialog::OnConnectionTypeChanged(int index)
{
  m_connect_port_box->setHidden(index != 0);
  m_connect_port_label->setHidden(index != 0);

  m_host_port_label->setHidden(index != 0);
  m_host_port_box->setHidden(index != 0);
#ifdef USE_UPNP
  m_host_upnp->setHidden(index != 0);
#endif
  m_host_force_port_check->setHidden(index == 0);
  m_host_force_port_box->setHidden(index == 0);

  m_reset_traversal_button->setHidden(index == 0);

  const std::string address =
      index == 0 ? Config::Get(Config::NETPLAY_ADDRESS) : Config::Get(Config::NETPLAY_HOST_CODE);

  m_ip_label->setText(index == 0 ? tr("IP Address:") : tr("Host Code:"));
  m_ip_edit->setText(QString::fromStdString(address));

  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_CHOICE,
                           std::string(index == 0 ? "direct" : "traversal"));
}

void NetPlaySetupDialog::show()
{
  PopulateGameList();
  // [accounts W3] Where "Online Now" cannot work (a server without accounts, or none that
  // answers) the window opens on Connect, as before accounts (review F5).
  if (!isVisible() && !AccountHooks::Instance()->Available() &&
      m_tab_widget->currentIndex() == ONLINE_TAB)
  {
    m_tab_widget->setCurrentIndex(CONNECT_TAB);
  }
  // The style may have changed since the window was made.
  m_close->setIcon(HomeLook::CloseIcon(this));
  QDialog::show();
}

void NetPlaySetupDialog::accept()
{
  SaveSettings();
  // [accounts W3] Online Now has no Connect or Host of its own to accept.
  if (m_tab_widget->currentIndex() == ONLINE_TAB)
    return;
  // Signed out while this window was open: the name is asked for first.
  if (!AccountHooks::HasName())
  {
    AccountHooks::Instance()->AskName(this, [this] {
      if (isVisible())
        accept();
    });
    return;
  }
  if (m_tab_widget->currentIndex() == CONNECT_TAB)
  {
    emit Join();
  }
  else
  {
    auto items = m_host_games->selectedItems();
    if (items.empty())
    {
      ModalMessageBox::critical(this, tr("Error"), tr("You must select a game to host!"));
      return;
    }

    if (m_host_server_browser->isChecked() && m_host_server_name->text().isEmpty())
    {
      ModalMessageBox::critical(this, tr("Error"), tr("You must provide a name for your session!"));
      return;
    }

    if (m_host_server_browser->isChecked() &&
        m_host_server_region->currentData().toString().isEmpty())
    {
      ModalMessageBox::critical(this, tr("Error"),
                                tr("You must provide a region for your session!"));
      return;
    }

    emit Host(*items[0]->data(Qt::UserRole).value<std::shared_ptr<const UICommon::GameFile>>());
  }
}

void NetPlaySetupDialog::PopulateGameList()
{
  QSignalBlocker blocker(m_host_games);

  m_host_games->clear();
  for (int i = 0; i < m_game_list_model.rowCount(QModelIndex()); i++)
  {
    std::shared_ptr<const UICommon::GameFile> game = m_game_list_model.GetGameFile(i);

    auto* item =
        new QListWidgetItem(QString::fromStdString(m_game_list_model.GetNetPlayName(*game)));
    item->setData(Qt::UserRole, QVariant::fromValue(std::move(game)));
    m_host_games->addItem(item);
  }

  m_host_games->sortItems();

  const QString selected_game =
      Settings::GetQSettings().value(QStringLiteral("netplay/hostgame"), QString{}).toString();
  const auto find_list = m_host_games->findItems(selected_game, Qt::MatchFlag::MatchExactly);

  if (find_list.count() > 0)
    m_host_games->setCurrentItem(find_list[0]);
}

void NetPlaySetupDialog::ResetTraversalHost()
{
  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_SERVER,
                           Config::NETPLAY_TRAVERSAL_SERVER.GetDefaultValue());
  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_PORT,
                           Config::NETPLAY_TRAVERSAL_PORT.GetDefaultValue());

  ModalMessageBox::information(
      this, tr("Reset Traversal Server"),
      tr("Reset Traversal Server to %1:%2")
          .arg(QString::fromStdString(Config::NETPLAY_TRAVERSAL_SERVER.GetDefaultValue()),
               QString::number(Config::NETPLAY_TRAVERSAL_PORT.GetDefaultValue())));
}

// [accounts W3] An invitation's two ends. Both go the way of the Connect and Host tabs (the
// Join and Host signals, host codes through the traversal server); only the typing is left out.
// The window's own choices (connection type, host code field, Spectate box) are put back after.
bool NetPlaySetupDialog::JoinByCode(const std::string& code, bool watch)
{
  const std::string old_choice = Config::Get(Config::NETPLAY_TRAVERSAL_CHOICE);
  const std::string old_code = Config::Get(Config::NETPLAY_HOST_CODE);
  const bool old_spectate = s_spectate;
  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_CHOICE, std::string("traversal"));
  Config::SetBaseOrCurrent(Config::NETPLAY_HOST_CODE, code);
  // A full room is joined with the Spectate box on.
  s_spectate = watch;
  const bool joined = emit Join();
  s_spectate = old_spectate;
  Config::SetBaseOrCurrent(Config::NETPLAY_HOST_CODE, old_code);
  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_CHOICE, old_choice);
  return joined;
}

bool NetPlaySetupDialog::HostForInvite(bool only_check, QString* why_not)
{
  PopulateGameList();
  // The game last hosted; with one game on the list, that one.
  if (m_host_games->selectedItems().empty() && m_host_games->count() == 1)
    m_host_games->setCurrentRow(0);
  const auto items = m_host_games->selectedItems();
  if (items.empty())
  {
    // No Error box: a plain hint for the note line of the list the friend was picked from.
    if (why_not)
      *why_not = tr("No game is chosen yet. Choose one on the Host tab, then invite your friend "
                    "again.");
    return false;
  }
  if (only_check)
    return true;
  const std::string old_choice = Config::Get(Config::NETPLAY_TRAVERSAL_CHOICE);
  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_CHOICE, std::string("traversal"));
  const bool hosted =
      emit Host(*items[0]->data(Qt::UserRole).value<std::shared_ptr<const UICommon::GameFile>>());
  Config::SetBaseOrCurrent(Config::NETPLAY_TRAVERSAL_CHOICE, old_choice);
  return hosted;
}
// [accounts W3] end
