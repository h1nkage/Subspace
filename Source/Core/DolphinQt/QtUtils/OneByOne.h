// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QAbstractItemView>
#include <QEvent>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QModelIndex>
#include <QMouseEvent>

// A list (`View`: QListView or QListWidget, with ExtendedSelection) whose rows are selected one by
// one: a click selects one row, Ctrl and a click adds or takes away one (the owner, 2026-12-25, for
// Online Now: "remove shift and drag selections"; the Spectate window's games follow the same
// rule). So there is an order in which they were selected. Shift, dragging and Ctrl+A select
// nothing. The arrow keys move the one selection; Ctrl+Space does what Ctrl and a click do.
template <typename View>
class OneByOne final : public View
{
public:
  void selectAll() override {}

protected:
  QItemSelectionModel::SelectionFlags selectionCommand(const QModelIndex& index,
                                                       const QEvent* event) const override
  {
    using Model = QItemSelectionModel;
    if (!event)
      return index.isValid() ? Model::ClearAndSelect : Model::NoUpdate;
    switch (event->type())
    {
    case QEvent::MouseButtonPress:
    {
      const auto* const mouse = static_cast<const QMouseEvent*>(event);
      if (mouse->button() != Qt::LeftButton || mouse->modifiers().testFlag(Qt::ShiftModifier))
        return Model::NoUpdate;
      if (mouse->modifiers().testFlag(Qt::ControlModifier))
        return index.isValid() ? Model::Toggle : Model::NoUpdate;
      return index.isValid() ? Model::ClearAndSelect : Model::Clear;
    }
    case QEvent::KeyPress:
    {
      const auto* const key = static_cast<const QKeyEvent*>(event);
      if (!index.isValid() || key->modifiers().testFlag(Qt::ShiftModifier))
        return Model::NoUpdate;
      if (key->modifiers().testFlag(Qt::ControlModifier))
        return key->key() == Qt::Key_Space ? Model::Toggle : Model::NoUpdate;
      return Model::ClearAndSelect;
    }
    default:
      return Model::NoUpdate;
    }
  }

  void mouseMoveEvent(QMouseEvent* event) override
  {
    if (event->buttons() != Qt::NoButton)
      event->accept();
    else
      View::mouseMoveEvent(event);
  }

  void keyPressEvent(QKeyEvent* event) override
  {
    // With Shift the keys that move through the list would select a range.
    switch (event->key())
    {
    case Qt::Key_Up:
    case Qt::Key_Down:
    case Qt::Key_Left:
    case Qt::Key_Right:
    case Qt::Key_Home:
    case Qt::Key_End:
    case Qt::Key_PageUp:
    case Qt::Key_PageDown:
    case Qt::Key_Space:
      if (event->modifiers().testFlag(Qt::ShiftModifier))
      {
        event->accept();
        return;
      }
      break;
    default:
      break;
    }
    View::keyPressEvent(event);
  }
};
