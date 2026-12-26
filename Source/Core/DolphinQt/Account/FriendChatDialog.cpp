// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/FriendChatDialog.h"

#include <QAction>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPointF>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include "Common/Logging/Log.h"
#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/Chat/ChatPanel.h"
#include "DolphinQt/HomeLook.h"

namespace
{
constexpr QSize OPENS_AT(420, 460);
constexpr QSize LEAST(320, 320);

// The friend's avatar at its picture's own size, and the name beside it, cut when it does not fit.
class Header final : public QWidget
{
public:
  explicit Header(const QString& name) : m_name(name)
  {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setAccessibleName(name);
    HomeLook::SeeThrough(this, QStringLiteral("friend_chat_header"));
    connect(AvatarArt::Instance(), &AvatarArt::Loaded, this, qOverload<>(&QWidget::update));
  }

  void SetAvatar(int number)
  {
    if (m_avatar == number)
      return;
    m_avatar = number;
    update();
  }

  QSize sizeHint() const override { return {200, AvatarArt::SIDE}; }

protected:
  void paintEvent(QPaintEvent*) override
  {
    QPainter painter(this);
    const QPalette colors = window()->palette();
    AvatarArt::Instance()->Paint(&painter, QPointF(0, 0), m_avatar, colors);
    QFont font = window()->font();
    font.setBold(true);
    font.setPointSizeF(font.pointSizeF() * 1.35);
    painter.setFont(font);
    painter.setPen(colors.color(QPalette::Active, QPalette::WindowText));
    const QRect place = rect().adjusted(AvatarArt::SIDE + 10, 0, 0, 0);
    painter.drawText(place,
                     static_cast<int>(Qt::AlignVCenter) | static_cast<int>(Qt::AlignLeft) |
                         static_cast<int>(Qt::TextSingleLine),
                     QFontMetrics(font).elidedText(m_name, Qt::ElideRight, place.width()));
  }

private:
  const QString m_name;
  int m_avatar = 0;
};
}  // namespace

FriendChatDialog::FriendChatDialog(const QString& name, ChatModel* model, QWidget* parent)
    : AccountLook::Window(parent), m_name(name), m_model(model)
{
  setWindowTitle(tr("Chat with %1").arg(name));
  HomeLook::MarkOwnWindow(this);

  m_avatar = new Header(name);
  auto* const top = new HomeLook::Panel;
  auto* const top_layout = new QHBoxLayout(top);
  top_layout->setContentsMargins(10, 8, 10, 8);
  top_layout->addWidget(m_avatar);

  m_view = new ChatView(model);
  m_view->setFrameShape(QFrame::NoFrame);
  m_view->setAccessibleName(tr("Messages"));
  m_view->viewport()->setAutoFillBackground(false);
  HomeLook::SeeThrough(m_view, QStringLiteral("friend_chat_view"));
  auto* const lines = new HomeLook::Panel;
  auto* const lines_layout = new QVBoxLayout(lines);
  lines_layout->setContentsMargins(6, 6, 6, 6);
  lines_layout->addWidget(m_view);

  m_input = new ChatInput;
  m_input->setAccessibleName(tr("Write a message"));
  m_input->setMinimumHeight(28);
  m_hint = AccountLook::NewLine(QStringLiteral("friend_chat_hint"));
  m_hint->hide();
  auto* const row = new QHBoxLayout;
  row->setSpacing(6);
  row->addWidget(m_input, 1);
  m_send = AccountLook::AddButton(row, this, tr("Send"));
  auto* const bottom = new HomeLook::Panel;
  auto* const bottom_layout = new QVBoxLayout(bottom);
  bottom_layout->setContentsMargins(10, 4, 6, 4);
  bottom_layout->setSpacing(2);
  bottom_layout->addLayout(row);
  bottom_layout->addWidget(m_hint);

  auto* const layout = new QVBoxLayout(this);
  layout->setContentsMargins(14, 12, 14, 12);
  layout->setSpacing(8);
  layout->addWidget(top);
  layout->addWidget(lines, 1);
  layout->addWidget(bottom);
  setMinimumSize(LEAST);
  resize(OPENS_AT);

  AccountHooks* const hooks = AccountHooks::Instance();
  connect(m_input, &ChatInput::Submitted, this, &FriendChatDialog::Submit);
  connect(m_input, &ChatInput::Escaped, this, &QDialog::reject);
  connect(m_input, &ChatInput::textEdited, this, [this] { ShowHint(QString()); });
  connect(m_send, &QAction::triggered, this, &FriendChatDialog::Submit);
  connect(model, &ChatModel::UnreadChanged, this, &FriendChatDialog::MarkIfSeen);
  connect(hooks, &AccountHooks::FriendsChanged, this, [this] {
    UpdateHeader();
    UpdateInput();
  });
  connect(hooks, &AccountHooks::Changed, this, &FriendChatDialog::UpdateInput);
  connect(hooks, &AccountHooks::ChatLinkChanged, this, &FriendChatDialog::UpdateInput);
  UpdateHeader();
  UpdateInput();
}

void FriendChatDialog::Open()
{
  NOTICE_LOG_FMT(COMMON, "Account: a chat window {}", isVisible() ? "brought forward" : "opened");
  if (isMinimized())
    showNormal();
  else
    show();
  raise();
  activateWindow();
  m_input->setFocus();
}

bool FriendChatDialog::Seen() const
{
  return isVisible() && !isMinimized() && isActiveWindow();
}

void FriendChatDialog::showEvent(QShowEvent* event)
{
  AccountLook::Window::showEvent(event);
  if (event->spontaneous())
    return;
  AvatarArt::Instance()->Load();
  UpdateHeader();
  UpdateInput();
  m_view->ScrollToEnd();
}

void FriendChatDialog::changeEvent(QEvent* event)
{
  AccountLook::Window::changeEvent(event);
  // The player came to the window: what stands in it is read.
  if (event->type() == QEvent::ActivationChange)
    QTimer::singleShot(0, this, &FriendChatDialog::MarkIfSeen);
}

void FriendChatDialog::MarkIfSeen()
{
  if (m_model && m_model->Unread() != 0 && Seen())
    m_model->MarkRead();
}

void FriendChatDialog::UpdateHeader()
{
  for (const AccountFriend& one : AccountHooks::Instance()->Friends())
  {
    if (one.name == m_name)
      static_cast<Header*>(m_avatar)->SetAvatar(one.avatar);
  }
}

void FriendChatDialog::UpdateInput()
{
  // Off with the reason in the box: signed out, not friends any more, no connection.
  const QString why = AccountHooks::Instance()->WhyNoChat(m_name);
  const bool had = m_input->hasFocus();
  m_input->setEnabled(why.isEmpty());
  m_send->setEnabled(why.isEmpty());
  m_input->setPlaceholderText(why.isEmpty() ? tr("Write a message") : why);
  // Back on: the keyboard is where it was when nothing else in the window took it.
  if (why.isEmpty() && !had && isActiveWindow() && focusWidget() == nullptr)
    m_input->setFocus();
}

void FriendChatDialog::ShowHint(const QString& text)
{
  m_hint->setText(text);
  m_hint->setVisible(!text.isEmpty());
}

void FriendChatDialog::Submit()
{
  QString problem;
  // What is not taken stays in the box.
  if (AccountHooks::Instance()->SendChat(m_name, m_input->text(), &problem))
    m_input->clear();
  ShowHint(problem);
  m_input->setFocus();
}
