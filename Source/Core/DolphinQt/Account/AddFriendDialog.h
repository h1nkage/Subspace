// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QString>
#include <QStringList>

#include "DolphinQt/Account/AccountLook.h"

class QAction;
class QLabel;
class QLineEdit;
class QListWidget;

// "Add Friend...": a search bar that asks the server for the account names that contain the
// typed text ("or" finds "or" and "forgotten"), at least 2 letters. "Add" asks the selected
// player to be friends; that player must accept.
class AddFriendDialog final : public AccountLook::Window
{
  Q_OBJECT

public:
  explicit AddFriendDialog(QWidget* parent = nullptr);

  void Open();

private:
  void Search();
  void Found(const QString& text, const QStringList& names, bool more, const QString& error);
  void Add();
  void UpdateButtons();
  QString Chosen() const;

  QLineEdit* m_search;
  QListWidget* m_names;
  QLabel* m_status;
  QAction* m_find;
  QAction* m_add;
  QAction* m_close;
  // The text the shown names were found for; a search that is still asked.
  QString m_asked;
  bool m_waiting = false;
};
