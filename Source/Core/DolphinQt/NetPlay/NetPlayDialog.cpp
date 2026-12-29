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
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QSignalBlocker>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QSpinBox>
#include <QSplitter>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>

#ifdef HAS_LIBMGBA
#include <fmt/ranges.h>
#endif

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Core/Orca/Session/Online.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/TraversalClient.h"
#include "Core/NetPlayCommon.h"
#include "Core/NetPlayProto.h"
#include "Core/Orca/UX/Probe.h"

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

#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/Chat/ChatPanel.h"
#include "DolphinQt/Chat/ChatSettings.h"
#include "DolphinQt/Chat/EngineLines.h"
#include "DolphinQt/Chat/GameChatWindow.h"
#include "DolphinQt/Chat/SaveReplay.h"
#include "DolphinQt/Account/AccountHooks.h"     // [accounts W3]
#include "DolphinQt/Account/AccountSettings.h"  // [accounts W3]
#include "DolphinQt/NetPlay/ChunkedProgressDialog.h"
#include "InputCommon/GCAdapter.h"
#include "DolphinQt/NetPlay/ClickBlurLabel.h"
#include "DolphinQt/NetPlay/GameDigestDialog.h"
#include "DolphinQt/NetPlay/GameListDialog.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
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
  setWindowTitle(tr("With Friends"));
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
  m_watch_button = new QPushButton(tr("Spectate"));
  m_join_wait_timer = new QTimer(this);
  m_join_wait_timer->setInterval(50);
  m_rollback_box = new QSpinBox;
  m_rollback_box->setMinimum(1);
  m_rollback_box->setMaximum(10);
  m_rollback_box->setValue(7);
  m_rollback_box->setToolTip(
      tr("How many frames the game may guess ahead of the other players' inputs before it pauses "
         "to wait for them.\nLower: The game pauses during ping spikes to ensure "
         "synchronization.\nHigher: The game continues through ping spikes, with bigger "
         "corrections (characters may appear to \"teleport\")."));
  m_rollback_label = new QLabel(tr("Rollback Frames:"));
  m_rollback_label->setToolTip(m_rollback_box->toolTip());
  m_buffer_size_box = new QSpinBox;
  m_buffer_size_box->setMinimum(1);
  m_buffer_size_box->setMaximum(12);
  m_buffer_size_box->setToolTip(
      tr("The lowest input delay that anyone in the room plays at. Set by the host."));
  m_buffer_label = new QLabel(tr("Min Buffer Frames:"));
  m_buffer_label->setToolTip(m_buffer_size_box->toolTip());
  m_buffer_size_box->setHidden(true);
  m_buffer_label->setHidden(true);
  m_own_buffer_box = new QSpinBox;
  m_own_buffer_box->setMinimum(1);
  m_own_buffer_box->setMaximum(12);
  m_own_buffer_box->setToolTip(
      tr("Your own input delay. A higher buffer means fewer rollbacks, but more delay."));
  m_own_buffer_label = new QLabel(tr("My Buffer Frames:"));
  m_own_buffer_label->setToolTip(m_own_buffer_box->toolTip());
  m_overrides_button = new QPushButton(tr("Overrides"));
  m_overrides_dialog = new QDialog(this);
  m_overrides_dialog->setWindowTitle(tr("Overrides"));
  m_overrides_check = new QCheckBox(tr("Override automatic settings"));
  m_overrides_check->setToolTip(
      tr("Off: Rollback Frames starts at 7, and each player's buffer is calculated from their ping "
         "when the game starts.\nOn: The numbers below are used.\nRollback Frames is set by the "
         "host."));
  m_auto_mode_label = new QLabel(tr("Auto Buffer Frames:"));
  m_auto_mode_box = new QComboBox;
  m_auto_mode_box->addItem(tr("High"));
  m_auto_mode_box->addItem(tr("Average"));
  m_auto_mode_box->addItem(tr("Low"));
  m_auto_mode_box->setCurrentIndex(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_AUTO_MODE), 0, 2));
  m_auto_mode_box->setToolTip(
      tr("Buffer frames by ping (round trip):\nHigh: <34ms, 2 / 34-73ms, 3 / 74-123ms, 4 / "
         "124-173ms, 5 / 174-233ms, 6. The fewest rollbacks; best for weaker PCs.\nAverage: "
         "<74ms, 2 / 74-123ms, 3 / 124-173ms, 4 / 174-233ms, 5.\nLow: <134ms, 2 / 134-166ms, "
         "3 / 167-200ms, 4 / 201-233ms, 5. The least delay and the most rollbacks; strong PC "
         "recommended.\n234ms+: Add 1 frame per 33ms."));
  m_auto_mode_label->setToolTip(m_auto_mode_box->toolTip());
  {
    auto* form = new QFormLayout;
    form->addRow(m_overrides_check);
    form->addRow(m_auto_mode_label, m_auto_mode_box);
    form->addRow(m_rollback_label, m_rollback_box);
    m_buffer_size_box->setParent(m_overrides_dialog);
    m_buffer_label->setParent(m_overrides_dialog);
    form->addRow(m_own_buffer_label, m_own_buffer_box);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(buttons, &QDialogButtonBox::rejected, m_overrides_dialog, &QDialog::reject);
    form->addRow(buttons);
    m_overrides_dialog->setLayout(form);
  }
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

  m_splitter->addWidget(m_chat_panel);
  m_splitter->addWidget(m_players_box);

  auto* options_widget = new QGridLayout;

  options_widget->addWidget(m_start_button, 0, 0, Qt::AlignVCenter);
  options_widget->addWidget(m_watch_button, 0, 0, Qt::AlignVCenter);
  options_widget->addWidget(m_overrides_button, 0, 1, Qt::AlignVCenter);
  options_widget->addWidget(m_save_button, 0, 2, Qt::AlignVCenter);
  options_widget->addWidget(m_link_button, 0, 3, Qt::AlignVCenter);
  options_widget->addWidget(m_quit_button, 0, 4, Qt::AlignVCenter | Qt::AlignRight);
  options_widget->setColumnStretch(4, 1000);

  m_main_layout->addLayout(options_widget, 2, 0, 1, -1, Qt::AlignRight);
  m_main_layout->setRowStretch(1, 1000);

  setLayout(m_main_layout);
}

void NetPlayDialog::CreateChatLayout()
{
  m_chat = new ChatModel(ChatModel::Mode::Friends, this);
  m_chat->SetSender([](quint32, const QString& text) {
    const auto client = Settings::Instance().GetNetPlayClient();
    if (!client)
      return false;
    client->SendChatMessage(text.toStdString());
    return true;
  });
  connect(m_chat, &ChatModel::TypingChanged, this, [this](bool typing) {
    if (m_orca_process && m_orca_process->state() == QProcess::Running)
      m_orca_process->write(typing ? "chat-typing 1\n" : "chat-typing 0\n");
  });
  // State lines of the chat's windows go into the engine's log.
  connect(m_chat, &ChatModel::Note, this, [this](const QString& text) {
    if (m_orca_lines)
      m_orca_lines->Note(text);
  });
  m_chat_panel = new ChatPanel(m_chat);
  m_games = new PlayedGames(m_chat, this);
  m_save_button = new SaveReplayButton;
  m_link_button = new SpectateLinkButton(m_games);
  connect(m_games, &PlayedGames::CurrentChanged, this,
          [this] { m_save_button->SetReplay(m_games->Current(), m_games->CurrentNumber()); });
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
  // [accounts W3] The friends who are online, in a window of their own: a double click adds that
  // friend to this room (to a room that has 4 players, as a spectator).
  if constexpr (AccountSettings::ROOM_HAS_INVITE_BUTTON)
  {
    auto* const invite_button = new QPushButton(tr("Invite friends..."));
    layout->addWidget(invite_button, 4, 0, 1, -1);
    connect(invite_button, &QPushButton::clicked, this,
            [this] { AccountHooks::Instance()->ShowInviteWindow(this); });
  }
  // [accounts W3] end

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
    const auto before = Settings::Instance().GetNetPlayServer()->GetPadMapping();
    m_pad_mapping->exec();

    // Only a change is written: a player may have joined or left while the window was open.
    if (m_pad_mapping->GetGCPadArray() != before)
      Settings::Instance().GetNetPlayServer()->SetPadMapping(m_pad_mapping->GetGCPadArray());
    Settings::Instance().GetNetPlayServer()->SetGBAConfig(m_pad_mapping->GetGBAArray(), true);
    Settings::Instance().GetNetPlayServer()->SetWiimoteMapping(m_pad_mapping->GetWiimoteArray());
  });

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

  connect(m_overrides_button, &QPushButton::clicked, this, [this] {
    m_overrides_dialog->show();
    m_overrides_dialog->raise();
    m_overrides_dialog->activateWindow();
  });

  connect(m_auto_mode_box, &QComboBox::currentIndexChanged, this, [this](int index) {
    Config::SetBase(Config::NETPLAY_SUBSPACE_AUTO_MODE, std::clamp(index, 0, 2));
    SendOrcaBuffer();
  });

  connect(m_overrides_check, &QCheckBox::toggled, this, [this](bool on) {
    Config::SetBase(Config::NETPLAY_SUBSPACE_OVERRIDES, on);
    ApplyOverrides();
  });

  connect(m_rollback_box, &QSpinBox::valueChanged, this, [this](int value) {
    const auto server = Settings::Instance().GetNetPlayServer();
    if (!server || !Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES))
      return;
    Config::SetBase(Config::NETPLAY_SUBSPACE_ROLLBACK, value);
    server->AdjustRollbackFrames(static_cast<unsigned int>(value), true);
  });

  connect(m_own_buffer_box, &QSpinBox::valueChanged, this, [this](int value) {
    if (!Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES) || value < 1)
      return;
    Config::SetBase(Config::NETPLAY_SUBSPACE_BUFFER, value);
    SendOrcaBuffer();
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
  connect(m_watch_button, &QPushButton::clicked, this, &NetPlayDialog::OnWatch);
  connect(m_join_wait_timer, &QTimer::timeout, this, &NetPlayDialog::UpdateJoinWait);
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

  QueueOnObject(this, [this, msg] {
    m_chat->AddOwn(QString::fromStdString(m_nickname), QString::fromStdString(msg));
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

static QString WatchNames()
{
  constexpr qsizetype MAX_NAME_POINTS = 24;
  const auto client = Settings::Instance().GetNetPlayClient();
  if (!client)
    return {};
  std::map<NetPlay::PlayerId, std::string> names;
  for (const NetPlay::Player& player : client->GetPlayersCopy())
    names[player.pid] = player.name;
  const NetPlay::PadMappingArray& pads = client->GetPadMapping();
  int host_port = -1;
  for (size_t port = 0; port < pads.size() && host_port < 0; ++port)
  {
    if (pads[port] == 1)
      host_port = static_cast<int>(port);
  }
  for (size_t port = 0; port < pads.size() && host_port < 0; ++port)
  {
    if (pads[port] == 0 || !names.contains(pads[port]))
      host_port = static_cast<int>(port);
  }
  std::set<NetPlay::PlayerId> placed;
  QStringList fields;
  for (size_t port = 0; port < pads.size(); ++port)
  {
    const NetPlay::PlayerId pid = static_cast<int>(port) == host_port ? 1 : pads[port];
    const auto name = names.find(pid);
    if (pid == 0 || name == names.end() || name->second.empty() || !placed.insert(pid).second)
      continue;
    QList<uint> points = QString::fromStdString(name->second).toUcs4();
    if (points.size() > MAX_NAME_POINTS)
      points.resize(MAX_NAME_POINTS);
    const QString shown =
        QString::fromUcs4(reinterpret_cast<const char32_t*>(points.constData()), points.size());
    fields << QString::number(port) << QString::fromLatin1(QUrl::toPercentEncoding(shown));
  }
  return fields.join(QLatin1Char(' '));
}

static int PlayersWithPorts()
{
  const auto client = Settings::Instance().GetNetPlayClient();
  if (!client)
    return 0;
  std::set<NetPlay::PlayerId> seated;
  for (const NetPlay::PlayerId pid : client->GetPadMapping())
  {
    if (pid != 0)
      seated.insert(pid);
  }
  return static_cast<int>(seated.size());
}

bool NetPlayDialog::LocalPlayerHasPort() const
{
  const auto client = Settings::Instance().GetNetPlayClient();
  if (!client)
    return false;
  const NetPlay::PadMappingArray& ports = client->GetPadMapping();
  return std::ranges::find(ports, client->GetLocalPlayerId()) != ports.end();
}

static void RefreshWatchButton(QPushButton* button, bool game_open)
{
  button->setEnabled(!game_open && !button->property("cooling").toBool());
}

void NetPlayDialog::OnWatch()
{
  const auto client = Settings::Instance().GetNetPlayClient();
  if (!client)
    return;
  constexpr int WATCH_BUTTON_COOLDOWN_MS = 3000;
  m_watch_button->setProperty("cooling", true);
  RefreshWatchButton(m_watch_button, m_orca_process != nullptr);
  QTimer::singleShot(WATCH_BUTTON_COOLDOWN_MS, this, [this] {
    m_watch_button->setProperty("cooling", false);
    RefreshWatchButton(m_watch_button, m_orca_process != nullptr);
  });
  if (!LocalPlayerHasPort())
  {
    client->RequestOrcaJoin();
    return;
  }
  if (m_orca_process)
  {
    DisplayMessage(tr("Close your game window first."), "red");
    return;
  }
  client->RequestOrcaWatch();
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
    // Before anyone's game starts: the host's own could not (StartOrcaEngine asks again).
    if (const QString refusal =
            m_orca_process ? QString() : OrcaEngine::Refusal(FolderUse::Kind::Match);
        !refusal.isEmpty())
    {
      DisplayMessage(refusal, "red");
      return;
    }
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
  m_own_buffer_box->setMinimum(1);

  m_room_box->clear();
  m_chat->Clear("a new lobby");
  m_seen_players.clear();
  m_chat->SetOwnName(QString::fromStdString(m_nickname));
  m_chat->SetOpen(true, QStringLiteral("a lobby"));
  m_chat_panel->Input()->clear();
  m_save_button->SetReplay(nullptr, 0);
  m_save_button->show();
  m_link_button->show();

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
  {
    const QSignalBlocker blocker(m_overrides_check);
    m_overrides_check->setChecked(Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES));
  }
  ApplyOverrides();
  m_start_button->setHidden(!is_hosting);
  m_watch_button->setHidden(is_hosting);
  m_kick_button->setHidden(!is_hosting);
  m_assign_ports_button->setHidden(!is_hosting);
  m_room_box->setHidden(!is_hosting);
  m_hostcode_label->setHidden(!is_hosting);
  m_hostcode_action_button->setHidden(!is_hosting);
  m_game_button->setEnabled(is_hosting);
  m_kick_button->setEnabled(false);

  SetOptionsEnabled(true);
  if (is_hosting && HostTournament() != 0)
    DisplayMessage(tr("%1. Start needs exactly 2 players.").arg(TournamentNotice()), "green");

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

  RememberPlayers();

  // Update Player List
  // Copies: the network thread erases a player who leaves while this runs (a crash once seen at
  // the last column's text, 2026-12-25).
  const std::vector<NetPlay::Player> players = client->GetPlayersCopy();

  if (static_cast<int>(players.size()) != m_player_count && m_player_count != 0)
    QApplication::alert(this);
  const bool joined = static_cast<int>(players.size()) > m_player_count && m_player_count != 0;
  if (joined)
    StartJoinWait();

  m_player_count = static_cast<int>(players.size());
  const bool has_port = LocalPlayerHasPort();
  m_watch_button->setText(has_port ? tr("Spectate") : tr("Join"));
  m_overrides_button->setEnabled(has_port);
  if (!has_port)
    m_overrides_dialog->hide();
  RefreshStartButton();
  if (joined && HostTournament() != 0)
    SendMessage(TournamentNotice().toStdString());
  ShowRollback(m_rollback_frames, m_rollback_chosen);
  AnnounceRollback();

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
    const NetPlay::Player* const p = &players[i];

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
  QueueOnObject(this, [this, color, msg] {
    m_chat->AddLocal(ChatKind::System, msg, {}, 0, QString::fromStdString(color));
  });
}

// A line that came from the other PCs. The client joins the name, the id and the text of a player's
// message ("name[2]: text"); its own notices have no such start.
void NetPlayDialog::ShowReceived(const QString& msg)
{
  RememberPlayers();
  if (const std::optional<Chat::Received> line = Chat::SplitReceived(msg, m_seen_players))
    m_chat->AddPlayer(line->peer, line->name, line->text);
  else
    m_chat->AddLocal(ChatKind::System, msg);
}

void NetPlayDialog::RememberPlayers()
{
  const auto client = Settings::Instance().GetNetPlayClient();
  if (!client)
    return;
  for (const NetPlay::Player& player : client->GetPlayersCopy())
    m_seen_players.emplace(player.pid, QString::fromStdString(player.name));
}

static const std::string TRAINING_SHARE_MARK = "#subspace-training# ";

void NetPlayDialog::ShareTrainingShapes()
{
}

void NetPlayDialog::AppendChat(const std::string& msg)
{
  if (const std::size_t mark_at = msg.find(TRAINING_SHARE_MARK); mark_at != std::string::npos)
  {
    const QStringList words =
        QString::fromStdString(msg.substr(mark_at + TRAINING_SHARE_MARK.size()))
            .trimmed()
            .split(QLatin1Char(' '));
    static const QStringList SHAPES{QStringLiteral("hitboxes"), QStringLiteral("hurtboxes"),
                                    QStringLiteral("ecb"), QStringLiteral("angles")};
    const bool known = words.size() == 2 && SHAPES.contains(words[0]) &&
                       (words[1] == QStringLiteral("0") || words[1] == QStringLiteral("1"));
    if (words.size() == 1 && words[0] == QStringLiteral("sync"))
      QueueOnObject(this, [this] { ShareTrainingShapes(); });
    if (known)
    {
      const QByteArray command = QStringLiteral("%1 %2\n").arg(words[0], words[1]).toUtf8();
      QueueOnObject(this, [this, command] {
        if (m_orca_process && m_orca_process->state() == QProcess::Running)
          m_orca_process->write(command);
      });
    }
    return;
  }
  QueueOnObject(this, [this, text = QString::fromStdString(msg)] {
    ShowReceived(text);
    // Never while somebody plays: it can take the focus from the game.
    if (!m_orca_process && Core::IsUninitialized(Core::System::GetInstance()))
      QApplication::alert(this);
  });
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

void NetPlayDialog::StartJoinWait()
{
  m_join_wait_clock.start();
  m_join_wait_timer->start();
  UpdateJoinWait();
}

void NetPlayDialog::UpdateJoinWait()
{
  constexpr qint64 JOIN_WAIT_MS = 1000;
  const qint64 left = JOIN_WAIT_MS - m_join_wait_clock.elapsed();
  if (left <= 0)
  {
    m_join_wait_timer->stop();
    RefreshStartButton();
    return;
  }
  m_start_button->setEnabled(false);
  m_start_button->setText(tr("Start (%1)").arg(QString::number((left + 99) / 100 / 10.0, 'f', 1)));
}

int NetPlayDialog::HostTournament() const
{
  const auto server = Settings::Instance().GetNetPlayServer();
  return server ? server->OrcaTournament() : 0;
}

bool NetPlayDialog::TournamentBlocksStart() const
{
  const auto server = Settings::Instance().GetNetPlayServer();
  if (!server || server->OrcaTournament() == 0)
    return false;
  std::set<NetPlay::PlayerId> with_ports{1};
  for (const NetPlay::PlayerId pid : server->GetPadMapping())
  {
    if (pid != 0)
      with_ports.insert(pid);
  }
  return with_ports.size() != 2;
}

void NetPlayDialog::RefreshStartButton()
{
  if (m_join_wait_timer->isActive())
    return;
  const bool blocked = TournamentBlocksStart();
  m_start_button->setText(blocked ? tr("Start (needs 2 players)") : tr("Start"));
  m_start_button->setEnabled(m_start_allowed && !blocked);
}

QString NetPlayDialog::TournamentNotice() const
{
  return tr("Tournament Mode: On (Best of %1)").arg(HostTournament());
}

void NetPlayDialog::SetOptionsEnabled(bool enabled)
{
  if (Settings::Instance().GetNetPlayServer())
  {
    m_start_allowed = enabled;
    RefreshStartButton();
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
  m_buffer_size = static_cast<int>(buffer);

  QueueOnObject(this, [this] {
    FitOwnBuffer();
    SendOrcaBuffer();
  });
}

int NetPlayDialog::AutoReduction() const
{
  return 2 + std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_AUTO_MODE), 0, 2);
}

int NetPlayDialog::AutoFloor() const
{
  return 1;
}

void NetPlayDialog::ApplyOverrides()
{
  const bool overrides = Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES);
  if (const auto server = Settings::Instance().GetNetPlayServer())
  {
    const int frames =
        overrides ? std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_ROLLBACK), 1, 10) : 7;
    ShowRollback(frames, overrides);
    server->AdjustRollbackFrames(static_cast<unsigned int>(frames), overrides);
    if (!m_host_input_authority)
    {
      const int min_buffer = 1;
      {
        const QSignalBlocker blocker(m_buffer_size_box);
        m_buffer_size_box->setValue(min_buffer);
      }
      server->AdjustPadBufferSize(static_cast<unsigned int>(min_buffer));
    }
  }
  UpdateOverrideWidgets();
  SendOrcaBuffer();
}

void NetPlayDialog::UpdateOverrideWidgets()
{
  const bool overrides = Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES);
  const bool hosting = IsHosting();
  m_rollback_box->setEnabled(hosting && overrides);
  m_rollback_label->setEnabled(hosting && overrides);
  m_buffer_size_box->setEnabled(hosting && overrides && !m_host_input_authority);
  m_buffer_label->setEnabled(hosting && overrides && !m_host_input_authority);
  m_own_buffer_box->setEnabled(overrides);
  m_own_buffer_label->setEnabled(overrides);
  m_auto_mode_box->setEnabled(!overrides);
  m_auto_mode_label->setEnabled(!overrides);
  FitOwnBuffer();
}

void NetPlayDialog::FitOwnBuffer()
{
  if (!Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES))
  {
    const QSignalBlocker blocker(m_own_buffer_box);
    m_own_buffer_box->setMinimum(0);
    m_own_buffer_box->setSpecialValueText(tr("Auto"));
    m_own_buffer_box->setValue(0);
    return;
  }
  const int floor = AutoFloor();
  const QSignalBlocker blocker(m_own_buffer_box);
  m_own_buffer_box->setSpecialValueText(QString());
  m_own_buffer_box->setMinimum(floor);
  m_own_buffer_box->setValue(
      std::max(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_BUFFER), 1, 12), floor));
}

void NetPlayDialog::OnRollbackFramesChanged(u32 frames, bool chosen)
{
  QueueOnObject(this, [this, frames, chosen] {
    m_rollback_frames = static_cast<int>(frames);
    m_rollback_chosen = chosen;
    ShowRollback(m_rollback_frames, chosen);
    AnnounceRollback();
    SendOrcaRollback();
  });
}

void NetPlayDialog::AnnounceRollback()
{
  const int shown = !m_rollback_chosen && PlayersWithPorts() > 2 ? 10 : m_rollback_frames;
  if (shown == m_rollback_announced && m_rollback_chosen == m_rollback_announced_chosen)
    return;
  m_rollback_announced = shown;
  m_rollback_announced_chosen = m_rollback_chosen;
  DisplayMessage(m_rollback_chosen ? tr("Rollback set to %1").arg(shown) :
                                     tr("Rollback calculated to %1").arg(shown),
                 "darkcyan");
}

void NetPlayDialog::ShowRollback(int frames, bool chosen)
{
  const QSignalBlocker blocker(m_rollback_box);
  m_rollback_box->setValue(!chosen && PlayersWithPorts() > 2 ? 10 : frames);
}

void NetPlayDialog::SendOrcaRollback()
{
  if (!m_orca_process || m_orca_process->state() != QProcess::Running ||
      (m_rollback_frames == m_orca_rollback_sent &&
       m_rollback_chosen == m_orca_rollback_chosen_sent))
  {
    return;
  }
  m_orca_rollback_sent = m_rollback_frames;
  m_orca_rollback_chosen_sent = m_rollback_chosen;
  m_orca_process->write(QStringLiteral("rollback %1%2\n")
                            .arg(m_rollback_frames)
                            .arg(m_rollback_chosen ? QStringLiteral(" chosen") : QString())
                            .toUtf8());
}

int NetPlayDialog::OwnBuffer() const
{
  return std::clamp(m_own_buffer_box->value(), 1, 12);
}

void NetPlayDialog::SendOrcaBuffer()
{
  const QString command = Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES) ?
                              QStringLiteral("delay %1").arg(OwnBuffer()) :
                              QStringLiteral("autodelay %1 %2").arg(AutoFloor()).arg(AutoReduction());
  if (!m_orca_process || m_orca_process->state() != QProcess::Running ||
      command == m_orca_buffer_sent || !LocalPlayerHasPort())
  {
    return;
  }
  m_orca_buffer_sent = command;
  m_orca_process->write((command + QStringLiteral("\n")).toUtf8());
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
  send("ping", std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_PING_DISPLAY), 0, 2),
       &m_orca_ping_sent);
  send("names", std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4),
       &m_orca_names_sent);
  send("cornersprite", Config::Get(Config::NETPLAY_SUBSPACE_CORNER_SPRITE) ? 1 : 0,
       &m_orca_corner_sprite_sent);
  send("cornerfps", Config::Get(Config::NETPLAY_SUBSPACE_CORNER_FPS) ? 1 : 0,
       &m_orca_corner_fps_sent);
  send("framems", Config::Get(Config::NETPLAY_SUBSPACE_FRAME_MS) ? 1 : 0, &m_orca_frame_ms_sent);
  send("cornerping", Config::Get(Config::NETPLAY_SUBSPACE_CORNER_PING) ? 1 : 0,
       &m_orca_corner_ping_sent);
  send("stallraise", Config::Get(Config::NETPLAY_SUBSPACE_STALL_RAISE) ? 1 : 0,
       &m_orca_stall_raise_sent);
  // The chat's option: the game's "player left" messages as chat lines.
  {
    const int leavechat = Config::Get(ChatSettings::NOTICES_IN_CHAT) ? 1 : 0;
    if (force || leavechat != m_orca_leavechat_sent)
      NOTICE_LOG_FMT(NETPLAY, "With Friends: leave messages in the chat: {} sent to the game",
                     leavechat);
    send("leavechat", leavechat, &m_orca_leavechat_sent);
  }
  const auto room_client = Settings::Instance().GetNetPlayClient();
  const auto share = [&](const char* shape, const Config::Info<bool>& setting, int* sent) {
    const int value = Config::Get(setting) ? 1 : 0;
    const bool changed = value != *sent;
    send(shape, value, sent);
    if (room_client && m_orca_training_owner && !force && changed)
    {
      room_client->SendChatMessage(TRAINING_SHARE_MARK + std::string(shape) +
                                   (value == 1 ? " 1" : " 0"));
    }
  };
  share("hitboxes", Config::NETPLAY_SUBSPACE_SHOW_HITBOXES, &m_orca_hitboxes_sent);
  share("hurtboxes", Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES, &m_orca_hurtboxes_sent);
  share("ecb", Config::NETPLAY_SUBSPACE_SHOW_ECB, &m_orca_ecb_sent);
  share("angles", Config::NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES, &m_orca_angles_sent);
  send("hitboxopacity", std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HITBOX_OPACITY), 0, 100),
       &m_orca_hitbox_opacity_sent);
  send("hurtboxopacity",
       std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HURTBOX_OPACITY), 0, 100),
       &m_orca_hurtbox_opacity_sent);
  send("ecbopacity", std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_ECB_OPACITY), 0, 100),
       &m_orca_ecb_opacity_sent);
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

void NetPlayDialog::OrcaDelay(u32, s32)
{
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
      m_buffer_size_box->setHidden(true);
      m_buffer_label->setHidden(true);
    }
    else
    {
      m_buffer_size_box->setEnabled(true);
      m_buffer_label->setEnabled(true);
      m_buffer_size_box->setHidden(true);
      m_buffer_label->setHidden(true);
    }

    m_buffer_label->setText(enabled ? tr("Max Buffer:") : tr("Min Buffer Frames:"));
    if (enabled)
    {
      const QSignalBlocker blocker(m_buffer_size_box);
      m_buffer_size_box->setValue(Config::Get(Config::NETPLAY_CLIENT_BUFFER_SIZE));
    }
    UpdateOverrideWidgets();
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
  {
    const QSignalBlocker blocker(m_own_buffer_box);
    m_own_buffer_box->setValue(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_BUFFER), 1, 12));
  }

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
  else if (Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES))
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


void NetPlayDialog::StartOrcaEngine(const NetPlay::OrcaLaunch& launch)
{
  // A host's game that can't start leaves its room open with nobody in it: each return below closes
  // it, or the next Start would find that room ("All ports already assigned.").
  const bool hosting = !launch.joining && !launch.watching;
  NetPlay::SyncIdentifierComparison found;
  const auto game = FindGameFile(m_current_game_identifier, &found);
  if (!game && found == NetPlay::SyncIdentifierComparison::DifferentRevision &&
      m_current_game_identifier.game_id == "RSBE01")
  {
    // Rev 1 and Rev 2 meet (FindGameFile), so one side of this is Rev 0.
    if (hosting)
      CloseHostsRoom();
    DisplayMessage(tr("Rev 0 not supported."), "red");
    return;
  }
  if (!game)
  {
    if (hosting)
      CloseHostsRoom();
    DisplayMessage(tr("You don't have the selected game, so your game can't start."),
                   "red");
    return;
  }
  const QString engine = OrcaEngine::Find();
  if (engine.isEmpty())
  {
    if (hosting)
      CloseHostsRoom();
    DisplayMessage(tr("Start failed: the match engine (SubspaceNoGUI) is missing."), "red");
    return;
  }

  // This room's own last game makes way for the new one. No other game does.
  StopOrcaEngine();
  OrcaEngine::GameStart start(launch.watching ? FolderUse::Kind::Watch : FolderUse::Kind::Match);
  if (!start.Refusal().isEmpty())
  {
    // The host's game never came, so nobody is in the room it was to run and nobody else's game was
    // started: without this, the next Start would find that room ("All ports already assigned.").
    if (const auto server = Settings::Instance().GetNetPlayServer();
        server && !launch.joining && !launch.watching)
    {
      NOTICE_LOG_FMT(NETPLAY, "With Friends: the host's start is refused: its room is closed");
      server->StopOrcaRoom();
    }
    DisplayMessage(start.Refusal(), "red");
    return;
  }
  QString folder_error;
  const QString rollback_user = start.PrepareUserFolder(game->GetGameID(), &folder_error);
  if (rollback_user.isEmpty())
  {
    if (hosting)
      CloseHostsRoom();
    DisplayMessage(tr("Game can't start; %1.").arg(folder_error), "red");
    return;
  }

  m_orca_process = new QProcess(this);
  RefreshWatchButton(m_watch_button, true);

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  // Never inherit YouGame's or a test's variables from the shell Dolphin started in.
  for (const char* name : {"YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_TOKEN", "YOUGAME_GAME",
                           "ORCA_TEST_DEV_GAME", "ORCA_TEST_PLAYER", "ORCA_TEST_ROOM",
                           "ORCA_FRIENDS_HOST", "ORCA_QUEUED_MATCH", "ORCA_REPLAY_PLAY"})
  {
    env.remove(QString::fromLatin1(name));
  }
  if (Orca::UX::ReleaseBuild())
  {
    for (const QString& key : env.keys())
    {
      if (key.startsWith(QStringLiteral("ORCA_TEST_"), Qt::CaseInsensitive) ||
          key.compare(QStringLiteral("ORCA_INPUT"), Qt::CaseInsensitive) == 0 ||
          key.compare(QStringLiteral("ORCA_FIGHT_SNAP"), Qt::CaseInsensitive) == 0 ||
          key.compare(QStringLiteral("ORCA_LATE_INPUT"), Qt::CaseInsensitive) == 0)
      {
        env.remove(key);
      }
    }
  }
  env.insert(QStringLiteral("ORCA_SESSION"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_LOCAL_ROOM"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SITE"), QString::fromStdString(launch.site));
  env.insert(QStringLiteral("ORCA_ROOM"), QString::fromStdString(launch.room));
  env.insert(QStringLiteral("ORCA_JOIN"), launch.joining ? QStringLiteral("1") : QStringLiteral("0"));
  if (!launch.joining && !launch.watching)
    env.insert(QStringLiteral("ORCA_FRIENDS_HOST"), QStringLiteral("1"));
  env.remove(QStringLiteral("ORCA_REPLAY_SOURCE"));
  env.remove(QStringLiteral("ORCA_REPLAY_ROOMS_ORIGIN"));
  env.remove(QStringLiteral("ORCA_WATCH_NAMES"));
  if (launch.watching)
  {
    QString watch_url = QString::fromStdString(launch.site);
    watch_url.replace(QStringLiteral("http://"), QStringLiteral("ws://"));
    watch_url += QStringLiteral("/room/%1?ticket=%2")
                     .arg(QString::fromStdString(launch.room),
                          QString::fromStdString(launch.ticket));
    env.insert(QStringLiteral("ORCA_REPLAY_SOURCE"), watch_url);
    env.insert(QStringLiteral("ORCA_REPLAY_ROOMS_ORIGIN"), QString::fromStdString(launch.site));
    env.insert(QStringLiteral("ORCA_WATCH_NAMES"), WatchNames());
  }
  env.insert(QStringLiteral("ORCA_NAME"), QString::fromStdString(launch.name).left(32));
  // The host's GameCube port: every game in the room maps seats to ports with it.
  env.insert(QStringLiteral("ORCA_HOST_PORT"), QString::number(launch.host_port));
  // Buffer changes reach the running game on stdin (SendOrcaBuffer).
  env.insert(QStringLiteral("ORCA_SUBSPACE_COMMANDS"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SUBSPACE_HUD_NAMES"),
             QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4)));
  env.insert(QStringLiteral("ORCA_MUSIC"), Config::Get(Config::MAIN_DISABLE_MUSIC) ?
                                                QStringLiteral("off") :
                                                QStringLiteral("on"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES"), Config::Get(Config::MAIN_JP_VOICES) ?
                                                        QStringLiteral("on") :
                                                        QStringLiteral("off"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES_FILE"),
             QString::fromStdString(File::GetUserPath(D_USER_IDX) + "jp-voices.brsar"));
  if (Config::Get(Config::NETPLAY_SUBSPACE_OVERRIDES))
  {
    m_orca_buffer_sent = QStringLiteral("delay %1").arg(OwnBuffer());
    env.insert(QStringLiteral("ORCA_INPUT_DELAY"), QString::number(OwnBuffer()));
  }
  else
  {
    m_orca_buffer_sent = QStringLiteral("autodelay %1 %2").arg(AutoFloor()).arg(AutoReduction());
    env.insert(QStringLiteral("ORCA_AUTO_DELAY_REDUCTION"), QString::number(AutoReduction()));
    env.insert(QStringLiteral("ORCA_INPUT_DELAY"), QStringLiteral("auto"));
    env.insert(QStringLiteral("ORCA_AUTO_DELAY_MIN"), QString::number(AutoFloor()));
  }
  env.remove(QStringLiteral("ORCA_START_PING"));
  if (launch.start_ping > 0)
    env.insert(QStringLiteral("ORCA_START_PING"), QString::number(launch.start_ping));
  env.remove(QStringLiteral("ORCA_TOURNAMENT"));
  if (launch.tournament != 0)
    env.insert(QStringLiteral("ORCA_TOURNAMENT"), QString::number(launch.tournament));
  m_orca_rollback_sent = m_rollback_frames;
  m_orca_rollback_chosen_sent = m_rollback_chosen;
  env.insert(QStringLiteral("ORCA_ROLLBACK_FRAMES"), QString::number(m_orca_rollback_sent));
  env.insert(QStringLiteral("ORCA_ROLLBACK_CHOSEN"),
             m_rollback_chosen ? QStringLiteral("1") : QStringLiteral("0"));
  env.insert(QStringLiteral("ORCA_REPLAY_KIND"), QStringLiteral("friends"));

  // The engine's output goes to Logs/orca-engine.log, and its "orca error <code> <sentence>" line,
  // if any, becomes the lobby's message when the game closes.
  m_orca_log_name = launch.watching ? OrcaEngine::PLAYBACK_LOG : OrcaEngine::GAME_LOG;
  m_orca_site = QString::fromStdString(launch.site);
  m_orca_replay_site.clear();
  m_orca_site_said = false;
  m_orca_lines = std::make_unique<EngineLines>(
      OrcaEngine::NextLogPath(m_orca_log_name), [this](const QString& line) { OrcaLine(line); },
      [this](const QString& name, const QJsonObject& message) { OrcaMessage(name, message); });
  m_orca_lines->SetVariables(&env);
  m_orca_process->setProcessEnvironment(env);
  m_games->Start();
  // A game that is only watched is not uploaded from here.
  m_save_button->setVisible(!launch.watching);
  m_link_button->setVisible(!launch.watching);
  m_chat->SetGameRunning(true);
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
    m_orca_lines->Feed(process->readAllStandardOutput());
  });
  connect(process, &QProcess::finished, this, [this, process, hosting](int code, QProcess::ExitStatus) {
    if (process != m_orca_process)
      return;
    if (hosting)
      CloseHostsRoom();
    ReadLastOutput(process);
    // These read on their own, with no "Your game closed" prefix.
    if (m_orca_error == QStringLiteral("Rev 0 not supported.") ||
        m_orca_error == QStringLiteral("Host closed game window.") ||
        m_orca_error.startsWith(QStringLiteral("The host's game has been open for over an hour")) ||
        m_orca_error == QStringLiteral("Game window closed. Host is running a different Subspace version."))
      DisplayMessage(m_orca_error, "red");
    else if (!m_orca_error.isEmpty() && !m_orca_error_passed)
      DisplayMessage(tr("Your game closed: %1").arg(m_orca_error), "red");
    else if (!m_orca_error.isEmpty())
      DisplayMessage(tr("Game window closed."), "");
    else if (code != 0)
      DisplayMessage(tr("Your game closed (exit code %1). Details: User\\Logs\\%2.log in your "
                        "Subspace folder.")
                         .arg(code)
                         .arg(m_orca_log_name),
                     "red");
    else
      DisplayMessage(tr("Game window closed."), "");
    m_orca_process->deleteLater();
    m_orca_process = nullptr;
    AccountHooks::Instance()->SetPlaying(false);  // [accounts W3]
    RefreshWatchButton(m_watch_button, false);
    GCAdapter::Init();  // the game gave the adapter back
    m_assign_ports_button->setEnabled(true);
  });
  connect(process, &QProcess::errorOccurred, this,
          [this, process, hosting](QProcess::ProcessError error) {
    if (process != m_orca_process || error != QProcess::FailedToStart)
      return;
    if (hosting)
      CloseHostsRoom();
    ReadLastOutput(process);
    DisplayMessage(tr("Start failed: the match engine (SubspaceNoGUI) did not start."), "red");
    AccountHooks::Instance()->SetPlaying(false);  // [accounts W3]
    RefreshWatchButton(m_watch_button, false);
  });

  // Ports only change while the game window is closed (the host's button; hidden for others).
  m_assign_ports_button->setEnabled(false);
  // Only one program can hold a GameCube adapter: let go of it so the game can read it.
  GCAdapter::Shutdown();
  // Dolphin's volume once the game starts, then whenever it changes (Options > Configuration >
  // Audio, the volume hotkeys): the copied Dolphin.ini may not have the newest yet.
  connect(m_orca_process, &QProcess::started, this, [this] {
    m_orca_training_owner = false;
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
  // [accounts W3] Friends see "in a match". Said before the start (review F2): a start that
  // fails at once says "ended" from within start(), and that must be the last word.
  AccountHooks::Instance()->SetPlaying(true);
  m_orca_process->start(engine, arguments);
  start.Started(process->processId());
  if (launch.watching)
  {
    DisplayMessage(tr("Starting to watch. Your game replays the match so far first, with no "
                      "picture; a long session takes a while."),
                   "green");
  }
  // The host already got the Start message (OnStart).
  if (launch.joining)
  {
    DisplayMessage(tr("Starting. Will boot directly to character select screen; do not press any "
                      "buttons."),
                   "green");
  }
}

void NetPlayDialog::OrcaLine(const QString& line)
{
  if (line.startsWith(QStringLiteral("orca training-owner ")))
  {
    m_orca_training_owner = line.endsWith(QLatin1Char('1'));
    ShareTrainingShapes();
    return;
  }
  if (line.startsWith(QStringLiteral("orca training-pad ")))
  {
    const QStringList words = line.split(QLatin1Char(' '));
    const int value = words.size() == 4 ? words[3].toInt() : -1;
    int* const sent = words.size() != 4                       ? nullptr :
                      words[2] == QStringLiteral("hitboxes")  ? &m_orca_hitboxes_sent :
                      words[2] == QStringLiteral("hurtboxes") ? &m_orca_hurtboxes_sent :
                      words[2] == QStringLiteral("ecb")       ? &m_orca_ecb_sent :
                      words[2] == QStringLiteral("angles")    ? &m_orca_angles_sent :
                                                                nullptr;
    if (sent && (value == 0 || value == 1))
    {
      *sent = value;
      Orca::Online::SaveTrainingLine(
          QStringLiteral("orca training %1 %2").arg(words[2]).arg(value).toStdString());
    }
    return;
  }
  if (Orca::Online::SaveTrainingLine(line.toStdString()))
  {
    const QString shared = line.mid(QStringLiteral("orca training ").size());
    const auto client = Settings::Instance().GetNetPlayClient();
    if (client && m_orca_training_owner)
      client->SendChatMessage(TRAINING_SHARE_MARK + shared.toStdString());
    return;
  }
  // "orca error <code> <sentence>"
  if (line.startsWith(QStringLiteral("orca error ")))
  {
    const qsizetype sentence = line.indexOf(QLatin1Char(' '), 11);
    m_orca_error = sentence > 0 ? line.mid(sentence + 1) : line.mid(11);
    m_orca_error_passed = false;
  }
  else if (line == QStringLiteral("orca hour-limit"))
  {
    if (IsHosting())
    {
      DisplayMessage(tr("Your game has been open for over an hour. Spectators and new players "
                        "can no longer join until you close the game window and restart."),
                     "red");
    }
  }
  // A non-fatal error (an assert the game survives) is followed by more of the game's states.
  else if (!m_orca_error.isEmpty() && line.startsWith(QStringLiteral("orca state ")) &&
           line != QStringLiteral("orca state ended"))
  {
    m_orca_error_passed = true;
  }
}

void NetPlayDialog::OrcaMessage(const QString& name, const QJsonObject& message)
{
  // The chat of this window has its own way; the engine's room chat is not used here.
  if (name == QStringLiteral("window"))
  {
    if (!m_orca_process)
      return;
    if (!m_game_chat)
      m_game_chat = std::make_unique<GameChatWindow>(m_chat);
    m_game_chat->SetGame(static_cast<quint64>(message.value(QStringLiteral("hwnd")).toInteger()),
                         message.value(QStringLiteral("pid")).toInteger(),
                         m_orca_process->processId());
  }
  else if (name == QStringLiteral("chat-key"))
  {
    if (m_game_chat)
      m_game_chat->ChatKey(message.value(QStringLiteral("granted")).toBool());
  }
  else if (name == QStringLiteral("replay"))
  {
    // The game knows only this launcher's own address; its replays are passed on to the match server.
    if (const auto client = Settings::Instance().GetNetPlayClient())
    {
      if (const std::string site = client->OrcaReplaySite(); !site.empty())
        m_orca_replay_site = QString::fromStdString(site);
    }
    QJsonObject shown = message;
    const QString site_key = QStringLiteral("site");
    if (!m_orca_site.isEmpty() && message.value(site_key).toString() == m_orca_site)
    {
      const bool known = !m_orca_replay_site.isEmpty();
      if (known)
        shown[site_key] = m_orca_replay_site;
      if (!std::exchange(m_orca_site_said, true))
      {
        NOTICE_LOG_FMT(NETPLAY, "With Friends: this launch's replays {}",
                       known ? "are at the match server" :
                               "stay on this PC: no upload ticket from the host");
      }
    }
    m_games->Message(shown);
  }
  else if (name == QStringLiteral("save-key"))
  {
    m_games->SaveKey(message);
  }
  else if (name == QStringLiteral("notice"))
  {
    // A leave message of the game, sent while "player left messages in the chat only" is on.
    const QString line = Chat::CleanText(message.value(QStringLiteral("text")).toString(), 1000);
    // This lobby says "... has left" itself: the game's bare "... left." would be a second line.
    RememberPlayers();
    bool said = false;
    for (const auto& seen : m_seen_players)
    {
      said = said || line == QStringLiteral("%1 left.").arg(seen.second) ||
             line == QStringLiteral("%1 left.").arg(Chat::CleanName(seen.second));
    }
    NOTICE_LOG_FMT(NETPLAY, "With Friends: leave message from the game, {} characters: {}",
                   line.size(),
                   line.isEmpty() ? "empty, not shown" :
                   said           ? "not shown, the lobby says who left" :
                                    "added to the chat");
    if (!line.isEmpty() && !said)
      m_chat->AddLocal(ChatKind::System, line);
  }
}

// What the ended engine still said, and what that means for its games.
void NetPlayDialog::ReadLastOutput(QProcess* process)
{
  if (!m_orca_lines)
    return;
  m_orca_lines->Drain(process);
  // Before the reset: the chat window's last state lines go into the engine's log (ChatModel::Note).
  if (m_game_chat)
    m_game_chat->GameGone("the game ended");
  m_orca_lines.reset();
  m_games->EngineEnded();
  m_chat->SetGameRunning(false);
}

// The host's game is gone, so its room is over. A game closed while it still loads never joined the
// room and can't end it itself: every later Start would then say "All ports already assigned."
void NetPlayDialog::CloseHostsRoom()
{
  const auto server = Settings::Instance().GetNetPlayServer();
  if (!server || !server->OrcaRoomRunning())
    return;
  NOTICE_LOG_FMT(NETPLAY, "With Friends: the host's game ended before its room did: room closed");
  server->StopOrcaRoom();
}

void NetPlayDialog::StopOrcaEngine()
{
  if (!m_orca_process)
    return;
  QProcess* process = m_orca_process;
  m_orca_process = nullptr;
  AccountHooks::Instance()->SetPlaying(false);  // [accounts W3]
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
  ReadLastOutput(process);
  process->deleteLater();
  RefreshWatchButton(m_watch_button, false);
  GCAdapter::Init();
  m_assign_ports_button->setEnabled(true);
}
