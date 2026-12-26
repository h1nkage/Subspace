// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <string>

#include <QElapsedTimer>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QString>
#include <QWidget>

class ChatInput;
class ChatModel;
class ChatView;
class QKeyEvent;
class QLabel;
class QMouseEvent;
class QTimer;
class QToolButton;

// The small chat window over a running game. It belongs to the launcher, not to the game, and takes
// the keyboard only when the person clicks its text box or presses the chat key. It is open or
// closed, nothing in between.
class GameChatWindow final : public QWidget
{
  Q_OBJECT
public:
  enum class Look
  {
    Hidden,
    Full,
  };

  // What is shown. `open`: the chat is open (the setting at the start of a game, then the chat key
  // and the close button).
  static Look Decide(bool open, bool game_front, bool chat_front, bool game_minimized);

  explicit GameChatWindow(ChatModel* model);
  ~GameChatWindow() override;

  // The engine's "window" message. `engine_pid`: the process the launcher started.
  void SetGame(quint64 window, qint64 pid, qint64 engine_pid);
  void GameGone(const char* why);
  // The engine's "chat-key" message.
  void ChatKey(bool granted);
  bool HasGame() const { return m_game != 0; }

  // Tests only: stand in for Windows' front window, which a desktop that isn't shown doesn't have.
  static std::function<quint64()> s_test_front;
  static std::function<void(quint64)> s_test_to_front;
  static std::function<bool()> s_test_button_held;

  // The chat key is one of this PC's game controls.
  static bool KeyIsAControl();

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;
  bool nativeEvent(const QByteArray& type, void* message, qintptr* result) override;
  void keyPressEvent(QKeyEvent* event) override;
  void mousePressEvent(QMouseEvent* event) override;
  void mouseMoveEvent(QMouseEvent* event) override;
  void mouseReleaseEvent(QMouseEvent* event) override;

private:
  void Tick();
  bool GameAlive() const;
  bool GameRect(QRect* rect) const;
  void Apply(Look look, const char* why);
  void Place();
  void Open(const char* why);
  void Close(const char* why);
  void OverChosen();
  // The launcher's log and, through the model, the engine's. Never chat text.
  void Say(const std::string& text);
  bool TakeFocus(const char* why);
  void LeaveBox(const char* why);
  void EndDrag();
  void UpdateTyping();
  void BeginGiveBack(const char* why);
  void PollKeys();
  void GiveBack();
  void SetNoActivate(bool on);
  void UpdateText();
  void ShowHint(const QString& text);
  bool Front() const;

  QPointer<ChatModel> m_model;
  QWidget* m_header;
  QLabel* m_title;
  QToolButton* m_hide;
  QWidget* m_body;
  ChatView* m_view;
  ChatInput* m_input = nullptr;
  QLabel* m_hint;
  QTimer* m_timer;
  QTimer* m_keys;
  QElapsedTimer m_held;
  QString m_return_why;

  quint64 m_game = 0;
  quint32 m_pid = 0;
  quint32 m_front_pid = 0;
  Look m_look = Look::Hidden;
  int m_over = -1;
  bool m_open = false;
  // This window was in front when it was last looked at.
  bool m_was_front = false;
  bool m_typing = false;
  bool m_returning = false;
  bool m_topmost = false;
  bool m_dragging = false;
  // Being destroyed: nothing is handed to the launcher window any more.
  bool m_ending = false;
  // How often Windows' own state of the window had to be put right in this game.
  int m_repairs = 0;
  QPoint m_drag_from;
  QRect m_placed;
};
