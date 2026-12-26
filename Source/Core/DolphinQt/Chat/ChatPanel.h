// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <vector>

#include <QLineEdit>
#include <QPointer>
#include <QString>
#include <QTextBrowser>
#include <QWidget>

#include "DolphinQt/Chat/ChatModel.h"

class QEvent;
class QFocusEvent;
class QKeyEvent;
class QLabel;
class QPaintEvent;
class QResizeEvent;
class QShowEvent;
class QToolButton;

// The lines of a ChatModel. Plain text only; a replay page of the match server can be clicked.
class ChatView final : public QTextBrowser
{
  Q_OBJECT
public:
  explicit ChatView(ChatModel* model, QWidget* parent = nullptr);

  // On: the newest line is always shown. Off: only when the view was at its end already.
  void SetFollow(bool follow);
  void ScrollToEnd();

protected:
  void showEvent(QShowEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;
  void paintEvent(QPaintEvent* event) override;
  void changeEvent(QEvent* event) override;

private:
  // The chat with one friend: this player's lines at the right, the friend's at the left, each on
  // a rounded plate; what became of a line in red.
  bool WithFriend() const;
  // This player's lines stand at the right; one that takes more than one row reads from the left.
  void PlaceOwn();
  void Append(const ChatLine& line);
  void AddLine(const ChatLine& line);
  void Rebuild();

  QPointer<ChatModel> m_model;
  bool m_empty = true;
  bool m_follow = false;
  bool m_scroll_waits = false;
};

// The text box. Enter and Esc stay in it: they never press a button of the window around it.
class ChatInput final : public QLineEdit
{
  Q_OBJECT
public:
  explicit ChatInput(QWidget* parent = nullptr);

signals:
  void Submitted();
  void Escaped();
  void FocusChanged(bool focused);

protected:
  void keyPressEvent(QKeyEvent* event) override;
  void focusInEvent(QFocusEvent* event) override;
  void focusOutEvent(QFocusEvent* event) override;
};

// The chat of a launcher window. It is always shown in that window.
class ChatPanel final : public QWidget
{
  Q_OBJECT
public:
  explicit ChatPanel(ChatModel* model, QWidget* parent = nullptr);
  ~ChatPanel() override;

  ChatInput* Input() const { return m_input; }
  void Submit();

  // What the text box says while somebody types in it, or nothing.
  static QString TypingHint(const ChatModel* model);

protected:
  void showEvent(QShowEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  void FillMenu();
  void UpdateUnread();
  void UpdateInput();
  void ShowHint(const QString& text);
  bool Seen() const;

  QPointer<ChatModel> m_model;
  QWidget* m_body;
  QLabel* m_title;
  QToolButton* m_options;
  ChatInput* m_input;
  QToolButton* m_send;
  QLabel* m_hint;
};

// Tests only: plays ORCA_TEST_UI_SCRIPT, lines of "<ms, or on:<name of a dump line>> <action> [text]",
// each after the one before it. The actions call what the buttons call.
class ChatScript final : public QObject
{
public:
  struct Actions
  {
    ChatPanel* panel = nullptr;
    ChatModel* model = nullptr;
    std::function<void()> save;
  };
  // Does nothing without the switch, or when a script was started already.
  static void Start(QObject* parent, Actions actions);

private:
  struct Step
  {
    int ms = 0;
    QString event;
    QString action;
    QString text;
  };
  ChatScript(QObject* parent, Actions actions, std::vector<Step> steps);
  void Next();
  void Run();

  Actions m_actions;
  std::vector<Step> m_steps;
  size_t m_at = 0;
  bool m_waiting = false;
};
