// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Chat/GameChatWindow.h"

#include <algorithm>
#include <string>
#include <utility>

#include <fmt/format.h>

#include <QApplication>
#include <QFile>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QRegularExpression>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#ifdef _WIN32
#include <windows.h>
#endif

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/Chat/ChatPanel.h"
#include "DolphinQt/Chat/ChatSettings.h"

namespace
{
constexpr int TICK_MS = 150;
constexpr int KEY_POLL_MS = 10;
constexpr int KEY_POLL_MOST_MS = 1000;
constexpr int WIDTH = 320;
constexpr int HEIGHT = 180;
// A repair that Windows undoes again and again is not logged for ever.
constexpr int REPAIRS_SAID = 20;

const char* LookName(GameChatWindow::Look look)
{
  return look == GameChatWindow::Look::Full ? "full" : "hidden";
}

const char* OverName(int over)
{
  return over == ChatSettings::OVER_FULL ? "shown" : "hidden while playing";
}

#ifdef _WIN32
HWND Handle(quint64 window)
{
  return reinterpret_cast<HWND>(static_cast<quintptr>(window));
}
HWND Handle(const QWidget* widget)
{
  return reinterpret_cast<HWND>(widget->winId());
}

HWND FrontWindow()
{
  return GameChatWindow::s_test_front ? Handle(GameChatWindow::s_test_front()) :
                                        GetForegroundWindow();
}

// The button that is the left one for this person.
bool ButtonHeld()
{
  if (GameChatWindow::s_test_button_held)
    return GameChatWindow::s_test_button_held();
  return (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
}

void ToFront(HWND window)
{
  if (GameChatWindow::s_test_to_front)
    GameChatWindow::s_test_to_front(reinterpret_cast<quintptr>(window));
  else
    SetForegroundWindow(window);
}
#endif
}

std::function<quint64()> GameChatWindow::s_test_front;
std::function<void(quint64)> GameChatWindow::s_test_to_front;
std::function<bool()> GameChatWindow::s_test_button_held;

GameChatWindow::Look GameChatWindow::Decide(bool open, bool game_front, bool chat_front,
                                            bool game_minimized)
{
  if (game_minimized)
    return Look::Hidden;
  if (chat_front)
    return Look::Full;
  if (!game_front)
    return Look::Hidden;
  return open ? Look::Full : Look::Hidden;
}

void GameChatWindow::Say(const std::string& text)
{
  NOTICE_LOG_FMT(COMMON, "Chat over the game: {}", text);
  if (m_model && !m_ending)
    emit m_model->Note(QStringLiteral("Chat over the game: ") + QString::fromStdString(text));
}

// No parent and no owner: Windows brings an owner to the front together with its window, and the
// launcher would cover the game.
GameChatWindow::GameChatWindow(ChatModel* model)
    : QWidget(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint),
      m_model(model)
{
  setAttribute(Qt::WA_ShowWithoutActivating);
  setAttribute(Qt::WA_QuitOnClose, false);
  setWindowTitle(tr("Subspace Chat"));
  setAutoFillBackground(true);

  const auto button = [](const QString& tip) {
    auto* made = new QToolButton;
    made->setAutoRaise(true);
    made->setFocusPolicy(Qt::NoFocus);
    made->setToolTip(tip);
    return made;
  };
  m_header = new QWidget;
  m_title = new QLabel;
  m_title->setTextFormat(Qt::PlainText);
  m_hide = button(tr("Close the chat (F9 opens it again)"));
  m_hide->setText(QString(QChar(0x00D7)));
  auto* header = new QHBoxLayout;
  header->setContentsMargins(4, 0, 0, 0);
  header->setSpacing(0);
  header->addWidget(m_title, 1);
  header->addWidget(m_hide);
  m_header->setLayout(header);

  m_body = new QWidget;
  m_view = new ChatView(model);
  m_view->setFocusPolicy(Qt::NoFocus);
  // The newest line is always the one that is seen.
  m_view->SetFollow(true);
  m_hint = new QLabel;
  m_hint->setTextFormat(Qt::PlainText);
  m_hint->hide();
  auto* body = new QVBoxLayout;
  body->setContentsMargins(0, 0, 0, 0);
  body->setSpacing(2);
  body->addWidget(m_view, 1);
  if (model->GetMode() != ChatModel::Mode::Watch)
  {
    m_input = new ChatInput;
    m_input->setFocusPolicy(Qt::ClickFocus);
    m_input->installEventFilter(this);
    body->addWidget(m_input);
    connect(m_input, &ChatInput::Submitted, this, [this] {
      QString problem;
      if (m_returning || !m_model)
        return;
      if (m_model->Send(m_input->text(), &problem))
      {
        m_input->clear();
        // The game gets the keyboard back; the window stays open.
        BeginGiveBack("Enter");
      }
      else
      {
        ShowHint(problem);
      }
    });
    connect(m_input, &ChatInput::Escaped, this, [this] { BeginGiveBack("Esc"); });
    connect(m_input, &ChatInput::FocusChanged, this, &GameChatWindow::UpdateTyping);
    connect(model, &ChatModel::OpenChanged, this, &GameChatWindow::UpdateText);
  }
  body->addWidget(m_hint);
  m_body->setLayout(body);

  auto* layout = new QVBoxLayout;
  layout->setSizeConstraint(QLayout::SetNoConstraint);
  layout->setContentsMargins(3, 3, 3, 3);
  layout->setSpacing(2);
  layout->addWidget(m_header);
  layout->addWidget(m_body, 1);
  setLayout(layout);

  // Closes it for now. The saved setting is not touched.
  connect(m_hide, &QToolButton::clicked, this, [this] { Close("the close button"); });
  connect(model, &ChatModel::UnreadChanged, this, &GameChatWindow::UpdateText);
  connect(model, &ChatModel::OverGameChosen, this, &GameChatWindow::OverChosen);

  m_timer = new QTimer(this);
  m_timer->setInterval(TICK_MS);
  connect(m_timer, &QTimer::timeout, this, &GameChatWindow::Tick);
  m_keys = new QTimer(this);
  m_keys->setInterval(KEY_POLL_MS);
  connect(m_keys, &QTimer::timeout, this, &GameChatWindow::PollKeys);
  UpdateText();
}

GameChatWindow::~GameChatWindow()
{
  // The launcher window that owns the engine's log may be half gone already.
  m_ending = true;
  GameGone("the launcher window ends");
  if (m_input)
    m_input->disconnect(this);
}

bool GameChatWindow::KeyIsAControl()
{
  QFile file(QString::fromStdString(File::GetUserPath(D_CONFIG_IDX) + "GCPadNew.ini"));
  if (!file.open(QIODevice::ReadOnly))
    return false;
  static const QRegularExpression s_key(QStringLiteral("(?<![A-Za-z0-9])F9(?![A-Za-z0-9])"));
  for (const QString& line : QString::fromUtf8(file.readAll()).split(QLatin1Char('\n')))
  {
    const qsizetype equals = line.indexOf(QLatin1Char('='));
    if (equals > 0 && line.mid(equals + 1).contains(s_key))
      return true;
  }
  return false;
}

// The game has no controls as long as this window is in front, also when its text box is switched off.
// The engine is told so: it lets no Esc through that was meant for the chat.
void GameChatWindow::UpdateTyping()
{
  const bool typing = m_input && m_game != 0 && (m_input->hasFocus() || Front());
  if (typing == m_typing)
    return;
  m_typing = typing;
  if (m_model)
    m_model->SetTyping(m_input, typing);
  ShowHint(typing ? ChatPanel::TypingHint(m_model) : QString());
}

void GameChatWindow::ShowHint(const QString& text)
{
  m_hint->setText(text);
  m_hint->setVisible(!text.isEmpty());
}

void GameChatWindow::UpdateText()
{
  if (!m_model)
    return;
  const int unread = m_model->Unread();
  m_title->setText(unread == 0 ? tr("Chat") : tr("Chat - %1 new").arg(unread));
  if (m_input)
  {
    // Switching the box off takes the keyboard from it: the game gets it first. The text stays.
    if (!m_model->CanSend() && m_input->isEnabled() && m_game != 0 && Front())
      BeginGiveBack("the chat closed");
    m_input->setEnabled(m_model->CanSend());
    m_input->setPlaceholderText(m_model->CanSend() ? tr("Click here to type") :
                                                     m_model->ClosedText());
  }
  if (m_look == Look::Full && unread != 0)
    QTimer::singleShot(0, m_model, &ChatModel::MarkRead);
}

void GameChatWindow::Open(const char* why)
{
  m_open = true;
  Say(fmt::format("opened ({})", why));
}

void GameChatWindow::Close(const char* why)
{
  m_open = false;
  Say(fmt::format("closed ({})", why));
  // Somebody types: the game gets the keyboard back before the window goes.
  if (m_game != 0 && Front())
    BeginGiveBack(why);
  else
    Tick();
}

// A mode was picked in the Options menu. Picking the one that is set already opens or closes too.
void GameChatWindow::OverChosen()
{
  if (m_game == 0)
    return;
  m_over = ChatSettings::OverNow();
  m_open = m_over == ChatSettings::OVER_FULL;
  Say(fmt::format("option chosen: {}; now {}", OverName(m_over), m_open ? "open" : "closed"));
  if (!m_open && Front() && !m_returning)
    BeginGiveBack("the mode was changed");
  Tick();
}

void GameChatWindow::SetNoActivate(bool on)
{
#ifdef _WIN32
  const HWND own = Handle(this);
  const LONG_PTR style = GetWindowLongPtrW(own, GWL_EXSTYLE);
  const LONG_PTR wanted = on ? style | WS_EX_NOACTIVATE : style & ~WS_EX_NOACTIVATE;
  if (style != wanted)
    SetWindowLongPtrW(own, GWL_EXSTYLE, wanted);
#endif
}

bool GameChatWindow::GameAlive() const
{
#ifdef _WIN32
  DWORD pid = 0;
  return m_game != 0 && GetWindowThreadProcessId(Handle(m_game), &pid) != 0 && pid == m_pid;
#else
  return false;
#endif
}

bool GameChatWindow::GameRect(QRect* rect) const
{
#ifdef _WIN32
  RECT client;
  POINT corner{0, 0};
  if (!GetClientRect(Handle(m_game), &client) || !ClientToScreen(Handle(m_game), &corner))
    return false;
  *rect = QRect(corner.x, corner.y, client.right, client.bottom);
  return client.right > 0 && client.bottom > 0;
#else
  return false;
#endif
}

bool GameChatWindow::Front() const
{
#ifdef _WIN32
  return FrontWindow() == Handle(this);
#else
  return false;
#endif
}

void GameChatWindow::SetGame(quint64 window, qint64 pid, qint64 engine_pid)
{
  if (pid != engine_pid || pid <= 0)
  {
    Say("a game window is not used: it is not the started process");
    return;
  }
  if (window == m_game)
    return;
  m_game = window;
  m_pid = static_cast<quint32>(pid);
  if (!GameAlive())
  {
    Say("a game window is not used: Windows says it is not the game's");
    m_game = 0;
    return;
  }
  Say(fmt::format("game window {:#x} received; setting {} (saved value {}), chat key {}", m_game,
                  OverName(ChatSettings::OverNow()), Config::Get(ChatSettings::OVER_GAME),
                  Config::Get(ChatSettings::CHAT_KEY) ? "on" : "off"));
  winId();
  SetNoActivate(true);
  // Tick takes open or closed from the setting.
  m_over = -1;
  m_open = false;
  m_repairs = 0;
  m_dragging = false;
  m_was_front = false;
  m_timer->start();
  Tick();
}

void GameChatWindow::GameGone(const char* why)
{
  if (m_game == 0)
    return;
  Say(fmt::format("game window gone: {}", why));
  m_timer->stop();
  m_keys->stop();
  m_return_why = QStringLiteral("the chat closes");
  if (GameAlive() && Front())
    GiveBack();
  m_returning = false;
  Apply(Look::Hidden, why);
  m_dragging = false;
  m_game = 0;
  UpdateTyping();
}

void GameChatWindow::Tick()
{
  if (m_game == 0)
    return;
#ifdef _WIN32
  if (!GameAlive())
    return GameGone("it was closed");
  const HWND front = FrontWindow();
  DWORD front_pid = 0;
  GetWindowThreadProcessId(front, &front_pid);
  if (front_pid != m_front_pid)
  {
    Say(fmt::format("in front now: {}", front_pid == m_pid                 ? "the game" :
                                        front_pid == GetCurrentProcessId() ? "the launcher" :
                                                                             "another program"));
    m_front_pid = front_pid;
  }
  const bool game_front = front == Handle(m_game);
  const bool chat_front = front == Handle(this);
  const bool minimized = IsIconic(Handle(m_game)) != FALSE;
  const int over = ChatSettings::OverNow();
  if (over != m_over)
  {
    // The setting says how a game starts; after that the chat key and the close button decide.
    const bool first = m_over < 0;
    m_over = over;
    m_open = over == ChatSettings::OVER_FULL;
    Say(fmt::format("mode {}; {}", OverName(over), m_open ? "open" : "closed"));
    // Changed while somebody types: the game gets the keyboard back before the window goes.
    if (!first && !m_open && chat_front && !m_returning)
      BeginGiveBack("the mode was changed");
  }
  // The keyboard went to the game or to another program without Enter or Esc: a click, Alt+Tab.
  if (std::exchange(m_was_front, chat_front) && !chat_front && !m_returning)
    LeaveBox(game_front ? "the game has the keyboard" : "another window has the keyboard");
  UpdateTyping();
  if (m_dragging && !ButtonHeld())
    EndDrag();
  const Look look = Decide(m_open, game_front, chat_front, minimized);
  Apply(look, minimized   ? "the game is minimized" :
              chat_front  ? "somebody types" :
              !game_front ? "the game is not in front" :
              m_open      ? "open" :
                            "closed");
#endif
}

void GameChatWindow::Apply(Look look, const char* why)
{
#ifdef _WIN32
  const HWND own = Handle(this);
  const bool changed = look != m_look;
  m_look = look;
  // What Windows says, not what was asked of it before.
  const auto on_top = [own] { return (GetWindowLongPtrW(own, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; };
  if (look == Look::Hidden)
  {
    // The button's release may never arrive here.
    if (std::exchange(m_dragging, false))
      Say("moving it was cut off; it goes back to its place");
    if (on_top())
    {
      SetWindowPos(own, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      if (std::exchange(m_topmost, false))
        Say("not on top any more");
    }
    if (isVisible())
      hide();
  }
  else
  {
    Place();
    if (!isVisible())
    {
      show();
      SetNoActivate(!Front());
      Place();
    }
    // Qt has it shown, Windows doesn't: looked at on every tick, not only when the look changes.
    if (!IsWindowVisible(own))
    {
      ShowWindow(own, SW_SHOWNOACTIVATE);
      if (++m_repairs <= REPAIRS_SAID)
      {
        Say(fmt::format("Windows had it hidden: shown again (now visible {})",
                        IsWindowVisible(own) != FALSE));
      }
    }
    if (!on_top())
    {
      SetWindowPos(own, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      if (!std::exchange(m_topmost, true))
        Say(fmt::format("on top (Windows agrees: {})", on_top()));
      else if (++m_repairs <= REPAIRS_SAID)
        Say(fmt::format("Windows had taken it from the top: on top again (now {})", on_top()));
    }
    if (changed)
      m_view->ScrollToEnd();
  }
  if (!changed)
    return;
  UpdateText();
  RECT rect{};
  GetWindowRect(own, &rect);
  QRect game;
  GameRect(&game);
  const HWND front = FrontWindow();
  const quint64 front_window = reinterpret_cast<quintptr>(front);
  DWORD front_pid = 0;
  GetWindowThreadProcessId(front, &front_pid);
  // Everything that decides whether the person sees it, in one line.
  Say(fmt::format("{} ({}); setting {}, {}; visible {}, topmost {}; at {},{} {}x{}; game picture "
                  "{},{} {}x{}; in front: window {:#x} of process {}; game window {:#x} of process "
                  "{}; launcher process {}",
                  LookName(look), why, OverName(m_over), m_open ? "open" : "closed",
                  IsWindowVisible(own) != FALSE, on_top(), rect.left, rect.top,
                  rect.right - rect.left, rect.bottom - rect.top, game.left(), game.top(),
                  game.width(), game.height(), front_window, front_pid, m_game, m_pid,
                  GetCurrentProcessId()));
  Chat::Dump("over", {{QStringLiteral("look"), QString::fromLatin1(LookName(look))},
                      {QStringLiteral("visible"), IsWindowVisible(own) != FALSE},
                      {QStringLiteral("topmost"),
                       (GetWindowLongPtrW(own, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0},
                      {QStringLiteral("x"), static_cast<int>(rect.left)},
                      {QStringLiteral("y"), static_cast<int>(rect.top)},
                      {QStringLiteral("w"), static_cast<int>(rect.right - rect.left)},
                      {QStringLiteral("h"), static_cast<int>(rect.bottom - rect.top)},
                      {QStringLiteral("front_pid"), static_cast<qint64>(m_front_pid)}});
#endif
}

// In physical pixels, as the game's window is: Qt's own coordinates are scaled.
void GameChatWindow::Place()
{
#ifdef _WIN32
  QRect game;
  if (m_dragging || !GameRect(&game))
    return;
  const HWND own = Handle(this);
  const int dpi = std::max<int>(96, static_cast<int>(GetDpiForWindow(own)));
  const int width = std::min(game.width(), MulDiv(WIDTH, dpi, 96));
  const int height = std::min(game.height(), MulDiv(HEIGHT, dpi, 96));
  const int left = std::clamp(Config::Get(ChatSettings::OVER_LEFT), 0, game.width() - width);
  const int bottom = std::clamp(Config::Get(ChatSettings::OVER_BOTTOM), 0, game.height() - height);
  const QRect wanted(game.left() + left, game.top() + game.height() - bottom - height, width, height);
  RECT now{};
  GetWindowRect(own, &now);
  if (now.left == wanted.left() && now.top == wanted.top() && now.right - now.left == width &&
      now.bottom - now.top == height)
  {
    return;
  }
  SetWindowPos(own, nullptr, wanted.left(), wanted.top(), width, height,
               SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  if (wanted != m_placed)
  {
    m_placed = wanted;
    Say(fmt::format("placed at {},{} {}x{}", wanted.left(), wanted.top(), width, height));
  }
#endif
}

void GameChatWindow::ChatKey(bool granted)
{
  if (!Config::Get(ChatSettings::CHAT_KEY))
  {
    Say("chat key not used: it is switched off");
    return;
  }
  if (KeyIsAControl())
  {
    Say("chat key not used: F9 is a game control here");
    return;
  }
  if (m_game == 0)
  {
    Say("chat key not used: no game window is known");
    return;
  }
  Say(fmt::format("chat key ({}); it was {}",
                  granted ? "Windows allows the change" : "Windows may not allow the change",
                  m_open ? "open" : "closed"));
  // The key that ends the typing is still on its way up.
  if (m_returning)
    return;
  // Open: the key closes it, in every mode. The game keeps the keyboard.
  if (m_open)
    return Close("the chat key");
  if (QApplication::activeModalWidget())
  {
    Say("not opened: the launcher waits for an answer in one of its windows");
    return;
  }
  const bool can_type = m_input && m_model && m_model->CanSend();
  Open("the chat key");
  if (!m_typing)
    ShowHint({});
  m_was_front = false;
  Tick();
  // Without the keyboard it stays open: TakeFocus says in the window that the game still has it.
  if (can_type && m_look == Look::Full)
    TakeFocus("the chat key");
}

#ifdef _WIN32
// Windows may finish the change of the front window a few ms after the call.
template <typename Done>
static bool Soon(Done done)
{
  for (int i = 0; i < 10 && !done(); ++i)
    Sleep(5);
  return done();
}
#endif

// False: the game still has the keyboard.
bool GameChatWindow::TakeFocus(const char* why)
{
#ifdef _WIN32
  if (!m_input || !m_input->isEnabled() || !GameAlive())
    return false;
  // A launcher window that waits for an answer blocks this one: it would get no keys.
  if (QApplication::activeModalWidget())
  {
    Say(fmt::format("keyboard not taken ({}): the launcher waits for an answer in one of its "
                    "windows",
                    why));
    return false;
  }
  if (Front())
  {
    m_input->setFocus();
    return true;
  }
  SetNoActivate(false);
  const HWND own = Handle(this);
  ToFront(own);
  if (!Soon([this] { return Front(); }))
  {
    Say(fmt::format("Windows didn't give it the keyboard ({}, error {})", why, GetLastError()));
    SetNoActivate(true);
    ShowHint(tr("The game still has the keyboard. Click here to type"));
    return false;
  }
  Say(fmt::format("it has the keyboard ({})", why));
  activateWindow();
  m_was_front = true;
  m_input->setReadOnly(false);
  m_input->setFocus();
  ShowHint(ChatPanel::TypingHint(m_model));
  UpdateTyping();
  return true;
#else
  return false;
#endif
}

void GameChatWindow::LeaveBox(const char* why)
{
  // The window stays as it is, open or closed.
  Say(fmt::format("left without a key: {}", why));
  if (m_input)
    m_input->clearFocus();
  SetNoActivate(true);
}

// The game reads the real keyboard: the key that ends the typing has to be let go first.
void GameChatWindow::BeginGiveBack(const char* why)
{
  if (m_returning)
    return;
  m_returning = true;
  m_return_why = QString::fromLatin1(why);
  if (m_input)
    m_input->setReadOnly(true);
  m_held.start();
  m_keys->start();
}

void GameChatWindow::PollKeys()
{
#ifdef _WIN32
  const auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
  if (m_held.elapsed() < KEY_POLL_MOST_MS && (down(VK_RETURN) || down(VK_ESCAPE) || down(VK_F9)))
    return;
#endif
  GiveBack();
}

void GameChatWindow::GiveBack()
{
  m_keys->stop();
  const qint64 ms = m_returning ? m_held.elapsed() : 0;
  m_returning = false;
  if (m_input)
    m_input->setReadOnly(false);
#ifdef _WIN32
  if (Front() && GameAlive())
  {
    const HWND game = Handle(m_game);
    ToFront(game);
    const DWORD error = GetLastError();
    if (Soon([game] { return FrontWindow() == game; }))
    {
      Say(fmt::format("the game has the keyboard again ({}, {} ms)", m_return_why.toStdString(),
                      ms));
    }
    else
    {
      Say(fmt::format("the game didn't get the keyboard back ({}, error {})",
                      m_return_why.toStdString(), error));
    }
  }
#endif
  if (m_input)
    m_input->clearFocus();
  SetNoActivate(true);
  m_was_front = false;
  UpdateTyping();
  if (m_timer->isActive())
    Tick();
}

bool GameChatWindow::eventFilter(QObject* watched, QEvent* event)
{
  if (watched == m_input && event->type() == QEvent::MouseButtonPress)
    TakeFocus("a click");
  return QWidget::eventFilter(watched, event);
}

bool GameChatWindow::nativeEvent(const QByteArray& type, void* message, qintptr* result)
{
#ifdef _WIN32
  // A click never activates the window by itself; one in the text box asks for the keyboard.
  if (static_cast<MSG*>(message)->message == WM_MOUSEACTIVATE)
  {
    *result = MA_NOACTIVATE;
    return true;
  }
#endif
  return QWidget::nativeEvent(type, message, result);
}

void GameChatWindow::keyPressEvent(QKeyEvent* event)
{
  if (event->key() == Qt::Key_F9 || event->key() == Qt::Key_Escape)
  {
    event->accept();
    if (event->isAutoRepeat())
      return;
    // F9 closes the chat. Esc only gives the keyboard back: the window stays.
    if (event->key() == Qt::Key_F9)
      Close("the chat key");
    else
      BeginGiveBack("Esc");
    return;
  }
  QWidget::keyPressEvent(event);
}

void GameChatWindow::mousePressEvent(QMouseEvent* event)
{
#ifdef _WIN32
  if (event->button() == Qt::LeftButton && m_header->geometry().contains(event->pos()))
  {
    POINT at;
    RECT rect;
    if (GetCursorPos(&at) && GetWindowRect(Handle(this), &rect))
    {
      m_dragging = true;
      m_drag_from = QPoint(at.x - rect.left, at.y - rect.top);
    }
  }
#endif
}

void GameChatWindow::mouseMoveEvent(QMouseEvent*)
{
#ifdef _WIN32
  POINT at;
  if (m_dragging && GetCursorPos(&at))
  {
    SetWindowPos(Handle(this), nullptr, at.x - m_drag_from.x(), at.y - m_drag_from.y(), 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  }
#endif
}

void GameChatWindow::mouseReleaseEvent(QMouseEvent*)
{
  if (!m_dragging)
    return;
  EndDrag();
  Tick();
}

// Keeps the place it was moved to.
void GameChatWindow::EndDrag()
{
#ifdef _WIN32
  m_dragging = false;
  QRect game;
  RECT rect;
  if (!GameRect(&game) || !GetWindowRect(Handle(this), &rect))
    return;
  const int left = std::max<int>(0, rect.left - game.left());
  const int bottom = std::max<int>(0, game.top() + game.height() - rect.bottom);
  Say(fmt::format("moved to {} from the left, {} from the bottom", left, bottom));
  Config::SetBaseOrCurrent(ChatSettings::OVER_LEFT, left);
  Config::SetBaseOrCurrent(ChatSettings::OVER_BOTTOM, bottom);
  Config::Save();
#endif
}
