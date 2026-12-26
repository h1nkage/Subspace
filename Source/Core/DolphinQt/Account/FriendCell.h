// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include <QColor>
#include <QModelIndex>
#include <QPersistentModelIndex>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QRectF>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QStyledItemDelegate>

class QEvent;
class QFont;
class QKeyEvent;
class QListWidget;
class QObject;
class QPainter;
class QStyleOptionViewItem;

// One friend as a panel of its own ("cell"), as a game of the Spectate window is one
// (HomeLook::PaintCell): the rows of Online Now, and of the Friends List's two tabs. A cell holds
// the name, quiet words behind it (what the friend is doing) and, at its right, round buttons
// that are drawn as shapes: no letters of a font, so they look the same on every PC.
//
// The list stays a QListWidget: selection, the keyboard's up and down, the double click and the
// selected rows of an invitation to several friends are the list's own. What a row shows comes
// from its item:
//   NAME_ROLE   the friend's name. A row without one is a plain sentence, not a cell.
//   WORDS_ROLE  the quiet words behind the name; may be empty.
//   SHOWN_ROLE  which buttons this row has (bit n: button n); not set: all of them.
//   OFF_ROLE    which of them are switched off (bit n: button n); not set: none.
//   TIPS_ROLE   a QStringList, one hover help per button, in place of the button's own; an empty
//               one keeps the button's own.
// A button is pressed with the mouse, or with its key while its row is the selected one.
class FriendCell final : public QStyledItemDelegate
{
  Q_OBJECT

public:
  static constexpr int NAME_ROLE = Qt::UserRole;
  static constexpr int WORDS_ROLE = Qt::UserRole + 8;
  static constexpr int SHOWN_ROLE = Qt::UserRole + 9;
  static constexpr int OFF_ROLE = Qt::UserRole + 10;
  static constexpr int TIPS_ROLE = Qt::UserRole + 11;
  // The avatar's number (the owner, 2026-12-25): its picture stands left of the name, at its own
  // size. Not set: .000.
  static constexpr int AVATAR_ROLE = Qt::UserRole + 12;
  // The number of this friend's messages not read yet, on the message bubble; none or 0: nothing.
  static constexpr int COUNT_ROLE = Qt::UserRole + 13;

  // The room a cell keeps for a name: this many letters of the names' font (the longest name
  // that can be registered has AccountSettings::NAME_MOST; the owner asked for 30).
  static constexpr int NAME_LETTERS = 30;

  enum class Icon
  {
    Check,        // a white check mark on green
    Cross,        // a white X on red
    PersonMinus,  // a person with a small red minus ("Remove")
    // A message bubble (the owner, 2026-12-25: "to the left of the person with minus button", and
    // "far right of the cell" in Online Now), with the row's COUNT_ROLE on it.
    Message,
  };

  struct Button
  {
    Icon icon;
    // The hover help.
    QString tip;
    // The key that presses it for the selected row (a Qt::Key); 0 for none. Qt::Key_Return
    // stands for Enter too.
    int key = 0;
  };

  // Becomes the delegate of `list`, and its child. The buttons stand at the cell's right in this
  // order, the last one furthest right. `stretch`: a cell is as wide as the list; without it, as
  // wide as CellWidth() at most.
  explicit FriendCell(QListWidget* list, std::vector<Button> buttons = {}, bool stretch = true);

  // Puts the number of unread messages of each row's friend on its bubble (AccountHooks counts).
  static void ShowUnread(QListWidget* list);

  // The quiet words a row of this list can have: a cell keeps room for the widest of them.
  void SetWords(const QStringList& words);
  // The width of a cell that holds a name of NAME_LETTERS letters, the widest words and the
  // buttons, with the room around it in its row.
  int CellWidth() const;
  // The height of a row with a cell in it: a list makes room for whole rows with it.
  int RowHeight() const;

  QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;
  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override;

signals:
  // Button `button` (its place in the constructor's list) of the row with this name was pressed.
  // It comes after the mouse's or the key's own event is over.
  void Pressed(const QString& name, int button);

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  // The row's panel room: the row itself, or less wide without `stretch`.
  QRectF CellRow(const QRect& row, const QFont& font) const;
  int CellWidth(const QFont& font) const;
  int RowHeight(const QFont& font) const;
  // Where each button of this row is; an empty one for a button the row does not have.
  std::vector<QRect> ButtonRects(const QRect& row, const QModelIndex& index,
                                 const QFont& font) const;
  // The button at `position` of the list's inside, or -1; `index` is the row there.
  int ButtonAt(const QPoint& position, QModelIndex* index) const;
  bool IsOff(const QModelIndex& index, int button) const;
  QString TipOf(const QModelIndex& index, int button) const;
  void SetHover(const QModelIndex& index, int button);
  void Press(const QModelIndex& index, int button);
  bool KeyPressed(const QKeyEvent* event);
  static void PaintCount(QPainter* painter, const QRect& button, int count, const QFont& font);
  void PaintButton(QPainter* painter, const QRect& place, Icon icon, bool off, bool hovered,
                   bool down, const QColor& window, const QColor& letters) const;

  QPointer<QListWidget> m_list;
  const std::vector<Button> m_buttons;
  const bool m_stretch;
  QStringList m_words;

  // The button under the mouse, and the one the mouse went down on.
  QPersistentModelIndex m_hover_row;
  int m_hover_button = -1;
  QPersistentModelIndex m_down_row;
  int m_down_button = -1;
  // The mouse went down on a button (switched off or not): the list is not told of that press,
  // nor of its release.
  bool m_press_taken = false;
};
