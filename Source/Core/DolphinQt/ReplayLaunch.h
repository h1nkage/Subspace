// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

namespace ReplayLaunch
{
void LinkReplayFiles();
bool IsReplayPath(const std::string& path);
std::optional<std::string> FindBrawlDisc();
bool StartEngine(const std::string& replay, const std::string& disc, std::string* error,
                 const std::string& mode = {});
}
