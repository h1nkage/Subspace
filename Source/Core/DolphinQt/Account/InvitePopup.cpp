// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/InvitePopup.h"

#include <algorithm>

#include <QCloseEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AccountSettings.h"

namespace
{
constexpr int TICK_MS = 250;
}  // namespace

InvitePopup::InvitePopup(const QString& id, const QString& from, bool watch, int seconds,
                         QWidget* parent)
    : QDialog(parent), m_id(id), m_from(from), m_seconds(seconds)
{
  setWindowTitle(tr("Invitation"));
  setAttribute(Qt::WA_DeleteOnClose);
  setModal(false);

  // `from` is a registered name as AccountHooks::Shown leaves it; still shown as plain text.
  // The owner's words (2026-12-26).
  m_words = new QLabel(watch ? tr("%1 is asking if you would like to spectate.").arg(from) :
                               tr("%1 is asking you to play.").arg(from));
  m_words->setTextFormat(Qt::PlainText);
  m_words->setWordWrap(true);
  m_left = new QLabel;
  m_left->setTextFormat(Qt::PlainText);
  m_accept = new QPushButton(tr("Accept"));
  m_decline = new QPushButton(tr("Decline"));
  // Enter must not accept an invitation that pops up while the player types elsewhere.
  m_accept->setAutoDefault(false);
  m_decline->setAutoDefault(false);

  auto* const buttons = new QHBoxLayout;
  buttons->addWidget(m_left);
  buttons->addStretch();
  buttons->addWidget(m_accept);
  buttons->addWidget(m_decline);
  auto* const layout = new QVBoxLayout(this);
  layout->addWidget(m_words);
  layout->addLayout(buttons);
  setMinimumWidth(340);

  connect(m_accept, &QPushButton::clicked, this, [this] { Answer(true); });
  connect(m_decline, &QPushButton::clicked, this, [this] { Answer(false); });
  m_tick = new QTimer(this);
  m_tick->setInterval(TICK_MS);
  connect(m_tick, &QTimer::timeout, this, &InvitePopup::Tick);
  m_clock.start();
  m_tick->start();
  Tick();
}

void InvitePopup::Tick()
{
  const int seconds = static_cast<int>(m_clock.elapsed() / 1000);
  if (m_step == Step::Asked)
  {
    const int left = m_seconds - seconds;
    if (left <= 0)
    {
      // No answer is sent: the server tells the inviter that there was none.
      m_step = Step::Over;
      close();
      return;
    }
    m_left->setText(tr("%1 s").arg(left));
  }
  else if (m_step == Step::Waiting)
  {
    if (seconds >= AccountSettings::JOIN_WAIT_SECONDS)
    {
      // A code that comes later than this is not used any more.
      AccountHooks::Instance()->Answer(m_id, false);
      m_step = Step::Over;
      m_tick->stop();
      m_words->setText(tr("%1 could not host the room.").arg(m_from));
      m_left->clear();
      m_decline->setText(tr("Close"));
      m_decline->setEnabled(true);
    }
  }
}

void InvitePopup::Answer(bool accept)
{
  if (m_step != Step::Asked)
  {
    // "Cancel" while waiting for the room, "Close" after it did not come.
    if (m_step == Step::Waiting)
      AccountHooks::Instance()->Answer(m_id, false);
    m_step = Step::Over;
    close();
    return;
  }
  AccountHooks::Instance()->Answer(m_id, accept);
  if (!accept)
  {
    m_step = Step::Over;
    close();
    return;
  }
  m_step = Step::Waiting;
  m_clock.restart();
  m_words->setText(tr("Waiting for the room of %1...").arg(m_from));
  m_left->clear();
  m_accept->hide();
  m_decline->setText(tr("Cancel"));
}

void InvitePopup::Finish()
{
  m_step = Step::Over;
  close();
}

void InvitePopup::reject()
{
  // Escape and the window's own close button: a decline while the question is open.
  if (m_step != Step::Over)
    AccountHooks::Instance()->Answer(m_id, false);
  m_step = Step::Over;
  QDialog::reject();
}

void InvitePopup::closeEvent(QCloseEvent* event)
{
  if (m_step != Step::Over)
    AccountHooks::Instance()->Answer(m_id, false);
  m_step = Step::Over;
  QDialog::closeEvent(event);
}
