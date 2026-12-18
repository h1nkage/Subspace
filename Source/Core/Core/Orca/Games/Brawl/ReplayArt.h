// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Orca::UX::ReplayArt
{
struct Image
{
  int width = 0;
  int height = 0;
  std::vector<u8> rgba;
};

bool Load(const std::string& disc_path);
std::optional<Image> Stage(int frame);
std::optional<Image> Stock(int number, int colour);
std::optional<Image> PortStock(int index);
}
