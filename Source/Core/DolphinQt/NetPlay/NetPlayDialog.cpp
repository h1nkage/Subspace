// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/NetPlayDialog.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QSignalBlocker>
#include <QCheckBox>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QTextBrowser>

#include <algorithm>
#include <utility>

#ifdef HAS_LIBMGBA
#include <fmt/ranges.h>
#endif

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/TraversalClient.h"
#include "Core/NetPlayCommon.h"
#include "Core/NetPlayProto.h"

#include "Core/Boot/Boot.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#ifdef HAS_LIBMGBA
#include "Core/HW/GBACore.h"
#endif
#include "Core/IOS/FS/FileSystem.h"
#include "Core/NetPlayServer.h"
#include "Core/SyncIdentifier.h"
#include "Core/System.h"

#include "DolphinQt/NetPlay/ChunkedProgressDialog.h"
#include "InputCommon/GCAdapter.h"
#include "DolphinQt/NetPlay/ClickBlurLabel.h"
#include "DolphinQt/NetPlay/GameDigestDialog.h"
#include "DolphinQt/NetPlay/GameListDialog.h"
#include "DolphinQt/NetPlay/PadMappingDialog.h"
#include "DolphinQt/QtUtils/ModalMessageBox.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"
#include "DolphinQt/QtUtils/RunOnObject.h"
#include "DolphinQt/Resources.h"
#include "DolphinQt/Settings.h"
#include "DolphinQt/Settings/GameCubePane.h"

#include "UICommon/DiscordPresence.h"
#include "UICommon/GameFile.h"
#include "UICommon/UICommon.h"

#include "VideoCommon/NetPlayChatUI.h"
#include "VideoCommon/NetPlayGolfUI.h"

namespace
{
QString InetAddressToString(const Common::TraversalInetAddress& addr)
{
  QString ip;

  if (addr.isIPV6)
  {
    ip = QStringLiteral("IPv6-Not-Implemented");
  }
  else
  {
    const auto ipv4 = reinterpret_cast<const u8*>(addr.address);
    ip = QString::number(ipv4[0]);
    for (u32 i = 1; i != 4; ++i)
    {
      ip += QStringLiteral(".");
      ip += QString::number(ipv4[i]);
    }
  }

  return QStringLiteral("%1:%2").arg(ip, QString::number(ntohs(addr.port)));
}
}  // namespace

NetPlayDialog::NetPlayDialog(const GameListModel& game_list_model,
                             StartGameCallback start_game_callback, QWidget* parent)
    : QDialog(parent), m_game_list_model(game_list_model),
      m_start_game_callback(std::move(start_game_callback))
{
  setWindowTitle(tr("NetPlay"));
  setWindowIcon(Resources::GetAppIcon());

  m_pad_mapping = new PadMappingDialog(this);
  m_game_digest_dialog = new GameDigestDialog(this);
  m_chunked_progress_dialog = new ChunkedProgressDialog(this);

  ResetExternalIP();
  CreateChatLayout();
  CreatePlayersLayout();
  CreateMainLayout();
  LoadSettings();
  ConnectWidgets();

  const auto& settings = Settings::Instance().GetQSettings();

  restoreGeometry(settings.value(QStringLiteral("netplaydialog/geometry")).toByteArray());
  m_splitter->restoreState(settings.value(QStringLiteral("netplaydialog/splitter")).toByteArray());
}

NetPlayDialog::~NetPlayDialog()
{
  StopOrcaEngine();

  auto& settings = Settings::Instance().GetQSettings();

  settings.setValue(QStringLiteral("netplaydialog/geometry"), saveGeometry());
  settings.setValue(QStringLiteral("netplaydialog/splitter"), m_splitter->saveState());
}

void NetPlayDialog::CreateMainLayout()
{
  m_main_layout = new QGridLayout;
  m_game_button = new QPushButton;
  m_start_button = new QPushButton(tr("Start"));
  m_buffer_size_box = new QSpinBox;
  m_buffer_size_box->setMinimum(1);
  m_buffer_size_box->setMaximum(12);
  m_buffer_label = new QLabel(tr("Buffer:"));
  m_quit_button = new QPushButton(tr("Quit"));
  m_splitter = new QSplitter(Qt::Horizontal);
  m_menu_bar = new QMenuBar(this);

  m_data_menu = m_menu_bar->addMenu(tr("Data"));
  m_data_menu->setToolTipsVisible(true);

  m_savedata_none_action = m_data_menu->addAction(tr("No Save Data"));
  m_savedata_none_action->setToolTip(
      tr("Netplay will start without any save data, and any created save data will be discarded at "
         "the end of the Netplay session."));
  m_savedata_none_action->setCheckable(true);
  m_savedata_load_only_action = m_data_menu->addAction(tr("Load Host's Save Data Only"));
  m_savedata_load_only_action->setToolTip(tr(
      "Netplay will start using the Host's save data, but any save data created or modified during "
      "the Netplay session will be discarded at the end of the session."));
  m_savedata_load_only_action->setCheckable(true);
  m_savedata_load_and_write_action = m_data_menu->addAction(tr("Load and Write Host's Save Data"));
  m_savedata_load_and_write_action->setToolTip(
      tr("Netplay will start using the Host's save data, and any save data created or modified "
         "during the Netplay session will remain in the Host's local saves."));
  m_savedata_load_and_write_action->setCheckable(true);

  m_savedata_style_group = new QActionGroup(this);
  m_savedata_style_group->setExclusive(true);
  m_savedata_style_group->addAction(m_savedata_none_action);
  m_savedata_style_group->addAction(m_savedata_load_only_action);
  m_savedata_style_group->addAction(m_savedata_load_and_write_action);

  m_data_menu->addSeparator();

  m_savedata_all_wii_saves_action = m_data_menu->addAction(tr("Use All Wii Save Data"));
  m_savedata_all_wii_saves_action->setToolTip(tr(
      "If checked, all Wii saves will be used instead of only the save of the game being started. "
      "Useful when switching games mid-session. Has no effect if No Save Data is selected."));
  m_savedata_all_wii_saves_action->setCheckable(true);

  m_data_menu->addSeparator();

  m_sync_codes_action = m_data_menu->addAction(tr("Sync AR/Gecko Codes"));
  m_sync_codes_action->setCheckable(true);
  m_strict_settings_sync_action = m_data_menu->addAction(tr("Strict Settings Sync"));
  m_strict_settings_sync_action->setToolTip(
      tr("This will sync additional graphics settings, and force everyone to the same internal "
         "resolution.\nMay prevent desync in some games that use EFB reads. Please ensure everyone "
         "uses the same video backend."));
  m_strict_settings_sync_action->setCheckable(true);

  m_network_menu = m_menu_bar->addMenu(tr("Network"));
  m_network_menu->setToolTipsVisible(true);
  m_fixed_delay_action = m_network_menu->addAction(tr("Fair Input Delay"));
  m_fixed_delay_action->setToolTip(
      tr("Each player sends their own inputs to the game, with equal buffer size for all players, "
         "configured by the host.\nSuitable for competitive games where fairness and minimal "
         "latency are most important."));
  m_fixed_delay_action->setCheckable(true);
  m_host_input_authority_action = m_network_menu->addAction(tr("Host Input Authority"));
  m_host_input_authority_action->setToolTip(
      tr("Host has control of sending all inputs to the game, as received from other players, "
         "giving the host zero latency but increasing latency for others.\nSuitable for casual "
         "games with 3+ players, possibly on unstable or high latency connections."));
  m_host_input_authority_action->setCheckable(true);
  m_golf_mode_action = m_network_menu->addAction(tr("Golf Mode"));
  m_golf_mode_action->setToolTip(
      tr("Identical to Host Input Authority, except the \"Host\" (who has zero latency) can be "
         "switched at any time.\nSuitable for turn-based games with timing-sensitive controls, "
         "such as golf."));
  m_golf_mode_action->setCheckable(true);

  m_network_mode_group = new QActionGroup(this);
  m_network_mode_group->setExclusive(true);
  m_network_mode_group->addAction(m_fixed_delay_action);
  m_network_mode_group->addAction(m_host_input_authority_action);
  m_network_mode_group->addAction(m_golf_mode_action);
  m_fixed_delay_action->setChecked(true);

  m_game_digest_menu = m_menu_bar->addMenu(tr("Checksum"));
  m_game_digest_menu->addAction(tr("Current game"), this, [this] {
    Settings::Instance().GetNetPlayServer()->ComputeGameDigest(m_current_game_identifier);
  });
  m_game_digest_menu->addAction(tr("Other game..."), this, [this] {
    GameListDialog gld(m_game_list_model, this);

    if (gld.exec() != QDialog::Accepted)
      return;
    Settings::Instance().GetNetPlayServer()->ComputeGameDigest(
        gld.GetSelectedGame().GetSyncIdentifier());
  });
  m_game_digest_menu->addAction(tr("SD Card"), this, [] {
    Settings::Instance().GetNetPlayServer()->ComputeGameDigest(
        NetPlay::NetPlayClient::GetSDCardIdentifier());
  });

  m_other_menu = m_menu_bar->addMenu(tr("Other"));
  m_record_input_action = m_other_menu->addAction(tr("Record Inputs"));
  m_record_input_action->setCheckable(true);
  m_golf_mode_overlay_action = m_other_menu->addAction(tr("Show Golf Mode Overlay"));
  m_golf_mode_overlay_action->setCheckable(true);
  m_hide_remote_gbas_action = m_other_menu->addAction(tr("Hide Remote GBAs"));
  m_hide_remote_gbas_action->setCheckable(true);

  m_game_button->setDefault(false);
  m_game_button->setAutoDefault(false);

  m_savedata_load_only_action->setChecked(true);
  m_sync_codes_action->setChecked(true);

  m_main_layout->setMenuBar(m_menu_bar);

  m_main_layout->addWidget(m_game_button, 0, 0, 1, -1);
  m_main_layout->addWidget(m_splitter, 1, 0, 1, -1);

  m_splitter->addWidget(m_chat_box);
  m_splitter->addWidget(m_players_box);

  auto* options_widget = new QGridLayout;

  options_widget->addWidget(m_start_button, 0, 0, Qt::AlignVCenter);
  options_widget->addWidget(m_buffer_label, 0, 1, Qt::AlignVCenter);
  options_widget->addWidget(m_buffer_size_box, 0, 2, Qt::AlignVCenter);
  options_widget->addWidget(m_quit_button, 0, 3, Qt::AlignVCenter | Qt::AlignRight);
  options_widget->setColumnStretch(3, 1000);

  m_main_layout->addLayout(options_widget, 2, 0, 1, -1, Qt::AlignRight);
  m_main_layout->setRowStretch(1, 1000);

  setLayout(m_main_layout);
}

void NetPlayDialog::CreateChatLayout()
{
  m_chat_box = new QGroupBox(tr("Chat"));
  m_chat_edit = new QTextBrowser;
  m_chat_type_edit = new QLineEdit;
  m_chat_send_button = new QPushButton(tr("Send"));

  // This button will get re-enabled when something gets entered into the chat box
  m_chat_send_button->setEnabled(false);
  m_chat_send_button->setDefault(false);
  m_chat_send_button->setAutoDefault(false);

  m_chat_edit->setReadOnly(true);

  auto* layout = new QGridLayout;

  layout->addWidget(m_chat_edit, 0, 0, 1, -1);
  layout->addWidget(m_chat_type_edit, 1, 0);
  layout->addWidget(m_chat_send_button, 1, 1);

  m_chat_box->setLayout(layout);
}

void NetPlayDialog::CreatePlayersLayout()
{
  m_players_box = new QGroupBox(tr("Players"));
  m_room_box = new QComboBox;
  m_hostcode_label = new ClickBlurLabel;
  m_hostcode_action_button = new QPushButton(tr("Copy"));
  m_players_list = new QTableWidget;
  m_kick_button = new QPushButton(tr("Kick Player"));
  m_assign_ports_button = new QPushButton(tr("Assign Controller Ports"));

  m_players_list->setTabKeyNavigation(false);
  m_players_list->setColumnCount(5);
  m_players_list->verticalHeader()->hide();
  m_players_list->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_players_list->horizontalHeader()->setStretchLastSection(true);
  m_players_list->horizontalHeader()->setHighlightSections(false);

  for (int i = 0; i < 4; i++)
    m_players_list->horizontalHeader()->setSectionResizeMode(i, QHeaderView::ResizeToContents);

  auto* layout = new QGridLayout;

  layout->addWidget(m_room_box, 0, 0);
  layout->addWidget(m_hostcode_label, 0, 1);
  layout->addWidget(m_hostcode_action_button, 0, 2);
  layout->addWidget(m_players_list, 1, 0, 1, -1);
  layout->addWidget(m_kick_button, 2, 0, 1, -1);
  layout->addWidget(m_assign_ports_button, 3, 0, 1, -1);

  m_players_box->setLayout(layout);
}

void NetPlayDialog::ConnectWidgets()
{
  connect(&Settings::Instance(), &Settings::ConfigChanged, this, [this] { SendOrcaShowPing(false); });
  // Players
  connect(m_room_box, &QComboBox::currentIndexChanged, this, &NetPlayDialog::UpdateGUI);
  connect(m_hostcode_action_button, &QPushButton::clicked, [this] {
    if (m_is_copy_button_retry)
      Common::g_TraversalClient->ReconnectToServer();
    else
      QApplication::clipboard()->setText(m_hostcode_label->text());
  });
  connect(m_players_list, &QTableWidget::itemSelectionChanged, [this] {
    const int row = m_players_list->currentRow();
    m_kick_button->setEnabled(row > 0 &&
                              !m_players_list->currentItem()->data(Qt::UserRole).isNull());
  });
  connect(m_kick_button, &QPushButton::clicked, [this] {
    const auto id = m_players_list->currentItem()->data(Qt::UserRole).toInt();
    Settings::Instance().GetNetPlayServer()->KickPlayer(id);
  });
  connect(m_assign_ports_button, &QPushButton::clicked, [this] {
    m_pad_mapping->exec();

    Settings::Instance().GetNetPlayServer()->SetPadMapping(m_pad_mapping->GetGCPadArray());
    Settings::Instance().GetNetPlayServer()->SetGBAConfig(m_pad_mapping->GetGBAArray(), true);
    Settings::Instance().GetNetPlayServer()->SetWiimoteMapping(m_pad_mapping->GetWiimoteArray());
  });

  // Chat
  connect(m_chat_send_button, &QPushButton::clicked, this, &NetPlayDialog::OnChat);
  connect(m_chat_type_edit, &QLineEdit::returnPressed, this, &NetPlayDialog::OnChat);
  connect(m_chat_type_edit, &QLineEdit::textChanged, this,
          [this] { m_chat_send_button->setEnabled(!m_chat_type_edit->text().isEmpty()); });

  // Other
  connect(m_buffer_size_box, &QSpinBox::valueChanged, [this](int value) {
    if (value == m_buffer_size)
      return;

    const auto client = Settings::Instance().GetNetPlayClient();
    const auto server = Settings::Instance().GetNetPlayServer();
    if (server && !m_host_input_authority)
      server->AdjustPadBufferSize(value);
    else
      client->AdjustPadBufferSize(value);
  });

  const auto hia_function = [this](bool enable) {
    if (m_host_input_authority != enable)
    {
      const auto server = Settings::Instance().GetNetPlayServer();
      if (server)
        server->SetHostInputAuthority(enable);
    }
  };

  connect(m_host_input_authority_action, &QAction::toggled, this,
          [hia_function] { hia_function(true); });
  connect(m_golf_mode_action, &QAction::toggled, this, [hia_function] { hia_function(true); });
  connect(m_fixed_delay_action, &QAction::toggled, this, [hia_function] { hia_function(false); });

  connect(m_start_button, &QPushButton::clicked, this, &NetPlayDialog::OnStart);
  connect(m_quit_button, &QPushButton::clicked, this, &NetPlayDialog::reject);

  connect(m_game_button, &QPushButton::clicked, [this] {
    GameListDialog gld(m_game_list_model, this);
    if (gld.exec() == QDialog::Accepted)
    {
      Settings& settings = Settings::Instance();

      const UICommon::GameFile& game = gld.GetSelectedGame();
      const std::string netplay_name = m_game_list_model.GetNetPlayName(game);

      settings.GetNetPlayServer()->ChangeGame(game.GetSyncIdentifier(), netplay_name);
      Settings::GetQSettings().setValue(QStringLiteral("netplay/hostgame"),
                                        QString::fromStdString(netplay_name));
    }
  });

  connect(&Settings::Instance(), &Settings::EmulationStateChanged, this, [this](Core::State state) {
    if (isVisible())
    {
      GameStatusChanged(state != Core::State::Uninitialized);
      if ((state == Core::State::Uninitialized || state == Core::State::Stopping) &&
          !m_got_stop_request)
      {
        Settings::Instance().GetNetPlayClient()->RequestStopGame();
      }
      if (state == Core::State::Uninitialized)
        DisplayMessage(tr("Stopped game"), "red");
    }
  });

  // SaveSettings() - Save Hosting-Dialog Settings

  connect(m_buffer_size_box, &QSpinBox::valueChanged, this, &NetPlayDialog::SaveSettings);
  connect(m_savedata_none_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_savedata_load_only_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_savedata_load_and_write_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_savedata_all_wii_saves_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_sync_codes_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_record_input_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_strict_settings_sync_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_host_input_authority_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_golf_mode_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_golf_mode_overlay_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_fixed_delay_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
  connect(m_hide_remote_gbas_action, &QAction::toggled, this, &NetPlayDialog::SaveSettings);
}

void NetPlayDialog::SendMessage(const std::string& msg)
{
  Settings::Instance().GetNetPlayClient()->SendChatMessage(msg);

  DisplayMessage(
      QStringLiteral("%1: %2").arg(QString::fromStdString(m_nickname), QString::fromStdString(msg)),
      "");
}

void NetPlayDialog::OnChat()
{
  QueueOnObject(this, [this] {
    const auto msg = m_chat_type_edit->text().toStdString();

    if (msg.empty())
      return;

    m_chat_type_edit->clear();

    SendMessage(msg);
  });
}

void NetPlayDialog::OnIndexAdded(bool success, const std::string error)
{
  DisplayMessage(success ? tr("Successfully added to the NetPlay index") :
                           tr("Failed to add this session to the NetPlay index: %1")
                               .arg(QString::fromStdString(error)),
                 success ? "green" : "red");
}

void NetPlayDialog::OnIndexRefreshFailed(const std::string error)
{
  DisplayMessage(QString::fromStdString(error), "red");
}

void NetPlayDialog::OnStart()
{
  if (!Settings::Instance().GetNetPlayClient()->DoAllPlayersHaveGame())
  {
    if (ModalMessageBox::question(
            this, tr("Warning"),
            tr("Not all players have the game. Do you really want to start?")) == QMessageBox::No)
      return;
  }

  // Games YG Dolphin has a profile for (vanilla Brawl) play with rollback: every player's own
  // engine, in a room this lobby carries. Players connect exactly as for ordinary NetPlay.
  if (const auto game = FindGameFile(m_current_game_identifier); game && IsRollbackGame(*game))
  {
    std::string error;
    if (!Settings::Instance().GetNetPlayServer()->StartOrcaRoom(&error))
    {
      ModalMessageBox::information(this, tr("Rollback NetPlay"), QString::fromStdString(error));
      return;
    }
    DisplayMessage(tr("Starting. Will load main menu, then automatically go to the character "
                      "select screen; do not press any buttons."),
                   "green");
    return;
  }

  if (m_strict_settings_sync_action->isChecked() && Config::Get(Config::GFX_EFB_SCALE) == 0)
  {
    ModalMessageBox::critical(
        this, tr("Error"),
        tr("Auto internal resolution is not allowed in strict sync mode, as it depends on window "
           "size.\n\nPlease select a specific internal resolution."));
    return;
  }

  const auto game = FindGameFile(m_current_game_identifier);
  if (!game)
  {
    PanicAlertFmtT("Selected game doesn't exist in game list!");
    return;
  }

  if (Settings::Instance().GetNetPlayServer()->RequestStartGame())
    SetOptionsEnabled(false);
}

void NetPlayDialog::reject()
{
  if (ModalMessageBox::question(this, tr("Confirmation"),
                                tr("Are you sure you want to quit NetPlay?")) == QMessageBox::Yes)
  {
    // Quitting NetPlay ends a rollback game as it ends an ordinary one.
    if (const auto server = Settings::Instance().GetNetPlayServer())
      server->StopOrcaRoom();
    StopOrcaEngine();
    QDialog::reject();
  }
}

void NetPlayDialog::show(std::string nickname, bool use_traversal)
{
  m_nickname = std::move(nickname);
  m_use_traversal = use_traversal;
  m_buffer_size = 0;
  m_old_player_count = 0;

  m_room_box->clear();
  m_chat_edit->clear();
  m_chat_type_edit->clear();

  const bool is_hosting = Settings::Instance().GetNetPlayServer() != nullptr;

  if (is_hosting)
  {
    if (use_traversal)
      m_room_box->addItem(tr("Room ID"));
    m_room_box->addItem(tr("External"));

    for (const auto& iface : Settings::Instance().GetNetPlayServer()->GetInterfaceSet())
    {
      const auto interface = QString::fromStdString(iface);
      m_room_box->addItem(iface == "!local!" ? tr("Local") : interface, interface);
    }
  }

  m_data_menu->menuAction()->setVisible(is_hosting);
  m_network_menu->menuAction()->setVisible(is_hosting);
  m_game_digest_menu->menuAction()->setVisible(is_hosting);
#ifdef HAS_LIBMGBA
  m_hide_remote_gbas_action->setVisible(is_hosting);
#else
  m_hide_remote_gbas_action->setVisible(false);
#endif
  m_start_button->setHidden(!is_hosting);
  m_kick_button->setHidden(!is_hosting);
  m_assign_ports_button->setHidden(!is_hosting);
  m_room_box->setHidden(!is_hosting);
  m_hostcode_label->setHidden(!is_hosting);
  m_hostcode_action_button->setHidden(!is_hosting);
  m_game_button->setEnabled(is_hosting);
  m_kick_button->setEnabled(false);

  SetOptionsEnabled(true);

  QDialog::show();
  UpdateGUI();
}

void NetPlayDialog::ResetExternalIP()
{
  m_external_ip_address =
      Common::Lazy<std::string>([]() -> std::string { return NetPlay::GetExternalIPAddress(); });
}

void NetPlayDialog::UpdateDiscordPresence()
{
#ifdef USE_DISCORD_PRESENCE
  // both m_current_game and m_player_count need to be set for the status to be displayed correctly
  if (m_player_count == 0 || m_current_game_name.empty())
    return;

  const auto use_default = [this] {
    Discord::UpdateDiscordPresence(m_player_count, Discord::SecretType::Empty, "",
                                   m_current_game_name);
  };

  if (Core::IsRunning(Core::System::GetInstance()))
    return use_default();

  if (IsHosting())
  {
    if (Common::g_TraversalClient)
    {
      const auto host_id = Common::g_TraversalClient->GetHostID();
      if (host_id[0] == '\0')
        return use_default();

      Discord::UpdateDiscordPresence(m_player_count, Discord::SecretType::RoomID,
                                     std::string(host_id.begin(), host_id.end()),
                                     m_current_game_name);
    }
    else
    {
      if (m_external_ip_address->empty())
        return use_default();
      const int port = Settings::Instance().GetNetPlayServer()->GetPort();

      Discord::UpdateDiscordPresence(
          m_player_count, Discord::SecretType::IPAddress,
          Discord::CreateSecretFromIPAddress(*m_external_ip_address, port), m_current_game_name);
    }
  }
  else
  {
    use_default();
  }
#endif
}

void NetPlayDialog::UpdateGUI()
{
  const auto client = Settings::Instance().GetNetPlayClient();
  const auto server = Settings::Instance().GetNetPlayServer();
  if (!client)
    return;

  // Update Player List
  const auto players = client->GetPlayers();

  if (static_cast<int>(players.size()) != m_player_count && m_player_count != 0)
    QApplication::alert(this);

  m_player_count = static_cast<int>(players.size());

  const int selection_pid = m_players_list->currentItem() ?
                                m_players_list->currentItem()->data(Qt::UserRole).toInt() :
                                -1;

  m_players_list->clear();
  m_players_list->setHorizontalHeaderLabels(
      {tr("Player"), tr("Game Status"), tr("Ping"), tr("Mapping"), tr("Revision")});
  m_players_list->setRowCount(m_player_count);

  static const std::map<NetPlay::SyncIdentifierComparison, std::pair<QString, QString>>
      player_status{
          {NetPlay::SyncIdentifierComparison::SameGame, {tr("OK"), tr("OK")}},
          {NetPlay::SyncIdentifierComparison::DifferentHash,
           {tr("Wrong hash"),
            tr("Game file has a different hash; right-click it, select Properties, switch to the "
               "Verify tab, and select Verify Integrity to check the hash")}},
          {NetPlay::SyncIdentifierComparison::DifferentDiscNumber,
           {tr("Wrong disc number"), tr("Game has a different disc number")}},
          {NetPlay::SyncIdentifierComparison::DifferentRevision,
           {tr("Wrong revision"), tr("Game has a different revision")}},
          {NetPlay::SyncIdentifierComparison::DifferentRegion,
           {tr("Wrong region"), tr("Game region does not match")}},
          {NetPlay::SyncIdentifierComparison::DifferentGame,
           {tr("Not found"), tr("No matching game was found")}},
      };

  for (int i = 0; i < m_player_count; i++)
  {
    const auto* p = players[i];

    auto* name_item = new QTableWidgetItem(QString::fromStdString(p->name));
    name_item->setToolTip(name_item->text());
    const auto it = player_status.find(p->game_status);
    const auto& status_info = it != player_status.end() ?
                                  it->second :
                                  std::make_pair(QStringLiteral("?"), QStringLiteral("?"));
    auto* status_item = new QTableWidgetItem(status_info.first);
    status_item->setToolTip(status_info.second);
    auto* ping_item = new QTableWidgetItem(QStringLiteral("%1 ms").arg(p->ping));
    ping_item->setToolTip(ping_item->text());
    auto* mapping_item =
        new QTableWidgetItem(QString::fromStdString(NetPlay::GetPlayerMappingString(
            p->pid, client->GetPadMapping(), client->GetGBAConfig(), client->GetWiimoteMapping())));
    mapping_item->setToolTip(mapping_item->text());
    auto* revision_item = new QTableWidgetItem(QString::fromStdString(p->revision));
    revision_item->setToolTip(revision_item->text());

    for (auto* item : {name_item, status_item, ping_item, mapping_item, revision_item})
    {
      item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
      item->setData(Qt::UserRole, static_cast<int>(p->pid));
    }

    m_players_list->setItem(i, 0, name_item);
    m_players_list->setItem(i, 1, status_item);
    m_players_list->setItem(i, 2, ping_item);
    m_players_list->setItem(i, 3, mapping_item);
    m_players_list->setItem(i, 4, revision_item);

    if (p->pid == selection_pid)
      m_players_list->selectRow(i);
  }

  if (m_old_player_count != m_player_count)
  {
    UpdateDiscordPresence();
    m_old_player_count = m_player_count;
  }

  if (!server)
    return;

  const bool is_local_ip_selected = m_room_box->currentIndex() > (m_use_traversal ? 1 : 0);
  if (is_local_ip_selected)
  {
    m_hostcode_label->setText(QString::fromStdString(
        server->GetInterfaceHost(m_room_box->currentData().toString().toStdString())));
    m_hostcode_action_button->setEnabled(true);
    m_hostcode_action_button->setText(tr("Copy"));
    m_is_copy_button_retry = false;
  }
  else if (m_use_traversal)
  {
    switch (Common::g_TraversalClient->GetState())
    {
    case Common::TraversalClient::State::Connecting:
      m_hostcode_label->setText(tr("Connecting"));
      m_hostcode_action_button->setEnabled(false);
      m_hostcode_action_button->setText(tr("..."));
      break;
    case Common::TraversalClient::State::Connected:
    {
      if (m_room_box->currentIndex() == 0)
      {
        // Display Room ID.
        const auto host_id = Common::g_TraversalClient->GetHostID();
        m_hostcode_label->setText(
            QString::fromStdString(std::string(host_id.begin(), host_id.end())));
      }
      else
      {
        // Externally mapped IP and port are known when using the traversal server.
        m_hostcode_label->setText(
            InetAddressToString(Common::g_TraversalClient->GetExternalAddress()));
      }

      m_hostcode_action_button->setEnabled(true);
      m_hostcode_action_button->setText(tr("Copy"));
      m_is_copy_button_retry = false;
      break;
    }
    case Common::TraversalClient::State::Failure:
      m_hostcode_label->setText(tr("Error"));
      m_hostcode_action_button->setText(tr("Retry"));
      m_hostcode_action_button->setEnabled(true);
      m_is_copy_button_retry = true;
      break;
    }
  }
  else
  {
    // Display External IP.
    if (!m_external_ip_address->empty())
    {
      const int port = Settings::Instance().GetNetPlayServer()->GetPort();
      m_hostcode_label->setText(QStringLiteral("%1:%2").arg(
          QString::fromStdString(*m_external_ip_address), QString::number(port)));
      m_hostcode_action_button->setEnabled(true);
    }
    else
    {
      m_hostcode_label->setText(tr("Unknown"));
      m_hostcode_action_button->setEnabled(false);
    }

    m_hostcode_action_button->setText(tr("Copy"));
    m_is_copy_button_retry = false;
  }
}

// NetPlayUI methods

void NetPlayDialog::BootGame(const std::string& filename,
                             std::unique_ptr<BootSessionData> boot_session_data)
{
  m_got_stop_request = false;
  m_start_game_callback(filename, std::move(boot_session_data));
}

void NetPlayDialog::StopGame()
{
  if (m_got_stop_request)
    return;

  m_got_stop_request = true;
  emit Stop();
}

bool NetPlayDialog::IsHosting() const
{
  return Settings::Instance().GetNetPlayServer() != nullptr;
}

void NetPlayDialog::Update()
{
  QueueOnObject(this, &NetPlayDialog::UpdateGUI);
}

void NetPlayDialog::DisplayMessage(const QString& msg, const std::string& color, int duration)
{
  QueueOnObject(m_chat_edit, [this, color, msg] {
    m_chat_edit->append(QStringLiteral("<font color='%1'>%2</font>")
                            .arg(QString::fromStdString(color), msg.toHtmlEscaped()));
  });
}

void NetPlayDialog::AppendChat(const std::string& msg)
{
  DisplayMessage(QString::fromStdString(msg), "");
  QApplication::alert(this);
}

void NetPlayDialog::OnMsgChangeGame(const NetPlay::SyncIdentifier& sync_identifier,
                                    const std::string& netplay_name)
{
  QString qname = QString::fromStdString(netplay_name);
  QueueOnObject(this, [this, qname, netplay_name, &sync_identifier] {
    m_game_button->setText(qname);
    m_current_game_identifier = sync_identifier;
    m_current_game_name = netplay_name;
    UpdateDiscordPresence();
  });
  DisplayMessage(tr("Game changed to \"%1\"").arg(qname), "magenta");
}

void NetPlayDialog::OnMsgChangeGBARom(int pad, const NetPlay::GBAConfig& config)
{
  if (config.has_rom)
  {
    DisplayMessage(
        tr("GBA%1 ROM changed to \"%2\"").arg(pad + 1).arg(QString::fromStdString(config.title)),
        "magenta");
  }
  else
  {
    DisplayMessage(tr("GBA%1 ROM disabled").arg(pad + 1), "magenta");
  }
}

void NetPlayDialog::GameStatusChanged(bool running)
{
  QueueOnObject(this, [this, running] { SetOptionsEnabled(!running); });
}

void NetPlayDialog::SetOptionsEnabled(bool enabled)
{
  if (Settings::Instance().GetNetPlayServer())
  {
    m_start_button->setEnabled(enabled);
    m_game_button->setEnabled(enabled);
    m_savedata_none_action->setEnabled(enabled);
    m_savedata_load_only_action->setEnabled(enabled);
    m_savedata_load_and_write_action->setEnabled(enabled);
    m_savedata_all_wii_saves_action->setEnabled(enabled);
    m_sync_codes_action->setEnabled(enabled);
    m_assign_ports_button->setEnabled(enabled);
    m_strict_settings_sync_action->setEnabled(enabled);
    m_host_input_authority_action->setEnabled(enabled);
    m_golf_mode_action->setEnabled(enabled);
    m_fixed_delay_action->setEnabled(enabled);
  }

  m_record_input_action->setEnabled(enabled);
}

void NetPlayDialog::OnMsgStartGame()
{
  DisplayMessage(tr("Started game"), "green");

  g_netplay_chat_ui =
      std::make_unique<NetPlayChatUI>([this](const std::string& message) { SendMessage(message); });

  if (m_host_input_authority && Settings::Instance().GetNetPlayClient()->GetNetSettings().golf_mode)
  {
    g_netplay_golf_ui = std::make_unique<NetPlayGolfUI>(Settings::Instance().GetNetPlayClient());
  }

  QueueOnObject(this, [this] {
    const auto client = Settings::Instance().GetNetPlayClient();

    if (client)
    {
      if (const auto game = FindGameFile(m_current_game_identifier))
        client->StartGame(game->GetFilePath());
      else
        PanicAlertFmtT("Selected game doesn't exist in game list!");
    }
    UpdateDiscordPresence();
  });
}

void NetPlayDialog::OnMsgStopGame()
{
  g_netplay_chat_ui.reset();
  g_netplay_golf_ui.reset();
  QueueOnObject(this, [this] { UpdateDiscordPresence(); });
}

void NetPlayDialog::OnMsgPowerButton()
{
  if (!Core::IsRunning(Core::System::GetInstance()))
    return;
  QueueOnObject(this, [] { UICommon::TriggerSTMPowerEvent(); });
}

void NetPlayDialog::OnPlayerConnect(const std::string& player)
{
  DisplayMessage(tr("%1 has joined").arg(QString::fromStdString(player)), "darkcyan");
}

void NetPlayDialog::OnPlayerDisconnect(const std::string& player)
{
  DisplayMessage(tr("%1 has left").arg(QString::fromStdString(player)), "darkcyan");
}

void NetPlayDialog::OnPadBufferChanged(u32 buffer)
{
  QueueOnObject(this, [this, buffer] {
    const QSignalBlocker blocker(m_buffer_size_box);
    m_buffer_size_box->setValue(buffer);
  });
  DisplayMessage(m_host_input_authority ? tr("Max buffer size changed to %1").arg(buffer) :
                                          tr("Buffer changed to %1").arg(buffer),
                 "darkcyan");

  m_buffer_size = static_cast<int>(buffer);

  QueueOnObject(this, [this, buffer] {
    if (IsHosting() && m_orca_process && m_orca_process->state() == QProcess::Running)
      m_orca_process->write(QStringLiteral("delay %1\n").arg(buffer).toUtf8());
  });
}

void NetPlayDialog::SendOrcaShowPing(bool force)
{
  if (!m_orca_process || m_orca_process->state() == QProcess::NotRunning)
    return;
  // And the fight HUD's name settings (Configuration > NetPlay), with the same channel.
  const auto send = [&](const char* command, int value, int* sent) {
    if (!force && value == *sent)
      return;
    *sent = value;
    m_orca_process->write(QStringLiteral("%1 %2\n").arg(QLatin1String(command)).arg(value).toUtf8());
  };
  send("ping", Config::Get(Config::NETPLAY_SUBSPACE_PING_DISPLAY) == 1 ? 1 : 0, &m_orca_ping_sent);
  send("names", std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4),
       &m_orca_names_sent);
  send("cornersprite", Config::Get(Config::NETPLAY_SUBSPACE_CORNER_SPRITE) ? 1 : 0,
       &m_orca_corner_sprite_sent);
  send("cornerfps", Config::Get(Config::NETPLAY_SUBSPACE_CORNER_FPS) ? 1 : 0,
       &m_orca_corner_fps_sent);
  send("framems", Config::Get(Config::NETPLAY_SUBSPACE_FRAME_MS) ? 1 : 0, &m_orca_frame_ms_sent);
  send("cornerping", Config::Get(Config::NETPLAY_SUBSPACE_CORNER_PING) ? 1 : 0,
       &m_orca_corner_ping_sent);
}

void NetPlayDialog::SendOrcaVolume(bool force)
{
  if (!m_orca_process || m_orca_process->state() == QProcess::NotRunning)
    return;
  const int volume =
      Config::Get(Config::MAIN_AUDIO_MUTED) ? 0 : Config::Get(Config::MAIN_AUDIO_VOLUME);
  if (!force && volume == m_orca_volume_sent)
    return;
  m_orca_volume_sent = volume;
  m_orca_process->write(QStringLiteral("volume %1\n").arg(volume).toUtf8());
}

void NetPlayDialog::SendOrcaMusic(bool force)
{
  if (!m_orca_process || m_orca_process->state() == QProcess::NotRunning)
    return;
  const int music = Config::Get(Config::MAIN_DISABLE_MUSIC) ? 0 : 1;
  if (!force && music == m_orca_music_sent)
    return;
  m_orca_music_sent = music;
  m_orca_process->write(music ? QByteArrayLiteral("music on\n") :
                               QByteArrayLiteral("music off\n"));
}

void NetPlayDialog::SendOrcaVoices(bool force)
{
  if (!m_orca_process || m_orca_process->state() == QProcess::NotRunning)
    return;
  const int voices = Config::Get(Config::MAIN_JP_VOICES) ? 1 : 0;
  if (!force && voices == m_orca_voices_sent)
    return;
  m_orca_voices_sent = voices;
  m_orca_process->write(voices ? QByteArrayLiteral("voices on\n") :
                                QByteArrayLiteral("voices off\n"));
}

void NetPlayDialog::OrcaDelay(u32 frames, s32 at)
{
  // The host's own game already switches on that frame.
  QueueOnObject(this, [this, frames, at] {
    if (!IsHosting() && m_orca_process && m_orca_process->state() == QProcess::Running)
      m_orca_process->write(QStringLiteral("delay %1 %2\n").arg(frames).arg(at).toUtf8());
  });
}

void NetPlayDialog::OnHostInputAuthorityChanged(bool enabled)
{
  m_host_input_authority = enabled;
  DisplayMessage(enabled ? tr("Host input authority enabled") : tr("Host input authority disabled"),
                 "");

  QueueOnObject(this, [this, enabled] {
    const bool is_hosting = IsHosting();
    const bool enable_buffer = is_hosting != enabled;

    if (is_hosting)
    {
      m_buffer_size_box->setEnabled(enable_buffer);
      m_buffer_label->setEnabled(enable_buffer);
      m_buffer_size_box->setHidden(false);
      m_buffer_label->setHidden(false);
    }
    else
    {
      m_buffer_size_box->setEnabled(true);
      m_buffer_label->setEnabled(true);
      m_buffer_size_box->setHidden(!enable_buffer);
      m_buffer_label->setHidden(!enable_buffer);
    }

    m_buffer_label->setText(enabled ? tr("Max Buffer:") : tr("Buffer:"));
    if (enabled)
    {
      const QSignalBlocker blocker(m_buffer_size_box);
      m_buffer_size_box->setValue(Config::Get(Config::NETPLAY_CLIENT_BUFFER_SIZE));
    }
  });
}

void NetPlayDialog::OnDesync(u32 frame, const std::string& player)
{
  DisplayMessage(tr("Possible desync detected: %1 might have desynced at frame %2")
                     .arg(QString::fromStdString(player), QString::number(frame)),
                 "red", OSD::Duration::VERY_LONG);
}

void NetPlayDialog::OnConnectionLost()
{
  DisplayMessage(tr("Lost connection to NetPlay server..."), "red");
}

void NetPlayDialog::OnConnectionError(const std::string& message)
{
  QueueOnObject(this, [this, message] {
    ModalMessageBox::critical(this, tr("Error"),
                              tr("Failed to connect to server: %1").arg(tr(message.c_str())));
  });
}

void NetPlayDialog::OnTraversalError(Common::TraversalClient::FailureReason error)
{
  QueueOnObject(this, [this, error] {
    switch (error)
    {
    case Common::TraversalClient::FailureReason::BadHost:
      ModalMessageBox::critical(this, tr("Traversal Error"), tr("Couldn't look up central server"));
      QDialog::reject();
      break;
    case Common::TraversalClient::FailureReason::VersionTooOld:
      ModalMessageBox::critical(this, tr("Traversal Error"),
                                tr("Dolphin base is too old for traversal server"));
      QDialog::reject();
      break;
    case Common::TraversalClient::FailureReason::ServerForgotAboutUs:
    case Common::TraversalClient::FailureReason::SocketSendError:
    case Common::TraversalClient::FailureReason::ResendTimeout:
      UpdateGUI();
      break;
    }
  });
}

void NetPlayDialog::OnTraversalStateChanged(Common::TraversalClient::State state)
{
  switch (state)
  {
  case Common::TraversalClient::State::Connected:
  case Common::TraversalClient::State::Failure:
    UpdateDiscordPresence();
    break;
  default:
    break;
  }
}

void NetPlayDialog::OnGameStartAborted()
{
  QueueOnObject(this, [this] { SetOptionsEnabled(true); });
}

void NetPlayDialog::OnGolferChanged(const bool is_golfer, const std::string& golfer_name)
{
  if (m_host_input_authority)
  {
    QueueOnObject(this, [this, is_golfer] {
      m_buffer_size_box->setEnabled(!is_golfer);
      m_buffer_label->setEnabled(!is_golfer);
    });
  }

  if (!golfer_name.empty())
    DisplayMessage(tr("%1 is now golfing").arg(QString::fromStdString(golfer_name)), "");
}

void NetPlayDialog::OnTtlDetermined(u8 ttl)
{
  DisplayMessage(tr("Using TTL %1 for probe packet").arg(QString::number(ttl)), "");
}

bool NetPlayDialog::IsRecording()
{
  const std::optional<bool> is_recording = RunOnObject(m_record_input_action, &QAction::isChecked);
  if (is_recording)
    return *is_recording;
  return false;
}

namespace
{
bool IsBrawlRev1Rev2Pair(const UICommon::GameFile& file, const NetPlay::SyncIdentifier& host)
{
  const auto rev_1_or_2 = [](u16 revision) { return revision == 1 || revision == 2; };
  return file.GetGameID() == "RSBE01" && host.game_id == "RSBE01" &&
         file.GetRevision() != host.revision && rev_1_or_2(file.GetRevision()) &&
         rev_1_or_2(host.revision) && file.GetDiscNumber() == host.disc_number;
}
}  // namespace

std::shared_ptr<const UICommon::GameFile>
NetPlayDialog::FindGameFile(const NetPlay::SyncIdentifier& sync_identifier,
                            NetPlay::SyncIdentifierComparison* found)
{
  NetPlay::SyncIdentifierComparison temp;
  if (!found)
    found = &temp;

  *found = NetPlay::SyncIdentifierComparison::DifferentGame;

  const std::optional<std::shared_ptr<const UICommon::GameFile>> game_file =
      RunOnObject(this, [this, &sync_identifier, found] {
        for (int i = 0; i < m_game_list_model.rowCount(QModelIndex()); i++)
        {
          auto file = m_game_list_model.GetGameFile(i);
          auto comparison = file->CompareSyncIdentifier(sync_identifier);
          // USA Brawl Rev 1 and Rev 2 are one game for rollback: the engine plays an unmodified
          // Rev 1 as Rev 2 (Orca/Disc.cpp AliasRevision) and refuses any other Rev 1 at Start, so
          // the lobby lets the two revisions meet (their disc hashes always differ).
          if (comparison == NetPlay::SyncIdentifierComparison::DifferentRevision &&
              IsBrawlRev1Rev2Pair(*file, sync_identifier) && IsRollbackGame(*file))
          {
            comparison = NetPlay::SyncIdentifierComparison::SameGame;
          }
          *found = std::min(*found, comparison);
          if (*found == NetPlay::SyncIdentifierComparison::SameGame)
            return file;
        }
        return static_cast<std::shared_ptr<const UICommon::GameFile>>(nullptr);
      });
  if (game_file)
    return *game_file;
  return nullptr;
}

std::string NetPlayDialog::FindGBARomPath(const std::array<u8, 20>& hash, std::string_view title,
                                          int device_number)
{
#ifdef HAS_LIBMGBA
  const auto result = RunOnObject(this, [&, this] {
    std::string rom_path;
    std::array<u8, 20> rom_hash;
    std::string rom_title;
    for (size_t i = device_number; i < static_cast<size_t>(device_number) + 4; ++i)
    {
      rom_path = Config::Get(Config::MAIN_GBA_ROM_PATHS[i % 4]);
      if (!rom_path.empty() && HW::GBA::Core::GetRomInfo(rom_path.c_str(), rom_hash, rom_title) &&
          rom_hash == hash && rom_title == title)
      {
        return rom_path;
      }
    }
    while (!(rom_path = GameCubePane::GetOpenGBARom(title)).empty())
    {
      if (HW::GBA::Core::GetRomInfo(rom_path.c_str(), rom_hash, rom_title))
      {
        if (rom_hash == hash && rom_title == title)
          return rom_path;
        ModalMessageBox::critical(
            this, tr("Error"),
            QString::fromStdString(Common::FmtFormatT(
                "Mismatched ROMs\n"
                "Selected: {0}\n- Title: {1}\n- Hash: {2:02X}\n"
                "Expected:\n- Title: {3}\n- Hash: {4:02X}",
                rom_path, rom_title, fmt::join(rom_hash, ""), title, fmt::join(hash, ""))));
      }
      else
      {
        ModalMessageBox::critical(
            this, tr("Error"), tr("%1 is not a valid ROM").arg(QString::fromStdString(rom_path)));
      }
    }
    return std::string();
  });
  if (result)
    return *result;
#endif
  return {};
}

void NetPlayDialog::LoadSettings()
{
  const int buffer_size = Config::Get(Config::NETPLAY_BUFFER_SIZE);
  const bool savedata_load = Config::Get(Config::NETPLAY_SAVEDATA_LOAD);
  const bool savedata_write = Config::Get(Config::NETPLAY_SAVEDATA_WRITE);
  const bool sync_all_wii_saves = Config::Get(Config::NETPLAY_SAVEDATA_SYNC_ALL_WII);
  const bool sync_codes = Config::Get(Config::NETPLAY_SYNC_CODES);
  const bool record_inputs = Config::Get(Config::NETPLAY_RECORD_INPUTS);
  const bool strict_settings_sync = Config::Get(Config::NETPLAY_STRICT_SETTINGS_SYNC);
  const bool golf_mode_overlay = Config::Get(Config::NETPLAY_GOLF_MODE_OVERLAY);
  const bool hide_remote_gbas = Config::Get(Config::NETPLAY_HIDE_REMOTE_GBAS);

  m_buffer_size_box->setValue(buffer_size);

  if (!savedata_load)
    m_savedata_none_action->setChecked(true);
  else if (!savedata_write)
    m_savedata_load_only_action->setChecked(true);
  else
    m_savedata_load_and_write_action->setChecked(true);
  m_savedata_all_wii_saves_action->setChecked(sync_all_wii_saves);

  m_sync_codes_action->setChecked(sync_codes);
  m_record_input_action->setChecked(record_inputs);
  m_strict_settings_sync_action->setChecked(strict_settings_sync);
  m_golf_mode_overlay_action->setChecked(golf_mode_overlay);
  m_hide_remote_gbas_action->setChecked(hide_remote_gbas);

  const std::string network_mode = Config::Get(Config::NETPLAY_NETWORK_MODE);

  if (network_mode == "fixeddelay")
  {
    m_fixed_delay_action->setChecked(true);
  }
  else if (network_mode == "hostinputauthority")
  {
    m_host_input_authority_action->setChecked(true);
  }
  else if (network_mode == "golf")
  {
    m_golf_mode_action->setChecked(true);
  }
  else
  {
    WARN_LOG_FMT(NETPLAY, "Unknown network mode '{}', using 'fixeddelay'", network_mode);
    m_fixed_delay_action->setChecked(true);
  }
}

void NetPlayDialog::SaveSettings()
{
  Config::ConfigChangeCallbackGuard config_guard;

  if (m_host_input_authority)
    Config::SetBase(Config::NETPLAY_CLIENT_BUFFER_SIZE, m_buffer_size_box->value());
  else
    Config::SetBase(Config::NETPLAY_BUFFER_SIZE, m_buffer_size_box->value());

  const bool write_savedata = m_savedata_load_and_write_action->isChecked();
  const bool load_savedata = write_savedata || m_savedata_load_only_action->isChecked();
  Config::SetBase(Config::NETPLAY_SAVEDATA_LOAD, load_savedata);
  Config::SetBase(Config::NETPLAY_SAVEDATA_WRITE, write_savedata);

  Config::SetBase(Config::NETPLAY_SAVEDATA_SYNC_ALL_WII,
                  m_savedata_all_wii_saves_action->isChecked());
  Config::SetBase(Config::NETPLAY_SYNC_CODES, m_sync_codes_action->isChecked());
  Config::SetBase(Config::NETPLAY_RECORD_INPUTS, m_record_input_action->isChecked());
  Config::SetBase(Config::NETPLAY_STRICT_SETTINGS_SYNC, m_strict_settings_sync_action->isChecked());
  Config::SetBase(Config::NETPLAY_GOLF_MODE_OVERLAY, m_golf_mode_overlay_action->isChecked());
  Config::SetBase(Config::NETPLAY_HIDE_REMOTE_GBAS, m_hide_remote_gbas_action->isChecked());

  std::string network_mode;
  if (m_fixed_delay_action->isChecked())
  {
    network_mode = "fixeddelay";
  }
  else if (m_host_input_authority_action->isChecked())
  {
    network_mode = "hostinputauthority";
  }
  else if (m_golf_mode_action->isChecked())
  {
    network_mode = "golf";
  }

  Config::SetBase(Config::NETPLAY_NETWORK_MODE, network_mode);
}

void NetPlayDialog::ShowGameDigestDialog(const std::string& title)
{
  QueueOnObject(this, [this, title] {
    m_game_digest_menu->setEnabled(false);

    if (m_game_digest_dialog->isVisible())
      m_game_digest_dialog->close();

    m_game_digest_dialog->show(QString::fromStdString(title));
  });
}

void NetPlayDialog::SetGameDigestProgress(int pid, int progress)
{
  QueueOnObject(this, [this, pid, progress] {
    if (m_game_digest_dialog->isVisible())
      m_game_digest_dialog->SetProgress(pid, progress);
  });
}

void NetPlayDialog::SetGameDigestResult(int pid, const std::string& result)
{
  QueueOnObject(this, [this, pid, result] {
    m_game_digest_dialog->SetResult(pid, result);
    m_game_digest_menu->setEnabled(true);
  });
}

void NetPlayDialog::AbortGameDigest()
{
  QueueOnObject(this, [this] {
    m_game_digest_dialog->close();
    m_game_digest_menu->setEnabled(true);
  });
}

void NetPlayDialog::ShowChunkedProgressDialog(const std::string& title, const u64 data_size,
                                              std::span<const int> players)
{
  QueueOnObject(this, [this, title, data_size, players] {
    if (m_chunked_progress_dialog->isVisible())
      m_chunked_progress_dialog->done(QDialog::Accepted);

    m_chunked_progress_dialog->show(QString::fromStdString(title), data_size, players);
  });
}

void NetPlayDialog::HideChunkedProgressDialog()
{
  QueueOnObject(this, [this] { m_chunked_progress_dialog->done(QDialog::Accepted); });
}

void NetPlayDialog::SetChunkedProgress(const int pid, const u64 progress)
{
  QueueOnObject(this, [this, pid, progress] {
    if (m_chunked_progress_dialog->isVisible())
      m_chunked_progress_dialog->SetProgress(pid, progress);
  });
}

void NetPlayDialog::SetHostWiiSyncData(std::vector<u64> titles, std::string redirect_folder)
{
  const auto client = Settings::Instance().GetNetPlayClient();
  if (client)
    client->SetWiiSyncData(nullptr, std::move(titles), std::move(redirect_folder));
}

// ---- Rollback NetPlay (YG Dolphin engine) ----

bool NetPlayDialog::IsRollbackGame(const UICommon::GameFile& game)
{
  return File::Exists(File::GetSysDirectory() + "Subspace/" + game.GetGameID() + ".ini");
}

// called from ---NETPLAY--- thread
void NetPlayDialog::LaunchOrca(const NetPlay::OrcaLaunch& launch)
{
  QueueOnObject(this, [this, launch] { StartOrcaEngine(launch); });
}

namespace
{
// The YG engine is built next to Dolphin (Binary/<arch>/ on Windows, the build's Binaries/ folder
// elsewhere).
QString FindOrcaEngine()
{
  const QString dir = QCoreApplication::applicationDirPath();
  for (const QString& name :
       {QStringLiteral("SubspaceNoGUI.exe"), QStringLiteral("DolphinNoGUI.exe"),
        QStringLiteral("dolphin-emu-nogui"),
        QStringLiteral("DolphinNoGUI"), QStringLiteral("dolphin-nogui")})
  {
    const QString path = dir + QLatin1Char('/') + name;
    if (QFileInfo(path).isExecutable())
      return path;
  }
  return {};
}
// Copies a folder's files and subfolders into `to`. False on any failure.
bool CopyFolder(const QString& from, const QString& to)
{
  const QDir source(from);
  if (!source.exists() || !QDir().mkpath(to))
    return false;
  QDirIterator it(from, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden,
                  QDirIterator::Subdirectories);
  while (it.hasNext())
  {
    const QString path = it.next();
    const QString target = to + QLatin1Char('/') + source.relativeFilePath(path);
    if (it.fileInfo().isDir())
    {
      if (!QDir().mkpath(target))
        return false;
    }
    else
    {
      QFile::remove(target);
      if (!QFile::copy(path, target))
        return false;
    }
  }
  return true;
}

// The user folder the engine plays rollback games in (<user folder>/Rollback), made fresh for
// every game. Every player's must hold the same things the engine's compatibility key reads, or
// their games refuse each other (Orca/Session/Online.cpp CompatibilityKeyParts): so it gets the
// build's standard save for the game (Sys/Subspace/Saves/<game ID>, laid out as the save's title
// folder; no save when the build has none) and no per-game settings, never the player's own save
// or INIs. The player's settings that don't change the game (controllers, hotkeys, video) are
// copied in. Returns the folder, or "" with *error.
QString PrepareRollbackUserFolder(const std::string& game_id, QString* error)
{
  const QString user = QString::fromStdString(File::GetUserPath(D_USER_IDX));
  const QString root = user + QStringLiteral("Rollback");
  const QString config = root + QStringLiteral("/Config");
  if (!QDir().mkpath(config))
  {
    *error = QStringLiteral("can't create %1").arg(QDir::toNativeSeparators(config));
    return {};
  }
  for (const char* name : {"Dolphin.ini", "GFX.ini", "GCPadNew.ini", "GCKeyNew.ini", "Hotkeys.ini"})
  {
    const QString target = config + QLatin1Char('/') + QLatin1String(name);
    QFile::remove(target);
    const QString source = user + QStringLiteral("Config/") + QLatin1String(name);
    if (QFile::exists(source) && !QFile::copy(source, target))
    {
      *error = QStringLiteral("can't copy %1").arg(QLatin1String(name));
      return {};
    }
  }
  QDir(root + QStringLiteral("/GameSettings")).removeRecursively();

  // A disc's save lives under title 00010000/<the game ID's first four characters, in hex>.
  if (game_id.size() >= 4)
  {
    const QString title =
        root + QStringLiteral("/Wii/title/00010000/") +
        QString::fromLatin1(QByteArray::fromStdString(game_id.substr(0, 4)).toHex());
    QDir(title).removeRecursively();
    const QString standard = QString::fromStdString(File::GetSysDirectory()) +
                             QStringLiteral("Subspace/Saves/") + QString::fromStdString(game_id);
    if (QDir(standard).exists() && !CopyFolder(standard, title))
    {
      *error = QStringLiteral("can't copy the standard save");
      return {};
    }
  }
  return root;
}
}  // namespace

void NetPlayDialog::StartOrcaEngine(const NetPlay::OrcaLaunch& launch)
{
  NetPlay::SyncIdentifierComparison found;
  const auto game = FindGameFile(m_current_game_identifier, &found);
  if (!game && found == NetPlay::SyncIdentifierComparison::DifferentRevision &&
      m_current_game_identifier.game_id == "RSBE01")
  {
    // Rev 1 and Rev 2 meet (FindGameFile), so one side of this is Rev 0.
    DisplayMessage(tr("Rev 0 not supported."), "red");
    return;
  }
  if (!game)
  {
    DisplayMessage(tr("You don't have the selected game, so your game can't start."),
                   "red");
    return;
  }
  const QString engine = FindOrcaEngine();
  if (engine.isEmpty())
  {
    DisplayMessage(tr("Start failed: SubspaceNoGUI.exe missing."), "red");
    return;
  }

  QString folder_error;
  const QString rollback_user = PrepareRollbackUserFolder(game->GetGameID(), &folder_error);
  if (rollback_user.isEmpty())
  {
    DisplayMessage(tr("Game can't start; %1.").arg(folder_error), "red");
    return;
  }

  StopOrcaEngine();
  m_orca_process = new QProcess(this);

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  // Never inherit YouGame's or a test's variables from the shell Dolphin started in.
  for (const char* name : {"YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_TOKEN", "YOUGAME_GAME",
                           "ORCA_TEST_DEV_GAME", "ORCA_TEST_PLAYER", "ORCA_TEST_ROOM"})
  {
    env.remove(QString::fromLatin1(name));
  }
  env.insert(QStringLiteral("ORCA_SESSION"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_LOCAL_ROOM"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SITE"), QString::fromStdString(launch.site));
  env.insert(QStringLiteral("ORCA_ROOM"), QString::fromStdString(launch.room));
  env.insert(QStringLiteral("ORCA_JOIN"), launch.joining ? QStringLiteral("1") : QStringLiteral("0"));
  env.insert(QStringLiteral("ORCA_NAME"), QString::fromStdString(launch.name).left(32));
  // The host's GameCube port: every game in the room maps seats to ports with it.
  env.insert(QStringLiteral("ORCA_HOST_PORT"), QString::number(launch.host_port));
  // Buffer changes reach the running game on stdin (OnPadBufferChanged, OrcaDelay).
  env.insert(QStringLiteral("ORCA_SUBSPACE_COMMANDS"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SUBSPACE_HUD_NAMES"),
             QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4)));
  // The lobby's Buffer is this player's rollback input delay, in frames (the game keeps it within
  // 1 to 12). The Buffer is never below 1; none yet leaves the game's default, 3.
  env.insert(QStringLiteral("ORCA_MUSIC"), Config::Get(Config::MAIN_DISABLE_MUSIC) ?
                                                QStringLiteral("off") :
                                                QStringLiteral("on"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES"), Config::Get(Config::MAIN_JP_VOICES) ?
                                                        QStringLiteral("on") :
                                                        QStringLiteral("off"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES_FILE"),
             QString::fromStdString(File::GetUserPath(D_USER_IDX) + "jp-voices.brsar"));
  if (m_buffer_size > 0)
    env.insert(QStringLiteral("ORCA_INPUT_DELAY"), QString::number(m_buffer_size));
  else
    env.remove(QStringLiteral("ORCA_INPUT_DELAY"));
  m_orca_process->setProcessEnvironment(env);

  // The engine's output goes to Logs/orca-engine.log, and its "orca error <code> <sentence>" line,
  // if any, becomes the lobby's message when the game closes.
  m_orca_log = std::make_unique<QFile>(
      QString::fromStdString(File::GetUserPath(D_LOGS_IDX) + "orca-engine.log"));
  if (!m_orca_log->open(QIODevice::WriteOnly | QIODevice::Truncate))
    m_orca_log.reset();
  m_orca_output.clear();
  m_orca_error.clear();
  m_orca_error_passed = false;
  m_orca_process->setProcessChannelMode(QProcess::MergedChannels);

  // The rollback folder: this player's settings, the build's standard save, nothing personal that
  // would make this game differ from the other players'.
  const QStringList arguments{QStringLiteral("-u"), rollback_user, QStringLiteral("-e"),
                              QString::fromStdString(game->GetFilePath())};

  QProcess* process = m_orca_process;
  connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
    if (process != m_orca_process)
      return;
    const QByteArray chunk = process->readAllStandardOutput();
    if (m_orca_log)
    {
      m_orca_log->write(chunk);
      m_orca_log->flush();
    }
    m_orca_output += chunk;
    qsizetype end;
    while ((end = m_orca_output.indexOf('\n')) >= 0)
    {
      const QString line = QString::fromUtf8(m_orca_output.left(end)).trimmed();
      m_orca_output.remove(0, end + 1);
      // "orca error <code> <sentence>"
      if (line.startsWith(QStringLiteral("orca error ")))
      {
        const qsizetype sentence = line.indexOf(QLatin1Char(' '), 11);
        m_orca_error = sentence > 0 ? line.mid(sentence + 1) : line.mid(11);
        m_orca_error_passed = false;
      }
      // "orca delay <frames> <frame>": the host's game switches its delay on that frame; so do
      // the other players' games.
      else if (line.startsWith(QStringLiteral("orca delay ")))
      {
        const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        bool frames_ok = false, at_ok = false;
        const uint frames = parts.size() == 4 ? parts[2].toUInt(&frames_ok) : 0;
        const int at = parts.size() == 4 ? parts[3].toInt(&at_ok) : -1;
        if (frames_ok && at_ok && frames >= 1 && frames <= 12 && at >= 0 && IsHosting())
        {
          if (const auto server = Settings::Instance().GetNetPlayServer())
            server->SendOrcaDelay(frames, at);
        }
      }
      // A non-fatal error (an assert the game survives) is followed by more of the game's states.
      else if (!m_orca_error.isEmpty() && line.startsWith(QStringLiteral("orca state ")) &&
               line != QStringLiteral("orca state ended"))
      {
        m_orca_error_passed = true;
      }
    }
    // A line that never ends is not kept forever.
    if (m_orca_output.size() > 64 * 1024)
      m_orca_output.clear();
  });
  connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus) {
    if (process != m_orca_process)
      return;
    // These read on their own, with no "Your game closed" prefix.
    if (m_orca_error == QStringLiteral("Rev 0 not supported.") ||
        m_orca_error == QStringLiteral("Host closed game window.") ||
        m_orca_error == QStringLiteral("Game window closed. Host is running a different Subspace version."))
      DisplayMessage(m_orca_error, "red");
    else if (!m_orca_error.isEmpty() && !m_orca_error_passed)
      DisplayMessage(tr("Your game closed: %1").arg(m_orca_error), "red");
    else if (!m_orca_error.isEmpty())
      DisplayMessage(tr("Game window closed."), "");
    else if (code != 0)
      DisplayMessage(tr("Your game closed (exit code %1). Details: User\\Logs\\orca-engine.log in "
                        "your Subspace folder.")
                         .arg(code),
                     "red");
    else
      DisplayMessage(tr("Game window closed."), "");
    m_orca_process->deleteLater();
    m_orca_process = nullptr;
    m_orca_log.reset();
    GCAdapter::Init();  // the game gave the adapter back
    m_assign_ports_button->setEnabled(true);
  });
  connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
    if (process != m_orca_process || error != QProcess::FailedToStart)
      return;
    DisplayMessage(tr("Start failed: SubspaceNoGUI.exe failed."), "red");
  });

  // Ports only change while the game window is closed (the host's button; hidden for others).
  m_assign_ports_button->setEnabled(false);
  // Only one program can hold a GameCube adapter: let go of it so the game can read it.
  GCAdapter::Shutdown();
  // Dolphin's volume once the game starts, then whenever it changes (Options > Configuration >
  // Audio, the volume hotkeys): the copied Dolphin.ini may not have the newest yet.
  connect(m_orca_process, &QProcess::started, this, [this] {
    SendOrcaVolume(true);
    SendOrcaMusic(true);
    SendOrcaVoices(true);
    SendOrcaShowPing(true);
  });
  connect(&Settings::Instance(), &Settings::ConfigChanged, m_orca_process, [this] {
    SendOrcaVolume(false);
    SendOrcaMusic(false);
    SendOrcaVoices(false);
  });
  m_orca_process->start(engine, arguments);
  // The host already got the Start message (OnStart).
  if (launch.joining)
  {
    DisplayMessage(tr("Starting. Will boot directly to character select screen; do not press any "
                      "buttons."),
                   "green");
  }
}

void NetPlayDialog::StopOrcaEngine()
{
  if (!m_orca_process)
    return;
  QProcess* process = m_orca_process;
  m_orca_process = nullptr;
  process->disconnect(this);
  if (process->state() != QProcess::NotRunning)
  {
    process->terminate();
    if (!process->waitForFinished(3000))
    {
      process->kill();
      process->waitForFinished(1000);
    }
  }
  process->deleteLater();
  m_orca_log.reset();
  GCAdapter::Init();
  m_assign_ports_button->setEnabled(true);
}
