// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/TournamentDialog.h"

#include <QButtonGroup>
#include <QDialogButtonBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QRadioButton>
#include <QVBoxLayout>

namespace
{
bool s_tournament_on = false;
int s_best_of = 3;
}

TournamentDialog::TournamentDialog(QWidget* parent) : QDialog(parent)
{
  setWindowTitle(tr("Tournament Mode"));

  m_on_button = new QRadioButton(tr("On"));
  m_off_button = new QRadioButton(tr("Off"));
  auto* mode_group = new QButtonGroup(this);
  mode_group->addButton(m_on_button);
  mode_group->addButton(m_off_button);

  auto* mode_row = new QHBoxLayout;
  mode_row->addWidget(m_on_button);
  mode_row->addWidget(m_off_button);
  mode_row->addStretch();

  m_mode_text = new QLabel;
  m_mode_text->setWordWrap(true);

  m_best_of_3_button = new QRadioButton(tr("Best of 3"));
  m_best_of_5_button = new QRadioButton(tr("Best of 5"));
  auto* format_group = new QButtonGroup(this);
  format_group->addButton(m_best_of_3_button);
  format_group->addButton(m_best_of_5_button);

  auto* format_row = new QHBoxLayout;
  format_row->addWidget(m_best_of_3_button);
  format_row->addWidget(m_best_of_5_button);
  format_row->addStretch();

  m_format_text = new QLabel;
  m_format_text->setWordWrap(true);

  m_format_widget = new QWidget;
  auto* format_layout = new QVBoxLayout;
  format_layout->setContentsMargins(0, 0, 0, 0);
  format_layout->addLayout(format_row);
  format_layout->addWidget(m_format_text);
  m_format_widget->setLayout(format_layout);

  auto* button_box = new QDialogButtonBox(QDialogButtonBox::Close);
  connect(button_box, &QDialogButtonBox::rejected, this, &QDialog::reject);

  auto* layout = new QVBoxLayout;
  layout->addLayout(mode_row);
  layout->addWidget(m_mode_text);
  layout->addWidget(m_format_widget);
  layout->addStretch();
  layout->addWidget(button_box);
  setLayout(layout);
  setMinimumWidth(420);

  m_on_button->setChecked(s_tournament_on);
  m_off_button->setChecked(!s_tournament_on);
  m_best_of_3_button->setChecked(s_best_of != 5);
  m_best_of_5_button->setChecked(s_best_of == 5);

  connect(m_on_button, &QRadioButton::toggled, this, &TournamentDialog::Update);
  connect(m_best_of_3_button, &QRadioButton::toggled, this, &TournamentDialog::Update);
  Update();
}

int TournamentDialog::BestOf()
{
  return s_tournament_on ? s_best_of : 0;
}

void TournamentDialog::Update()
{
  s_tournament_on = m_on_button->isChecked();
  s_best_of = m_best_of_5_button->isChecked() ? 5 : 3;

  m_mode_text->setText(s_tournament_on ?
                           tr("Sets are played as if in a tournament/ranked setting: Stage "
                              "striking, stage bans, MK clause, etc.") :
                           tr("Play however you like."));
  m_format_text->setText(s_best_of == 5 ? tr("Sets are played in a best 3/5 format.") :
                                          tr("Sets are played in a best 2/3 format."));
  m_format_widget->setVisible(s_tournament_on);
  adjustSize();
}
