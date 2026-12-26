// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// How the players of a Spectate row or a Replays cell share ONE line (owner, 2026-12-25: "theres
// never any wrapping ... truncating names with elipses ... however short it needs to be to stay on
// one line"). Numbers only, no window: the cells' painter (DolphinQt/HomeLook.cpp) measures the
// letters and asks here.

#include <algorithm>
#include <cstddef>
#include <vector>

namespace Orca::NameFit
{
// The width each player gets in a line `room` wide. `wanted[i]`: what player i needs to show the
// whole name. `least[i]`: what the player keeps whatever happens (the portrait, or one letter of
// the name and the dots); taken as no more than wanted[i].
//  - Everything fits: everybody gets what is wanted.
//  - Otherwise the widest are cut first, down to one common width, so that short names stay whole;
//    nobody goes under their least. The line is then exactly `room` wide.
//  - Even the leasts do not fit: everybody gets the least (the line is wider than `room`; nothing
//    is dropped).
inline std::vector<int> Share(const std::vector<int>& wanted, const std::vector<int>& least,
                              int room)
{
  const std::size_t count = wanted.size();
  std::vector<int> low(count, 0);
  long long all = 0;
  long long all_low = 0;
  int widest = 0;
  for (std::size_t i = 0; i < count; ++i)
  {
    const int want = std::max(0, wanted[i]);
    low[i] = std::clamp(i < least.size() ? least[i] : 0, 0, want);
    all += want;
    all_low += low[i];
    widest = std::max(widest, want);
  }
  std::vector<int> widths(count);
  for (std::size_t i = 0; i < count; ++i)
    widths[i] = std::max(0, wanted[i]);
  if (all <= room)
    return widths;
  if (all_low >= room)
    return low;

  // The highest common width under which the line fits.
  const auto at = [&](int cap, std::size_t i) {
    return std::max(low[i], std::min(std::max(0, wanted[i]), cap));
  };
  const auto sum_at = [&](int cap) {
    long long sum = 0;
    for (std::size_t i = 0; i < count; ++i)
      sum += at(cap, i);
    return sum;
  };
  int fits = 0;
  int too_wide = widest;
  while (too_wide - fits > 1)
  {
    const int middle = fits + (too_wide - fits) / 2;
    if (sum_at(middle) <= room)
      fits = middle;
    else
      too_wide = middle;
  }
  long long used = 0;
  for (std::size_t i = 0; i < count; ++i)
  {
    widths[i] = at(fits, i);
    used += widths[i];
  }
  // What whole pixels are left go to the cut ones, one each, from the first.
  for (std::size_t i = 0; i < count && used < room; ++i)
  {
    if (widths[i] == fits && std::max(0, wanted[i]) > fits)
    {
      ++widths[i];
      ++used;
    }
  }
  return widths;
}

// The widest a gap between two players gets, in pixels: "vs." with the room around it, or the room
// between two team mates (owner, 2026-12-25: "same way the 64 pixel spacing was done but 128",
// "dont adjust anymore").
constexpr int GAP_MOST = 128;

// The width of each gap between the players of a line. `least[i]`: the smallest width of gap i
// (what it had before the gaps could grow). `spare`: the pixels the line has left once every
// player has the width Share gave and every gap its least.
//  - Nothing spare (names are cut, or the line is exactly full): every gap has its least.
//  - Otherwise the gaps grow by the same amount each, none beyond `most`; a gap whose least is
//    `most` or more stays as it is. What whole pixels are left go to the first gaps that can still
//    grow, one each. The gaps together never take more than `spare` over their leasts.
inline std::vector<int> Gaps(const std::vector<int>& least, int spare, int most = GAP_MOST)
{
  const std::size_t count = least.size();
  std::vector<int> gaps(count);
  int widest_growth = 0;
  for (std::size_t i = 0; i < count; ++i)
  {
    gaps[i] = std::max(0, least[i]);
    widest_growth = std::max(widest_growth, most - gaps[i]);
  }
  if (spare <= 0 || widest_growth <= 0)
    return gaps;
  const auto growth_at = [&](int add, std::size_t i) {
    return std::min(add, std::max(0, most - std::max(0, least[i])));
  };
  const auto sum_at = [&](int add) {
    long long sum = 0;
    for (std::size_t i = 0; i < count; ++i)
      sum += growth_at(add, i);
    return sum;
  };
  // The largest common growth the spare room pays for.
  int fits = 0;
  int too_much = widest_growth + 1;
  while (too_much - fits > 1)
  {
    const int middle = fits + (too_much - fits) / 2;
    if (sum_at(middle) <= spare)
      fits = middle;
    else
      too_much = middle;
  }
  long long used = 0;
  for (std::size_t i = 0; i < count; ++i)
  {
    const int growth = growth_at(fits, i);
    gaps[i] += growth;
    used += growth;
  }
  for (std::size_t i = 0; i < count && used < spare; ++i)
  {
    if (gaps[i] < most && growth_at(fits, i) == fits)
    {
      ++gaps[i];
      ++used;
    }
  }
  return gaps;
}

// How many of a name's `letters` are kept before the dots when the whole name does not fit in
// `room`: the most for which `cut_width(kept)` (the width of that many letters and the dots) fits;
// never fewer than 1, never all of them. A name of one letter keeps it.
template <typename Width>
int LettersKept(int letters, int room, Width&& cut_width)
{
  for (int kept = letters - 1; kept > 1; --kept)
  {
    if (cut_width(kept) <= room)
      return kept;
  }
  return 1;
}
}  // namespace Orca::NameFit
