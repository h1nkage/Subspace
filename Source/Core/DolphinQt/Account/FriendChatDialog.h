// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QPointer>
#include <QString>

#include "DolphinQt/Account/AccountLook.h"

class ChatInput;
class ChatModel;
class ChatView;
class QAction;
class QEvent;
class QLabel;
class QShowEvent;

// The chat with one friend (the owner, 2026-12-25), in the home screen's look: the friend's
// avatar and name above, the lines, and the text box with Send. AccountHooks makes one per
// friend, keeps its lines (also while the window is closed) and does the sending.
class FriendChatDialog final : public AccountLook::Window
{
  Q_OBJECT

public:
  FriendChatDialog(const QString& name, ChatModel* model, QWidget* parent);

  // Shows the window, or brings the shown one forward, with the keyboard in the text box.
  void Open();
  // The player looks at this window now: what comes is read.
  bool Seen() const;

protected:
  void showEvent(QShowEvent* event) override;
  void changeEvent(QEvent* event) override;

private:
  void Submit();
  void UpdateHeader();
  void UpdateInput();
  void MarkIfSeen();
  void ShowHint(const QString& text);

  const QString m_name;
  QPointer<ChatModel> m_model;
  QWidget* m_avatar;
  ChatView* m_view;
  ChatInput* m_input;
  QAction* m_send;
  QLabel* m_hint;
};
