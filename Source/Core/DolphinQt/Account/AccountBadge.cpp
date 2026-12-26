// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/AccountBadge.h"

#include <algorithm>
#include <cmath>

#include <QAction>
#include <QCoreApplication>
#include <QFontMetrics>
#include <QRect>
#include <QRectF>

#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/HomeLook.h"

namespace
{
// From the home screen's edges.
constexpr int MARGIN = 10;
// The name's letters where the home screen is shown at its drawing's own size: about those of
// its small buttons (Friends List, Spectate, Ladder). They follow the home screen's size.
constexpr double LETTERS = 14;
constexpr int LEAST_LETTERS = 11;
// The face around the name, in parts of the letters' size; and its least width in heights, so
// that the name always stands on one line (a face broader than 1.5 heights).
constexpr double FACE_HEIGHT = 2.1;
constexpr double FACE_SIDES = 1.8;
constexpr double LEAST_BROAD = 2.0;
// The letters are drawn a little wider than the font says (HomeLook::DrawLines).
constexpr double DRAWN_WIDER = 1.1;
// Where a home button's face begins under its widget's top when no picture stands on it.
constexpr double FACE_TOP = 3;

QString Words(const char* text)
{
  return QCoreApplication::translate("AccountBadge", text);
}
}  // namespace

AccountBadge::AccountBadge(ButtonGrid* home) : QWidget(home), m_home(home)
{
  // Nothing of its own is drawn: only the button.
  HomeLook::SeeThrough(this, QStringLiteral("account_badge"));

  // The name is the button's own text. A name can hold "&": it must not become a shortcut mark.
  m_open = new QAction(this);
  m_open->setToolTip(Words("Change your name, add a password to it, or sign out."));
  m_button = new RaisedButton(m_open, false, this);

  AccountHooks* const hooks = AccountHooks::Instance();
  QObject::connect(m_open, &QAction::triggered, this,
                   [this, hooks] { hooks->ShowAccountWindow(window()); });
  QObject::connect(hooks, &AccountHooks::Changed, this, [this] { Update(); });
  // The home screen was resized, or its buttons changed their style (a disc was found or lost).
  if (home)
    QObject::connect(home, &ButtonGrid::LookChanged, this, [this] { Place(); });
  Update();
}

void AccountBadge::Update()
{
  // "<name>", or "<name> (guest)" for a name without a password.
  QString shown = AccountHooks::Instance()->NameShown();
  shown.replace(QLatin1Char('&'), QStringLiteral("&&"));
  m_open->setText(shown);
  // "Choose name" is no user's name: it keeps the letters of its neighbours.
  m_button->SetTyped(AccountHooks::HasName());
  Place();
}

void AccountBadge::Place()
{
  if (!m_home)
    return;
  const int letters =
      std::max(LEAST_LETTERS, static_cast<int>(std::lround(LETTERS * m_home->Scale())));
  const QFontMetrics metrics(AccountHooks::HasName() ? HomeLook::TypedFont(letters) :
                                                       HomeLook::NameFont(letters));
  // "&&" is drawn as one "&".
  QString drawn = m_button->text();
  drawn.replace(QStringLiteral("&&"), QStringLiteral("&"));
  const double face_height = std::round(letters * FACE_HEIGHT);
  const double face_width =
      std::max(std::ceil(metrics.horizontalAdvance(drawn) * DRAWN_WIDER +
                         letters * FACE_SIDES),
               std::ceil(face_height * LEAST_BROAD));
  // As the home screen does it for its own buttons: no picture, so nothing stands above the face.
  m_button->SetViolet(m_home->Disc());
  m_button->SetLook(0, 0, letters, false, 0, 1, FACE_TOP);
  const QRect place = RaisedButton::PlaceFor(QRectF(0, 0, face_width, face_height), 0);
  resize(place.size());
  m_button->setGeometry(0, 0, place.width(), place.height());
  // The bottom left corner (owner's layout).
  move(MARGIN, m_home->height() - height() - MARGIN);
  raise();
}
