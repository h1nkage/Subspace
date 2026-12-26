// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QDialog>
#include <QImage>
#include <QList>
#include <QPixmap>
#include <QString>

class QAction;
class QBoxLayout;
class QEvent;
class QLabel;
class QListWidget;
class QObject;
class QPaintEvent;
class QWidget;

// What the account's windows share: the home screen's look, as the Spectate window has it
// (DolphinQt/HomeLook.h, DolphinQt/NetPlay/WatchDialog.cpp).
namespace AccountLook
{
// A window with the home screen's background picture. What stands in it stands on
// HomeLook::Panel.
class Window : public QDialog
{
public:
  explicit Window(QWidget* parent = nullptr);

protected:
  void paintEvent(QPaintEvent* event) override;
  void changeEvent(QEvent* event) override;

private:
  QImage m_light;
  QPixmap m_back;
  bool m_back_warm = false;
};

// The window's name in the letters of the home screen's buttons, as the Spectate window's.
QWidget* NewTitle(const QString& text);

// A button as the Spectate window's (RaisedButton, flat) at the end of `layout`. The action it
// returns belongs to `owner`: connect to its triggered(), and enable, rename, show or hide the
// button by it (hiding works once the layout stands in a window).
QAction* AddButton(QBoxLayout* layout, QObject* owner, const QString& text);

// The width these buttons (the actions AddButton returned) need side by side with `spacing`
// between them, whether they are shown now or not: a window that is at least this wide, plus its
// margins, cuts none of their names.
int ButtonsWidth(const QList<QAction*>& buttons, int spacing);

// Makes `window` at least as high as what stands in it needs at the window's width. A window
// with wrapped lines does not grow by itself when a line or a row is added while it is shown:
// its edit boxes were squeezed instead.
void FitHeight(QWidget* window);

// A list that stands on a panel: no frame and no filled background of its own.
void OnPanel(QListWidget* list, const QString& name);

// A line of plain text on a panel, wrapped. Names from the server are never read as markup.
QLabel* NewLine(const QString& name);
}  // namespace AccountLook
