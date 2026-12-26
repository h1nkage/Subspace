// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QDialog>
#include <QElapsedTimer>
#include <QString>

class QCloseEvent;
class QLabel;
class QPushButton;
class QTimer;

// What an invited player sees: who invites, to play or to watch, with Accept and Decline. It
// goes away by itself after `seconds`, the server's time for an answer (the inviter is then told
// that there was none). After Accept it waits for the room: the launcher joins by itself.
class InvitePopup final : public QDialog
{
  Q_OBJECT

public:
  InvitePopup(const QString& id, const QString& from, bool watch, int seconds,
              QWidget* parent = nullptr);

  // The room was joined, or could not be: the popup closes.
  void Finish();

protected:
  void closeEvent(QCloseEvent* event) override;
  void reject() override;

private:
  void Answer(bool accept);
  void Tick();

  const QString m_id;
  const QString m_from;
  const int m_seconds;
  QLabel* m_words;
  QLabel* m_left;
  QPushButton* m_accept;
  QPushButton* m_decline;
  QTimer* m_tick;
  QElapsedTimer m_clock;
  // Not answered yet; accepted and waiting for the room; over.
  enum class Step { Asked, Waiting, Over };
  Step m_step = Step::Asked;
};
