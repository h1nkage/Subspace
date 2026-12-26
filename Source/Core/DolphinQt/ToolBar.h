// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QList>
#include <QToolBar>

class QAction;

namespace Core
{
enum class State;
}

class ToolBar final : public QToolBar
{
  Q_OBJECT

public:
  explicit ToolBar(QWidget* parent = nullptr);

  void closeEvent(QCloseEvent*) override;

  // The home screen's buttons, in the order of the places in ButtonGrid.cpp.
  QList<QAction*> GridActions() const;
  // Without a Brawl disc nothing can be played, watched or replayed: those buttons are off.
  void SetDisc(bool found);
signals:
  void OpenPressed();
  void ReplaysPressed();
  void NetPlayPressed();
  void FindMatchPressed();
  void WatchPressed();
  void PlayPressed();
  void PausePressed();
  void StopPressed();

  void SettingsPressed();
  void ControllersPressed();
  void GraphicsPressed();

  void StepPressed();
  void StepOverPressed();
  void StepOutPressed();
  void SkipPressed();
  void ShowPCPressed();
  void SetPCPressed();

private:
  void OnEmulationStateChanged(Core::State state);
  void OnDebugModeToggled(bool enabled);

  void MakeActions();
  void UpdateIcons();
  void UpdatePausePlayButtonState(bool playing_state);

  QAction* m_open_action;
  QAction* m_replays_action;
  QAction* m_textures_action;
  QAction* m_netplay_action;
  QAction* m_match_action;
  QAction* m_ladder_action;
  QAction* m_friends_list_action = nullptr;
  QAction* m_watch_action;
  QAction* m_pause_play_action;
  QAction* m_stop_action;
  QAction* m_config_action;
  QAction* m_controllers_action;
  QAction* m_graphics_action;

  QAction* m_step_action;
  QAction* m_step_over_action;
  QAction* m_step_out_action;
  QAction* m_skip_action;
  QAction* m_show_pc_action;
  QAction* m_set_pc_action;
};
