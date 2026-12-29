// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/HomeLook.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <QAbstractButton>
#include <QApplication>
#include <QChar>
#include <QEvent>
#include <QFontMetrics>
#include <QFontMetricsF>
#include <QImage>
#include <QMessageBox>
#include <QPaintDevice>
#include <QPainter>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QPalette>
#include <QPen>
#include <QPixmap>
#include <QString>
#include <QStringList>
#include <QStyle>
#include <QTransform>
#include <QVariant>

#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/NameFit.h"
#include "DolphinQt/HomePicture.h"

namespace HomeLook
{
QColor Tint(bool warm, int red, int green, int blue, int alpha)
{
  if (!warm)
    return QColor(red, green, blue, alpha);
  return QColor(red, static_cast<int>(std::lround(green * WARM_GREEN)),
                static_cast<int>(std::lround(blue * WARM_BLUE)), alpha);
}

QFont NameFont(int pixels)
{
  QFont font;
  font.setFamilies({QStringLiteral("Liberation Sans"), QStringLiteral("Arial")});
  font.setBold(true);
  font.setCapitalization(QFont::SmallCaps);
  font.setPixelSize(pixels);
  return font;
}

QFont TypedFont(int pixels)
{
  QFont font = NameFont(pixels);
  font.setCapitalization(QFont::MixedCase);
  return font;
}

void DrawTyped(QPainter* painter, const QRectF& place, const QString& name, int pixels)
{
  painter->setFont(TypedFont(pixels));
  // "&&" in a button's text is one "&" of the name.
  painter->drawText(place,
                    static_cast<int>(Qt::AlignCenter) | static_cast<int>(Qt::TextSingleLine) |
                        static_cast<int>(Qt::TextHideMnemonic),
                    name);
}

QColor Mix(const QColor& a, const QColor& b, double part)
{
  return QColor::fromRgbF(static_cast<float>(a.redF() + (b.redF() - a.redF()) * part),
                          static_cast<float>(a.greenF() + (b.greenF() - a.greenF()) * part),
                          static_cast<float>(a.blueF() + (b.blueF() - a.blueF()) * part));
}

// In parts of the letters' size: a small capital's height, the height of a capital, and the outlines
// that give both kinds the same weight to the eye (the first makes up for what the font's own
// drawing adds at small sizes).
void DrawLines(QPainter* painter, const QRectF& place, const QStringList& lines, int pixels,
               Qt::Alignment across)
{
  constexpr double SMALL = 0.7;
  constexpr double HEIGHT = 0.716;
  constexpr double FIRST = 0.022;
  constexpr double OUTLINE = 0.05;
  // The small letters are drawn smaller still, so that the outline does not make them taller.
  constexpr double INNER = SMALL - (OUTLINE - FIRST) / HEIGHT;

  const QFontMetricsF metrics(NameFont(pixels));
  // Letters from a large font, scaled: a font's size is in whole pixels.
  constexpr int DRAWN = 200;
  QFont font = NameFont(DRAWN);
  font.setCapitalization(QFont::MixedCase);
  font.setHintingPreference(QFont::PreferNoHinting);
  const QFontMetricsF drawn(font);
  const double unit = static_cast<double>(pixels) / DRAWN;

  QPainterPath large, small;
  double y = place.center().y() - metrics.height() * lines.size() / 2.0 + metrics.ascent();
  for (const QString& line : lines)
  {
    const auto advance = [&](QChar letter) {
      return drawn.horizontalAdvance(letter.toUpper()) * unit * (letter.isLower() ? SMALL : 1.0);
    };
    double width = 0;
    for (const QChar letter : line)
      width += advance(letter);
    double x = place.left() + (across == Qt::AlignLeft ? 0.0 : (place.width() - width) / 2);
    for (const QChar letter : line)
    {
      const bool lower = letter.isLower();
      QPainterPath path;
      path.addText(0, 0, font, QString(letter.toUpper()));
      const double scale = unit * (lower ? INNER : 1.0);
      const double inset = lower ? advance(letter) * (1 - INNER / SMALL) / 2 : 0.0;
      const double up = lower ? (OUTLINE - FIRST) * pixels / 2 : 0.0;
      (lower ? small : large).addPath(QTransform(scale, 0, 0, scale, x + inset, y - up).map(path));
      x += advance(letter);
    }
    y += metrics.height();
  }
  const QColor color = painter->pen().color();
  const auto fill = [&](QPainterPath letters, double outline) {
    letters.setFillRule(Qt::WindingFill);
    const QPainterPathStroker stroker(
        QPen(color, outline * pixels, Qt::SolidLine, Qt::FlatCap, Qt::MiterJoin));
    painter->fillPath(stroker.createStroke(letters).united(letters), color);
  };
  fill(large, FIRST);
  fill(small, OUTLINE);
}

void DrawName(QPainter* painter, const QRectF& place, const QString& name, int pixels, bool broad,
              Qt::Alignment across)
{
  const bool one = broad || QFontMetricsF(NameFont(pixels)).horizontalAdvance(name) <= place.width();
  DrawLines(painter, place, one ? QStringList{name} : name.split(QLatin1Char(' ')), pixels, across);
}

bool IsDark(const QPalette& palette)
{
  return palette.color(QPalette::Active, QPalette::Window).lightnessF() < 0.5f;
}

bool Warm()
{
  return Config::Get(Config::MAIN_TINT) == Config::Tint::Cove;
}

void PaintWarm(QPainter* painter, const QRectF& place)
{
  painter->save();
  painter->setCompositionMode(QPainter::CompositionMode_Multiply);
  painter->fillRect(place, Tint(true, 255, 255, 255));
  painter->restore();
}

void PaintBack(QPainter* painter, const QRectF& place, const QImage& light, bool warm, QPointF middle)
{
  // What shows where the picture does not reach, or is not there.
  painter->fillRect(place, QColor(8, 5, 20));
  if (!light.isNull())
  {
    // A tenth larger than what brings its rim to the corner farthest from its middle.
    const double half = 1.1 *
                        std::hypot(std::max(middle.x() - place.left(), place.right() - middle.x()),
                                   std::max(middle.y() - place.top(), place.bottom() - middle.y())) /
                        LIGHT_RIM;
    painter->drawImage(QRectF(middle.x() - half, middle.y() - half, 2 * half, 2 * half), light);
  }
  if (warm)
    PaintWarm(painter, place);
}

void PaintBack(QPainter* painter, const QRectF& place, const QImage& light, bool warm)
{
  PaintBack(painter, place, light, warm, place.center());
}

const char* const CLEAR_NAME = "home_clear";

void SeeThrough(QWidget* widget, const QString& name)
{
  widget->setObjectName(name);
  widget->setStyleSheet(QStringLiteral("#%1 { background: transparent; border: none; }").arg(name));
}

void NoStrip(QWidget* widget, const QString& name)
{
  widget->setObjectName(name);
  widget->setStyleSheet(QStringLiteral("#%1 { background: transparent; }").arg(name));
}

Panel::Panel(bool clear_inside)
{
  const QString name = QStringLiteral("home_panel");
  setObjectName(name);
  QString rules = QStringLiteral("#%1 { background: transparent; border: none; }").arg(name);
  if (clear_inside)
  {
    rules += QStringLiteral(" #%1 QLabel, #%1 QWidget#%2 { background: transparent; }")
                 .arg(name, QString::fromLatin1(CLEAR_NAME));
  }
  setStyleSheet(rules);
}

void Panel::paintEvent(QPaintEvent*)
{
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  // The window's colours, not this widget's own: the rule that makes it see-through (SeeThrough)
  // also turns its own Window colour into "nothing", which would be drawn as black.
  QColor face = window()->palette().color(QPalette::Active, QPalette::Window);
  face.setAlphaF(static_cast<float>(PANEL_ALPHA));
  painter.setPen(Qt::NoPen);
  painter.setBrush(face);
  painter.drawRoundedRect(QRectF(rect()), CORNER, CORNER);
}

namespace
{
// A note's room to the list's sides, and around its words.
constexpr int NOTE_SIDE = 16;
constexpr int NOTE_PAD_W = 16;
constexpr int NOTE_PAD_H = 10;
constexpr int NOTE_LEAST_W = 80;
// The facts' column is as wide as its longest line, and never wider than this.
constexpr int FACTS_MOST = 280;
// The least the facts keep where they give way to the players (PaintCellFacts).
constexpr int FACTS_FLOOR = 96;
constexpr int STOCK_GAP = 2;
// A row that cannot be used: its letters are this far towards the panel's colour. Not the
// palette's own colour for what is off: on the panel that one cannot be read in the light theme.
constexpr double OFF_PART = 0.4;
constexpr double QUIET_PART = 0.3;
// A window of Subspace's own keeps this (MarkOwnWindow).
constexpr char OWN_WINDOW_PROPERTY[] = "subspace_own_window";
// The check mark on a home-style button: as dark as the style's own X on the Close button beside
// it (the button lifts both on a dark face).
const QColor CHECK_GREY(60, 60, 60);

// Within `place`, as large as it fits, enlarged too, its middle on the middle.
QRectF Scaled(const QPixmap& picture, const QRectF& place)
{
  QSizeF size = picture.deviceIndependentSize();
  size.scale(place.size(), Qt::KeepAspectRatio);
  QRectF target(QPointF(0, 0), size);
  target.moveCenter(place.center());
  return target;
}
}  // namespace

Note::Note(QWidget* over) : QLabel(over), m_over(over)
{
  SeeThrough(this, QStringLiteral("home_note"));
  setTextFormat(Qt::PlainText);
  setWordWrap(true);
  setAlignment(Qt::AlignCenter);
  // A click on it is a click on the list.
  setAttribute(Qt::WA_TransparentForMouseEvents);
  if (over)
    over->installEventFilter(this);
  hide();
}

void Note::Say(const QString& words)
{
  if (words != text())
    setText(words);
  Place();
}

void Note::Place()
{
  QWidget* const host = m_over ? m_over->parentWidget() : nullptr;
  if (!host || text().isEmpty())
  {
    hide();
    return;
  }
  if (parentWidget() != host)
    setParent(host);
  const QRect over = m_over->geometry();
  const QFontMetrics metrics(font());
  const int most = std::max(NOTE_LEAST_W, over.width() - 2 * NOTE_SIDE);
  const int width = std::min(most, metrics.horizontalAdvance(text()) + 2 * NOTE_PAD_W + 4);
  const QRect lines = metrics.boundingRect(QRect(0, 0, width - 2 * NOTE_PAD_W, 10000),
                                           Qt::AlignCenter | Qt::TextWordWrap, text());
  const int height = lines.height() + 2 * NOTE_PAD_H;
  setGeometry(over.x() + (over.width() - width) / 2,
              over.y() + std::max(0, (over.height() - height) / 2), width, height);
  show();
  raise();
  update();
}

bool Note::eventFilter(QObject* watched, QEvent* event)
{
  if (watched == m_over && (event->type() == QEvent::Resize || event->type() == QEvent::Move))
    Place();
  return QLabel::eventFilter(watched, event);
}

void Note::paintEvent(QPaintEvent*)
{
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  // The window's colours, as on a Panel.
  const QPalette colors = window()->palette();
  const QColor back = colors.color(QPalette::Active, QPalette::Window);
  const QColor letters = colors.color(QPalette::Active, QPalette::WindowText);
  QColor face = back;
  face.setAlphaF(static_cast<float>(PANEL_ALPHA));
  painter.setBrush(face);
  painter.setPen(QPen(Mix(back, letters, 0.25), 1.0));
  painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), CORNER, CORNER);
  painter.setFont(font());
  painter.setPen(letters);
  painter.drawText(rect().adjusted(NOTE_PAD_W, NOTE_PAD_H, -NOTE_PAD_W, -NOTE_PAD_H),
                   Qt::AlignCenter | Qt::TextWordWrap, text());
}

ModeButton::ModeButton(const QString& name)
{
  setText(name);
  setAccessibleName(name);
  setCheckable(true);
  setAutoExclusive(true);
  setFocusPolicy(Qt::TabFocus);
  setAttribute(Qt::WA_Hover);
}

QSize ModeButton::sizeHint() const
{
  const QFontMetrics metrics(NameFont(fontMetrics().height()));
  return {metrics.horizontalAdvance(text()) + 18, metrics.height() + 12};
}

QSize ModeButton::minimumSizeHint() const
{
  return sizeHint();
}

void ModeButton::paintEvent(QPaintEvent*)
{
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  const QPalette& colors = palette();
  const QColor accent = colors.color(QPalette::Active, QPalette::Highlight);
  // A button that cannot be pressed (Spectate's Friends for a guest) is greyed: quieter letters,
  // no answer to the mouse. An enabled one is drawn as before.
  const bool usable = isEnabled();
  const QColor letters =
      usable ? colors.color(QPalette::Active, QPalette::ButtonText) :
               Mix(colors.color(QPalette::Active, QPalette::ButtonText),
                   colors.color(QPalette::Active, QPalette::Button), 0.6);
  const bool hovered = usable && underMouse();
  const QColor face = isChecked() ? accent :
                                    Mix(colors.color(QPalette::Active, QPalette::Button), accent,
                                        isDown() ? 0.35 : hovered ? 0.2 : 0.0);
  painter.setBrush(face);
  painter.setPen(QPen(isChecked() || hovered ? accent : Mix(face, letters, 0.35), 1.0));
  painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), CORNER, CORNER);
  if (hasFocus())
  {
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(isChecked() ? colors.color(QPalette::Active, QPalette::HighlightedText) :
                                      accent,
                        1.5));
    painter.drawRoundedRect(QRectF(rect()).adjusted(3, 3, -3, -3), CORNER - 3, CORNER - 3);
  }
  // The letters of the home screen's kind of button beside them, drawn the same way.
  painter.setPen(isChecked() ? colors.color(QPalette::Active, QPalette::HighlightedText) : letters);
  DrawName(&painter, QRectF(rect()), text(), fontMetrics().height(), true);
}

QIcon CheckIcon(const QColor& color)
{
  // Drawn large: a button takes it at 16 pixels, a home-style button at 24, a scaled screen at
  // more.
  constexpr int SIDE = 128;
  constexpr double DRAWN = 24.0;
  QPixmap picture(SIDE, SIDE);
  picture.fill(Qt::transparent);
  QPainter painter(&picture);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.scale(SIDE / DRAWN, SIDE / DRAWN);
  QPen pen(color, 3.2);
  pen.setCapStyle(Qt::RoundCap);
  pen.setJoinStyle(Qt::RoundJoin);
  painter.setPen(pen);
  painter.setBrush(Qt::NoBrush);
  QPainterPath mark;
  mark.moveTo(4.6, 12.8);
  mark.lineTo(9.6, 17.8);
  mark.lineTo(19.4, 6.6);
  painter.drawPath(mark);
  painter.end();
  return QIcon(picture);
}

QIcon CheckIcon()
{
  return CheckIcon(CHECK_GREY);
}

void DrawPersonPlus(QPainter* painter, const QColor& person, const QColor& sign)
{
  // The person: a head over shoulders, left of the middle; its sign stands at the top right.
  DrawPerson(painter, person);
  QPen pen(sign, 2.4);
  pen.setCapStyle(Qt::RoundCap);
  painter->setBrush(Qt::NoBrush);
  painter->setPen(pen);
  painter->drawLine(QPointF(15.4, 8.5), QPointF(21.4, 8.5));
  painter->drawLine(QPointF(18.4, 5.5), QPointF(18.4, 11.5));
}

void DrawPerson(QPainter* painter, const QColor& color)
{
  QPainterPath shoulders;
  shoulders.moveTo(3.4, 19.4);
  shoulders.cubicTo(3.4, 15.0, 6.0, 13.2, 9.5, 13.2);
  shoulders.cubicTo(13.0, 13.2, 15.6, 15.0, 15.6, 19.4);
  shoulders.closeSubpath();
  painter->setPen(Qt::NoPen);
  painter->setBrush(color);
  painter->drawEllipse(QPointF(9.5, 8.2), 3.4, 3.4);
  painter->drawPath(shoulders);
}

QIcon PersonPlusIcon()
{
  // As large as CheckIcon draws its mark. The plus is of the person's colour: a home-style button
  // lifts its picture on a dark face, and a colour would become a pale one there.
  constexpr int SIDE = 128;
  constexpr double DRAWN = 24.0;
  QPixmap picture(SIDE, SIDE);
  picture.fill(Qt::transparent);
  QPainter painter(&picture);
  painter.setRenderHint(QPainter::Antialiasing);
  // A little larger than in a friend's round button, where the circle needs room: here the shape
  // fills the picture as the other buttons' pictures do.
  painter.scale(SIDE / DRAWN, SIDE / DRAWN);
  painter.translate(12.0, 12.0);
  painter.scale(1.18, 1.18);
  painter.translate(-12.5, -12.1);
  DrawPersonPlus(&painter, CHECK_GREY, CHECK_GREY);
  painter.end();
  return QIcon(picture);
}

QIcon CloseIcon(const QWidget* styled)
{
  QStyle* const style = styled ? styled->style() : QApplication::style();
  return style->standardIcon(QStyle::SP_DialogCloseButton);
}

void MarkOwnWindow(QWidget* window)
{
  if (window)
    window->setProperty(OWN_WINDOW_PROPERTY, true);
}

void MarkOk(QMessageBox* box, const QWidget* parent, bool always)
{
  if (!box)
    return;
  if (!always)
  {
    const QWidget* const window = parent ? parent->window() : nullptr;
    if (!window || !window->property(OWN_WINDOW_PROPERTY).toBool())
      return;
  }
  if (QAbstractButton* const ok = box->button(QMessageBox::Ok))
    ok->setIcon(CheckIcon(box->palette().color(QPalette::Active, QPalette::ButtonText)));
}

Cell PaintCell(QPainter* painter, const QRectF& row, const QPalette& colors, bool selected,
               bool hovered, bool usable)
{
  Cell cell;
  cell.window = colors.color(QPalette::Active, QPalette::Window);
  cell.accent = colors.color(QPalette::Active, QPalette::Highlight);
  // A row that cannot be used is quieter as a whole, and its words stay readable.
  const QColor text = colors.color(QPalette::Active, QPalette::WindowText);
  cell.letters = usable ? text : Mix(text, cell.window, OFF_PART);
  cell.quiet = usable ? Mix(text, cell.window, QUIET_PART) : cell.letters;
  cell.panel = row.adjusted(CELL_SIDE, CELL_BETWEEN, -CELL_SIDE, -CELL_BETWEEN);

  // The panel: the window's own colour, the picture behind it showing through a little.
  QColor face = Mix(cell.window, cell.accent, selected ? 0.30 : hovered ? 0.12 : 0.0);
  face.setAlphaF(static_cast<float>(selected ? 0.95 : PANEL_ALPHA));
  painter->setBrush(face);
  painter->setPen(selected ? QPen(cell.accent, 2.0) :
                             QPen(Mix(cell.window, cell.letters, hovered ? 0.45 : 0.25), 1.0));
  painter->drawRoundedRect(cell.panel.adjusted(1, 1, -1, -1), CORNER, CORNER);
  return cell;
}

QRectF Fitted(const QPixmap& picture, const QRectF& place)
{
  QSizeF size = picture.deviceIndependentSize();
  if (size.width() > place.width() || size.height() > place.height())
    size.scale(place.size(), Qt::KeepAspectRatio);
  QRectF target(QPointF(0, 0), size);
  target.moveCenter(place.center());
  return target;
}

QRectF CellStagePlace(const QRectF& row)
{
  return QRectF(row.left() + CELL_SIDE + CELL_PAD, row.center().y() - STAGE_H / 2.0, STAGE_W,
                STAGE_H);
}

double PaintCellStage(QPainter* painter, const Cell& cell, const QFont& font, double left,
                      const QPixmap& stage, const QString& words)
{
  const QRectF place(left, cell.panel.center().y() - STAGE_H / 2.0, STAGE_W, STAGE_H);
  if (!stage.isNull())
  {
    // At its own size (a narrower one, 104x88, in the middle of the place), its corner on a whole
    // pixel of the screen: at 100 % each of its pixels is one of the screen's, and nothing is
    // smoothed. On a scaled screen (or for a picture larger than its place) it has to be scaled,
    // and then smoothly.
    const QPaintDevice* const device = painter->device();
    const double scale = device ? device->devicePixelRatioF() : 1.0;
    QRectF target = Fitted(stage, place);
    target.moveTo(std::round(target.left() * scale) / scale,
                  std::round(target.top() * scale) / scale);
    const bool exact = std::abs(target.width() * scale - stage.width()) < 0.01 &&
                       std::abs(target.height() * scale - stage.height()) < 0.01;
    painter->save();
    painter->setRenderHint(QPainter::SmoothPixmapTransform, !exact);
    painter->drawPixmap(target, stage, QRectF(stage.rect()));
    painter->restore();
    return left + STAGE_W + CELL_COLUMN_GAP;
  }
  if (words.isEmpty())
    return left;
  painter->setFont(font);
  painter->setPen(cell.quiet);
  painter->drawText(place, Qt::AlignCenter | Qt::TextWordWrap, words);
  return left + STAGE_W + CELL_COLUMN_GAP;
}

int CellPlayersLeast(const QFont& font, const QString& versus, int players)
{
  const QFontMetrics names(CellNameFont(font));
  return players * FACE_W +
         std::max(0, players - 1) * (names.horizontalAdvance(versus) + CELL_COLUMN_GAP);
}

int CellFactsWidth(const QFont& font, const QStringList& facts)
{
  const QFontMetrics metrics(font);
  QFont bold = font;
  bold.setBold(true);
  const QFontMetrics bold_metrics(bold);
  int width = 0;
  bool first = true;
  for (const QString& fact : facts)
  {
    if (fact.isEmpty())
      continue;
    // One pixel more than the font says: a line that fits exactly is not cut by rounding.
    width = std::max(width, (first ? bold_metrics : metrics).horizontalAdvance(fact) + 1);
    first = false;
  }
  return std::min(width, FACTS_MOST);
}

double PaintCellFacts(QPainter* painter, const Cell& cell, const QFont& font, double left,
                      double right, const QStringList& facts, int players_least, int column)
{
  // What is not known leaves no empty line.
  QStringList lines;
  for (const QString& fact : facts)
  {
    if (!fact.isEmpty())
      lines.append(fact);
  }
  const QFontMetrics metrics(font);
  QFont bold = font;
  bold.setBold(true);
  const QFontMetrics bold_metrics(bold);
  const int line = metrics.height();
  // At the cell's right edge, only as wide as the longest line (owner, 2026-12-25: "can the
  // facts column be moved further to the right"): this cell's own, or the list's (`column`) so
  // that the facts of every row begin at the same place.
  double width = std::min(std::max(CellFactsWidth(font, lines), column), FACTS_MOST);
  if (players_least > 0)
  {
    // A narrow cell: four portraits and "vs." between them stood on the facts (seen at the
    // Spectate window's least width, 2026-12-25). The facts give way to them, measured as if the
    // row had the stage's picture and four players: the same in every row, so one column.
    const double rest = cell.panel.width() - 2 * CELL_PAD - (STAGE_W + CELL_COLUMN_GAP) -
                        players_least - CELL_COLUMN_GAP;
    width = std::min(width, std::max(rest, static_cast<double>(FACTS_FLOOR)));
  }
  const QRectF place(std::max(left, right - width), cell.panel.top(), std::min(width, right - left),
                     cell.panel.height());
  double y = cell.panel.center().y() - line * static_cast<double>(lines.size()) / 2.0;
  for (qsizetype i = 0; i < lines.size(); ++i)
  {
    const bool first = i == 0;
    painter->setFont(first ? bold : font);
    painter->setPen(first ? cell.letters : cell.quiet);
    const QString shown = (first ? bold_metrics : metrics)
                              .elidedText(lines[i], Qt::ElideRight, static_cast<int>(place.width()));
    painter->drawText(QRectF(place.left(), y, place.width(), line),
                      Qt::AlignLeft | Qt::AlignVCenter, shown);
    y += line;
  }
  return place.left() - CELL_COLUMN_GAP;
}

QSizeF StockSize(const QPixmap& stock)
{
  if (stock.isNull())
    return {};
  QSizeF size = stock.deviceIndependentSize();
  if (size.width() > CELL_STOCK_MOST)
    size.scale(QSizeF(CELL_STOCK_MOST, CELL_STOCK_MOST), Qt::KeepAspectRatio);
  return size;
}

QString CutName(const QString& name, const QFontMetrics& metrics, int room)
{
  if (metrics.horizontalAdvance(name) <= room)
    return name;
  // Where each character ends: one that takes two halves is not cut in two.
  std::vector<qsizetype> ends;
  for (qsizetype i = 0; i < name.size(); ++i)
  {
    if (name[i].isHighSurrogate() && i + 1 < name.size() && name[i + 1].isLowSurrogate())
      ++i;
    ends.push_back(i + 1);
  }
  // A name of one letter stays as it is: the dots would only make it longer.
  if (ends.size() < 2)
    return name;
  // (A QString by name: with QStringBuilder "kept + dots" alone would point at `kept`.)
  const auto cut = [&name, &ends](int letters) -> QString {
    QString kept = name.left(ends[static_cast<size_t>(letters) - 1]);
    while (kept.size() > 1 && kept.back().isSpace())
      kept.chop(1);
    return kept + QStringLiteral("...");
  };
  const int kept =
      Orca::NameFit::LettersKept(static_cast<int>(ends.size()), room, [&metrics, &cut](int letters) {
        return metrics.horizontalAdvance(cut(letters));
      });
  return cut(kept);
}

namespace
{
// The letters a cell's players are written in: the names larger than the facts and the notes;
// "vs." in the names' size, so that it stands on their line as one of its words.
struct PlayerFonts
{
  explicit PlayerFonts(const QFont& font)
      : name(CellNameFont(font)), bold(Bold(name)), metrics(font), plain_metrics(name),
        bold_metrics(bold)
  {
  }
  static QFont Bold(QFont font)
  {
    font.setBold(true);
    return font;
  }
  const QFontMetrics& Of(const CellPlayer& player) const
  {
    return player.bold ? bold_metrics : plain_metrics;
  }
  int VersusWidth(const QString& versus) const
  {
    return plain_metrics.horizontalAdvance(versus) + CELL_COLUMN_GAP;
  }

  QFont name;
  QFont bold;
  QFontMetrics metrics;
  QFontMetrics plain_metrics;
  QFontMetrics bold_metrics;
};

// What a player needs: the stocks left (up to three of the player's dots, or one and how many).
struct PlayerNeeds
{
  int dots = 0;
  QString many;
  QSizeF stock_size;
  int stock_width = 0;
  int stocks_width = 0;
};

// What the players of one row need. `wanted`: the width of each whole name; `least`: what the
// player keeps (the portrait and the stocks, or one letter of the name and the dots).
struct RowNeeds
{
  bool any_face = false;
  bool any_icon = false;
  int icon_room = 0;
  std::vector<PlayerNeeds> players;
  std::vector<int> wanted;
  std::vector<int> least;
};

RowNeeds NeedsOf(const PlayerFonts& fonts, const std::vector<CellPlayer>& players, bool stock_row)
{
  RowNeeds row;
  // Without portraits the names stand alone, each with its small icon if there is one.
  for (const CellPlayer& player : players)
  {
    row.any_face = row.any_face || !player.face.isNull();
    row.any_icon = row.any_icon || !player.icon.isNull();
  }
  row.any_icon = row.any_icon && !row.any_face;
  row.icon_room = row.any_icon ? CELL_ICON + CELL_ICON_GAP : 0;
  for (const CellPlayer& player : players)
  {
    PlayerNeeds need;
    need.dots = !stock_row || player.stocks <= 0 ? 0 :
                player.stocks > CELL_MOST_STOCKS ? 1 :
                                                   player.stocks;
    if (stock_row && player.stocks > CELL_MOST_STOCKS)
      need.many = QStringLiteral("x%1").arg(player.stocks);
    // Each stock at its picture's own size; without a picture its room stays empty.
    need.stock_size = player.stock.isNull() ? QSizeF(CELL_STOCK, CELL_STOCK) :
                                              StockSize(player.stock);
    need.stock_width = static_cast<int>(std::ceil(need.stock_size.width()));
    need.stocks_width =
        need.dots * need.stock_width + std::max(0, need.dots - 1) * STOCK_GAP +
        (need.many.isEmpty() ? 0 : STOCK_GAP + fonts.metrics.horizontalAdvance(need.many));
    const QFontMetrics& name_metrics = fonts.Of(player);
    const int whole_name = name_metrics.horizontalAdvance(player.name) + 2;
    const int cut_name = std::min(
        whole_name, name_metrics.horizontalAdvance(CutName(player.name, name_metrics, 0)) + 2);
    const int kept =
        std::max(player.face.isNull() ? 0 : FACE_W, row.icon_room + need.stocks_width);
    row.wanted.push_back(std::max(kept, row.icon_room + whole_name));
    row.least.push_back(std::max(kept, row.icon_room + cut_name));
    row.players.push_back(std::move(need));
  }
  return row;
}

// The line under a name: the stocks, and the note beside them.
int StockLineWidth(const QFontMetrics& metrics, int stocks_width, const QString& note)
{
  return note.isEmpty() ? stocks_width :
                          stocks_width + (stocks_width > 0 ? CELL_ICON_GAP : 0) +
                              metrics.horizontalAdvance(note) + 2;
}

// A player's note in form 0 (whole), 1 (short) or -1 (none).
QString NoteOf(const CellPlayer& player, int form)
{
  return form == 0 ? player.note : form == 1 ? player.note_short : QString();
}
constexpr int NOTE_FORMS = 2;
}  // namespace

Orca::NameFit::Columns CellPlayersColumns(const QFont& font,
                                          const std::vector<std::vector<CellPlayer>>& rows,
                                          const QString& versus, const CellReserve& reserve,
                                          int room)
{
  const PlayerFonts fonts(font);
  std::vector<std::vector<int>> wanted;
  std::vector<std::vector<int>> least;
  std::vector<std::vector<std::vector<int>>> forms(NOTE_FORMS);
  for (const std::vector<CellPlayer>& players : rows)
  {
    const RowNeeds row = NeedsOf(fonts, players, true);
    wanted.push_back(row.wanted);
    least.push_back(row.least);
    for (int form = 0; form < NOTE_FORMS; ++form)
    {
      std::vector<int> widths;
      for (size_t i = 0; i < players.size(); ++i)
      {
        widths.push_back(row.icon_room + StockLineWidth(fonts.metrics, row.players[i].stocks_width,
                                                        NoteOf(players[i], form)));
      }
      forms[form].push_back(std::move(widths));
    }
  }
  const int stocks = CELL_MOST_STOCKS * reserve.stock_width + (CELL_MOST_STOCKS - 1) * STOCK_GAP;
  return Orca::NameFit::Together(wanted, least, forms,
                                 {StockLineWidth(fonts.metrics, stocks, reserve.note),
                                  StockLineWidth(fonts.metrics, stocks, reserve.note_short)},
                                 std::max(fonts.VersusWidth(versus), CELL_COLUMN_GAP), room);
}

void PaintCellPlayers(QPainter* painter, const Cell& cell, const QFont& font, double left,
                      double right, const std::vector<CellPlayer>& players, const QString& versus,
                      bool stock_row, int stock_line, const Orca::NameFit::Columns* columns)
{
  if (players.empty())
    return;
  const PlayerFonts fonts(font);
  const QFontMetrics& metrics = fonts.metrics;
  const RowNeeds row = NeedsOf(fonts, players, stock_row);
  const bool any_face = row.any_face;
  const bool any_icon = row.any_icon;
  const int icon_room = row.icon_room;
  const int line = std::max(fonts.plain_metrics.height(), fonts.bold_metrics.height());
  const int name_line = any_icon ? std::max(line, CELL_ICON) : line;
  const auto line_width = [&](size_t i, const QString& note) {
    return StockLineWidth(metrics, row.players[i].stocks_width, note);
  };

  // ONE line, at any width (owner, 2026-12-25: "theres never any wrapping"). Where it has no room
  // for every name in full the longest names are cut first, with dots, so that short ones stay
  // whole; a portrait or "vs." is never left out. The row's tool tip has the whole names.
  std::vector<int> widths;
  std::vector<int> gaps;
  int note_form = -1;
  if (columns && columns->widths.size() >= players.size())
  {
    // The list's columns: every row the same (owner, 2026-12-28: "so that way all columns always
    // stay aligned").
    widths = columns->widths;
    gaps = columns->gaps;
    note_form = columns->form;
  }
  else
  {
    // The gaps before each player but the first, at their smallest: "vs." and the room around it,
    // or the room between team mates.
    std::vector<int> least_gaps;
    int between = 0;
    for (size_t i = 1; i < players.size(); ++i)
    {
      least_gaps.push_back(players[i].versus ? fonts.VersusWidth(versus) : CELL_COLUMN_GAP);
      between += least_gaps.back();
    }
    const int room = static_cast<int>(std::floor(right - left));
    std::vector<int> wanted = row.wanted;
    // The notes only where every name stays whole beside them: all of them in the same form.
    for (int form = 0; stock_row && form < NOTE_FORMS; ++form)
    {
      std::vector<int> with_notes = wanted;
      int all = between;
      for (size_t i = 0; i < players.size(); ++i)
      {
        with_notes[i] =
            std::max(with_notes[i], icon_room + line_width(i, NoteOf(players[i], form)));
        all += with_notes[i];
      }
      if (all <= room)
      {
        wanted = with_notes;
        note_form = form;
        break;
      }
    }
    widths = Orca::NameFit::Share(wanted, row.least, room - between);
    // The space between the players follows the row's width: what the line has left once every name
    // is whole goes to the gaps, the same to each, up to Orca::NameFit::GAP_MOST a gap; with names
    // cut every gap is at its smallest.
    int names_width = 0;
    for (const int width : widths)
      names_width += width;
    gaps = Orca::NameFit::Gaps(least_gaps, room - between - names_width);
  }

  // The block's middle on the cell's middle, beside the stage's picture. On whole pixels: the
  // portraits and the stocks are drawn at their own size and stay sharp.
  const double block = (any_face ? FACE_H + FACE_NAME_GAP : 0) + name_line +
                       (stock_row ? FACE_NAME_GAP + stock_line : 0);
  const double top = std::round(cell.panel.center().y() - block / 2.0);
  double x = std::floor(left);
  for (size_t i = 0; i < players.size(); ++i)
  {
    const CellPlayer& player = players[i];
    const PlayerNeeds& need = row.players[i];
    const int gap = i > 0 ? gaps[i - 1] : 0;
    if (i > 0 && player.versus)
    {
      painter->setFont(fonts.name);
      painter->setPen(cell.quiet);
      // On the names' line, in the Replays' cells and in the Spectate rows alike (owner,
      // 2026-12-25: "lower the vs. in spectate too"), in the middle of its gap.
      const QRectF versus_place(x, top + (any_face ? FACE_H + FACE_NAME_GAP : 0), gap, name_line);
      painter->drawText(versus_place, Qt::AlignCenter, versus);
    }
    x += gap;
    const QFontMetrics& name_metrics = fonts.Of(player);
    const double width = widths[i];
    double y = top;
    if (any_face)
    {
      // The portrait at its own size (64x24), never enlarged, and on whole pixels: over a name
      // of an odd width its middle would fall between two.
      if (!player.face.isNull())
      {
        QRectF face = Fitted(player.face, QRectF(x, y, width, FACE_H));
        face.moveLeft(std::floor(face.left()));
        painter->drawPixmap(face, player.face, QRectF(player.face.rect()));
      }
      y += FACE_H + FACE_NAME_GAP;
    }
    if (any_icon && !player.icon.isNull())
    {
      painter->drawPixmap(
          Scaled(player.icon, QRectF(x, y + (name_line - CELL_ICON) / 2.0, CELL_ICON, CELL_ICON)),
          player.icon, QRectF(player.icon.rect()));
    }
    painter->setFont(player.bold ? fonts.bold : fonts.name);
    painter->setPen(cell.letters);
    painter->drawText(QRectF(x + icon_room, y, width - icon_room, name_line),
                      (any_face ? Qt::AlignHCenter : Qt::AlignLeft) | Qt::AlignVCenter |
                          Qt::TextSingleLine,
                      CutName(player.name, name_metrics, static_cast<int>(width) - icon_room));
    y += name_line + FACE_NAME_GAP;
    const QString note = NoteOf(player, note_form);
    if (need.dots > 0 || !note.isEmpty())
    {
      // Under a portrait the dots stand in its middle, as the name does; otherwise under the
      // name.
      double dot_x = any_face ?
                         std::floor(x + std::max(0.0, (width - line_width(i, note)) / 2.0)) :
                         x + icon_room;
      if (!note.isEmpty())
      {
        painter->setFont(font);
        painter->setPen(cell.quiet);
        painter->drawText(QRectF(dot_x, y, line_width(i, note), stock_line),
                          Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine |
                              Qt::TextDontClip,
                          note);
      }
      for (int n = 0; n < need.dots; ++n)
      {
        if (!player.stock.isNull())
        {
          // Not scaled (unless wider than a portrait); the bottoms of all stand on one line.
          painter->drawPixmap(QRectF(dot_x, y + stock_line - need.stock_size.height(),
                                     need.stock_size.width(), need.stock_size.height()),
                              player.stock, QRectF(player.stock.rect()));
        }
        dot_x += need.stock_width + STOCK_GAP;
      }
      if (!need.many.isEmpty())
      {
        // Beside the one stock, its middle on the stock's middle.
        painter->setFont(font);
        painter->setPen(cell.quiet);
        painter->drawText(QRectF(dot_x, y + stock_line - need.stock_size.height(),
                                 metrics.horizontalAdvance(need.many) + 2,
                                 need.stock_size.height()),
                          Qt::AlignLeft | Qt::AlignVCenter, need.many);
      }
    }
    x += width;
  }
}

QFont CellNameFont(const QFont& font)
{
  // A font has its size in pixels or in points; the other one is not set then.
  QFont names = font;
  if (font.pixelSize() > 0)
    names.setPixelSize(static_cast<int>(std::lround(font.pixelSize() * CELL_NAME_SCALE)));
  else if (font.pointSizeF() > 0)
    names.setPointSizeF(font.pointSizeF() * CELL_NAME_SCALE);
  return names;
}

int CellRowHeight(const QFontMetrics& metrics, int fact_lines, bool stock_row, int stock_line)
{
  const int line = metrics.height();
  // The names' line, in their larger letters; only this font's measures are known here.
  const int name_line = static_cast<int>(std::ceil(line * CELL_NAME_SCALE)) + 1;
  const int players =
      FACE_H + FACE_NAME_GAP + name_line + (stock_row ? FACE_NAME_GAP + stock_line : 0);
  // CELL_ROW_H: the stage's picture at its own size and what is around it.
  return std::max({CELL_ROW_H, fact_lines * line + 2 * CELL_BETWEEN + 2 * CELL_PAD,
                   players + 2 * CELL_BETWEEN + 2 * CELL_PAD});
}
}  // namespace HomeLook
