// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QWidget>

class ButtonGrid;
class QAction;
class RaisedButton;

// The home screen's name button (owner's layout, review F6): one button with the name this
// player has, "<name> (guest)" for a name without a password. A click opens the small window
// with Change name, Register and Sign out (AccountHooks::ShowAccountWindow). It is a child of
// the home screen and keeps itself in that one's bottom left corner. It is drawn as the home
// screen's own buttons are (RaisedButton, not flat: violet glass with a disc, the palette's
// colours without one), small, with no picture.
class AccountBadge final : public QWidget
{
public:
  explicit AccountBadge(ButtonGrid* home);

private:
  void Update();
  void Place();

  ButtonGrid* const m_home;
  QAction* m_open;
  RaisedButton* m_button;
};
