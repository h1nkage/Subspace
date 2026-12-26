// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QString>
#include <QStringList>
#include <QWidget>

class QAction;
class QLabel;
class QListWidget;
class QPushButton;
class QShowEvent;
class QTimer;

// "Online Now": the friends who are online. It is the first tab of the With Friends window, and
// (`in_room`) the list behind the room window's "Invite friends...".
//  - Each friend is a cell of its own (FriendCell), only as tall as the name needs.
//  - A double click on a friend invites that one.
//  - A click selects one friend, Ctrl and a click adds or takes away one; nothing selects a range.
//  - "Invite to room" (it was "Host") invites the selected friends into one room: the first 3 in
//    the order they were clicked to play, the others to watch.
//  - "Refresh", in With Friends left of that window's Close: once in 10 seconds, with the seconds left shown on it; after the
//    5th press within 60 seconds the wait is 60 seconds (Orca::Account::RefreshGate counts).
// In a room, an invited friend joins that room; into a room that has 4 players, as a spectator.
class OnlineNowTab final : public QWidget
{
  Q_OBJECT

public:
  explicit OnlineNowTab(bool in_room, QWidget* parent = nullptr);

  // With Friends' Refresh button, for the row of that window's Close button: the window takes it
  // into its own layout. (In a room it stands in this widget.)
  QWidget* RefreshButton() const { return m_refresh_button; }

protected:
  void showEvent(QShowEvent* event) override;

private:
  void Fill();
  void Tick();
  void Invite(const QStringList& names);
  void NoteSelection();

  const bool m_in_room;
  QLabel* m_hint;
  QListWidget* m_list;
  QLabel* m_note;
  QPushButton* m_sign_in;
  // "Invite to room" and "Refresh": the buttons follow these.
  QAction* m_host;
  QAction* m_refresh;
  QWidget* m_refresh_button;
  QTimer* m_tick;
  // The names of the selected friends, in the order they were selected.
  QStringList m_selected;
  bool m_filling = false;
};
