// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QDialog>

class QLabel;
class QRadioButton;
class QWidget;

class TournamentDialog final : public QDialog
{
  Q_OBJECT
public:
  explicit TournamentDialog(QWidget* parent);

  static int BestOf();

private:
  void Update();

  QRadioButton* m_on_button;
  QRadioButton* m_off_button;
  QLabel* m_mode_text;
  QWidget* m_format_widget;
  QRadioButton* m_best_of_3_button;
  QRadioButton* m_best_of_5_button;
  QLabel* m_format_text;
};
