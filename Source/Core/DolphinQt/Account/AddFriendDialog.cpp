// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/AddFriendDialog.h"

#include <algorithm>

#include <QAbstractItemView>
#include <QAction>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QSize>
#include <QVBoxLayout>

#include "Common/Logging/Log.h"
#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AccountSettings.h"
#include "DolphinQt/HomeLook.h"

namespace
{
constexpr QSize OPENS_AT(440, 440);
constexpr QSize LEAST(380, 320);
constexpr int NAME_ROLE = Qt::UserRole;

bool Same(const QString& a, const QString& b)
{
  return a.compare(b, Qt::CaseInsensitive) == 0;
}
}  // namespace

AddFriendDialog::AddFriendDialog(QWidget* parent) : AccountLook::Window(parent)
{
  setWindowTitle(tr("Add Friend"));
  HomeLook::MarkOwnWindow(this);

  m_search = new QLineEdit;
  m_search->setPlaceholderText(tr("Account name, or a part of it"));
  m_search->setAccessibleName(tr("Account name, or a part of it"));
  m_search->setClearButtonEnabled(true);
  m_search->setMaxLength(AccountSettings::NAME_MOST);
  auto* const top = new HomeLook::Panel;
  auto* const top_layout = new QHBoxLayout(top);
  top_layout->setContentsMargins(10, 8, 10, 8);
  top_layout->setSpacing(6);
  top_layout->addWidget(m_search, 1);
  m_find = AccountLook::AddButton(top_layout, this, tr("Search"));

  m_names = new QListWidget;
  m_names->setSelectionMode(QAbstractItemView::SingleSelection);
  m_names->setAccessibleName(tr("Found names"));
  AccountLook::OnPanel(m_names, QStringLiteral("add_friend_names"));
  m_status = AccountLook::NewLine(QStringLiteral("add_friend_status"));
  auto* const middle = new HomeLook::Panel;
  auto* const middle_layout = new QVBoxLayout(middle);
  middle_layout->setContentsMargins(8, 8, 8, 8);
  middle_layout->addWidget(m_names, 1);
  middle_layout->addWidget(m_status);

  auto* const buttons = new QHBoxLayout;
  buttons->addStretch();
  m_add = AccountLook::AddButton(buttons, this, tr("Add"));
  m_close = AccountLook::AddButton(buttons, this, tr("Close"));
  m_add->setToolTip(tr("Asks the selected player to be friends. They must accept."));

  auto* const layout = new QVBoxLayout(this);
  layout->setContentsMargins(14, 10, 14, 10);
  layout->setSpacing(8);
  layout->addWidget(AccountLook::NewTitle(tr("Add Friend")));
  layout->addWidget(top);
  layout->addWidget(middle, 1);
  layout->addLayout(buttons);
  setMinimumSize(LEAST);
  resize(OPENS_AT);

  AccountHooks* const hooks = AccountHooks::Instance();
  connect(m_find, &QAction::triggered, this, &AddFriendDialog::Search);
  connect(m_search, &QLineEdit::returnPressed, this, &AddFriendDialog::Search);
  connect(m_search, &QLineEdit::textChanged, this, &AddFriendDialog::UpdateButtons);
  connect(m_names, &QListWidget::itemSelectionChanged, this, &AddFriendDialog::UpdateButtons);
  connect(m_names, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem*) { Add(); });
  connect(m_add, &QAction::triggered, this, &AddFriendDialog::Add);
  connect(m_close, &QAction::triggered, this, &QDialog::reject);
  connect(hooks, &AccountHooks::SearchDone, this, &AddFriendDialog::Found);
  connect(hooks, &AccountHooks::SocialDone, this,
          [this](const QString& what, const QString& name, bool ok, const QString& error) {
            if (what != QStringLiteral("add") || !isVisible())
              return;
            m_status->setText(
                ok ? tr("Friend request sent to %1.").arg(AccountHooks::Shown(name)) : error);
          });
  connect(hooks, &AccountHooks::FriendsChanged, this, &AddFriendDialog::UpdateButtons);
  UpdateButtons();
}

void AddFriendDialog::Open()
{
  // A search whose answer never came (the match server was changed meanwhile) is given up.
  m_waiting = false;
  m_status->setText(tr("Type at least %1 letters of an account name, then press Search.")
                        .arg(AccountSettings::SEARCH_LEAST_LETTERS));
  show();
  raise();
  activateWindow();
  m_search->setFocus(Qt::OtherFocusReason);
  m_search->selectAll();
  UpdateButtons();
}

QString AddFriendDialog::Chosen() const
{
  const QList<QListWidgetItem*> items = m_names->selectedItems();
  return items.isEmpty() ? QString() : items.first()->data(NAME_ROLE).toString();
}

void AddFriendDialog::UpdateButtons()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  const bool usable = hooks->SignedIn();
  m_find->setEnabled(usable && !m_waiting &&
                     m_search->text().trimmed().size() >= AccountSettings::SEARCH_LEAST_LETTERS);
  m_add->setEnabled(usable && !Chosen().isEmpty());
}

void AddFriendDialog::Search()
{
  if (m_waiting || !m_find->isEnabled())
    return;
  m_waiting = true;
  m_asked = m_search->text().trimmed();
  m_status->setText(tr("Searching..."));
  UpdateButtons();
  AccountHooks::Instance()->Search(m_asked);
}

void AddFriendDialog::Found(const QString& text, const QStringList& names, bool more,
                            const QString& error)
{
  if (!m_waiting || text != m_asked)
    return;
  m_waiting = false;
  m_names->clear();
  const AccountHooks* const hooks = AccountHooks::Instance();
  const QString self = hooks->Name();
  for (const QString& name : names)
  {
    // Who cannot be added is shown, and says why.
    const bool is_self = Same(name, self);
    const bool is_friend =
        std::any_of(hooks->Friends().begin(), hooks->Friends().end(),
                    [&name](const AccountFriend& one) { return Same(one.name, name); });
    const bool asked = std::any_of(hooks->RequestsOut().begin(), hooks->RequestsOut().end(),
                                   [&name](const QString& one) { return Same(one, name); });
    const QString words = is_self   ? tr("%1  (you)").arg(name) :
                          is_friend ? tr("%1  (your friend)").arg(name) :
                          asked     ? tr("%1  (asked; not answered yet)").arg(name) :
                                      name;
    auto* const item = new QListWidgetItem(words, m_names);
    if (is_self || is_friend || asked)
      item->setFlags(Qt::NoItemFlags);
    else
      item->setData(NAME_ROLE, name);
  }
  if (!error.isEmpty())
    m_status->setText(error);
  else if (names.isEmpty())
    m_status->setText(tr("No account name contains \"%1\".").arg(text));
  else if (more)
    m_status->setText(tr("More names match than are shown. Type more letters."));
  else
    m_status->setText(QString());
  UpdateButtons();
}

void AddFriendDialog::Add()
{
  const QString name = Chosen();
  if (name.isEmpty() || !AccountHooks::Instance()->SignedIn())
    return;
  NOTICE_LOG_FMT(COMMON, "Account: a friend request is sent");
  m_status->setText(tr("Asking..."));
  AccountHooks::Instance()->Social(QStringLiteral("add"), name);
}
