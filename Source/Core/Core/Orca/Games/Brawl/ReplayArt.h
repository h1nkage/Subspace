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

// THE ONE-LINE SWITCH for the stages' pictures in the Spectate rows and the Replays cells.
//   false: the replay list's pictures, MenCollReplaySt.NN of menu/collection/Replay_en.brres,
//          112x88 (104x88 for two of the special modes). The build's choice (2026-12-25).
//   true:  the stage select screen's, MenSelmapPrevbase.NN of
//          menu/selmap_common/Selmap_common_en.brres, 176x176, and the replay list's one only
//          where that file has none (the custom stage, the special modes).
// The cells' sizes follow it (DolphinQt/HomeLook.h: STAGE_W, STAGE_H and the rows' height).
constexpr bool STAGE_ART_PREVIEWS = false;
constexpr int STAGE_ART_W = STAGE_ART_PREVIEWS ? 176 : 112;
constexpr int STAGE_ART_H = STAGE_ART_PREVIEWS ? 176 : 88;

bool Load(const std::string& disc_path);
// The picture of a stage by its number in the replay list (ReplayInfo::StageFrame).
std::optional<Image> Stage(int frame);
// A fighter's small face in one of his colours. A colour he does not have (ReplayInfo::CostumeCount),
// or one the disc has no picture for, gives his first one.
std::optional<Image> Stock(int number, int colour);
// The NNN of that picture's name, InfStc.NNN. The numbers of two fighters can follow each other, so a
// colour too many would be another fighter's picture.
int StockPictureNumber(int number, int colour);
std::optional<Image> PortStock(int index);
// The wide face Brawl's own replay list shows; one per character, no colours. A number below zero,
// or one the disc has no face for, gives the disc's "no entry" plate.
std::optional<Image> Face(int number);

// For the home screen, read from the disc at each call: the lower half of the circle in Brawl's main
// menu. The orb of the Subspace Emissary's map is no longer read (2026-12-24): `orb` stays empty.
struct HomeImages
{
  std::optional<Image> circle;
  std::optional<Image> orb;
};
HomeImages Home(const std::string& disc_path);

// The avatars (the owner, 2026-12-25): the pictures of Brawl's own friend list,
// MenWifiListIcn.NNN of menu/wifi/wifi_friend_list_en.brres, 48x48 (.076 is 48x49). Read from the
// disc at each call, like Home: it does not wait for Load and keeps nothing, so a disc that is set
// later is read by the next call. One entry per number asked for, in that order; an entry is
// empty when the disc has no such picture. Empty altogether when the disc or the file cannot be
// read.
constexpr int AVATAR_SIDE = 48;
std::vector<std::optional<Image>> Avatars(const std::string& disc_path,
                                          const std::vector<int>& numbers);
}
