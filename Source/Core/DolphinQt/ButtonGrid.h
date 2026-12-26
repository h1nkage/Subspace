// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include <QAbstractButton>
#include <QList>
#include <QPixmap>
#include <QWidget>

#include "DolphinQt/HomePicture.h"

class GrownPicture;
class QAction;
class QLabel;

// A raised button for a QAction: its text, picture, tooltip and enabled state, in the colors of the
// current palette. The home screen's ones have the name inside and the picture standing on the upper
// edge, in the sizes SetLook gives; a flat one is small, for a bar, with the picture beside the name.
class RaisedButton final : public QAbstractButton
{
  Q_OBJECT

public:
  explicit RaisedButton(QAction* action, bool flat = false, QWidget* parent = nullptr);

  // The largest letters, in pixels, with which the name fits a face of this size. A name of more
  // words may take more lines on a face that is not broad.
  int NameSizeFor(QSizeF face) const;
  // The picture's size, how much of it stands above the face, and the letters, all in pixels; whether
  // the name is as the font draws it, its small capitals thinner than the large ones;
  // where the picture's lowest drawn point goes, as a part of its size (0: as it is); how much larger
  // than that size it is drawn; and the room above it, which is a part of `above`.
  void SetLook(double picture, double above, int name_size, bool plain_name, double foot, double larger,
               double headroom);
  // A flat button in the size of the home screen's large ones ("With Friends"): larger letters,
  // drawn as those are, on a face as much higher.
  void SetLarge();
  // Dark violet glass, in a warm light with the tint Cove, for the disc's picture behind it, instead of the palette's colors.
  void SetViolet(bool violet);
  // The text is a user's name: drawn as typed, not in small capitals.
  void SetTyped(bool typed);
  // A red dot at the face's upper right corner: something new waits behind this button. `why`: for
  // a screen reader. Empty: no dot.
  void SetDot(const QString& why);
  // The widget's place for a face there (the shadow and the picture stand out of the face).
  static QRect PlaceFor(const QRectF& face, double above);

  // While the mouse is over a button of the home screen its picture is larger, and drawn by the home
  // screen above all buttons: within GrownRect, in this widget's coordinates.
  void SetGrown(bool grown);
  bool IsGrown() const { return m_grown; }
  QRect GrownRect() const;
  void PaintGrown(QPainter* painter) const;

  QSize sizeHint() const override;
  QSize minimumSizeHint() const override;

signals:
  void PictureChanged();

protected:
  void paintEvent(QPaintEvent* event) override;
  void focusInEvent(QFocusEvent* event) override;
  void changeEvent(QEvent* event) override;
  bool event(QEvent* event) override;

private:
  void TakeAction();
  void PaintViolet();
  void PaintDot(QPainter* painter, const QRectF& face) const;

  QAction* const m_action;
  const bool m_flat;
  bool m_large = false;
  double m_picture = 0;
  double m_above = 0;
  int m_name_size = 12;
  double m_foot = 0;
  double m_larger = 1;
  double m_headroom = 0;
  bool m_plain_name = false;
  bool m_typed = false;
  bool m_violet = false;
  bool m_dot = false;
  bool m_grown = false;
  bool m_by_keyboard = false;  // the focus came with the Tab key: only then it is shown
};

// The main window's home screen: a button for each action at its own place, and behind them the
// pictures from the Brawl disc, or without a disc the message that asks for one.
class ButtonGrid final : public QWidget
{
  Q_OBJECT

public:
  explicit ButtonGrid(const QList<QAction*>& actions, QWidget* parent = nullptr);

  QSize sizeHint() const override;

  void SetMessage(const QString& message);
  // Until this is called it looks as with a disc whose pictures are not there yet.
  void SetDisc(bool found, const HomePicture& picture);
  // The dot on the Friends List button (RaisedButton::SetDot).
  void SetFriendsDot(const QString& why);

  // For what else stands on the home screen in its buttons' style (the name button): how large
  // the drawing is shown, and whether the buttons are the violet ones (a disc was found).
  double Scale() const;
  bool Disc() const { return m_disc; }

signals:
  void MessageDoubleClicked();
  // The buttons were placed anew (the size changed) or changed their style.
  void LookChanged();

protected:
  void paintEvent(QPaintEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;
  void changeEvent(QEvent* event) override;
  void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
  struct Entry
  {
    QAction* action;
    RaisedButton* button;
  };

  // From the drawing's units to this widget's pixels.
  QRectF Placed(const QRectF& place) const;
  void Arrange();

  std::vector<Entry> m_entries;
  QLabel* m_message;
  GrownPicture* m_grown;
  bool m_disc = true;
  HomePicture m_picture;
  QImage m_light;  // the app's own background picture, shown with or without a disc
  QPixmap m_back;  // the background at this size
  bool m_back_warm = false;  // and whether it has the tint
};
