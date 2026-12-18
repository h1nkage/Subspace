// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "Core/Orca/Games/Brawl/ReplayInfo.h"

namespace Orca::UX::ReplayVideoInfo
{
inline constexpr const char* TAG_KEY = "subspace_info";
inline constexpr int VERSION = 1;

struct VideoInfo
{
  bool render = false;
  int from_frame = 0;
  int to_frame = 0;
  int width = 0;
  int height = 0;
  std::string mode;
  ReplayInfo::Info match;
};

std::string Build(const VideoInfo& video);
std::string WithSize(std::string_view text, int width, int height);
std::optional<VideoInfo> Parse(std::string_view text);
std::optional<std::string> ReadTag(const std::string& path);
}
