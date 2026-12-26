// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/OnlineNowTab.h"

#include <QAbstractItemView>
#include <QAction>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QShowEvent>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>

#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AccountSettings.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/Account/FriendCell.h"
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/QtUtils/NonDefaultQPushButton.h"
#include "DolphinQt/QtUtils/OneByOne.h"
#include "DolphinQt/Resources.h"

namespace
{
constexpr int TICK_MS = 500;

// A button at the end of `layout` that follows `action` (its name, whether it can be pressed, its
// hover help) and triggers it. `home`: in the home screen's style, as the Spectate and Replays
// windows' buttons are (the owner, 2026-12-25, for With Friends); otherwise a plain one, as the
// room's "Invite friends" window keeps them.
QWidget* AddActionButton(QBoxLayout* layout, QAction* action, bool home)
{
  if (home)
  {
    auto* const button = new RaisedButton(action, true);
    layout->addWidget(button);
    return button;
  }
  auto* const button = new NonDefaultQPushButton(action->text());
  const auto take = [action, button] {
    button->setText(action->text());
    button->setToolTip(action->toolTip());
    button->setEnabled(action->isEnabled());
  };
  take();
  QObject::connect(action, &QAction::changed, button, take);
  QObject::connect(button, &QPushButton::clicked, action, [action] { action->trigger(); });
  layout->addWidget(button);
  return button;
}
}  // namespace

OnlineNowTab::OnlineNowTab(bool in_room, QWidget* parent) : QWidget(parent), m_in_room(in_room)
{
  m_hint = new QLabel(in_room ? tr("Double-click a friend to add them to this room. A room that "
                                   "has %1 players takes a friend as a spectator.")
                                    .arg(AccountSettings::ROOM_PLAYERS) :
                                // The owner's words (2026-12-25, "wording 3"), two lines.
                                tr("Double-click to quickly invite a friend to join your room.\n"
                                   "Ctrl+Left Click to select/deselect multiple friends. Only the "
                                   "first 3 selections get ports; after that, invitees are added "
                                   "as spectators."));
  m_hint->setTextFormat(Qt::PlainText);
  // The owner's two lines stay two lines: the window is as wide as the longer one.
  m_hint->setWordWrap(in_room);
  m_list = new OneByOne<QListWidget>;
  m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_list->setAccessibleName(tr("Friends online now"));
  // Each friend is a cell of its own (the owner, 2026-12-25): only as tall as the name needs,
  // and wide enough for a name of FriendCell::NAME_LETTERS letters. One button in it, at its far
  // right: the message bubble, which opens the chat with that friend and selects nothing. A
  // double click invites one friend, the button below the selected ones.
  auto* const cells =
      new FriendCell(m_list, {{FriendCell::Icon::Message, tr("Message")}}, false);
  connect(cells, &FriendCell::Pressed, this,
          [](const QString& name, int) { AccountHooks::Instance()->ShowChat(name); });
  cells->SetWords({tr("in a match"), tr("in a room")});
  m_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  const int scroll_bar = m_list->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, m_list);
  m_list->setMinimumWidth(cells->CellWidth() + 2 * m_list->frameWidth() + scroll_bar);
  // Four whole rows at least, now that a row is as tall as an avatar (three and a cut one fitted).
  if (!in_room)
    m_list->setMinimumHeight(4 * cells->RowHeight() + 2 * m_list->frameWidth());
  m_note = new QLabel;
  m_note->setTextFormat(Qt::PlainText);
  m_note->setWordWrap(true);
  // Room for two lines from the start (the line that names who was asked to play and who to
  // watch takes two): the list keeps its height when the note comes, and no row is cut by it.
  if (!in_room)
  {
    m_note->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_note->setMinimumHeight(2 * m_note->fontMetrics().lineSpacing());
  }
  m_sign_in = new NonDefaultQPushButton(tr("Sign in..."));
  // "Invite to room" (the owner, 2026-12-25; it was "Host"). The Host tab keeps its name.
  m_host = new QAction(in_room ? tr("Invite") : tr("Invite to room"), this);
  m_host->setToolTip(in_room ? tr("Invites the selected friends into this room.") :
                               // In the order they were clicked.
                               tr("Invites the selected friends into one room: the first %1 to "
                                  "play, the others to watch. The room opens when the first of "
                                  "them accepts.")
                                   .arg(AccountSettings::INVITE_MOST));
  m_refresh = new QAction(tr("Refresh"), this);

  // In With Friends both buttons are in the home screen's style, as the Spectate window's (the
  // owner, 2026-12-25), and Refresh has the same picture as there. "Invite to room" is as large as
  // Refresh and Close (the owner, 2026-12-26: "make invite to room button in with friends
  // smaller"), and Refresh stands left of the window's Close button: NetPlaySetupDialog puts it
  // there. In the room's window both are here.
  const bool home = !in_room;
  if (home)
    m_refresh->setIcon(Resources::GetThemeIcon("refresh"));
  auto* const bottom = new QHBoxLayout;
  bottom->addWidget(m_sign_in);
  bottom->addStretch();
  QWidget* const host_button = AddActionButton(bottom, m_host, home);
  if (home)
    m_refresh_button = new RaisedButton(m_refresh, true, this);
  else
    m_refresh_button = AddActionButton(bottom, m_refresh, home);
  // Room around a plain button's name: at the style's own least width the letters touched the
  // button's edges. The Refresh button keeps the width of its longest name, so that the seconds
  // counted on it move nothing.
  if (!home)
    host_button->setMinimumWidth(host_button->fontMetrics().horizontalAdvance(m_host->text()) + 28);
  m_refresh->setText(tr("Refresh (%1)").arg(60));
  m_refresh_button->setMinimumWidth(m_refresh_button->sizeHint().width());
  m_refresh->setText(tr("Refresh"));
  auto* const layout = new QVBoxLayout(this);
  layout->addWidget(m_hint);
  layout->addWidget(m_list, 1);
  layout->addWidget(m_note);
  layout->addLayout(bottom);

  AccountHooks* const hooks = AccountHooks::Instance();
  connect(m_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
    // The shortcut is for one friend, whatever else is selected.
    if (item)
      Invite({item->data(FriendCell::NAME_ROLE).toString()});
  });
  connect(m_list, &QListWidget::itemSelectionChanged, this, &OnlineNowTab::NoteSelection);
  connect(m_host, &QAction::triggered, this, [this] { Invite(m_selected); });
  connect(m_refresh, &QAction::triggered, this, [this, hooks] {
    hooks->RefreshByUser();
    Tick();
  });
  connect(m_sign_in, &QPushButton::clicked, this,
          [this, hooks] { hooks->ShowSignIn(window(), false); });
  connect(hooks, &AccountHooks::FriendsChanged, this, &OnlineNowTab::Fill);
  connect(hooks, &AccountHooks::Changed, this, &OnlineNowTab::Fill);
  connect(hooks, &AccountHooks::ChatsChanged, this,
          [this] { FriendCell::ShowUnread(m_list); });
  connect(hooks, &AccountHooks::InviteNote, this, [this](const QString& text) {
    if (isVisible())
      m_note->setText(text);
  });
  m_tick = new QTimer(this);
  m_tick->setInterval(TICK_MS);
  connect(m_tick, &QTimer::timeout, this, &OnlineNowTab::Tick);
  Fill();
}

void OnlineNowTab::showEvent(QShowEvent* event)
{
  QWidget::showEvent(event);
  if (event->spontaneous())
    return;
  m_note->clear();
  // The theme may have changed since the tab was made.
  if (!m_in_room)
    m_refresh->setIcon(Resources::GetThemeIcon("refresh"));
  m_tick->start();
  // The avatars' pictures: this list reads them itself, and looks for the disc at each opening.
  AvatarArt::Instance()->Load();
  // Not a press of Refresh: the list is asked at most once in ten seconds this way.
  AccountHooks::Instance()->RefreshQuietly();
  Fill();
}

void OnlineNowTab::NoteSelection()
{
  if (m_filling)
    return;
  QStringList now;
  for (int row = 0; row < m_list->count(); ++row)
  {
    const QListWidgetItem* const item = m_list->item(row);
    if (item->isSelected())
      now.push_back(item->data(FriendCell::NAME_ROLE).toString());
  }
  // Who is selected still keeps the place; who was selected just now comes last.
  m_selected.removeIf([&now](const QString& name) { return !now.contains(name); });
  for (const QString& name : now)
  {
    if (!m_selected.contains(name))
      m_selected.push_back(name);
  }
  Tick();
}

void OnlineNowTab::Fill()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  // A disc that was set while the list stands open is found at its next filling.
  if (isVisible())
    AvatarArt::Instance()->Load();
  // The list is made anew: who was selected is selected again, in the same order.
  m_filling = true;
  m_list->clear();
  const QString why = hooks->WhyNoFriends();
  if (!why.isEmpty())
  {
    // Signed out: "Sign in to see your friends." A row without a name is a sentence, not a cell.
    auto* const item = new QListWidgetItem(why, m_list);
    item->setFlags(Qt::NoItemFlags);
  }
  else
  {
    for (const AccountFriend& one : hooks->Friends())
    {
      if (!one.Online())
        continue;
      const bool in_match = one.state == QStringLiteral("match");
      const bool in_room = one.state == QStringLiteral("room");
      // The whole line, for a screen reader; the cell shows the name and the quiet words.
      const QString line = in_match ? tr("%1  (in a match)").arg(one.name) :
                           in_room  ? tr("%1  (in a room)").arg(one.name) :
                                      one.name;
      auto* const item = new QListWidgetItem(line, m_list);
      item->setData(FriendCell::NAME_ROLE, one.name);
      item->setData(FriendCell::AVATAR_ROLE, one.avatar);
      item->setData(FriendCell::WORDS_ROLE,
                    in_match ? tr("in a match") : in_room ? tr("in a room") : QString());
      if (m_selected.contains(one.name))
        item->setSelected(true);
    }
    if (m_list->count() == 0)
    {
      auto* const item = new QListWidgetItem(
          hooks->Friends().isEmpty() ? tr("You have no friends.") :
                                       tr("None of your friends are online."),
          m_list);
      item->setFlags(Qt::NoItemFlags);
    }
  }
  m_filling = false;
  FriendCell::ShowUnread(m_list);
  m_sign_in->setVisible(hooks->Available() && !hooks->SignedIn());
  // Without those who went offline.
  NoteSelection();
}

void OnlineNowTab::Tick()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  const bool usable = hooks->SignedIn();
  const int wait = usable ? hooks->RefreshWait() : 0;
  // The seconds left stand on the button.
  m_refresh->setText(wait > 0 ? tr("Refresh (%1)").arg(wait) : tr("Refresh"));
  m_refresh->setEnabled(usable && wait == 0);
  const int chosen = static_cast<int>(m_selected.size());
  // More than INVITE_MOST may be selected: the others are asked to watch.
  m_host->setEnabled(usable && chosen >= 1 && chosen <= AccountSettings::INVITE_AT_ONCE_MOST);
  if (!isVisible())
    m_tick->stop();
}

void OnlineNowTab::Invite(const QStringList& names)
{
  QStringList wanted;
  for (const QString& name : names)
  {
    if (!name.isEmpty())
      wanted.push_back(name);
  }
  if (wanted.isEmpty())
    return;
  AccountHooks::Instance()->Invite(wanted, this);
}
