// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace Orca::Pf
{
struct Texture
{
  std::vector<std::string> ids;
  std::string path;
};

std::vector<Texture> Build();

void WriteGuides(const std::string& disc, const std::string& root, bool stages,
                 const std::vector<std::pair<std::string, std::vector<std::string>>>& folders);
}  // namespace Orca::Pf
