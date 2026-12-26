// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QPointer>
#include <QSet>
#include <QString>

#include "DolphinQt/Account/AccountLook.h"

class AddFriendDialog;
class QAbstractButton;
class QAction;
class QHideEvent;
class QLabel;
class QLineEdit;
class QListWidget;
class QShowEvent;
class QStackedWidget;

namespace HomeLook
{
class Note;
}

// The Friends List window, in the home screen's look. Every friend and every request is a cell
// of its own (FriendCell), with its buttons at the cell's right.
//  - Tab "Friends": all your friends. A cell has two buttons (the owner, 2026-12-25): a message
//    bubble, "Message" (the chat with this friend; the number of his unread messages stands on
//    it), and right of it a person with a small red minus, "Remove" (takes the friend off your
//    list, and you off theirs, after a question). Friends are invited from Online Now in With
//    Friends, not from here.
//    The search bar narrows this list by name; it is shown on this tab only.
//  - Tab "Requests": who added you, each with Accept (a green check mark) and Decline (a red X);
//    below them the requests you sent, each with an X that takes it back.
//  - "Add Friend..." opens the window that searches the server for account names.
class FriendsListDialog final : public AccountLook::Window
{
  Q_OBJECT

public:
  explicit FriendsListDialog(QWidget* parent = nullptr);

protected:
  void showEvent(QShowEvent* event) override;
  void hideEvent(QHideEvent* event) override;

private:
  void Fill();
  void UpdateCounts();
  void UpdateButtons();
  void Remove(const QString& name);
  void TakeBack(const QString& name);
  void AnswerRequest(const QString& name, bool accept);
  void Say(const QString& text);
  QString Chosen() const;
  bool OnRequests() const;

  QAbstractButton* m_friends_tab;
  QAbstractButton* m_requests_tab;
  QLineEdit* m_search;
  QStackedWidget* m_pages;
  QListWidget* m_friends;
  QListWidget* m_requests;
  HomeLook::Note* m_empty;
  QLabel* m_status;
  QWidget* m_status_panel;
  QAction* m_sign_in;
  QAction* m_add;
  QAction* m_close;
  QPointer<AddFriendDialog> m_add_window;
  // Requests whose answer is on its way to the server: not answered a second time meanwhile.
  QSet<QString> m_answering;
  // Requests this player sent and is taking back now: the status line says "Rescinded friend
  // request to ..." for them, not "Removed ... from your friends list." (the server's call is
  // the same one).
  QSet<QString> m_rescinding;
};
