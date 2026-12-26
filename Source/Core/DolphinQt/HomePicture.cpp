// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/HomePicture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <vector>

namespace
{
float Step(float v)
{
  v = std::clamp(v, 0.0f, 1.0f);
  return v * v * (3 - 2 * v);
}

// The circle, larger, with sharp edges between its gray and its black, and the black clear. The upper
// half is the lower one's mirror image. Its middle is at 32, 32 and its radius 31 of the disc's pixels.
QImage MakeRing(const QImage& lower)
{
  constexpr int WIDTH = 72;
  constexpr int HEIGHT = 64;
  constexpr int MIDDLE = 32;
  constexpr int RADIUS = 31;
  constexpr int UP = 5;
  constexpr float GRAY = 0.58f;
  if (lower.width() != WIDTH || lower.height() != HEIGHT / 2)
    return {};
  std::vector<float> light(WIDTH * HEIGHT);
  for (int y = 0; y < HEIGHT / 2; ++y)
  {
    for (int x = 0; x < WIDTH; ++x)
    {
      const float value = qRed(lower.pixel(x, y)) / 255.0f;
      light[(MIDDLE + y) * WIDTH + x] = value;
      light[(MIDDLE - 1 - y) * WIDTH + x] = value;
    }
  }
  // The mean of `weight` around a point.
  const auto mean = [&light](float px, float py, int reach, const auto& weight) {
    float sum = 0, all = 0;
    for (int y = std::max(0, int(py) - reach); y <= std::min(HEIGHT - 1, int(py) + reach); ++y)
    {
      for (int x = std::max(0, int(px) - reach); x <= std::min(WIDTH - 1, int(px) + reach); ++x)
      {
        const float w = weight(x, y);
        sum += w * light[y * WIDTH + x];
        all += w;
      }
    }
    return all > 1e-9f ? sum / all : 0.0f;
  };
  const auto gray = [&](float px, float py, float sigma) {
    return mean(px, py, int(std::ceil(sigma * 3)) + 1, [&](int x, int y) {
      const float dx = x + 0.5f - px, dy = y + 0.5f - py;
      return light[y * WIDTH + x] > GRAY ? std::exp(-(dx * dx + dy * dy) / (2 * sigma * sigma)) : 0.0f;
    });
  };
  // The same along the arc through the point.
  const auto arc = [&](float px, float py, float across, float along) {
    const float r = std::hypot(px - MIDDLE, py - MIDDLE), turn = std::atan2(py - MIDDLE, px - MIDDLE);
    return mean(px, py, int(std::ceil(along * 2.5f)) + 1, [&](int x, int y) {
      const float cx = x + 0.5f - MIDDLE, cy = y + 0.5f - MIDDLE;
      const float a = (std::hypot(cx, cy) - r) / across;
      const float b =
          std::remainder(std::atan2(cy, cx) - turn, 2 * std::numbers::pi_v<float>) * r / along;
      return std::exp(-(a * a + b * b) / 2);
    });
  };

  constexpr int SIDE = 2 * RADIUS * UP;
  QImage out(SIDE, SIDE, QImage::Format_ARGB32);
  for (int oy = 0; oy < SIDE / 2; ++oy)
  {
    for (int ox = 0; ox < SIDE; ++ox)
    {
      const float px = (ox + 0.5f) / UP + MIDDLE - RADIUS, py = (oy + 0.5f) / UP + MIDDLE;
      const float from = std::hypot(px - MIDDLE, py - MIDDLE);
      const float disc = Step((RADIUS - from) * UP / 2 + 0.5f);
      float shade = 0;
      if (disc > 0)
      {
        float g = gray(px, py, 0.62f);
        if (g <= 0)
          g = gray(px, py, 1.2f);
        // The ring's edges are arcs: smooth along them, but not near the straight notch.
        const float off = from > 23 ? 9 : std::hypot(std::max(0.0f, px - 30), std::max(0.0f, py - MIDDLE - 5));
        const float along = std::clamp(0.5f + (off - 1.5f) * 0.6f, 0.5f, 2.6f);
        if (g > 0)
          shade = g * Step((arc(px, py, 0.5f, along) / g - 0.5f) * UP / 3 + 0.5f);
      }
      const float bright = 255 * shade * disc;
      const float solid = std::min(bright / 150, 1.0f);
      const int c = solid > 0 ? static_cast<int>(std::min(255.0f, bright / solid)) : 0;
      const QRgb color = qRgba(c, c, c, static_cast<int>(std::lround(255 * solid)));
      out.setPixel(ox, SIDE / 2 + oy, color);
      out.setPixel(ox, SIDE / 2 - 1 - oy, color);
    }
  }
  return out;
}
}  // namespace

HomePicture MakeHomePicture(const QImage& light, const QImage& lower_circle)
{
  return {light.isNull() ? QImage() : light.convertToFormat(QImage::Format_RGB32), MakeRing(lower_circle)};
}
