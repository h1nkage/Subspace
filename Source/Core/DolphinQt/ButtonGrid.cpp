// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ButtonGrid.h"

#include <algorithm>
#include <array>
#include <cmath>

#include <QAction>
#include <QEvent>
#include <QFocusEvent>
#include <QFont>
#include <QFontMetrics>
#include <QIcon>
#include <QImage>
#include <QLabel>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>

#include "Common/FileUtil.h"
#include "DolphinQt/HomeLook.h"

namespace
{
// The home screen as it was drawn: the places of the buttons' faces in the drawing's own units, the
// picture's size and how much of it stands above the face. In the order of ToolBar::GridActions.
struct Place
{
  QRectF face;
  double picture;
  double above;
  int letters;  // buttons with the same number have letters of the same size
  // Where the lowest drawn point of the picture goes, as a part of the picture's size, so that a row's
  // pictures stand on one line whatever their shapes; 0 leaves the picture as it is.
  double foot = 0;
  double larger = 1;  // for a picture that is drawn smaller than its row's others
};
// The feet of the Friends List's and the Replays' pictures: the others in their rows match them.
constexpr double SMALL_FOOT = 108.0 / 128;
constexpr double LOW_FOOT = 118.0 / 128;
constexpr QRectF Face(double center_x, double top, double width, double height)
{
  return {center_x - width / 2, top, width, height};
}
constexpr std::array PLACES{
    Place{Face(480, 48, 156, 54), 52, 38, 0},     // Play Offline
    Place{Face(221, 178, 243, 90), 78, 56, 1},    // With Friends
    Place{Face(221, 331, 80, 76), 38, 12, 2, SMALL_FOOT},       // Friends List
    Place{Face(739, 178, 243, 90), 78, 56, 1},    // With Anyone
    Place{Face(688, 331, 80, 76), 38, 12, 2, SMALL_FOOT, 1.2},  // Spectate
    Place{Face(790, 331, 80, 76), 38, 12, 2, SMALL_FOOT},       // Ladder
    Place{Face(200, 616, 131, 54), 38, 26, 3, LOW_FOOT},        // Replays
    Place{Face(387, 616, 131, 54), 38, 26, 3, LOW_FOOT},        // Controllers
    Place{Face(573, 616, 131, 54), 38, 26, 3, LOW_FOOT},        // Textures
    Place{Face(760, 616, 131, 54), 38, 26, 3, LOW_FOOT},        // Settings
};
constexpr std::size_t FRIENDS_LIST = 2;
constexpr int LETTER_SIZES = 4;
constexpr int LARGEST_LETTERS = 1;
// The part of the drawing the window shows, and how small and how large it may get.
constexpr QRectF DRAWING(84, 0, 792, 692);
constexpr double LEAST_SCALE = 0.5;
constexpr double MOST_SCALE = 1.8;
// The ring from the disc. The orb behind everything has the same middle.
constexpr QPointF CIRCLE_CENTER(480, 304);
constexpr double CIRCLE = 162;
constexpr QRectF MESSAGE(352, 130, 256, 350);
constexpr int MIN_NAME = 7;
// Room above a picture that is moved up to its foot, in the drawing's units.
constexpr double HEADROOM = 5;
// How much larger a picture gets while the mouse is over its button.
constexpr double HOVER_LARGER = 1.5;
// Room around a button's face for its shadow, and the height of its lower edge.
constexpr int SHADOW = 6;
constexpr int EDGE = 4;
// Beside the name of a flat button that has no picture, both sides together.
constexpr int FLAT_PLAIN_PAD = 28;
// A large flat button's letters and face, in heights of the window's own letters. At the usual 15
// pixels: 30 and 66, as "With Friends" on the home screen has them (31 and 75) at its usual size.
constexpr double LARGE_LETTERS = 2.0;
constexpr double LARGE_FACE = 4.4;
constexpr double LARGE_CORNER = 14.0;

// The warm tint, the names' font, how their letters are drawn (DrawLines, DrawName),
// the mixing of two colours and the background are shared with the windows that look like the home
// screen (HomeLook.h).
using HomeLook::DrawLines;
using HomeLook::DrawName;
using HomeLook::IsDark;
using HomeLook::Mix;
using HomeLook::NameFont;
using HomeLook::Tint;
using HomeLook::WARM_BLUE;
using HomeLook::WARM_GREEN;

// Those windows put the background picture's middle where the ring's is here.
static_assert(HomeLook::BACK_MIDDLE == 304.0 / 692 && CIRCLE_CENTER.y() == 304 && DRAWING.height() == 692);

// The largest names stay as the font draws them.
void DrawPlainName(QPainter* painter, const QRectF& place, const QString& name, int pixels)
{
  painter->setFont(NameFont(pixels));
  painter->drawText(place, Qt::AlignCenter, name);
}

// A label with the letters of the names.
class MessageLabel final : public QLabel
{
public:
  using QLabel::QLabel;

protected:
  void paintEvent(QPaintEvent*) override
  {
    // A little room: the letters are drawn wider than the font's own.
    const QFontMetricsF metrics(font());
    QStringList lines;
    for (const QString& word : text().split(QLatin1Char(' '), Qt::SkipEmptyParts))
    {
      const QString longer = lines.isEmpty() ? word : lines.back() + QLatin1Char(' ') + word;
      if (lines.isEmpty() || metrics.horizontalAdvance(longer) > width() * 0.93)
        lines.push_back(word);
      else
        lines.back() = longer;
    }
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    // Over the background picture, which is dark in both themes: the buttons' own letter color.
    painter.setPen(Tint(HomeLook::Warm(), 244, 240, 255));
    DrawLines(&painter, QRectF(rect()), lines, font().pixelSize());
  }
};

// The picture from its largest version, as the toolbar's size is too small for a tile. The themes'
// gray pictures are made for a light window: on a dark face all their shades are lifted, and on a
// violet one tinted a little.
enum class On
{
  Light,
  Dark,
  Violet,
  WarmViolet,
};
On VioletFor(bool warm)
{
  return warm ? On::WarmViolet : On::Violet;
}
void DrawPicture(QPainter* painter, const QIcon& icon, const QRect& place, QIcon::Mode mode, On face,
                 double foot = 0, double larger = 1, double grown = 1)
{
  QImage image = icon.pixmap(QSize(32, 32), 4.0, mode).toImage();
  if (image.isNull())
    return;
  image = image.convertToFormat(QImage::Format_ARGB32);
  if (face != On::Light)
  {
    const bool warm = face == On::WarmViolet;
    const bool violet = warm || face == On::Violet;
    const int least = mode == QIcon::Disabled ? (violet ? 110 : 90) : (violet ? 195 : 160);
    const double red = violet ? 0.93 : 1.0;
    const double green = (violet ? 0.88 : 1.0) * (warm ? WARM_GREEN : 1.0);
    const double blue = warm ? WARM_BLUE : 1.0;
    const auto lift = [least](int value) { return least + value * (255 - least) / 255; };
    for (int y = 0; y < image.height(); ++y)
    {
      QRgb* const row = reinterpret_cast<QRgb*>(image.scanLine(y));
      for (int x = 0; x < image.width(); ++x)
      {
        row[x] = qRgba(static_cast<int>(lift(qRed(row[x])) * red),
                       static_cast<int>(lift(qGreen(row[x])) * green),
                       static_cast<int>(lift(qBlue(row[x])) * blue), qAlpha(row[x]));
      }
    }
  }
  image.setDevicePixelRatio(1.0);
  QSizeF size = image.size();
  size.scale(QSizeF(place.size()) * larger, Qt::KeepAspectRatio);
  QRectF target(QPointF(0, 0), size);
  target.moveCenter(QRectF(place).center());
  if (foot > 0 || grown != 1)
  {
    const auto drawn = [&image](int y) {
      for (int x = 0; x < image.width(); ++x)
      {
        if (qAlpha(image.pixel(x, y)) > 60)
          return true;
      }
      return false;
    };
    int below = image.height();
    while (below > 1 && !drawn(below - 1))
      --below;
    if (foot > 0)
      target.moveTop(place.top() + foot * place.height() - size.height() * below / image.height());
    // It grows up and to the sides: its foot stays, so the name stays free.
    const double line = target.top() + size.height() * below / image.height();
    const double middle = target.center().x();
    size *= grown;
    target.setSize(size);
    target.moveLeft(middle - size.width() / 2);
    target.moveTop(line - size.height() * below / image.height());
  }
  const qreal scale = painter->device()->devicePixelRatioF();
  painter->drawImage(target, image.scaled((size * scale).toSize(), Qt::IgnoreAspectRatio,
                                          Qt::SmoothTransformation));
}
}  // namespace

RaisedButton::RaisedButton(QAction* action, bool flat, QWidget* parent)
    : QAbstractButton(parent), m_action(action), m_flat(flat)
{
  setFocusPolicy(Qt::TabFocus);
  setAttribute(Qt::WA_Hover);
  TakeAction();
  connect(m_action, &QAction::changed, this, &RaisedButton::TakeAction);
  connect(this, &QAbstractButton::clicked, m_action, [this] { m_action->trigger(); });
}

void RaisedButton::TakeAction()
{
  setText(m_action->text());
  setIcon(m_action->icon());
  setToolTip(m_action->toolTip());
  setAccessibleName(m_action->text());
  setEnabled(m_action->isEnabled());
  updateGeometry();
  update();
}

QRect RaisedButton::PlaceFor(const QRectF& face, double above)
{
  return face.adjusted(-SHADOW, -std::max(above, SHADOW / 2.0), SHADOW, SHADOW * 1.5).toAlignedRect();
}

int RaisedButton::NameSizeFor(QSizeF face) const
{
  const bool broad = face.width() > face.height() * 1.5;
  const QStringList parts = broad ? QStringList{text()} : text().split(QLatin1Char(' '));
  int pixels = static_cast<int>(face.height() * (broad ? 0.42 : 0.24));
  const auto fits = [&] {
    const QFontMetrics metrics(NameFont(pixels));
    return std::ranges::all_of(parts, [&](const QString& part) {
      return metrics.horizontalAdvance(part) <= face.width() * 0.88;
    });
  };
  while (pixels > MIN_NAME && !fits())
    --pixels;
  return pixels;
}

void RaisedButton::SetLook(double picture, double above, int name_size, bool plain_name, double foot,
                           double larger, double headroom)
{
  m_foot = foot;
  m_larger = larger;
  m_headroom = headroom;
  m_plain_name = plain_name;
  m_picture = picture;
  m_above = above;
  m_name_size = name_size;
  update();
}

void RaisedButton::SetLarge()
{
  m_large = true;
  updateGeometry();
  update();
}

void RaisedButton::SetViolet(bool violet)
{
  m_violet = violet;
  update();
}

void RaisedButton::SetTyped(bool typed)
{
  m_typed = typed;
  update();
}

void RaisedButton::SetDot(const QString& why)
{
  setAccessibleDescription(why);
  if (m_dot == !why.isEmpty())
    return;
  m_dot = !why.isEmpty();
  update();
}

void RaisedButton::PaintDot(QPainter* painter, const QRectF& face) const
{
  if (!m_dot)
    return;
  // On the corner, free of the picture; what stands out of the face fits its shadow's room.
  const double radius = std::max(5.0, std::min(face.width(), face.height()) * 0.085);
  const QPointF middle(face.right() - radius + 3, face.top() + radius - 3);
  painter->setPen(QPen(QColor(255, 255, 255), 1.5));
  painter->setBrush(QColor(224, 52, 52));
  painter->drawEllipse(middle, radius, radius);
}

QSize RaisedButton::sizeHint() const
{
  if (m_flat && m_large)
  {
    const int letters = static_cast<int>(std::lround(fontMetrics().height() * LARGE_LETTERS));
    const int face = static_cast<int>(std::lround(fontMetrics().height() * LARGE_FACE));
    return {QFontMetrics(NameFont(letters)).horizontalAdvance(text()) + 2 * letters + 2 * SHADOW,
            face + 2 * SHADOW + EDGE};
  }
  if (m_flat)
  {
    const QFontMetrics metrics(NameFont(fontMetrics().height()));
    // Without a picture the name stands in the middle and needs no room for one. A tenth more
    // than the font says: the letters are drawn a little wider (DrawLines).
    const int name = metrics.horizontalAdvance(text());
    const int width = icon().isNull() ? name + name / 10 + FLAT_PLAIN_PAD : name + 64;
    return {width + 2 * SHADOW, std::max(24, metrics.height()) + 14 + 2 * SHADOW + EDGE};
  }
  return {40, 40};  // the home screen places it
}

QSize RaisedButton::minimumSizeHint() const
{
  return sizeHint();
}

void RaisedButton::SetGrown(bool grown)
{
  if (m_flat || m_grown == grown)
    return;
  m_grown = grown;
  update();
  emit PictureChanged();
}

QRect RaisedButton::GrownRect() const
{
  const double side = m_picture * m_larger * HOVER_LARGER + 8;
  return QRectF((width() - side) / 2, m_headroom + m_picture + 4 - side, side, side).toAlignedRect();
}

void RaisedButton::PaintGrown(QPainter* painter) const
{
  const bool dark = IsDark(palette());
  const double down = !isDown() ? 0 : m_violet ? 2 : EDGE - 1;
  const QRectF picture((width() - m_picture) / 2, m_headroom + down, m_picture, m_picture);
  DrawPicture(painter, icon(), picture.toRect(), QIcon::Normal,
              m_violet ? VioletFor(HomeLook::Warm()) : dark ? On::Dark : On::Light, m_foot, m_larger, HOVER_LARGER);
}

bool RaisedButton::event(QEvent* event)
{
  if (event->type() == QEvent::HoverEnter)
    SetGrown(isEnabled());
  else if (event->type() == QEvent::HoverLeave || event->type() == QEvent::Hide)
    SetGrown(false);
  else if (event->type() == QEvent::EnabledChange)
    SetGrown(isEnabled() && underMouse());
  if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave)
    update();
  return QAbstractButton::event(event);
}

void RaisedButton::focusInEvent(QFocusEvent* event)
{
  m_by_keyboard = event->reason() == Qt::TabFocusReason || event->reason() == Qt::BacktabFocusReason;
  QAbstractButton::focusInEvent(event);
}

void RaisedButton::changeEvent(QEvent* event)
{
  if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange ||
      event->type() == QEvent::FontChange)
  {
    updateGeometry();
    update();
  }
  QAbstractButton::changeEvent(event);
}

void RaisedButton::PaintViolet()
{
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);
  const bool warm = HomeLook::Warm();
  const bool on = isEnabled();
  const bool hovered = on && underMouse();
  const bool pressed = on && isDown();
  const QRectF body = QRectF(rect()).adjusted(SHADOW, std::max(0.0, m_above - SHADOW / 2.0) + SHADOW / 2.0,
                                              -SHADOW, -SHADOW * 1.5);
  const bool broad = body.width() > body.height() * 1.5;
  const qreal rx = body.width() * (broad ? 0.2 : 0.17);
  const qreal ry = body.height() * (broad ? 0.3 : 0.17);

  // A violet light around the button, only outside of it: the face is glass.
  if (on)
  {
    QPainterPath inside, outside;
    inside.addRoundedRect(body, rx, ry);
    outside.addRect(QRectF(rect()));
    painter.save();
    painter.setClipPath(outside.subtracted(inside));
    painter.setBrush(Qt::NoBrush);
    for (int i = SHADOW - 1; i > 0; --i)
    {
      painter.setPen(QPen(Tint(warm, 150, 90, 255, hovered ? 40 : 20), i * 2.0));
      painter.drawRoundedRect(body, rx, ry);
    }
    painter.restore();
  }

  const int lift = pressed ? -14 : hovered ? 26 : 0;
  QLinearGradient glass(body.topLeft(), body.bottomLeft());
  glass.setColorAt(0.0, Tint(warm, 78 + lift, 52 + lift, 138 + lift, on ? 225 : 120));
  glass.setColorAt(0.5, Tint(warm, 46 + lift, 30 + lift, 92 + lift, on ? 225 : 120));
  glass.setColorAt(1.0, Tint(warm, 28 + lift, 18 + lift, 62 + lift, on ? 232 : 120));
  painter.setBrush(glass);
  painter.setPen(QPen(!on     ? Tint(warm, 110, 90, 160, 130) :
                      hovered ? Tint(warm, 205, 165, 255) :
                                Tint(warm, 150, 100, 235),
                      1.5));
  painter.drawRoundedRect(body.adjusted(0.75, 0.75, -0.75, -0.75), rx, ry);
  if (hasFocus() && m_by_keyboard)
  {
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(Tint(warm, 225, 205, 255), 2.0));
    painter.drawRoundedRect(body.adjusted(4, 4, -4, -4), rx - 4, ry - 4);
  }

  const QRectF picture((width() - m_picture) / 2, m_headroom + (pressed ? 2 : 0), m_picture, m_picture);
  if (!m_grown)
  {
    DrawPicture(&painter, icon(), picture.toRect(), on ? QIcon::Normal : QIcon::Disabled, VioletFor(warm), m_foot,
                m_larger);
  }
  painter.setPen(on ? Tint(warm, 244, 240, 255) : Tint(warm, 150, 140, 180));
  const QRectF name(body.left() + 2, picture.bottom(), body.width() - 4,
                    body.bottom() - EDGE - picture.bottom());
  if (m_typed)
    HomeLook::DrawTyped(&painter, name, text(), m_name_size);
  else if (m_plain_name)
    DrawPlainName(&painter, name, text(), m_name_size);
  else
    DrawName(&painter, name, text(), m_name_size, broad);
  PaintDot(&painter, body);
}

void RaisedButton::paintEvent(QPaintEvent*)
{
  if (m_violet && !m_flat)
  {
    PaintViolet();
    return;
  }
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  painter.setRenderHint(QPainter::SmoothPixmapTransform);

  const QPalette& colors = palette();
  const QPalette::ColorGroup group = isEnabled() ? QPalette::Active : QPalette::Disabled;
  const QColor window = colors.color(group, QPalette::Window);
  const QColor accent = colors.color(QPalette::Active, QPalette::Highlight);
  const bool dark = window.lightnessF() < 0.5f;
  const bool hovered = isEnabled() && underMouse();
  const bool pressed = isEnabled() && isDown();

  // The face stands out from the window in every theme: a little lighter, with a touch of the
  // theme's own highlight color.
  QColor face = Mix(colors.color(group, QPalette::Button), Qt::white, dark ? 0.10 : 0.45);
  face = Mix(face, accent, !isEnabled() ? 0.0 : hovered ? 0.20 : 0.08);
  if (!isEnabled())
    face = Mix(face, window, 0.5);
  const QColor edge = Mix(face, Qt::black, dark ? 0.45 : 0.28);

  const int down = pressed ? EDGE - 1 : 0;
  QRectF place(rect());
  if (!m_flat)
    place.setTop(std::max(0.0, m_above - SHADOW / 2.0));
  const QRectF body = place.adjusted(SHADOW, SHADOW / 2.0, -SHADOW, -SHADOW * 1.5);
  // A broad button's corners are long and low.
  const bool broad = body.width() > body.height() * 1.5;
  const qreal rx = m_flat ? (m_large ? LARGE_CORNER : 8.0) : body.width() * (broad ? 0.2 : 0.17);
  const qreal ry = m_flat ? (m_large ? LARGE_CORNER : 8.0) : body.height() * (broad ? 0.3 : 0.17);
  const QRectF top = body.adjusted(0, down, 0, down - EDGE);

  // Drop shadow: soft, below the button, smaller while it is pressed or cannot be used.
  painter.setPen(Qt::NoPen);
  const int depth = !isEnabled() ? 2 : pressed ? 3 : SHADOW;
  for (int i = depth; i > 0; --i)
  {
    painter.setBrush(QColor(0, 0, 0, dark ? 34 : 16));
    painter.drawRoundedRect(body.adjusted(-i + 1, 1, i - 1, i), rx + i, ry + i);
  }

  // The lower edge, then the face on top of it.
  painter.setBrush(edge);
  painter.drawRoundedRect(body.adjusted(0, down, 0, 0), rx, ry);
  QLinearGradient light(top.topLeft(), top.bottomLeft());
  light.setColorAt(0.0, Mix(face, pressed ? Qt::black : Qt::white, dark ? 0.12 : 0.35));
  light.setColorAt(1.0, Mix(face, Qt::black, 0.06));
  painter.setBrush(light);
  painter.setPen(QPen(hovered ? accent : edge, 1.0));
  painter.drawRoundedRect(top.adjusted(0.5, 0.5, -0.5, -0.5), rx, ry);

  // The light on the upper rim.
  if (isEnabled() && !pressed)
  {
    painter.save();
    painter.setClipRect(QRectF(top.left(), top.top(), top.width(), ry));
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(QColor(255, 255, 255, dark ? 60 : 200), 1.0));
    painter.drawRoundedRect(top.adjusted(1.5, 1.5, -1.5, -1.5), rx - 1, ry - 1);
    painter.restore();
  }

  if (hasFocus() && m_by_keyboard)
  {
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(accent, 2.0));
    painter.drawRoundedRect(top.adjusted(3, 3, -3, -3), rx - 3, ry - 3);
  }

  const QIcon::Mode mode = isEnabled() ? QIcon::Normal : QIcon::Disabled;
  painter.setPen(colors.color(group, QPalette::ButtonText));
  if (m_flat)
  {
    // A flat button that is off stands on a pale face: the palette's own colour for what is off can
    // hardly be read on it. The home screen's buttons are not flat and keep theirs.
    if (!isEnabled())
      painter.setPen(Mix(colors.color(QPalette::Active, QPalette::ButtonText), face, 0.45));
    if (m_large)
    {
      DrawPlainName(&painter, top.adjusted(4, 0, -4, 0), text(),
                    static_cast<int>(std::lround(fontMetrics().height() * LARGE_LETTERS)));
      return;
    }
    if (icon().isNull())
    {
      // No picture: the name in the face's middle (the account windows' buttons).
      DrawName(&painter, top.adjusted(4, 0, -4, 0), text(), fontMetrics().height(), true);
      return;
    }
    QRect inside = top.toRect().adjusted(12, 0, -12, 0);
    // One of a column of buttons as wide as their window (the Profile window's Close): picture and
    // name together in the middle, as the names of the others are. A button that only keeps room
    // for a longer name of its own (Refresh and its seconds) holds still.
    if (const int wanted = sizeHint().width(); width() > wanted * 3 / 2)
      inside.adjust((width() - wanted) / 2, 0, -(width() - wanted) / 2, 0);
    const QRect picture(inside.left(), inside.center().y() - 11, 24, 24);
    DrawPicture(&painter, icon(), picture, mode, dark ? On::Dark : On::Light);
    DrawName(&painter, inside.adjusted(32, 0, 0, 0), text(), fontMetrics().height(), true, Qt::AlignLeft);
    return;
  }
  const QRectF picture((width() - m_picture) / 2, m_headroom + down, m_picture, m_picture);
  if (!m_grown)
    DrawPicture(&painter, icon(), picture.toRect(), mode, dark ? On::Dark : On::Light, m_foot, m_larger);
  // The name stands in what the picture leaves of the face.
  const QRectF name(top.left() + 2, picture.bottom(), top.width() - 4, top.bottom() - picture.bottom());
  if (m_typed)
    HomeLook::DrawTyped(&painter, name, text(), m_name_size);
  else if (m_plain_name)
    DrawPlainName(&painter, name, text(), m_name_size);
  else
    DrawName(&painter, name, text(), m_name_size, broad);
  PaintDot(&painter, top);
}

// The picture of the button under the mouse. It is larger than its button has room for, so it is drawn
// above them all; the mouse goes through it.
class GrownPicture final : public QWidget
{
public:
  explicit GrownPicture(QWidget* parent) : QWidget(parent)
  {
    setAttribute(Qt::WA_TransparentForMouseEvents);
    hide();
  }
  void Follow(const RaisedButton* button)
  {
    if (button->IsGrown())
      m_button = button;
    else if (m_button == button)
      m_button = nullptr;
    if (m_button)
    {
      setGeometry(m_button->GrownRect().translated(m_button->pos()));
      raise();
    }
    setVisible(m_button != nullptr);
    update();
  }

protected:
  void paintEvent(QPaintEvent*) override
  {
    if (!m_button)
      return;
    QPainter painter(this);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.translate(m_button->pos() - pos());
    m_button->PaintGrown(&painter);
  }

private:
  const RaisedButton* m_button = nullptr;
};

ButtonGrid::ButtonGrid(const QList<QAction*>& actions, QWidget* parent)
    : QWidget(parent), m_message(new MessageLabel(this)), m_grown(new GrownPicture(this))
{
  // The background comes with the app and is shown with or without a disc.
  m_light = QImage(QString::fromStdString(File::GetSysDirectory() + "Resources/home_light.png"))
                .convertToFormat(QImage::Format_RGB32);
  m_message->setAlignment(Qt::AlignCenter);
  m_message->setWordWrap(true);
  m_message->hide();
  Q_ASSERT(actions.size() == static_cast<qsizetype>(PLACES.size()));
  for (QAction* action : actions.first(std::min<qsizetype>(actions.size(), PLACES.size())))
  {
    m_entries.push_back({action, new RaisedButton(action, false, this)});
    RaisedButton* const button = m_entries.back().button;
    button->SetViolet(m_disc);
    // One at a time: the last one the mouse came to.
    const auto follow = [this, button] {
      for (const Entry& entry : m_entries)
      {
        if (button->IsGrown() && entry.button != button)
          entry.button->SetGrown(false);
      }
      m_grown->Follow(button);
    };
    connect(button, &RaisedButton::PictureChanged, this, follow);
    connect(button, &QAbstractButton::pressed, this, follow);
    connect(button, &QAbstractButton::released, this, follow);
    connect(action, &QAction::changed, this, &ButtonGrid::Arrange);
  }
  // A pointer of its own, which its buttons take from it: the text cursor of a box in another
  // window does not stay here.
  setCursor(Qt::ArrowCursor);
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  setMinimumSize((DRAWING.size() * LEAST_SCALE).toSize());
  Arrange();
}

void ButtonGrid::SetMessage(const QString& message)
{
  m_message->setText(message);
}

void ButtonGrid::SetDisc(bool found, const HomePicture& picture)
{
  m_disc = found;
  m_picture = found ? picture : HomePicture();
  m_back = {};
  m_message->setVisible(!found);
  for (const Entry& entry : m_entries)
    entry.button->SetViolet(found);
  update();
  emit LookChanged();
}

void ButtonGrid::SetFriendsDot(const QString& why)
{
  if (FRIENDS_LIST < m_entries.size())
    m_entries[FRIENDS_LIST].button->SetDot(why);
}

QSize ButtonGrid::sizeHint() const
{
  return DRAWING.size().toSize();
}

double ButtonGrid::Scale() const
{
  return std::clamp(std::min(width() / DRAWING.width(), height() / DRAWING.height()), LEAST_SCALE,
                    MOST_SCALE);
}

QRectF ButtonGrid::Placed(const QRectF& place) const
{
  const double scale = Scale();
  const QPointF middle(width() / 2.0, height() / 2.0);
  return {middle + (place.topLeft() - DRAWING.center()) * scale, place.size() * scale};
}

void ButtonGrid::paintEvent(QPaintEvent*)
{
  const double dpr = devicePixelRatioF();
  const QSize pixels = (QSizeF(size()) * dpr).toSize();
  const bool warm = HomeLook::Warm();
  if (m_back.size() != pixels || m_back_warm != warm)
  {
    m_back_warm = warm;
    m_back = QPixmap(pixels);
    m_back.setDevicePixelRatio(dpr);
    m_back.fill(QColor(8, 5, 20));
    QPainter painter(&m_back);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const QRectF ring = Placed({CIRCLE_CENTER.x() - CIRCLE / 2, CIRCLE_CENTER.y() - CIRCLE / 2, CIRCLE, CIRCLE});
    // The picture has the ring's middle. The tint comes last here, over the ring as well.
    HomeLook::PaintBack(&painter, QRectF(rect()), m_light, false, ring.center());
    if (m_disc && !m_picture.ring.isNull())
    {
      painter.drawImage(ring, m_picture.ring.scaled((ring.size() * dpr).toSize(), Qt::IgnoreAspectRatio,
                                                    Qt::SmoothTransformation));
    }
    if (warm)
      HomeLook::PaintWarm(&painter, QRectF(rect()));
  }
  QPainter(this).drawPixmap(0, 0, m_back);
}

void ButtonGrid::resizeEvent(QResizeEvent* event)
{
  QWidget::resizeEvent(event);
  Arrange();
}

void ButtonGrid::changeEvent(QEvent* event)
{
  QWidget::changeEvent(event);
  if (event->type() == QEvent::PaletteChange)
  {
    m_back = {};
    update();
  }
  if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange)
    Arrange();
}

void ButtonGrid::mouseDoubleClickEvent(QMouseEvent* event)
{
  if (event->button() == Qt::LeftButton && m_message->isVisible() &&
      m_message->geometry().contains(event->position().toPoint()))
  {
    emit MessageDoubleClicked();
  }
}

void ButtonGrid::Arrange()
{
  const double scale = Scale();
  std::array<int, LETTER_SIZES> letters;
  letters.fill(1000);
  for (std::size_t i = 0; i < m_entries.size(); ++i)
  {
    int& size = letters[PLACES[i].letters];
    size = std::min(size, m_entries[i].button->NameSizeFor(PLACES[i].face.size() * scale));
  }
  for (std::size_t i = 0; i < m_entries.size(); ++i)
  {
    const Place& place = PLACES[i];
    RaisedButton* const button = m_entries[i].button;
    button->setVisible(m_entries[i].action->isVisible());
    const double headroom = place.foot > 0 ? HEADROOM * scale : 0;
    const double above = place.above * scale + headroom;
    button->SetLook(place.picture * scale, above, letters[place.letters],
                    place.letters == LARGEST_LETTERS, place.foot, place.larger, headroom);
    button->setGeometry(RaisedButton::PlaceFor(Placed(place.face), above));
    m_grown->Follow(button);
  }
  m_message->setFont(NameFont(std::max(12, static_cast<int>(20 * scale))));
  m_message->setGeometry(Placed(MESSAGE).toRect());
  update();
  emit LookChanged();
}
