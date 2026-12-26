// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QAbstractButton>
#include <QMargins>
#include <QPoint>
#include <QPointer>

#include "DolphinQt/Account/AccountLook.h"

class QEvent;
class QKeyEvent;
class QLabel;
class QObject;
class QPaintEvent;
class QResizeEvent;
class QScrollArea;
class QShowEvent;
class QTimer;
class QWidget;

// The avatar window (the owner, 2026-12-25): all 80 pictures at their own size, TEN across and
// EIGHT rows, .000 to .078 in order and .999 last. The player's own is marked; a click on one (or
// Enter on it) makes it the avatar and closes the window. It is a window of its own beside the
// Profile window, not a menu: the app and the Profile window can be moved, resized, maximised and
// minimised while it is open. It is never wider or narrower than its ten pictures and never scales
// them; when it is not high enough for eight rows it scrolls. It follows the Profile window when
// that is moved, stays on the screen, and closes with it.
class AvatarPicker final : public AccountLook::Window
{
  Q_OBJECT

public:
  // `owner`: the Profile window it belongs to.
  explicit AvatarPicker(QWidget* owner);

  // Shows it beside its Profile window, or brings it to the front.
  void Open();

protected:
  void showEvent(QShowEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  class Grid;

  // The words in place of the pictures while there is no disc, or the pictures.
  void Update();
  // The window's width for its ten pictures, with the scroll bar's when it scrolls; its height
  // between two rows and all eight.
  void Fit();
  // The frame the system puts around this window's inside.
  QMargins Frame() const;
  // As high as all eight rows, or as the screen allows.
  void Grow();
  // Beside the Profile window, on the screen.
  void Place();
  void KeepOnScreen();
  void Choose(int number);

  QPointer<QWidget> m_owner;
  QScrollArea* m_scroll;
  Grid* m_grid;
  QLabel* m_words;
  QTimer* m_retry;
  QPoint m_owner_at;
  bool m_fitting = false;
};

// The player's own avatar in a Profile window, at the picture's own size: a button. A click, or
// Space or Enter while it has the keyboard, opens the avatar window. The mouse is a pointing hand
// over it. It cannot be pressed until the disc's pictures are read.
class AvatarButton final : public QAbstractButton
{
  Q_OBJECT

public:
  explicit AvatarButton(QWidget* parent = nullptr);

  QSize sizeHint() const override;
  QSize minimumSizeHint() const override;

protected:
  void paintEvent(QPaintEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;
  void showEvent(QShowEvent* event) override;
  bool event(QEvent* event) override;

private:
  // Whether it can be pressed now.
  void TakeReady();

  QPointer<AvatarPicker> m_picker;
  // Looks for the disc again while the window is open.
  QTimer* m_retry;
  // The keyboard's place came here by the keyboard.
  bool m_by_keys = false;
};
