// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Orca::Pf
{
struct Texture
{
  std::vector<std::string> ids;
  std::string path;
};

// The Brawl disc of a game that the launcher runs itself (offline); empty for any other game. The
// disc that the game program gives to UX::SetGameDisc comes first.
void SetLauncherDisc(std::string path);

std::vector<Texture> Build();

// A stage's folder below Load/stage: the game's file name without STG, in lowercase.
struct StageFolder
{
  std::string_view folder;
  std::string_view title;
};
std::span<const StageFolder> StageFolders();

// Whether a file of the disc belongs to the stage whose files begin with prefix; both in lowercase.
bool StageName(const std::string& lower, const std::string& prefix);

// Textures/RSBE01/readme.txt.
std::string MainReadme();

// The readme of one character's or stage's folder. files: name and path on the disc.
std::string GuideText(const std::string& title, bool stages,
                      const std::vector<std::pair<std::string, std::string>>& files);

// Makes load/fighter/<character> and load/stage/<stage> with a readme each, then the previews. What
// is there already stays as it is. may_preview is asked before each preview; false ends them, and a
// later call makes the rest. Reads the disc: not for the UI thread.
void WriteTextureFolders(const std::string& disc, const std::string& load,
                         const std::function<bool()>& may_preview);
}  // namespace Orca::Pf
