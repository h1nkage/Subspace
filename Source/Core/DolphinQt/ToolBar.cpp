// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ToolBar.h"

#include <algorithm>
#include <atomic>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <QAction>
#include <QDesktopServices>
#include <QIcon>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QPixmap>
#include <QTimer>  // [accounts W3]
#include <QUrl>

#include "Common/FileUtil.h"
#include "Core/Core.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Pf.h"
#include "Core/System.h"
#include "DolphinQt/Account/AccountHooks.h"  // [accounts W3]
#include "DolphinQt/Account/GameProgram.h"
#include "DolphinQt/Host.h"
#include "DolphinQt/NetPlay/LadderDialog.h"
#include "DolphinQt/ReplayLaunch.h"
#include "DolphinQt/Resources.h"
#include "DolphinQt/Settings.h"

static QSize ICON_SIZE(32, 32);

// The themes have no ladder: one in the shades of another of their pictures.
static QIcon LadderIcon(const QIcon& like)
{
  const QImage shades = like.pixmap(QSize(32, 32), 4.0).toImage();
  const auto shade = [&shades](int from, int to, int step) {
    for (int y = from; y != to; y += step)
    {
      for (int x = 0; x < shades.width(); ++x)
      {
        if (qAlpha(shades.pixel(x, y)) > 200)
          return QColor(shades.pixel(x, y));
      }
    }
    return QColor(90, 90, 90);
  };
  constexpr int SIDE = 128;
  QLinearGradient colors(0, 0, 0, SIDE);
  colors.setColorAt(0, shade(0, shades.height(), 1));
  colors.setColorAt(1, shade(shades.height() - 1, -1, -1));
  QPixmap pixmap(SIDE, SIDE);
  pixmap.fill(Qt::transparent);
  QPainter painter(&pixmap);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setPen(Qt::NoPen);
  painter.setBrush(colors);
  for (const int x : {28, 86})
    painter.drawRect(x, 6, 14, 116);
  for (int y = 18; y < 116; y += 21)
    painter.drawRect(42, y, 44, 10);
  painter.end();
  pixmap.setDevicePixelRatio(4);
  return QIcon(pixmap);
}

// The folders and the readme stand at once. What needs the disc (a folder for each character and
// stage, the previews) is made on a thread of its own; without a disc, at a later press.
static void OpenTextures()
{
  const std::string game = File::GetExeDirectory() + "/Textures/RSBE01";
  const std::string load = game + "/Load";
  for (const std::string& folder :
       {load + "/fighter", load + "/stage", load + "/dol", game + "/Dump"})
  {
    File::CreateDirs(folder);
  }
  if (const std::string readme = game + "/readme.txt"; !File::Exists(readme))
    File::WriteStringToFile(readme, Orca::Pf::MainReadme());
  QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(game)));

  static std::atomic<bool> s_busy = false;
  if (s_busy.exchange(true))
    return;
  const bool playing = AccountHooks::Instance()->GameRunning();
  std::thread([load, playing] {
    // The names and pictures are on every version of the disc.
    if (const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc(0))
    {
      // No previews beside a game: they read hundreds of MB.
      Orca::Pf::WriteTextureFolders(*disc, load,
                                    [playing] { return !playing && !GameProgramRuns(); });
    }
    s_busy = false;
  }).detach();
}

ToolBar::ToolBar(QWidget* parent) : QToolBar(parent)
{
  setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
  setMovable(!Settings::Instance().AreWidgetsLocked());
  setFloatable(false);
  setIconSize(ICON_SIZE);

  setWindowTitle(tr("Toolbar"));
  setObjectName(QStringLiteral("toolbar"));

  MakeActions();
  connect(&Settings::Instance(), &Settings::ThemeChanged, this, &ToolBar::UpdateIcons);
  UpdateIcons();

  connect(&Settings::Instance(), &Settings::EmulationStateChanged, this,
          [this](Core::State state) { OnEmulationStateChanged(state); });

  connect(Host::GetInstance(), &Host::UpdateDisasmDialog, this,
          [this] { OnEmulationStateChanged(Core::GetState(Core::System::GetInstance())); });

  connect(&Settings::Instance(), &Settings::DebugModeToggled, this, &ToolBar::OnDebugModeToggled);

  // The main window decides when this row shows (MainWindow::UpdateButtons).
  toggleViewAction()->setVisible(false);

  connect(&Settings::Instance(), &Settings::WidgetLockChanged, this,
          [this](bool locked) { setMovable(!locked); });

  OnEmulationStateChanged(Core::GetState(Core::System::GetInstance()));
  OnDebugModeToggled(Settings::Instance().IsDebugModeEnabled());
}

void ToolBar::OnEmulationStateChanged(Core::State state)
{
  bool running = state != Core::State::Uninitialized;
  m_stop_action->setEnabled(running);

  bool playing = running && state != Core::State::Paused;
  UpdatePausePlayButtonState(playing);

  const bool paused = Core::GetState(Core::System::GetInstance()) == Core::State::Paused;
  m_step_action->setEnabled(paused);
  m_step_over_action->setEnabled(paused);
  m_step_out_action->setEnabled(paused);
  m_skip_action->setEnabled(paused);
  m_set_pc_action->setEnabled(paused);
}

void ToolBar::closeEvent(QCloseEvent*)
{
  Settings::Instance().SetToolBarVisible(false);
}

void ToolBar::OnDebugModeToggled(bool enabled)
{
  m_step_action->setVisible(enabled);
  m_step_over_action->setVisible(enabled);
  m_step_out_action->setVisible(enabled);
  m_skip_action->setVisible(enabled);
  m_show_pc_action->setVisible(enabled);
  m_set_pc_action->setVisible(enabled);

  const bool paused = Core::GetState(Core::System::GetInstance()) == Core::State::Paused;
  m_step_action->setEnabled(paused);
  m_step_over_action->setEnabled(paused);
  m_step_out_action->setEnabled(paused);
  m_skip_action->setEnabled(paused);
  m_set_pc_action->setEnabled(paused);
}

void ToolBar::MakeActions()
{
  // i18n: Here, "Step" is a verb. This feature is used for
  // going through code step by step.
  m_step_action = addAction(tr("Step"), this, &ToolBar::StepPressed);
  // i18n: Here, "Step" is a verb. This feature is used for
  // going through code step by step.
  m_step_over_action = addAction(tr("Step Over"), this, &ToolBar::StepOverPressed);
  // i18n: Here, "Step" is a verb. This feature is used for
  // going through code step by step.
  m_step_out_action = addAction(tr("Step Out"), this, &ToolBar::StepOutPressed);
  m_skip_action = addAction(tr("Skip"), this, &ToolBar::SkipPressed);
  // i18n: Here, PC is an acronym for program counter, not personal computer.
  m_show_pc_action = addAction(tr("Show PC"), this, &ToolBar::ShowPCPressed);
  // i18n: Here, PC is an acronym for program counter, not personal computer.
  m_set_pc_action = addAction(tr("Set PC"), this, &ToolBar::SetPCPressed);

  m_open_action = addAction(tr("Play Offline"), this, &ToolBar::OpenPressed);
  m_replays_action = addAction(tr("Replays"), this, &ToolBar::ReplaysPressed);
  m_textures_action = addAction(tr("Textures"), [] { OpenTextures(); });

  addSeparator();

  m_pause_play_action = addAction(tr("Play"), this, &ToolBar::PlayPressed);

  m_stop_action = addAction(tr("Stop"), this, &ToolBar::StopPressed);

  addSeparator();

  m_config_action = addAction(tr("Settings"), this, &ToolBar::SettingsPressed);
  m_graphics_action = addAction(tr("Graphics"), this, &ToolBar::GraphicsPressed);
  m_controllers_action = addAction(tr("Controllers"), this, &ToolBar::ControllersPressed);
  m_netplay_action = addAction(tr("With Friends"), this, &ToolBar::NetPlayPressed);
  m_match_action = addAction(tr("With Anyone"), this, &ToolBar::FindMatchPressed);
  m_ladder_action = addAction(tr("Ladder"), [this] {
    QWidget* const owner = window();
    auto* dialog = owner->findChild<LadderDialog*>(QString(), Qt::FindDirectChildrenOnly);
    if (!dialog)
      dialog = new LadderDialog(owner);
    if (dialog->isVisible())
      dialog->Refresh();
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
  });
  m_watch_action = addAction(tr("Spectate"), this, &ToolBar::WatchPressed);
  // Only on the home screen.
  m_friends_list_action = new QAction(tr("Friends List"), this);
  // [accounts W3] The friends list, and the home screen's panel with the name and Sign in: the
  // panel is placed once the main window stands (this tool bar is made before the home screen).
  connect(m_friends_list_action, &QAction::triggered, this,
          [this] { AccountHooks::Instance()->ShowFriendsList(window()); });
  QTimer::singleShot(0, this, [this] { AccountHooks::Instance()->PlaceBadge(window()); });
  // [accounts W3] end
  m_pause_play_action->setVisible(false);
  m_stop_action->setVisible(false);
  m_graphics_action->setVisible(false);

  // Ensure every button has about the same width
  std::vector<QWidget*> items;
  for (const auto& action :
       {m_open_action, m_replays_action, m_textures_action, m_netplay_action, m_match_action, m_ladder_action, m_watch_action, m_pause_play_action, m_stop_action,
        m_config_action, m_graphics_action, m_controllers_action,
        m_step_action, m_step_over_action, m_step_out_action, m_skip_action, m_show_pc_action,
        m_set_pc_action})
  {
    items.emplace_back(widgetForAction(action));
  }

  std::vector<int> widths;
  std::ranges::transform(items, std::back_inserter(widths),
                         [](QWidget* item) { return item->sizeHint().width(); });

  const int min_width = *std::ranges::max_element(widths) * 0.85;
  for (QWidget* widget : items)
    widget->setMinimumWidth(min_width);
}

void ToolBar::SetDisc(bool found)
{
  for (QAction* const action :
       {m_open_action, m_netplay_action, m_match_action, m_watch_action, m_replays_action})
  {
    action->setEnabled(found);
  }
}

QList<QAction*> ToolBar::GridActions() const
{
  return {m_open_action,    m_netplay_action,     m_friends_list_action, m_match_action,
          m_watch_action,   m_ladder_action,      m_replays_action,      m_controllers_action,
          m_textures_action, m_config_action};
}

void ToolBar::UpdatePausePlayButtonState(const bool playing_state)
{
  if (playing_state)
  {
    disconnect(m_pause_play_action, nullptr, nullptr, nullptr);
    m_pause_play_action->setText(tr("Pause"));
    m_pause_play_action->setIcon(Resources::GetThemeIcon("pause"));
    connect(m_pause_play_action, &QAction::triggered, this, &ToolBar::PausePressed);
  }
  else
  {
    disconnect(m_pause_play_action, nullptr, nullptr, nullptr);
    m_pause_play_action->setText(tr("Play"));
    m_pause_play_action->setIcon(Resources::GetThemeIcon("play"));
    connect(m_pause_play_action, &QAction::triggered, this, &ToolBar::PlayPressed);
  }
}

void ToolBar::UpdateIcons()
{
  m_step_action->setIcon(Resources::GetThemeIcon("debugger_step_in"));
  m_step_over_action->setIcon(Resources::GetThemeIcon("debugger_step_over"));
  m_step_out_action->setIcon(Resources::GetThemeIcon("debugger_step_out"));
  m_skip_action->setIcon(Resources::GetThemeIcon("debugger_skip"));
  m_show_pc_action->setIcon(Resources::GetThemeIcon("debugger_show_pc"));
  m_set_pc_action->setIcon(Resources::GetThemeIcon("debugger_set_pc"));

  m_open_action->setIcon(Resources::GetThemeIcon("open"));
  m_replays_action->setIcon(Resources::GetThemeIcon("assembler_openasm"));
  m_textures_action->setIcon(Resources::GetThemeIcon("assembler_new"));
  m_netplay_action->setIcon(Resources::GetThemeIcon("netplay"));
  m_match_action->setIcon(Resources::GetThemeIcon("match"));
  m_friends_list_action->setIcon(Resources::GetThemeIcon("browse"));
  m_ladder_action->setIcon(LadderIcon(m_friends_list_action->icon()));
  m_watch_action->setIcon(Resources::GetThemeIcon("play"));

  const Core::State state = Core::GetState(Core::System::GetInstance());
  const bool playing = state != Core::State::Uninitialized && state != Core::State::Paused;
  if (!playing)
    m_pause_play_action->setIcon(Resources::GetThemeIcon("play"));
  else
    m_pause_play_action->setIcon(Resources::GetThemeIcon("pause"));

  m_stop_action->setIcon(Resources::GetThemeIcon("stop"));
  m_config_action->setIcon(Resources::GetThemeIcon("config"));
  m_controllers_action->setIcon(Resources::GetThemeIcon("gcpad"));
  m_graphics_action->setIcon(Resources::GetThemeIcon("graphics"));
}
