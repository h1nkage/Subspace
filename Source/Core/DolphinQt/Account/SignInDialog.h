// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QString>

#include "DolphinQt/Account/AccountLook.h"

class QAction;
class QFormLayout;
class QLabel;
class QLineEdit;

// The window with the name field (owner's layout, review F6). Three uses:
//   First:    the first press of With Anyone or With Friends (AccountHooks::AskName). A name only;
//             no password is asked for.
//   Name:     "Change name". A name; the password row comes for a name that has one (that signs
//             in), and goes when another name is typed.
//   Register: adds a password to the name (typed twice).
// A password is typed here and nowhere else; it is never stored and never logged.
class SignInDialog final : public AccountLook::Window
{
  Q_OBJECT

public:
  explicit SignInDialog(QWidget* parent = nullptr);

  enum class Mode
  {
    First,
    Name,
    Register,
  };

  // Shows the window, the fields emptied of any password.
  void Open(Mode mode);

private:
  void Try();
  void Done(bool ok, const QString& error, bool has_password, bool taken);
  void NameEdited();
  void Update();
  void Say(const QString& text);
  void Fit();

  QLabel* m_words;
  QLabel* m_taken;
  QLabel* m_taken_hint;
  QLabel* m_taken_name;
  QFormLayout* m_form;
  QLineEdit* m_name;
  QLineEdit* m_password;
  QLineEdit* m_repeat;
  QLabel* m_status;
  QLabel* m_password_label;
  QLabel* m_repeat_label;
  QAction* m_ok;
  QAction* m_close;
  Mode m_mode = Mode::Name;
  // The password row is shown: always to register; for a name once the server said it has one.
  bool m_ask_password = false;
  // The name it said that of.
  QString m_password_name;
  bool m_waiting = false;
  bool m_taken_here = false;
};
