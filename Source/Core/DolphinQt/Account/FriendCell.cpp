// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/FriendCell.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <QAbstractItemView>
#include <QColor>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHelpEvent>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLatin1Char>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPen>
#include <QPointF>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QToolTip>
#include <QVariant>
#include <QWidget>

#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/HomeLook.h"

namespace
{
using HomeLook::CELL_BETWEEN;
using HomeLook::CELL_PAD;
using HomeLook::CELL_SIDE;

// A button is a circle this wide, with this much between two of them and above and below one.
constexpr int BUTTON = 24;
constexpr int BUTTON_GAP = 6;
constexpr int BUTTON_PAD = 3;
// Above and below the name: a cell is only as tall as the name needs.
constexpr int TEXT_PAD = 5;
// Between the name and the quiet words behind it.
constexpr int WORDS_GAP = 10;
// A button's shapes are drawn on a square this wide, then brought to the button's size.
constexpr double DRAWN = 24.0;
constexpr double OFF_OPACITY = 0.4;
// The number on the message bubble: its height and letters in pixels, and the largest one shown.
constexpr int COUNT_HEIGHT = 15;
constexpr int COUNT_LETTERS = 11;
constexpr int COUNT_MOST = 9;
// The avatar at the cell's left, at its picture's own size: this much above and below it (the
// cell is as tall as that needs), and this much between it and the name.
constexpr int AVATAR = AvatarArt::SIDE;
constexpr int AVATAR_PAD = 4;
constexpr int AVATAR_GAP = 8;

// The names: the list's own letters, bold.
QFont NameFont(const QFont& font)
{
  QFont bold = font;
  bold.setBold(true);
  return bold;
}

int ShownMask(const QModelIndex& index, size_t buttons)
{
  const int all = static_cast<int>((1u << buttons) - 1u);
  const QVariant kept = index.data(FriendCell::SHOWN_ROLE);
  return kept.isValid() ? (kept.toInt() & all) : all;
}

bool IsCell(const QModelIndex& index)
{
  return index.isValid() && !index.data(FriendCell::NAME_ROLE).toString().isEmpty();
}
}  // namespace

FriendCell::FriendCell(QListWidget* list, std::vector<Button> buttons, bool stretch)
    : QStyledItemDelegate(list), m_list(list), m_buttons(std::move(buttons)), m_stretch(stretch)
{
  list->setItemDelegate(this);
  // The row and the button under the mouse are drawn so.
  list->setMouseTracking(true);
  list->viewport()->setMouseTracking(true);
  list->viewport()->setAttribute(Qt::WA_Hover);
  // The buttons' presses, hover help and keys. This object is not an editor's filter here: the
  // lists have nothing to edit.
  list->installEventFilter(this);
  list->viewport()->installEventFilter(this);
  // The avatars' pictures came from the disc: the rows are drawn again.
  connect(AvatarArt::Instance(), &AvatarArt::Loaded, list->viewport(),
          qOverload<>(&QWidget::update));
}

void FriendCell::ShowUnread(QListWidget* list)
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  for (int row = 0; row < list->count(); ++row)
  {
    QListWidgetItem* const item = list->item(row);
    const QString name = item->data(NAME_ROLE).toString();
    const int unread = name.isEmpty() ? 0 : hooks->ChatUnread(name);
    if (item->data(COUNT_ROLE).toInt() == unread)
      continue;
    item->setData(COUNT_ROLE, unread);
    // For a screen reader.
    item->setData(Qt::AccessibleDescriptionRole,
                  unread > 0 ? tr("Unread messages: %1").arg(unread) : QString());
  }
}

void FriendCell::SetWords(const QStringList& words)
{
  m_words = words;
}

int FriendCell::CellWidth(const QFont& font) const
{
  const QFontMetrics names(NameFont(font));
  const QFontMetrics quiet(font);
  int words = 0;
  for (const QString& one : m_words)
    words = std::max(words, quiet.horizontalAdvance(one));
  return 2 * (CELL_SIDE + CELL_PAD) + AVATAR + AVATAR_GAP +
         names.horizontalAdvance(QString(NAME_LETTERS, QLatin1Char('M'))) +
         (words > 0 ? WORDS_GAP + words : 0) +
         static_cast<int>(m_buttons.size()) * (BUTTON + BUTTON_GAP);
}

int FriendCell::CellWidth() const
{
  return m_list ? CellWidth(m_list->font()) : 0;
}

QRectF FriendCell::CellRow(const QRect& row, const QFont& font) const
{
  QRectF place(row);
  if (!m_stretch)
    place.setWidth(std::min(place.width(), static_cast<double>(CellWidth(font))));
  return place;
}

QSize FriendCell::sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const
{
  // A sentence in place of the rows ("None of your friends are online.").
  if (!IsCell(index))
    return {200, option.fontMetrics.height() + 2 * TEXT_PAD};
  return {m_stretch ? 200 : CellWidth(option.font), RowHeight(option.font)};
}

int FriendCell::RowHeight(const QFont& font) const
{
  const QFontMetrics names(NameFont(font));
  // As tall as the avatar needs (the owner, 2026-12-25: "make cells taller to accomadate"); the
  // name and the buttons stand in the middle of that height.
  const int inside = std::max({names.height() + 2 * TEXT_PAD, AVATAR + 2 * AVATAR_PAD,
                               m_buttons.empty() ? 0 : BUTTON + 2 * BUTTON_PAD});
  // The panel is drawn one pixel inside its room.
  return inside + 2 * CELL_BETWEEN + 2;
}

int FriendCell::RowHeight() const
{
  return RowHeight(m_list->font());
}

std::vector<QRect> FriendCell::ButtonRects(const QRect& row, const QModelIndex& index,
                                           const QFont& font) const
{
  std::vector<QRect> rects(m_buttons.size());
  if (m_buttons.empty())
    return rects;
  const QRectF cell = CellRow(row, font);
  const int shown = ShownMask(index, m_buttons.size());
  int right = static_cast<int>(cell.right()) - CELL_SIDE - CELL_PAD;
  const int top = row.top() + (row.height() - BUTTON) / 2;
  for (size_t i = m_buttons.size(); i-- > 0;)
  {
    if ((shown & (1 << i)) == 0)
      continue;
    rects[i] = QRect(right - BUTTON, top, BUTTON, BUTTON);
    right -= BUTTON + BUTTON_GAP;
  }
  return rects;
}

int FriendCell::ButtonAt(const QPoint& position, QModelIndex* index) const
{
  if (!m_list || m_buttons.empty())
    return -1;
  const QModelIndex at = m_list->indexAt(position);
  if (index)
    *index = at;
  if (!IsCell(at))
    return -1;
  const std::vector<QRect> rects = ButtonRects(m_list->visualRect(at), at, m_list->font());
  for (size_t i = 0; i < rects.size(); ++i)
  {
    if (rects[i].contains(position))
      return static_cast<int>(i);
  }
  return -1;
}

bool FriendCell::IsOff(const QModelIndex& index, int button) const
{
  return (index.data(OFF_ROLE).toInt() & (1 << button)) != 0;
}

QString FriendCell::TipOf(const QModelIndex& index, int button) const
{
  if (button < 0 || static_cast<size_t>(button) >= m_buttons.size())
    return QString();
  const QStringList own = index.data(TIPS_ROLE).toStringList();
  if (button < own.size() && !own.at(button).isEmpty())
    return own.at(button);
  return m_buttons[static_cast<size_t>(button)].tip;
}

void FriendCell::SetHover(const QModelIndex& index, int button)
{
  const QPersistentModelIndex row(button >= 0 ? index : QModelIndex());
  if (row == m_hover_row && button == m_hover_button)
    return;
  m_hover_row = row;
  m_hover_button = button;
  if (m_list)
    m_list->viewport()->update();
}

void FriendCell::Press(const QModelIndex& index, int button)
{
  const QString name = index.data(NAME_ROLE).toString();
  if (name.isEmpty())
    return;
  // Told once this event is over: what is done about it may ask a question or fill the list
  // anew, and the row is gone then.
  QMetaObject::invokeMethod(
      this, [this, name, button] { emit Pressed(name, button); }, Qt::QueuedConnection);
}

bool FriendCell::KeyPressed(const QKeyEvent* event)
{
  if (!m_list || m_buttons.empty() || event->isAutoRepeat())
    return false;
  const Qt::KeyboardModifiers held = event->modifiers();
  if (held.testFlag(Qt::ShiftModifier) || held.testFlag(Qt::ControlModifier) ||
      held.testFlag(Qt::AltModifier) || held.testFlag(Qt::MetaModifier))
  {
    return false;
  }
  const int key = event->key() == Qt::Key_Enter ? static_cast<int>(Qt::Key_Return) : event->key();
  // The buttons of the one selected row.
  const QItemSelectionModel* const selection = m_list->selectionModel();
  if (!selection)
    return false;
  const QModelIndexList rows = selection->selectedIndexes();
  if (rows.size() != 1 || !IsCell(rows.first()))
    return false;
  const QModelIndex index = rows.first();
  const int shown = ShownMask(index, m_buttons.size());
  for (size_t i = 0; i < m_buttons.size(); ++i)
  {
    if (m_buttons[i].key == 0 || m_buttons[i].key != key || (shown & (1 << i)) == 0)
      continue;
    if (!IsOff(index, static_cast<int>(i)))
      Press(index, static_cast<int>(i));
    return true;
  }
  return false;
}

bool FriendCell::eventFilter(QObject* watched, QEvent* event)
{
  if (!m_list || (watched != m_list && watched != m_list->viewport()))
    return QStyledItemDelegate::eventFilter(watched, event);
  if (watched == m_list)
  {
    if (event->type() == QEvent::KeyPress)
      return KeyPressed(static_cast<const QKeyEvent*>(event));
    return false;
  }
  if (m_buttons.empty())
    return false;

  switch (event->type())
  {
  case QEvent::MouseMove:
  {
    QModelIndex index;
    const int button = ButtonAt(static_cast<QMouseEvent*>(event)->position().toPoint(), &index);
    SetHover(index, button);
    // While the mouse is down on a button the list selects nothing by its moves.
    return m_press_taken;
  }
  case QEvent::Leave:
    SetHover(QModelIndex(), -1);
    return false;
  case QEvent::MouseButtonPress:
  case QEvent::MouseButtonDblClick:
  {
    // On a button the list is told nothing: its double click (which invites, or accepts) is
    // not meant by two quick presses of a button. The second press of a double click presses
    // nothing either: the first one's answer may have put another row under the mouse, and
    // "accept" must not be sent twice.
    const auto* const mouse = static_cast<QMouseEvent*>(event);
    QModelIndex index;
    const int button = ButtonAt(mouse->position().toPoint(), &index);
    if (button < 0)
      return false;
    m_press_taken = true;
    m_down_row = QPersistentModelIndex();
    m_down_button = -1;
    if (mouse->button() == Qt::LeftButton)
    {
      m_list->setFocus(Qt::MouseFocusReason);
      // Where several rows can be selected (to invite them) a press of the bubble leaves the
      // selection as it is.
      if (m_list->selectionMode() == QAbstractItemView::SingleSelection)
        m_list->setCurrentIndex(index);
      if (event->type() == QEvent::MouseButtonPress && !IsOff(index, button))
      {
        m_down_row = QPersistentModelIndex(index);
        m_down_button = button;
      }
    }
    m_list->viewport()->update();
    return true;
  }
  case QEvent::MouseButtonRelease:
  {
    if (!m_press_taken)
      return false;
    m_press_taken = false;
    const QPersistentModelIndex down_row = m_down_row;
    const int down_button = m_down_button;
    m_down_row = QPersistentModelIndex();
    m_down_button = -1;
    QModelIndex index;
    const int button =
        ButtonAt(static_cast<QMouseEvent*>(event)->position().toPoint(), &index);
    m_list->viewport()->update();
    // Pressed: let go over the button it went down on.
    if (down_button >= 0 && button == down_button && down_row.isValid() && down_row == index &&
        !IsOff(index, button))
    {
      Press(index, button);
    }
    return true;
  }
  case QEvent::ToolTip:
  {
    const auto* const help = static_cast<QHelpEvent*>(event);
    QModelIndex index;
    const int button = ButtonAt(help->pos(), &index);
    if (button < 0)
      return false;
    const QString tip = TipOf(index, button);
    if (tip.isEmpty())
    {
      QToolTip::hideText();
      return true;
    }
    const std::vector<QRect> rects =
        ButtonRects(m_list->visualRect(index), index, m_list->font());
    // A tool tip takes what looks like markup for markup: escaped, so it is plain text.
    QToolTip::showText(help->globalPos(),
                       QStringLiteral("<qt>") + tip.toHtmlEscaped() + QStringLiteral("</qt>"),
                       m_list->viewport(), rects[static_cast<size_t>(button)]);
    return true;
  }
  default:
    return false;
  }
}

void FriendCell::PaintButton(QPainter* painter, const QRect& place, Icon icon, bool off,
                             bool hovered, bool down, const QColor& window,
                             const QColor& letters) const
{
  // The same green and red in both themes: they say what the button does.
  const QColor green(46, 160, 67);
  const QColor red(214, 57, 57);
  const QColor white(255, 255, 255);
  // The quiet round buttons: their shape says what they do, not their colour.
  const bool neutral = icon == Icon::PersonMinus || icon == Icon::Message;

  painter->save();
  if (off)
    painter->setOpacity(OFF_OPACITY);

  // The round button.
  QColor fill = icon == Icon::Check ? green :
                icon == Icon::Cross ? red :
                                      HomeLook::Mix(window, letters, 0.10);
  if (!off && down)
    fill = neutral ? HomeLook::Mix(window, letters, 0.30) : fill.darker(125);
  else if (!off && hovered)
    fill = neutral ? HomeLook::Mix(window, letters, 0.20) : fill.lighter(118);
  painter->setBrush(fill);
  if (neutral)
    painter->setPen(QPen(HomeLook::Mix(window, letters, hovered && !off ? 0.60 : 0.35), 1.0));
  else
    painter->setPen(Qt::NoPen);
  painter->drawEllipse(QRectF(place).adjusted(0.5, 0.5, -0.5, -0.5));

  // Its shapes, on a square DRAWN wide.
  painter->translate(place.topLeft());
  painter->scale(place.width() / DRAWN, place.height() / DRAWN);
  const auto stroke = [](const QColor& color, double width) {
    QPen pen(color, width);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    return pen;
  };
  if (icon == Icon::Check)
  {
    QPainterPath mark;
    mark.moveTo(6.6, 12.6);
    mark.lineTo(10.4, 16.4);
    mark.lineTo(17.4, 8.2);
    painter->setBrush(Qt::NoBrush);
    painter->setPen(stroke(white, 2.6));
    painter->drawPath(mark);
  }
  else if (icon == Icon::Cross)
  {
    painter->setBrush(Qt::NoBrush);
    painter->setPen(stroke(white, 2.6));
    painter->drawLine(QPointF(8.0, 8.0), QPointF(16.0, 16.0));
    painter->drawLine(QPointF(16.0, 8.0), QPointF(8.0, 16.0));
  }
  else if (icon == Icon::Message)
  {
    // A speech bubble with its tail at the lower left, and three dots in it.
    QPainterPath bubble;
    bubble.addRoundedRect(QRectF(5.0, 6.0, 14.0, 9.6), 3.4, 3.4);
    QPainterPath tail;
    tail.moveTo(7.6, 14.6);
    tail.lineTo(7.6, 19.2);
    tail.lineTo(12.6, 14.6);
    tail.closeSubpath();
    painter->setPen(Qt::NoPen);
    painter->setBrush(letters);
    painter->drawPath(bubble.united(tail));
    painter->setBrush(fill);
    for (const double x : {8.6, 12.0, 15.4})
      painter->drawEllipse(QPointF(x, 10.8), 1.05, 1.05);
  }
  else
  {
    // The person: a head over shoulders, left of the middle; its sign stands at the top right.
    HomeLook::DrawPerson(painter, letters);
    // A small red minus (the owner, 2026-12-25: "a person with a minus").
    painter->setBrush(Qt::NoBrush);
    painter->setPen(stroke(red, 2.4));
    painter->drawLine(QPointF(15.4, 8.5), QPointF(21.4, 8.5));
  }
  painter->restore();
}

// The number of unread messages at the bubble's top right corner.
void FriendCell::PaintCount(QPainter* painter, const QRect& button, int count, const QFont& font)
{
  QFont small = font;
  small.setBold(true);
  small.setPixelSize(COUNT_LETTERS);
  const QString text = count > COUNT_MOST ? tr("%1+").arg(COUNT_MOST) : QString::number(count);
  const double width =
      std::max<double>(COUNT_HEIGHT, QFontMetrics(small).horizontalAdvance(text) + 7);
  // Its right end stays within the gap to the next button.
  const QRectF place(button.right() + 1 + BUTTON_GAP - 1 - width, button.top() - 5, width,
                     COUNT_HEIGHT);
  painter->save();
  painter->setPen(Qt::NoPen);
  painter->setBrush(QColor(214, 57, 57));
  painter->drawRoundedRect(place, COUNT_HEIGHT / 2.0, COUNT_HEIGHT / 2.0);
  painter->setFont(small);
  painter->setPen(QColor(255, 255, 255));
  painter->drawText(place, Qt::AlignCenter, text);
  painter->restore();
}

void FriendCell::paint(QPainter* painter, const QStyleOptionViewItem& option,
                       const QModelIndex& index) const
{
  painter->save();
  painter->setClipRect(option.rect);
  painter->setRenderHint(QPainter::Antialiasing);

  // The window's colours, not the list's own: the rule that makes a list see-through also turns
  // its own Window colour into "nothing" (as the Spectate window's rows do it).
  const QPalette colors = option.widget ? option.widget->window()->palette() : option.palette;
  const int flags = static_cast<int>(Qt::AlignVCenter) | static_cast<int>(Qt::AlignLeft) |
                    static_cast<int>(Qt::TextSingleLine);

  if (!IsCell(index))
  {
    // A sentence, not a friend: quiet words and no panel.
    const QColor text = colors.color(QPalette::Active, QPalette::WindowText);
    const QColor window = colors.color(QPalette::Active, QPalette::Window);
    const QRectF place = QRectF(option.rect).adjusted(CELL_SIDE + CELL_PAD, 0,
                                                      -(CELL_SIDE + CELL_PAD), 0);
    painter->setFont(option.font);
    painter->setPen(HomeLook::Mix(text, window, 0.30));
    painter->drawText(place, flags,
                      option.fontMetrics.elidedText(index.data(Qt::DisplayRole).toString(),
                                                    Qt::ElideRight,
                                                    static_cast<int>(place.width())));
    painter->restore();
    return;
  }

  const HomeLook::Cell cell =
      HomeLook::PaintCell(painter, CellRow(option.rect, option.font), colors,
                          option.state.testFlag(QStyle::State_Selected),
                          option.state.testFlag(QStyle::State_MouseOver));
  // The avatar, on whole pixels so that its picture stays sharp; the name begins right of it.
  const double avatar_left = std::floor(cell.panel.left() + CELL_PAD);
  const double avatar_top = std::floor(cell.panel.top() + (cell.panel.height() - AVATAR) / 2.0);
  const QVariant avatar = index.data(AVATAR_ROLE);
  AvatarArt::Instance()->Paint(painter, QPointF(avatar_left, avatar_top),
                               avatar.isValid() ? avatar.toInt() : 0, colors);
  const double left = avatar_left + AVATAR + AVATAR_GAP;
  double right = cell.panel.right() - CELL_PAD;

  // The buttons, at the right.
  const std::vector<QRect> rects = ButtonRects(option.rect, index, option.font);
  const bool hover_row = m_hover_row.isValid() && m_hover_row == index;
  const bool down_row = m_down_row.isValid() && m_down_row == index;
  for (size_t i = 0; i < rects.size(); ++i)
  {
    if (rects[i].isEmpty())
      continue;
    const int button = static_cast<int>(i);
    PaintButton(painter, rects[i], m_buttons[i].icon, IsOff(index, button),
                hover_row && m_hover_button == button, down_row && m_down_button == button,
                cell.window, cell.letters);
    if (const int count = index.data(COUNT_ROLE).toInt();
        count > 0 && m_buttons[i].icon == Icon::Message)
    {
      PaintCount(painter, rects[i], count, option.font);
    }
    right = std::min(right, static_cast<double>(rects[i].left() - BUTTON_GAP));
  }

  // The name, bold, and the quiet words behind it. Each is cut to its room; the name has at
  // least half of it.
  const QFont name_font = NameFont(option.font);
  const QFontMetrics names(name_font);
  const QFontMetrics quiet(option.font);
  const QString name = index.data(NAME_ROLE).toString();
  const QString words = index.data(WORDS_ROLE).toString();
  const double room = std::max(0.0, right - left);
  const double words_room = words.isEmpty() ? 0.0 : quiet.horizontalAdvance(words) + WORDS_GAP;
  const double name_room = std::max(room - words_room, room / 2);
  const QString name_shown = names.elidedText(name, Qt::ElideRight, static_cast<int>(name_room));
  painter->setFont(name_font);
  painter->setPen(cell.letters);
  painter->drawText(QRectF(left, cell.panel.top(), name_room, cell.panel.height()), flags,
                    name_shown);
  const double words_left = left + names.horizontalAdvance(name_shown) + WORDS_GAP;
  if (!words.isEmpty() && right - words_left > WORDS_GAP)
  {
    painter->setFont(option.font);
    painter->setPen(cell.quiet);
    painter->drawText(QRectF(words_left, cell.panel.top(), right - words_left,
                             cell.panel.height()),
                      flags,
                      quiet.elidedText(words, Qt::ElideRight,
                                       static_cast<int>(right - words_left)));
  }

  painter->restore();
}
