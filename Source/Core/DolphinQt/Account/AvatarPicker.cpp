// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/AvatarPicker.h"

#include <algorithm>
#include <functional>
#include <utility>

#include <QColor>
#include <QEvent>
#include <QFocusEvent>
#include <QFrame>
#include <QKeyEvent>
#include <QLabel>
#include <QMargins>
#include <QMouseEvent>
#include <QMoveEvent>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QPoint>
#include <QRect>
#include <QRectF>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QShowEvent>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>

#include "Common/Logging/Log.h"
#include "Core/Orca/Account/Account.h"
#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/HomeLook.h"

namespace OA = Orca::Account;

namespace
{
// The owner, 2026-12-25: "maybe 8 rows of 10 would be cleaner".
constexpr int COLUMNS = 10;
constexpr int ROWS = OA::AVATAR_COUNT / COLUMNS;
constexpr int SIDE = AvatarArt::SIDE;
// Between two pictures, and around them all.
constexpr int GAP = 6;
constexpr int MARGIN = 8;
constexpr int PITCH = SIDE + GAP;
constexpr int GRID_W = 2 * MARGIN + COLUMNS * SIDE + (COLUMNS - 1) * GAP;
constexpr int GRID_H = 2 * MARGIN + ROWS * SIDE + (ROWS - 1) * GAP;
// The window is never lower than this many rows.
constexpr int LEAST_ROWS = 2;
constexpr int WINDOW_MARGIN = 10;
constexpr int PANEL_MARGIN = 4;
// Between the Profile window and this one.
constexpr int BESIDE = 8;
// While there is no disc and the window is open, the disc is looked for this often.
constexpr int RETRY_MS = 3000;
// Around the Profile window's avatar, for the ring that shows the keyboard is on it.
constexpr int BUTTON_RING = 3;
constexpr double RING_CORNER = 7.0;

// The rings: the marked picture's is the style's highlight colour.
QPen Ring(const QColor& color, double width)
{
  QPen pen(color, width);
  pen.setJoinStyle(Qt::RoundJoin);
  return pen;
}
}  // namespace

// The eighty pictures. It is always GRID_W by GRID_H: the window around it scrolls, it never
// lays them out anew.
class AvatarPicker::Grid final : public QWidget
{
public:
  Grid(std::function<void(int)> chosen, std::function<void(const QRect&)> show)
      : m_chosen(std::move(chosen)), m_show(std::move(show))
  {
    setFixedSize(GRID_W, GRID_H);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setAccessibleName(AvatarPicker::tr("Avatars"));
    HomeLook::SeeThrough(this, QStringLiteral("avatar_grid"));
    Take();
  }

  // The keyboard's place goes to the player's own picture.
  void Take()
  {
    m_at = OA::AvatarPlace(AccountHooks::Instance()->Avatar());
    update();
  }

  static QRect Slot(int place)
  {
    return QRect(MARGIN + (place % COLUMNS) * PITCH, MARGIN + (place / COLUMNS) * PITCH, SIDE,
                 SIDE);
  }

  QRect At() const { return Slot(m_at); }

protected:
  void paintEvent(QPaintEvent*) override
  {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QPalette colors = window()->palette();
    const QColor window_color = colors.color(QPalette::Active, QPalette::Window);
    const QColor letters = colors.color(QPalette::Active, QPalette::WindowText);
    const int own = OA::AvatarPlace(AccountHooks::Instance()->Avatar());
    AvatarArt* const art = AvatarArt::Instance();
    for (int place = 0; place < OA::AVATAR_COUNT; ++place)
    {
      const QRect slot = Slot(place);
      art->Paint(&painter, slot.topLeft(), OA::AvatarAt(place), colors);
      const QRectF around = QRectF(slot).adjusted(-2.5, -2.5, 2.5, 2.5);
      painter.setBrush(Qt::NoBrush);
      if (place == own)
      {
        // The player's own: a thick ring in the highlight colour.
        painter.setPen(Ring(colors.color(QPalette::Active, QPalette::Highlight), 3.0));
        painter.drawRoundedRect(around, RING_CORNER, RING_CORNER);
      }
      else if (place == m_hover || (hasFocus() && place == m_at))
      {
        // Under the mouse, or the keyboard's place: a ring in the letters' colour.
        painter.setPen(Ring(HomeLook::Mix(window_color, letters, 0.9), 2.0));
        painter.drawRoundedRect(around.adjusted(0.5, 0.5, -0.5, -0.5), RING_CORNER, RING_CORNER);
      }
      if (place == own && hasFocus() && place == m_at)
      {
        // The keyboard is on the marked one: a thin line around the ring.
        painter.setPen(Ring(HomeLook::Mix(window_color, letters, 0.75), 1.0));
        painter.drawRoundedRect(around.adjusted(-2.0, -2.0, 2.0, 2.0), RING_CORNER + 2.0,
                                RING_CORNER + 2.0);
      }
    }
  }

  void mouseMoveEvent(QMouseEvent* event) override { Hover(PlaceAt(event->position().toPoint())); }

  void leaveEvent(QEvent*) override { Hover(-1); }

  void mousePressEvent(QMouseEvent* event) override
  {
    const int place = PlaceAt(event->position().toPoint());
    if (event->button() != Qt::LeftButton || place < 0)
      return;
    m_at = place;
    m_chosen(OA::AvatarAt(place));
  }

  void keyPressEvent(QKeyEvent* event) override
  {
    int at = m_at;
    switch (event->key())
    {
    case Qt::Key_Left:
      at -= 1;
      break;
    case Qt::Key_Right:
      at += 1;
      break;
    case Qt::Key_Up:
      at -= COLUMNS;
      break;
    case Qt::Key_Down:
      at += COLUMNS;
      break;
    case Qt::Key_Home:
      at = 0;
      break;
    case Qt::Key_End:
      at = OA::AVATAR_COUNT - 1;
      break;
    case Qt::Key_PageUp:
      at -= 2 * COLUMNS;
      break;
    case Qt::Key_PageDown:
      at += 2 * COLUMNS;
      break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
      m_chosen(OA::AvatarAt(m_at));
      return;
    default:
      QWidget::keyPressEvent(event);
      return;
    }
    // A step that would leave the pictures stays where it is.
    if (at < 0 || at >= OA::AVATAR_COUNT)
      return;
    m_at = at;
    m_show(Slot(m_at));
    update();
  }

  void focusInEvent(QFocusEvent*) override { update(); }
  void focusOutEvent(QFocusEvent*) override { update(); }

private:
  // The picture at this point; -1 between two of them.
  static int PlaceAt(const QPoint& point)
  {
    const int x = point.x() - MARGIN, y = point.y() - MARGIN;
    if (x < 0 || y < 0 || x % PITCH >= SIDE || y % PITCH >= SIDE)
      return -1;
    const int column = x / PITCH, row = y / PITCH;
    return column < COLUMNS && row < ROWS ? row * COLUMNS + column : -1;
  }

  void Hover(int place)
  {
    if (place == m_hover)
      return;
    m_hover = place;
    // A pointing hand over every picture (the owner, 2026-12-25), the usual arrow between them.
    if (place >= 0)
      setCursor(Qt::PointingHandCursor);
    else
      unsetCursor();
    update();
  }

  const std::function<void(int)> m_chosen;
  const std::function<void(const QRect&)> m_show;
  int m_at = 0;
  int m_hover = -1;
};

AvatarPicker::AvatarPicker(QWidget* owner) : AccountLook::Window(owner), m_owner(owner)
{
  // The owner's word for it is "avatar window".
  setWindowTitle(tr("Avatar"));
  HomeLook::MarkOwnWindow(this);

  m_scroll = new QScrollArea;
  m_scroll->setFrameShape(QFrame::NoFrame);
  m_scroll->setWidgetResizable(false);
  m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  m_scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
  m_scroll->setFocusPolicy(Qt::NoFocus);
  HomeLook::SeeThrough(m_scroll, QStringLiteral("avatar_scroll"));
  m_scroll->viewport()->setAutoFillBackground(false);
  HomeLook::SeeThrough(m_scroll->viewport(), QStringLiteral("avatar_view"));
  m_grid = new Grid([this](int number) { Choose(number); },
                    [this](const QRect& slot) {
                      m_scroll->ensureVisible(slot.center().x(), slot.center().y(), SIDE / 2 + GAP,
                                              SIDE / 2 + GAP);
                    });
  m_scroll->setWidget(m_grid);
  m_scroll->verticalScrollBar()->setSingleStep(PITCH);

  // In place of the pictures while they cannot be read.
  m_words = AccountLook::NewLine(QStringLiteral("avatar_words"));
  m_words->setText(tr("The avatars are pictures from your Brawl disc. Set your Brawl disc, then "
                      "choose one here."));
  m_words->setAlignment(Qt::AlignCenter);
  m_words->setMargin(16);

  auto* const panel = new HomeLook::Panel(true);
  auto* const panel_layout = new QVBoxLayout(panel);
  panel_layout->setContentsMargins(PANEL_MARGIN, PANEL_MARGIN, PANEL_MARGIN, PANEL_MARGIN);
  panel_layout->setSpacing(0);
  panel_layout->addWidget(m_scroll);
  panel_layout->addWidget(m_words);
  auto* const layout = new QVBoxLayout(this);
  layout->setContentsMargins(WINDOW_MARGIN, WINDOW_MARGIN, WINDOW_MARGIN, WINDOW_MARGIN);
  layout->addWidget(panel);

  m_retry = new QTimer(this);
  m_retry->setInterval(RETRY_MS);
  connect(m_retry, &QTimer::timeout, this, [this] {
    // A disc that is set while the window is open is found without closing it.
    if (isVisible() && !AvatarArt::Instance()->Ready())
      AvatarArt::Instance()->Load();
    else
      m_retry->stop();
  });
  connect(AvatarArt::Instance(), &AvatarArt::Loaded, this, [this] {
    // The disc was set while the sentence stood here: the pictures take its place.
    Update();
    if (!isVisible())
      return;
    Grow();
    KeepOnScreen();
    m_grid->Take();
    m_grid->setFocus(Qt::OtherFocusReason);
  });
  connect(AccountHooks::Instance(), &AccountHooks::Changed, m_grid, [this] { m_grid->update(); });
  if (owner)
    owner->installEventFilter(this);
  Update();
}

void AvatarPicker::Open()
{
  AvatarArt::Instance()->Load();
  Update();
  if (!isVisible())
  {
    m_grid->Take();
    Place();
  }
  show();
  raise();
  activateWindow();
  if (AvatarArt::Instance()->Ready())
  {
    m_grid->setFocus(Qt::OtherFocusReason);
    const QRect at = m_grid->At();
    m_scroll->ensureVisible(at.center().x(), at.center().y(), SIDE, SIDE);
  }
  NOTICE_LOG_FMT(COMMON, "Account: the avatar window opened ({})",
                 AvatarArt::Instance()->Ready() ? "pictures" : "no disc");
}

void AvatarPicker::Update()
{
  const bool ready = AvatarArt::Instance()->Ready();
  m_scroll->setVisible(ready);
  m_words->setVisible(!ready);
  if (!ready && isVisible() && !m_retry->isActive())
    m_retry->start();
  m_grid->update();
  Fit();
}

void AvatarPicker::Fit()
{
  if (m_fitting)
    return;
  m_fitting = true;
  const int around = 2 * (WINDOW_MARGIN + PANEL_MARGIN);
  if (!AvatarArt::Instance()->Ready())
  {
    // Only the sentence: as wide as the pictures would be, as high as it needs.
    const int width = GRID_W + around;
    const int height = m_words->heightForWidth(GRID_W) + around;
    setFixedSize(width, std::max(height, 2 * SIDE));
  }
  else
  {
    // Never another number of pictures across: the width is the grid's, and the scroll bar's
    // beside it only while the window is too low for all eight rows.
    const int full = GRID_H + around;
    const int least = 2 * MARGIN + LEAST_ROWS * SIDE + (LEAST_ROWS - 1) * GAP + around;
    setMinimumHeight(least);
    setMaximumHeight(full);
    const bool scrolls = height() < full;
    const int bar =
        scrolls ? style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, m_scroll) : 0;
    setFixedWidth(GRID_W + around + bar);
  }
  m_fitting = false;
}

QMargins AvatarPicker::Frame() const
{
  // The frame around a window's inside is taken from the Profile window: both are dialogs, and
  // this one may not have been shown yet.
  if (!m_owner)
    return {};
  const QRect owner_frame = m_owner->frameGeometry();
  const QRect owner_inside = m_owner->geometry();
  return QMargins(owner_inside.left() - owner_frame.left(), owner_inside.top() - owner_frame.top(),
                  owner_frame.right() - owner_inside.right(),
                  owner_frame.bottom() - owner_inside.bottom());
}

void AvatarPicker::Grow()
{
  if (!AvatarArt::Instance()->Ready())
    return;
  // All eight rows where the screen has the room; otherwise as many as fit, and it scrolls.
  const QScreen* const here = m_owner ? m_owner->screen() : screen();
  const QMargins frame = Frame();
  const int around = 2 * (WINDOW_MARGIN + PANEL_MARGIN);
  const int most =
      here ? here->availableGeometry().height() - frame.top() - frame.bottom() : GRID_H + around;
  Fit();
  resize(width(), std::clamp(GRID_H + around, minimumHeight(), std::max(minimumHeight(), most)));
  Fit();
}

void AvatarPicker::Place()
{
  if (!m_owner)
    return;
  const QRect owner_frame = m_owner->frameGeometry();
  const QMargins frame = Frame();
  const QScreen* const screen = m_owner->screen();
  const QRect room = screen ? screen->availableGeometry() : owner_frame;
  Grow();
  const int outer_w = width() + frame.left() + frame.right();
  const int outer_h = height() + frame.top() + frame.bottom();
  // Right of the Profile window; left of it where the right has no room; else over it.
  int x = owner_frame.right() + 1 + BESIDE;
  if (x + outer_w > room.right() + 1)
    x = owner_frame.left() - BESIDE - outer_w;
  if (x < room.left())
    x = room.right() + 1 - outer_w;
  x = std::max(room.left(), x);
  int y = std::min(owner_frame.top(), room.bottom() + 1 - outer_h);
  y = std::max(room.top(), y);
  move(x, y);
  m_owner_at = m_owner->pos();
}

void AvatarPicker::KeepOnScreen()
{
  const QScreen* const here = screen();
  if (!here || !isVisible() || isMinimized())
    return;
  const QRect room = here->availableGeometry();
  QRect outer = frameGeometry();
  const int frame_h = outer.height() - height();
  // Too high for the screen: lower, and it scrolls.
  if (outer.height() > room.height())
  {
    resize(width(), std::max(minimumHeight(), room.height() - frame_h));
    outer = frameGeometry();
  }
  const int x = std::clamp(outer.left(), room.left(),
                           std::max(room.left(), room.right() + 1 - outer.width()));
  const int y = std::clamp(outer.top(), room.top(),
                           std::max(room.top(), room.bottom() + 1 - outer.height()));
  if (x != outer.left() || y != outer.top())
    move(x, y);
}

void AvatarPicker::Choose(int number)
{
  NOTICE_LOG_FMT(COMMON, "Account: avatar {} chosen in the avatar window", number);
  AccountHooks::Instance()->SetAvatar(number);
  close();
}

void AvatarPicker::showEvent(QShowEvent* event)
{
  AccountLook::Window::showEvent(event);
  if (event->spontaneous())
    return;
  if (!AvatarArt::Instance()->Ready())
    m_retry->start();
  Fit();
}

void AvatarPicker::resizeEvent(QResizeEvent* event)
{
  AccountLook::Window::resizeEvent(event);
  // The scroll bar comes and goes with the height: the pictures keep their ten across.
  Fit();
}

bool AvatarPicker::eventFilter(QObject* watched, QEvent* event)
{
  if (watched != m_owner)
    return AccountLook::Window::eventFilter(watched, event);
  switch (event->type())
  {
  case QEvent::Move:
    // The Profile window was moved: this one goes with it, and stays on the screen.
    if (isVisible() && !m_owner->isMinimized())
    {
      const QPoint now = m_owner->pos();
      move(pos() + (now - m_owner_at));
      m_owner_at = now;
      KeepOnScreen();
    }
    else
    {
      m_owner_at = m_owner->pos();
    }
    break;
  case QEvent::Resize:
  case QEvent::WindowStateChange:
  case QEvent::Show:
    if (isVisible())
      KeepOnScreen();
    break;
  case QEvent::Hide:
  case QEvent::Close:
    // With its Profile window. (Minimised, the Profile window is not hidden: this one is put away
    // and brought back by the system with it.)
    if (!m_owner->isMinimized())
      close();
    break;
  default:
    break;
  }
  return false;
}

// ---------------------------------------------------------------------------------------------

namespace
{
constexpr int DISC_AGAIN_MS = 3000;
}  // namespace

AvatarButton::AvatarButton(QWidget* parent) : QAbstractButton(parent)
{
  setFocusPolicy(Qt::StrongFocus);
  setAccessibleName(tr("Avatar"));
  setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
  setAttribute(Qt::WA_Hover);
  HomeLook::SeeThrough(this, QStringLiteral("avatar_button"));
  connect(this, &QAbstractButton::clicked, this, [this] {
    if (!m_picker)
      m_picker = new AvatarPicker(window());
    m_picker->Open();
  });
  connect(AccountHooks::Instance(), &AccountHooks::Changed, this, [this] { update(); });
  connect(AvatarArt::Instance(), &AvatarArt::Loaded, this, &AvatarButton::TakeReady);
  m_retry = new QTimer(this);
  m_retry->setInterval(DISC_AGAIN_MS);
  connect(m_retry, &QTimer::timeout, this, [this] {
    if (AvatarArt::Instance()->Ready() || !isVisible())
      m_retry->stop();
    else
      AvatarArt::Instance()->Load();
  });
  TakeReady();
}

void AvatarButton::TakeReady()
{
  // The owner, 2026-12-26: "when the disc isnt read yet, dont allow avatar to be clicked."
  const bool ready = AvatarArt::Instance()->Ready();
  setEnabled(ready);
  // The owner, 2026-12-25: the pointing hand over the clickable avatar.
  if (ready)
    setCursor(Qt::PointingHandCursor);
  else
    unsetCursor();
  setToolTip(ready ? tr("Choose your avatar") : QString());
  update();
}

QSize AvatarButton::sizeHint() const
{
  // The picture's own size, and the ring's room around it (.076 is one row higher).
  return {AvatarArt::SIDE + 2 * BUTTON_RING, AvatarArt::SIDE + 1 + 2 * BUTTON_RING};
}

QSize AvatarButton::minimumSizeHint() const
{
  return sizeHint();
}

void AvatarButton::paintEvent(QPaintEvent*)
{
  QPainter painter(this);
  painter.setRenderHint(QPainter::Antialiasing);
  const QPalette colors = window()->palette();
  AvatarArt::Instance()->Paint(&painter, QPoint(BUTTON_RING, BUTTON_RING),
                               AccountHooks::Instance()->Avatar(), colors, true);
  // The ring of the keyboard's place only when the keyboard brought it here (Tab): a window that
  // opens with it, or gets it back from the avatar window, does not show it as if chosen.
  const bool keys = hasFocus() && m_by_keys;
  if (!isEnabled() || (!keys && !underMouse() && !isDown()))
    return;
  const QColor window_color = colors.color(QPalette::Active, QPalette::Window);
  const QColor letters = colors.color(QPalette::Active, QPalette::WindowText);
  painter.setBrush(Qt::NoBrush);
  painter.setPen(Ring(keys ? colors.color(QPalette::Active, QPalette::Highlight) :
                             HomeLook::Mix(window_color, letters, 0.75),
                      keys ? 2.0 : 1.5));
  painter.drawRoundedRect(QRectF(BUTTON_RING, BUTTON_RING, AvatarArt::SIDE, AvatarArt::SIDE)
                              .adjusted(-1.75, -1.75, 1.75, 1.75),
                          RING_CORNER, RING_CORNER);
}

void AvatarButton::keyPressEvent(QKeyEvent* event)
{
  // Space is the button's own key; Enter opens the avatars too.
  if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) && !event->isAutoRepeat())
  {
    click();
    return;
  }
  QAbstractButton::keyPressEvent(event);
}

void AvatarButton::showEvent(QShowEvent* event)
{
  QAbstractButton::showEvent(event);
  // The Profile window reads the pictures itself; a disc set since the last time is found now, and
  // one set while it is open a little later.
  AvatarArt::Instance()->Load();
  TakeReady();
  if (!AvatarArt::Instance()->Ready())
    m_retry->start();
}

bool AvatarButton::event(QEvent* event)
{
  if (event->type() == QEvent::HoverEnter || event->type() == QEvent::HoverLeave)
    update();
  if (event->type() == QEvent::FocusIn)
  {
    const Qt::FocusReason why = static_cast<QFocusEvent*>(event)->reason();
    m_by_keys = why == Qt::TabFocusReason || why == Qt::BacktabFocusReason ||
                why == Qt::ShortcutFocusReason;
  }
  return QAbstractButton::event(event);
}
