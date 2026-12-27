// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/FriendsListDialog.h"

#include <algorithm>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QShowEvent>
#include <QSize>
#include <QStackedWidget>
#include <QStringList>
#include <QVBoxLayout>

#include "Common/Logging/Log.h"
#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AccountSettings.h"
#include "DolphinQt/Account/AddFriendDialog.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/Account/FriendCell.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/QtUtils/ModalMessageBox.h"

namespace
{
constexpr int MAX_SEARCH = 64;
// As high as five whole rows need with the status line shown, now that a row is as tall as an
// avatar (at 520 the fifth one was cut).
constexpr QSize OPENS_AT(520, 552);
constexpr QSize LEAST(420, 360);
constexpr int SIDE_MARGIN = 14;
// Between the buttons at the bottom; each has its shadow's room around it besides.
constexpr int BUTTON_SPACING = 2;
// What a row keeps besides what its cell shows (FriendCell's roles): whether it is a request
// this player sent.
constexpr int OWN_REQUEST_ROLE = Qt::UserRole + 1;
// The buttons of a cell, in the order they stand in it: in a Friends cell the message bubble is
// left of Remove (the owner, 2026-12-25).
constexpr int FRIEND_MESSAGE = 0;
constexpr int FRIEND_REMOVE = 1;
constexpr int REQUEST_ACCEPT = 0;
constexpr int REQUEST_DECLINE = 1;

QListWidget* NewList(const QString& name, const QString& spoken)
{
  auto* const list = new QListWidget;
  list->setSelectionMode(QAbstractItemView::SingleSelection);
  list->setAccessibleName(spoken);
  AccountLook::OnPanel(list, name);
  return list;
}

// The row of this name; none when the list was filled anew without it.
QListWidgetItem* RowOf(const QListWidget* list, const QString& name)
{
  for (int i = 0; i < list->count(); ++i)
  {
    QListWidgetItem* const item = list->item(i);
    if (item->data(FriendCell::NAME_ROLE).toString() == name)
      return item;
  }
  return nullptr;
}
}  // namespace

FriendsListDialog::FriendsListDialog(QWidget* parent) : AccountLook::Window(parent)
{
  setWindowTitle(tr("Friends List"));

  // Above the lists: the two tabs and, on the Friends tab only, the search over your own list.
  m_friends_tab = new HomeLook::ModeButton(tr("Friends"));
  m_requests_tab = new HomeLook::ModeButton(tr("Requests"));
  m_friends_tab->setChecked(true);
  m_search = new QLineEdit;
  // The owner's words (2026-12-25).
  m_search->setPlaceholderText(tr("Search by name"));
  m_search->setAccessibleName(tr("Search by name"));
  m_search->setClearButtonEnabled(true);
  m_search->setMaxLength(MAX_SEARCH);
  auto* const narrow = new HomeLook::Panel;
  auto* const narrow_layout = new QHBoxLayout(narrow);
  narrow_layout->setContentsMargins(10, 8, 10, 8);
  narrow_layout->setSpacing(6);
  narrow_layout->addWidget(m_friends_tab);
  narrow_layout->addWidget(m_requests_tab);
  narrow_layout->addSpacing(6);
  narrow_layout->addWidget(m_search, 1);
  // Takes the search bar's room while that is not shown: the tabs stay at the left.
  narrow_layout->addStretch();

  // Each friend and each request is a cell of its own, its buttons at its right.
  m_friends = NewList(QStringLiteral("friends_all"), tr("Friends"));
  m_requests = NewList(QStringLiteral("friends_requests"), tr("Requests"));
  m_friends->setAccessibleDescription(tr("Enter opens the chat with the selected friend. "
                                         "Delete removes the friend."));
  m_requests->setAccessibleDescription(tr("Enter accepts the selected request. Delete declines "
                                          "it, or takes back a request you sent."));
  // In a friend's cell: a message bubble, and a person with a small red minus, "Remove".
  auto* const friend_cells = new FriendCell(
      m_friends,
      {{FriendCell::Icon::Message, tr("Message"), static_cast<int>(Qt::Key_Return)},
       {FriendCell::Icon::PersonMinus, tr("Remove"), static_cast<int>(Qt::Key_Delete)}});
  auto* const request_cells = new FriendCell(
      m_requests,
      {{FriendCell::Icon::Check, tr("Accept"), static_cast<int>(Qt::Key_Return)},
       {FriendCell::Icon::Cross, tr("Decline"), static_cast<int>(Qt::Key_Delete)}});
  m_pages = new QStackedWidget;
  HomeLook::SeeThrough(m_pages, QStringLiteral("friends_pages"));
  m_pages->addWidget(m_friends);
  m_pages->addWidget(m_requests);
  auto* const lists = new HomeLook::Panel;
  auto* const lists_layout = new QVBoxLayout(lists);
  lists_layout->setContentsMargins(8, 8, 8, 8);
  lists_layout->addWidget(m_pages);
  // One sentence in the lists' middle when the shown one has no rows.
  m_empty = new HomeLook::Note(m_pages);

  m_status = AccountLook::NewLine(QStringLiteral("friends_status"));
  m_status->setAlignment(Qt::AlignCenter);
  auto* const status_panel = new HomeLook::Panel;
  auto* const status_layout = new QHBoxLayout(status_panel);
  status_layout->setContentsMargins(10, 6, 10, 6);
  status_layout->addWidget(m_status);
  status_panel->hide();
  m_status_panel = status_panel;

  // At the bottom (the owner, 2026-12-25): Add Friends and Close. Accept, Decline and Remove
  // are in the cells.
  auto* const buttons = new QHBoxLayout;
  buttons->setSpacing(BUTTON_SPACING);
  // For a guest (owner's spec): "Register", which opens the Register step of the name window.
  m_sign_in = AccountLook::AddButton(buttons, this, tr("Register"));
  m_sign_in->setToolTip(tr("Add a password to your name. With it you get a friends list."));
  buttons->addStretch();
  m_add = AccountLook::AddButton(buttons, this, tr("Add Friends"));
  // A person with a plus in front (the owner, 2026-12-25), drawn as the one with a minus in the
  // cells.
  m_add->setIcon(HomeLook::PersonPlusIcon());
  m_close = AccountLook::AddButton(buttons, this, tr("Close"));
  // The X in front, as the Spectate and Replays windows' Close has it (the owner, 2026-12-25).
  m_close->setIcon(HomeLook::CloseIcon(this));
  HomeLook::MarkOwnWindow(this);
  m_add->setToolTip(tr("Search the server for an account name and ask to be friends. The other "
                       "player must accept."));

  auto* const layout = new QVBoxLayout(this);
  layout->setContentsMargins(SIDE_MARGIN, 10, SIDE_MARGIN, 10);
  layout->setSpacing(8);
  layout->addWidget(AccountLook::NewTitle(tr("Friends List")));
  layout->addWidget(narrow);
  layout->addWidget(lists, 1);
  layout->addWidget(m_status_panel);
  layout->addLayout(buttons);
  // Never narrower than its buttons need side by side: their names were cut.
  const int needed =
      AccountLook::ButtonsWidth({m_sign_in, m_add, m_close}, BUTTON_SPACING) + 2 * SIDE_MARGIN;
  const QSize least(std::max(LEAST.width(), needed), LEAST.height());
  setMinimumSize(least);
  resize(OPENS_AT.expandedTo(least));

  AccountHooks* const hooks = AccountHooks::Instance();
  connect(m_friends_tab, &QAbstractButton::toggled, this, [this](bool on) {
    if (!on)
      return;
    m_pages->setCurrentWidget(m_friends);
    m_search->setVisible(true);
    Fill();
  });
  connect(m_requests_tab, &QAbstractButton::toggled, this, [this](bool on) {
    if (!on)
      return;
    m_pages->setCurrentWidget(m_requests);
    // The search is over your friends: not shown here.
    m_search->setVisible(false);
    Fill();
  });
  connect(m_search, &QLineEdit::textChanged, this, &FriendsListDialog::Fill);
  connect(m_requests, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
    if (item && !item->data(OWN_REQUEST_ROLE).toBool())
      AnswerRequest(item->data(FriendCell::NAME_ROLE).toString(), true);
  });
  // A cell's button. It is told after the press; the row may be gone or changed by then.
  connect(friend_cells, &FriendCell::Pressed, this, [this](const QString& name, int button) {
    if (!RowOf(m_friends, name))
      return;
    if (button == FRIEND_MESSAGE)
      AccountHooks::Instance()->ShowChat(name);
    else if (button == FRIEND_REMOVE)
      Remove(name);
  });
  connect(request_cells, &FriendCell::Pressed, this, [this](const QString& name, int button) {
    const QListWidgetItem* const row = RowOf(m_requests, name);
    if (!row)
      return;
    const bool own_request = row->data(OWN_REQUEST_ROLE).toBool();
    if (button == REQUEST_ACCEPT && !own_request)
      AnswerRequest(name, true);
    else if (button == REQUEST_DECLINE && own_request)
      TakeBack(name);
    else if (button == REQUEST_DECLINE)
      AnswerRequest(name, false);
  });
  connect(m_sign_in, &QAction::triggered, this, [this, hooks] { hooks->ShowSignIn(this, true); });
  connect(m_add, &QAction::triggered, this, [this] {
    if (!m_add_window)
      m_add_window = new AddFriendDialog(this);
    m_add_window->Open();
  });
  connect(m_close, &QAction::triggered, this, &QDialog::reject);
  connect(hooks, &AccountHooks::FriendsChanged, this, &FriendsListDialog::Fill);
  connect(hooks, &AccountHooks::Changed, this, &FriendsListDialog::Fill);
  connect(hooks, &AccountHooks::ChatsChanged, this, &FriendsListDialog::UpdateCounts);
  connect(hooks, &AccountHooks::SocialDone, this,
          [this](const QString& what, const QString& name, bool ok, const QString& error) {
            const QString shown = AccountHooks::Shown(name);
            // Answered: the request may be answered again (a refused answer, say).
            if (what == QStringLiteral("accept") || what == QStringLiteral("decline"))
              m_answering.remove(name);
            // "remove" is the server's word for ending a friendship and for taking back a
            // request one sent: which of the two this was is kept here.
            const bool rescinded = what == QStringLiteral("remove") && m_rescinding.remove(name);
            if (!ok)
              Say(error);
            else if (what == QStringLiteral("add"))
              Say(tr("Friend request sent to %1.").arg(shown));
            else if (what == QStringLiteral("accept"))
              Say(tr("%1 is now your friend.").arg(shown));
            else if (rescinded)
              Say(tr("Rescinded friend request to %1.").arg(shown));
            else if (what == QStringLiteral("remove"))
              Say(tr("Removed %1 from your friends list.").arg(shown));
            else if (what == QStringLiteral("decline"))
              Say(tr("Declined friend request from %1.").arg(shown));
            else
              Say(QString());
          });
  Fill();
}

void FriendsListDialog::showEvent(QShowEvent* event)
{
  AccountLook::Window::showEvent(event);
  if (event->spontaneous())
    return;
  NOTICE_LOG_FMT(COMMON, "Account: the Friends List window opened");
  Say(QString());
  m_answering.clear();
  m_rescinding.clear();
  // The style may have changed since the window was made.
  m_close->setIcon(HomeLook::CloseIcon(this));
  // The avatars' pictures: this window reads them itself, and looks for the disc at each opening.
  AvatarArt::Instance()->Load();
  AccountHooks::Instance()->RefreshQuietly();
  Fill();
}

void FriendsListDialog::hideEvent(QHideEvent* event)
{
  AccountLook::Window::hideEvent(event);
  if (event->spontaneous())
    return;
  // The text cursor of the search box was once left over the home screen, and why is not known:
  // what stands under the pointer now, and the cursor it asks for (0: arrow, 4: text).
  const QWidget* const under = QApplication::widgetAt(QCursor::pos());
  NOTICE_LOG_FMT(COMMON, "Account: the Friends List window closed; under the pointer: {} ({})",
                 under ? under->metaObject()->className() : "nothing of this app",
                 under ? static_cast<int>(under->cursor().shape()) : -1);
}

bool FriendsListDialog::OnRequests() const
{
  return m_pages->currentWidget() == m_requests;
}

QString FriendsListDialog::Chosen() const
{
  const QListWidget* const list = OnRequests() ? m_requests : m_friends;
  const QList<QListWidgetItem*> items = list->selectedItems();
  if (items.isEmpty())
    return QString();
  return items.first()->data(FriendCell::NAME_ROLE).toString();
}

void FriendsListDialog::Say(const QString& text)
{
  m_status->setText(text);
  m_status_panel->setVisible(!text.isEmpty());
}

void FriendsListDialog::Fill()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  // A disc that was set while the window stands open is found at the list's next filling.
  if (isVisible())
    AvatarArt::Instance()->Load();
  // The search narrows the Friends tab only.
  const QString wanted = m_search->text().trimmed();
  const auto shown = [&wanted](const QString& name) {
    return wanted.isEmpty() || name.contains(wanted, Qt::CaseInsensitive);
  };
  const QString kept_friend = OnRequests() ? QString() : Chosen();
  const QString kept_request = OnRequests() ? Chosen() : QString();
  const QString why = hooks->WhyNoFriends();

  m_friends->clear();
  m_requests->clear();
  // No session: no answer is on its way any more.
  if (!why.isEmpty())
    m_answering.clear();
  if (why.isEmpty())
  {
    for (const AccountFriend& one : hooks->Friends())
    {
      if (!shown(one.name))
        continue;
      const bool in_match = one.state == QStringLiteral("match");
      const bool in_room = one.state == QStringLiteral("room");
      // The whole line, for a screen reader; the cell shows the name and the quiet words.
      const QString line = in_match     ? tr("%1  (in a match)").arg(one.name) :
                           in_room      ? tr("%1  (in a room)").arg(one.name) :
                           one.Online() ? tr("%1  (online)").arg(one.name) :
                                          one.name;
      auto* const item = new QListWidgetItem(line, m_friends);
      item->setData(FriendCell::NAME_ROLE, one.name);
      item->setData(FriendCell::AVATAR_ROLE, one.avatar);
      item->setData(FriendCell::WORDS_ROLE, in_match     ? tr("in a match") :
                                            in_room      ? tr("in a room") :
                                            one.Online() ? tr("online") :
                                                           QString());
      if (one.name == kept_friend)
        m_friends->setCurrentItem(item);
    }
    for (const QString& name : hooks->RequestsIn())
    {
      // The name alone: the tab says what these are (the owner, 2026-12-25).
      auto* const item = new QListWidgetItem(name, m_requests);
      item->setData(FriendCell::NAME_ROLE, name);
      // The asker's avatar when the server gives it; .000 otherwise.
      item->setData(FriendCell::AVATAR_ROLE, hooks->RequestAvatar(name));
      item->setData(OWN_REQUEST_ROLE, false);
      item->setData(FriendCell::SHOWN_ROLE,
                    (1 << REQUEST_ACCEPT) |
                        (AccountSettings::REQUESTS_HAVE_DECLINE ? (1 << REQUEST_DECLINE) : 0));
      if (name == kept_request)
        m_requests->setCurrentItem(item);
    }
    for (const QString& name : hooks->RequestsOut())
    {
      auto* const item =
          new QListWidgetItem(tr("%1  (you asked; not answered yet)").arg(name), m_requests);
      item->setData(FriendCell::NAME_ROLE, name);
      item->setData(FriendCell::AVATAR_ROLE, hooks->RequestAvatar(name));
      item->setData(FriendCell::WORDS_ROLE, tr("you asked; not answered yet"));
      item->setData(OWN_REQUEST_ROLE, true);
      // One button: the X, which takes the request back (what Remove did for it).
      item->setData(FriendCell::SHOWN_ROLE, 1 << REQUEST_DECLINE);
      item->setData(FriendCell::TIPS_ROLE, QStringList{QString(), tr("Rescind request")});
      if (name == kept_request)
        m_requests->setCurrentItem(item);
    }
  }
  // The Requests tab says how many wait for an answer.
  const qsizetype waiting = why.isEmpty() ? hooks->RequestsIn().size() : 0;
  m_requests_tab->setText(waiting > 0 ? tr("Requests (%1)").arg(waiting) : tr("Requests"));
  m_requests_tab->updateGeometry();

  const QListWidget* const list = OnRequests() ? m_requests : m_friends;
  QString empty;
  if (!why.isEmpty())
  {
    // A guest has no friends list: a name needs a password for one (the owner's words).
    empty = hooks->Available() && !hooks->SignedIn() ?
                tr("Register your account to add friends.") :
                why;
  }
  else if (list->count() == 0)
  {
    empty = OnRequests()      ? tr("No one has asked to be your friend.") :
            !wanted.isEmpty() ? tr("No name contains \"%1\".").arg(wanted) :
                                tr("You have no friends.");
  }
  m_empty->Say(empty);
  UpdateCounts();
  UpdateButtons();
}

void FriendsListDialog::UpdateCounts()
{
  FriendCell::ShowUnread(m_friends);
}

void FriendsListDialog::UpdateButtons()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  const bool usable = hooks->SignedIn();
  m_sign_in->setVisible(hooks->Available() && !usable);
  m_add->setEnabled(usable);
}

void FriendsListDialog::AnswerRequest(const QString& name, bool accept)
{
  if (name.isEmpty() || !AccountHooks::Instance()->SignedIn())
    return;
  // One answer for a request: a double click, or Enter held, sends nothing more while the first
  // one is on its way.
  if (m_answering.contains(name))
    return;
  m_answering.insert(name);
  AccountHooks::Instance()->Social(accept ? QStringLiteral("accept") : QStringLiteral("decline"),
                                   name);
}

void FriendsListDialog::TakeBack(const QString& name)
{
  // Taking back a request one sent needs no question.
  if (name.isEmpty() || !AccountHooks::Instance()->SignedIn())
    return;
  m_rescinding.insert(name);
  AccountHooks::Instance()->Social(QStringLiteral("remove"), name);
}

void FriendsListDialog::Remove(const QString& name)
{
  if (name.isEmpty() || !AccountHooks::Instance()->SignedIn())
    return;
  // Ending a friendship needs a question.
  const int answer = ModalMessageBox::question(
      this, tr("Remove friend"),
      // A name may look like HTML: it is shown as it is.
      QStringLiteral("<qt>") +
          tr("Remove %1 from your friends? You are removed from their list too.")
              .arg(AccountHooks::Shown(name))
              .toHtmlEscaped() +
          QStringLiteral("</qt>"));
  if (answer != QMessageBox::Yes)
    return;
  AccountHooks::Instance()->Social(QStringLiteral("remove"), name);
}
