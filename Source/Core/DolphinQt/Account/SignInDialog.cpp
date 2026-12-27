// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/SignInDialog.h"

#include <algorithm>

#include <QAction>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QSizePolicy>
#include <QTimer>
#include <QVBoxLayout>

#include "Common/Logging/Log.h"
#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AccountSettings.h"
#include "DolphinQt/Account/AvatarPicker.h"
#include "DolphinQt/HomeLook.h"

namespace
{
// The longest name that can be chosen, with or without a password (owner, 2026-12-25: "make the
// limit 20 characters for guests and registered names"). A kept name of 21 to 24 stands here cut.
constexpr int NAME_FIELD_MOST = 20;
}  // namespace

SignInDialog::SignInDialog(QWidget* parent) : AccountLook::Window(parent)
{
  // "Profile" (the owner, 2026-12-25: "rename Choose Name window to Profile").
  setWindowTitle(tr("Profile"));

  m_words = AccountLook::NewLine(QStringLiteral("signin_words"));
  m_taken = AccountLook::NewLine(QStringLiteral("signin_taken"));
  m_taken->setStyleSheet(QStringLiteral("#signin_taken { background: transparent; "
                                        "color: rgb(214, 57, 57); font-weight: bold; }"));
  m_taken->setText(tr("The username you chose is registered."));
  m_taken_hint = AccountLook::NewLine(QStringLiteral("signin_taken_hint"));
  m_taken_hint->setText(tr("If this is your account:"));
  m_taken_name = AccountLook::NewLine(QStringLiteral("signin_taken_name"));
  m_taken_name->setStyleSheet(
      QStringLiteral("#signin_taken_name { background: transparent; font-weight: bold; }"));
  m_name = new QLineEdit;
  m_name->setMaxLength(NAME_FIELD_MOST);
  m_name->setAccessibleName(tr("Username"));
  m_password = new QLineEdit;
  m_password->setEchoMode(QLineEdit::Password);
  m_password->setMaxLength(AccountSettings::PASSWORD_MOST);
  m_password->setAccessibleName(tr("Password"));
  m_repeat = new QLineEdit;
  m_repeat->setEchoMode(QLineEdit::Password);
  m_repeat->setMaxLength(AccountSettings::PASSWORD_MOST);
  m_repeat->setAccessibleName(tr("Password again"));
  m_password_label = new QLabel(tr("Password:"));
  m_repeat_label = new QLabel(tr("Password again:"));
  m_status = AccountLook::NewLine(QStringLiteral("signin_status"));

  // The labels of the form lose the dark style's strip with the panel's own rule.
  auto* const panel = new HomeLook::Panel(true);
  m_form = new QFormLayout;
  QFormLayout* const form = m_form;
  form->setVerticalSpacing(8);
  // The boxes keep their own height whatever else wants room, and are as wide as the panel.
  form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
  for (QLineEdit* const box : {m_name, m_password, m_repeat})
  {
    box->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    box->setMinimumHeight(box->sizeHint().height());
  }
  form->addRow(tr("Username:"), m_name);
  form->addRow(m_password_label, m_password);
  form->addRow(m_repeat_label, m_repeat);
  auto* const panel_layout = new QVBoxLayout(panel);
  panel_layout->setContentsMargins(12, 10, 12, 10);
  panel_layout->setSpacing(8);
  panel_layout->addWidget(m_words);
  panel_layout->addWidget(m_taken);
  panel_layout->addWidget(m_taken_hint);
  panel_layout->addWidget(m_taken_name);
  panel_layout->addLayout(form);
  panel_layout->addWidget(m_status);

  auto* const buttons = new QHBoxLayout;
  // The avatar at the bottom left, at its picture's own size (the owner, 2026-12-25); a click on
  // it, or Space or Enter while it has the keyboard, opens the avatar window.
  buttons->addWidget(new AvatarButton(this), 0, Qt::AlignLeft | Qt::AlignBottom);
  buttons->addStretch();
  m_ok = AccountLook::AddButton(buttons, this, tr("OK"));
  // A check mark in front of "OK" (the owner, 2026-12-25); Open takes it away where the button
  // has another name ("Choose name", "Register").
  m_ok->setIcon(HomeLook::CheckIcon());
  HomeLook::MarkOwnWindow(this);
  m_close = AccountLook::AddButton(buttons, this, tr("Close"));
  // The X in front, as every other Close button has it (the owner, 2026-12-25).
  m_close->setIcon(HomeLook::CloseIcon(this));
  connect(m_ok, &QAction::triggered, this, [this] { Try(); });
  connect(m_close, &QAction::triggered, this, &QDialog::reject);
  connect(m_name, &QLineEdit::returnPressed, this, [this] { Try(); });
  connect(m_name, &QLineEdit::textChanged, this, [this] { NameEdited(); });
  connect(m_password, &QLineEdit::returnPressed, this, [this] { Try(); });
  connect(m_repeat, &QLineEdit::returnPressed, this, [this] { Try(); });

  auto* const layout = new QVBoxLayout(this);
  layout->setContentsMargins(14, 10, 14, 10);
  layout->setSpacing(8);
  layout->addWidget(AccountLook::NewTitle(tr("Profile")));
  layout->addWidget(panel);
  layout->addStretch();
  layout->addLayout(buttons);
  setMinimumWidth(460);

  AccountHooks* const hooks = AccountHooks::Instance();
  connect(hooks, &AccountHooks::EnterDone, this, &SignInDialog::Done);
  connect(hooks, &AccountHooks::Changed, this, &SignInDialog::Update);
  Update();
}

void SignInDialog::Open(Mode mode)
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  m_mode = mode;
  m_password->clear();
  m_repeat->clear();
  m_status->clear();
  m_status->hide();
  // A name only (the owner, 2026-12-26: "only show password field if user is trying to sign in to
  // an account that is already registered"). The row comes when the server says the name has one.
  m_ask_password = mode == Mode::Register;
  m_taken_here = false;
  m_password_name.clear();
  if (mode == Mode::First)
    m_name->clear();
  else
    m_name->setText(AccountHooks::HasName() ? hooks->PlayName() : QString());
  switch (mode)
  {
  case Mode::First:
    // No sentence here (the owner, 2026-12-25: "just remove ... text entirely"): the heading and
    // the name box only. The line is hidden below, so it leaves no gap.
    m_words->clear();
    m_ok->setText(tr("OK"));
    m_ok->setIcon(HomeLook::CheckIcon());
    break;
  case Mode::Name:
    m_words->setText(
        hooks->SignedIn() ?
            tr("Type the name you want to play under. Changing it signs you out of %1; that "
               "name and its password stay yours.")
                .arg(hooks->Name()) :
            tr("Type the name you want to play under. A name that has a password asks for it."));
    m_ok->setText(tr("Choose name"));
    m_ok->setIcon(QIcon());
    break;
  case Mode::Register:
    m_words->setText(tr("Register adds a password to your name. From then on only you can play "
                        "under it, and you get a friends list. A forgotten password cannot be "
                        "recovered."));
    m_ok->setText(tr("Register"));
    m_ok->setIcon(QIcon());
    break;
  }
  // A hidden line takes no room in the panel, and none of its spacing.
  m_words->setVisible(!m_words->text().isEmpty());
  Update();
  // The least height it needs is found anew for this use (Fit, once it is shown).
  setMinimumHeight(0);
  show();
  raise();
  activateWindow();
  Fit();
  (mode == Mode::Register && AccountHooks::HasName() ? m_password : m_name)
      ->setFocus(Qt::OtherFocusReason);
  if (mode != Mode::Register)
    m_name->selectAll();
  NOTICE_LOG_FMT(COMMON, "Account: the name window opened ({})",
                 mode == Mode::First ? "first name" :
                 mode == Mode::Name  ? "change name" :
                                       "register");
}

// The status line. A new line of text, or a row that came, needs room: the window grows for it
// (it did not, and the edit boxes were squeezed to 16 px with their hint cut).
void SignInDialog::Say(const QString& text)
{
  m_status->setText(text);
  m_status->setVisible(!text.isEmpty());
  Fit();
}

void SignInDialog::Fit()
{
  if (!isVisible())
    return;
  AccountLook::FitHeight(this);
  // Once more when the rows that were shown or hidden just now are laid out.
  QTimer::singleShot(0, this, [this] {
    if (isVisible())
      AccountLook::FitHeight(this);
  });
}

void SignInDialog::Update()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  const bool accounts = hooks->Available();
  const bool to_register = m_mode == Mode::Register;
  m_ok->setEnabled(!m_waiting && (!to_register || accounts));
  // To register, the name is the one played under now: it is changed with "Change name". After a
  // sign-out there is none, and it is typed here.
  m_name->setEnabled(!m_waiting);
  m_name->setReadOnly(to_register && AccountHooks::HasName());
  m_taken->setVisible(m_taken_here);
  m_taken_hint->setVisible(m_taken_here);
  m_taken_name->setVisible(m_taken_here);
  m_form->setRowVisible(m_name, !m_taken_here);
  m_password_label->setVisible(m_ask_password);
  m_password->setVisible(m_ask_password);
  m_password->setEnabled(!m_waiting && accounts);
  m_repeat_label->setVisible(to_register);
  m_repeat->setVisible(to_register);
  m_repeat->setEnabled(!m_waiting && accounts);
  if (to_register && !accounts && !m_waiting && m_status->text().isEmpty())
    Say(tr("Register: %1").arg(hooks->WhyNoFriends()));
  else
    Fit();
}

// The password row belongs to the name the server spoke of: it goes with that name.
void SignInDialog::NameEdited()
{
  if (m_mode == Mode::Register || !m_ask_password ||
      m_name->text().trimmed().compare(m_password_name, Qt::CaseInsensitive) == 0)
  {
    return;
  }
  // As high as it had to be, not made higher by the player: it gets lower again.
  const bool snug = height() <= minimumHeight();
  m_ask_password = false;
  m_password_name.clear();
  m_password->clear();
  m_status->clear();
  m_status->hide();
  Update();
  if (snug)
  {
    // After the rows that were hidden just now are laid out (Fit).
    QTimer::singleShot(0, this, [this] { resize(width(), minimumHeight()); });
  }
}

void SignInDialog::Try()
{
  if (m_waiting)
    return;
  const bool to_register = m_mode == Mode::Register;
  const QString name = m_name->text().trimmed();
  const QString password = m_ask_password ? m_password->text() : QString();
  if (to_register && password.isEmpty())
  {
    Say(tr("Type the password you want."));
    return;
  }
  if (to_register && password != m_repeat->text())
  {
    Say(tr("Type the same password twice to register: it cannot be recovered."));
    m_repeat->setFocus(Qt::OtherFocusReason);
    return;
  }
  m_waiting = true;
  // The fields give the password away as soon as it is handed on.
  m_password->clear();
  m_repeat->clear();
  Say(tr("Asking the match server..."));
  Update();
  // Without a password the name is taken as a guest's; with one it signs in.
  if (to_register)
    AccountHooks::Instance()->Register(name, password);
  else
    AccountHooks::Instance()->Enter(name, password);
}

void SignInDialog::Done(bool ok, const QString& error, bool has_password, bool taken)
{
  // Also the answer to a sign-out made elsewhere: nothing of this window's then.
  if (!m_waiting)
    return;
  m_waiting = false;
  if (!ok && taken && m_mode == Mode::Register && m_name->isReadOnly())
  {
    m_mode = Mode::Name;
    m_taken_here = true;
    m_ask_password = true;
    m_password_name = m_name->text().trimmed();
    m_taken_name->setText(m_password_name);
    m_words->hide();
    m_ok->setText(tr("Choose name"));
    m_ok->setIcon(QIcon());
    Say(QString());
    Update();
    m_password->setFocus(Qt::OtherFocusReason);
    NOTICE_LOG_FMT(COMMON, "Account: register refused, the name has a password: asking for it");
    return;
  }
  Say(ok ? QString() : error);
  // The name is registered: the row for its password is shown from now on, and the sentence above
  // says what the server answered. No other refusal shows it.
  if (!ok && has_password && m_mode != Mode::Register)
  {
    m_ask_password = true;
    m_password_name = m_name->text().trimmed();
  }
  Update();
  if (ok)
    accept();
  else if (m_ask_password && m_mode != Mode::Register)
    m_password->setFocus(Qt::OtherFocusReason);
}
