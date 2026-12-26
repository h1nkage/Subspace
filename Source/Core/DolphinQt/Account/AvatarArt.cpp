// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/AvatarArt.h"

#include <cmath>
#include <optional>
#include <string>
#include <thread>

#include <QApplication>
#include <QColor>
#include <QDateTime>
#include <QFile>
#include <QMetaObject>
#include <QPaintDevice>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPen>
#include <QPointF>
#include <QPointer>
#include <QRectF>
#include <QSize>

#include "Common/Logging/Log.h"
#include "Core/Orca/Games/Brawl/ReplayArt.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/ReplayLaunch.h"

namespace OA = Orca::Account;
namespace Art = Orca::UX::ReplayArt;

namespace
{
// The disc is not looked for more often than this (every opening of a window asks).
constexpr qint64 TRY_AGAIN_MS = 3000;
// The series' symbols are see-through: .000 to this one, and .999.
constexpr int LAST_SYMBOL = 21;
// Behind a see-through picture in a dark style (looked at on dark, 2026-12-25): the black
// Game & Watch symbol (.018) cannot be seen on a dark panel, and on a plate that is only a little
// lighter the grey ones (.009, .014) go instead. So the plate is as light as a light style's
// window: every symbol reads on it as it does there. A light style needs none.
constexpr int PLATE_RED = 214;
constexpr int PLATE_GREEN = 212;
constexpr int PLATE_BLUE = 210;
constexpr double PLATE_CORNER = 6.0;

// For the tests: no pictures while this switch is "1", or while the file it names is there (the
// test takes the file away to see that a later Load finds the disc).
bool SwitchedOff()
{
  const QString off = Chat::TestSwitch("ORCA_TEST_AVATAR_NO_ART");
  return !off.isEmpty() && (off == QStringLiteral("1") || QFile::exists(off));
}

QImage ToImage(const std::optional<Art::Image>& image)
{
  if (!image || image->width <= 0 || image->height <= 0 ||
      image->rgba.size() <
          static_cast<size_t>(image->width) * static_cast<size_t>(image->height) * 4)
  {
    return {};
  }
  const QImage view(image->rgba.data(), image->width, image->height, image->width * 4,
                    QImage::Format_RGBA8888);
  return view.copy();
}
}  // namespace

AvatarArt* AvatarArt::Instance()
{
  // Made by the first window that shows an avatar, on the main thread; it goes with the
  // application object.
  static AvatarArt* const instance = new AvatarArt;
  return instance;
}

AvatarArt::AvatarArt() : QObject(qApp)
{
}

bool AvatarArt::SeeThrough(int number)
{
  return (number >= 0 && number <= LAST_SYMBOL) || number == OA::AVATAR_EXTRA;
}

void AvatarArt::Load()
{
  if (m_ready || m_loading)
    return;
  const qint64 now = QDateTime::currentMSecsSinceEpoch();
  if (m_tried_ms != 0 && now - m_tried_ms < TRY_AGAIN_MS)
    return;
  m_tried_ms = now;
  if (SwitchedOff())
  {
    if (!m_said)
      NOTICE_LOG_FMT(COMMON, "Avatars: no pictures: switched off for a test");
    m_said = true;
    return;
  }
  m_loading = true;
  QPointer<AvatarArt> self(this);
  std::thread([self] {
    // The pictures are on every version of the disc.
    const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc(0);
    std::vector<QImage> images;
    if (disc)
    {
      std::vector<int> numbers;
      for (int place = 0; place < OA::AVATAR_COUNT; ++place)
        numbers.push_back(OA::AvatarAt(place));
      for (const std::optional<Art::Image>& one : Art::Avatars(*disc, numbers))
        images.push_back(ToImage(one));
    }
    QMetaObject::invokeMethod(
        qApp,
        [self, found = disc.has_value(), images = std::move(images)]() mutable {
          if (self)
            self->Done(found, std::move(images));
        },
        Qt::QueuedConnection);
  }).detach();
}

void AvatarArt::Done(bool found, std::vector<QImage> images)
{
  m_loading = false;
  int read = 0;
  for (const QImage& one : images)
    read += one.isNull() ? 0 : 1;
  // Without .000 there is nothing to show for most players: taken as no pictures at all.
  if (images.size() != m_images.size() || images.front().isNull())
  {
    // Every opening of a window looks again; said once.
    if (!m_said)
    {
      NOTICE_LOG_FMT(COMMON, "Avatars: no pictures: {}",
                     found ? "the disc's friend list pictures couldn't be read" :
                             "no Brawl disc in the game folders");
    }
    m_said = true;
    return;
  }
  for (size_t place = 0; place < m_images.size(); ++place)
    m_images[place] = std::move(images[place]);
  m_pixmaps.clear();
  m_ready = true;
  NOTICE_LOG_FMT(COMMON, "Avatars: {} of {} pictures read from the disc", read, m_images.size());
  emit Loaded();
}

const QPixmap& AvatarArt::Picture(int place, double ratio)
{
  const int thousandths = static_cast<int>(std::lround(ratio * 1000.0));
  const auto key = std::make_pair(place, thousandths);
  auto it = m_pixmaps.find(key);
  if (it != m_pixmaps.end())
    return it->second;
  const QImage& image = m_images[static_cast<size_t>(place)];
  QPixmap pixmap;
  if (!image.isNull())
  {
    if (thousandths == 1000)
    {
      pixmap = QPixmap::fromImage(image);
    }
    else
    {
      // A scaled display: one picture made for exactly its pixels, so that nothing is scaled
      // again while it is drawn. A whole ratio (200 %) repeats each pixel and stays sharp; a
      // part one (125 %, 150 %) is smoothed once.
      const QSize pixels(static_cast<int>(std::lround(image.width() * ratio)),
                         static_cast<int>(std::lround(image.height() * ratio)));
      const bool whole = thousandths % 1000 == 0;
      pixmap = QPixmap::fromImage(image.scaled(pixels, Qt::IgnoreAspectRatio,
                                               whole ? Qt::FastTransformation :
                                                       Qt::SmoothTransformation));
      pixmap.setDevicePixelRatio(ratio);
    }
  }
  return m_pixmaps.emplace(key, std::move(pixmap)).first->second;
}

void AvatarArt::Paint(QPainter* painter, const QPointF& at, int number, const QPalette& colors,
                      bool plate)
{
  number = OA::AvatarOrDefault(number);
  const QColor window = colors.color(QPalette::Active, QPalette::Window);
  const QColor letters = colors.color(QPalette::Active, QPalette::WindowText);
  const QRectF slot(at.x(), at.y(), SIDE, SIDE);
  const QPaintDevice* const device = painter->device();
  const QPixmap* picture = nullptr;
  if (m_ready)
  {
    const QPixmap& found =
        Picture(OA::AvatarPlace(number), device ? device->devicePixelRatioF() : 1.0);
    if (!found.isNull())
      picture = &found;
  }

  painter->save();
  painter->setRenderHint(QPainter::Antialiasing);
  if (!picture)
  {
    // No disc (or no such picture on it): a plain person on a quiet plate, as large as a picture,
    // so that rows keep their height.
    painter->setPen(QPen(HomeLook::Mix(window, letters, 0.30), 1.0));
    painter->setBrush(HomeLook::Mix(window, letters, 0.08));
    painter->drawRoundedRect(slot.adjusted(0.5, 0.5, -0.5, -0.5), PLATE_CORNER, PLATE_CORNER);
    QPainterPath shoulders;
    shoulders.moveTo(at.x() + 10.0, at.y() + 41.0);
    shoulders.cubicTo(at.x() + 10.0, at.y() + 30.0, at.x() + 16.0, at.y() + 26.5, at.x() + 24.0,
                      at.y() + 26.5);
    shoulders.cubicTo(at.x() + 32.0, at.y() + 26.5, at.x() + 38.0, at.y() + 30.0, at.x() + 38.0,
                      at.y() + 41.0);
    shoulders.closeSubpath();
    painter->setPen(Qt::NoPen);
    painter->setBrush(HomeLook::Mix(window, letters, 0.50));
    painter->drawEllipse(QPointF(at.x() + 24.0, at.y() + 16.5), 7.5, 7.5);
    painter->drawPath(shoulders);
    painter->restore();
    return;
  }
  if (SeeThrough(number) && (plate || HomeLook::IsDark(colors)))
  {
    painter->setPen(Qt::NoPen);
    painter->setBrush(QColor(PLATE_RED, PLATE_GREEN, PLATE_BLUE));
    painter->drawRoundedRect(slot, PLATE_CORNER, PLATE_CORNER);
  }
  // At its own size, on whole pixels: never smoothed here.
  painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
  painter->drawPixmap(at, *picture);
  painter->restore();
}
