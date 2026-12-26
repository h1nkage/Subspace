// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <map>
#include <utility>
#include <vector>

#include <QImage>
#include <QObject>
#include <QPixmap>

#include "Core/Orca/Account/Account.h"

class QPainter;
class QPalette;
class QPointF;

// The avatars' pictures (the owner, 2026-12-25): MenWifiListIcn.000 to .078 and .999 of the Brawl
// disc's own friend list, read once on a thread of its own and kept. The Profile window, the
// Friends List and Online Now ask for them themselves (Load); none of them waits for the Spectate
// or the Replays window. While there is no disc a plain person stands in a picture's place, and
// every later Load looks for the disc again.
//
// Main thread only.
class AvatarArt final : public QObject
{
  Q_OBJECT

public:
  // A picture's size in the windows, at 100 % display scale: the disc's own (48x48; .076 is one
  // row higher and is drawn so). Never scaled in the windows' own pixels.
  static constexpr int SIDE = 48;

  static AvatarArt* Instance();

  // Reads the pictures unless they are there, are being read, or were looked for a moment ago.
  void Load();
  bool Ready() const { return m_ready; }

  // Draws avatar `number` with its top left corner at `at` (whole pixels), SIDE wide. A number
  // that is no avatar is drawn as .000. Without the disc's pictures: a plain person of the same
  // size. `colors`: the window's, for that person and for the plate behind a see-through picture
  // in a dark style.
  // plate: the light plate stands behind a see-through picture in every style (for a place
  // that is not on a panel: the Profile window's own background is dark in both styles).
  void Paint(QPainter* painter, const QPointF& at, int number, const QPalette& colors,
             bool plate = false);

  // Which pictures are see-through (the series' symbols .000 to .021, and .999): the others are
  // faces with a frame of their own.
  static bool SeeThrough(int number);

signals:
  // The pictures came: what shows avatars draws itself again.
  void Loaded();

private:
  AvatarArt();
  void Done(bool found, std::vector<QImage> images);
  // The picture for a display of this pixel ratio; an empty one when there is none.
  const QPixmap& Picture(int place, double ratio);

  bool m_ready = false;
  bool m_loading = false;
  bool m_said = false;
  qint64 m_tried_ms = 0;
  std::array<QImage, Orca::Account::AVATAR_COUNT> m_images;
  // By place in the picker and by the display's pixel ratio (in thousandths).
  std::map<std::pair<int, int>, QPixmap> m_pixmaps;
};
