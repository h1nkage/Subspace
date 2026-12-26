// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QImage>

// The home screen's pictures: the background, which comes with the app (Sys\Resources\home_light.png),
// and the circle, made larger and cleaner from the Brawl disc's own small one. This takes a moment: not
// for the window's thread.
struct HomePicture
{
  QImage light;  // the round picture behind everything; its rim is at LIGHT_RIM of half its width
  QImage ring;   // the main menu's circle, its black parts clear
};
constexpr double LIGHT_RIM = 69.0 / 74.0;

// The app's own background picture, as loaded, and the lower half of the main menu's circle from the
// disc (MenMainSg11). A circle of another shape than on the disc gives none.
HomePicture MakeHomePicture(const QImage& light, const QImage& lower_circle);
