// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <set>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "Core/Config/GraphicsSettings.h"
#include "Core/Orca/Pf.h"

namespace
{
// stage/melee of the disc, in lowercase.
constexpr std::string_view DISC_STAGES[] = {
    "stgbattlefield.pac", "stgcrayon.pac", "stgdolpic.pac", "stgdonkey.pac", "stgdxbigblue.pac",
    "stgdxcorneria.pac", "stgdxgarden.pac", "stgdxgreens.pac", "stgdxonett.pac",
    "stgdxonett_en.pac", "stgdxpstadium_en.pac", "stgdxrcruise.pac", "stgdxshrine.pac",
    "stgdxyorster.pac", "stgdxzebes.pac", "stgearth.pac", "stgemblem.pac", "stgemblem_00.pac",
    "stgemblem_01.pac", "stgemblem_02.pac", "stgfamicom.pac", "stgfinal.pac", "stgfzero.pac",
    "stggreenhill.pac", "stggw.pac", "stggw_en.pac", "stghalberd.pac", "stgice.pac",
    "stgjungle.pac", "stgkart.pac", "stgmadein_en.pac", "stgmansion.pac", "stgmariopast_00.pac",
    "stgmariopast_01.pac", "stgmetalgear_00.pac", "stgmetalgear_01.pac", "stgmetalgear_02.pac",
    "stgnewpork_en.pac", "stgnorfair.pac", "stgoldin.pac", "stgorpheon.pac", "stgpalutena.pac",
    "stgpictchat_en.pac", "stgpirates.pac", "stgplankton.pac", "stgstadium_en.pac",
    "stgstarfox_asteroid.pac", "stgstarfox_battleship.pac", "stgstarfox_corneria.pac",
    "stgstarfox_gdiff.pac", "stgstarfox_space.pac", "stgtengan_1.pac", "stgtengan_2.pac",
    "stgtengan_3.pac", "stgvillage_00_en.pac", "stgvillage_01_en.pac", "stgvillage_02_en.pac",
    "stgvillage_03_en.pac", "stgvillage_04_en.pac",
};
// No fighting stages: they get no folder.
constexpr std::string_view OTHER_FILES[] = {
    "stgchararoll.pac", "stgconfigtest.pac", "stgedit_0.pac", "stgedit_1.pac", "stgedit_2.pac",
    "stgheal.pac", "stghomerun.pac", "stghomerun_en.pac", "stgonlinetraining.pac",
    "stgresult_en.pac", "stgtargetlv1.pac", "stgtargetlv2.pac", "stgtargetlv3.pac",
    "stgtargetlv4.pac", "stgtargetlv5.pac",
};

int FoldersOf(std::string_view file)
{
  int count = 0;
  for (const Orca::Pf::StageFolder& stage : Orca::Pf::StageFolders())
    count += Orca::Pf::StageName(std::string(file), "stg" + std::string(stage.folder)) ? 1 : 0;
  return count;
}

// Every line ends with \r\n.
void ExpectWindowsLines(const std::string& text)
{
  ASSERT_TRUE(text.ends_with("\r\n"));
  for (size_t i = 0; i < text.size(); ++i)
  {
    if (text[i] == '\n')
      EXPECT_TRUE(i > 0 && text[i - 1] == '\r') << i;
    else if (text[i] == '\r')
      EXPECT_TRUE(i + 1 < text.size() && text[i + 1] == '\n') << i;
  }
}
}  // namespace

TEST(OrcaPf, StageFoldersAreLowercaseAndDistinct)
{
  const auto folders = Orca::Pf::StageFolders();
  EXPECT_EQ(folders.size(), 41u);
  std::set<std::string_view> names;
  std::set<std::string_view> titles;
  for (const Orca::Pf::StageFolder& stage : folders)
  {
    EXPECT_FALSE(stage.folder.empty());
    EXPECT_EQ(stage.folder.find_first_not_of("abcdefghijklmnopqrstuvwxyz"), std::string_view::npos)
        << stage.folder;
    EXPECT_TRUE(names.insert(stage.folder).second) << stage.folder;
    EXPECT_FALSE(stage.title.empty());
    EXPECT_TRUE(titles.insert(stage.title).second) << stage.title;
  }
}

TEST(OrcaPf, EveryStageFileBelongsToOneFolderAndEveryFolderHasAFile)
{
  for (const std::string_view file : DISC_STAGES)
    EXPECT_EQ(FoldersOf(file), 1) << file;
  for (const std::string_view file : OTHER_FILES)
    EXPECT_EQ(FoldersOf(file), 0) << file;
  for (const Orca::Pf::StageFolder& stage : Orca::Pf::StageFolders())
  {
    int files = 0;
    for (const std::string_view file : DISC_STAGES)
    {
      files +=
          Orca::Pf::StageName(std::string(file), "stg" + std::string(stage.folder)) ? 1 : 0;
    }
    EXPECT_GT(files, 0) << stage.folder;
  }
}

TEST(OrcaPf, MainReadmeIsTheApprovedText)
{
  // As the owner approved it, with the folders in lowercase.
  std::string expected = R"(Custom textures for Subspace

You can use either method, or both. Restart the game after adding files.

1. Costume and stage files (.pac)
Put the file in its character's folder in Load\fighter, or its stage's folder in Load\stage. It must have the same name as the game file it replaces, such as FitMario00.pac. The readme in each folder lists the names. Only the textures are used, not custom models.

2. Dolphin textures (tex1_... .png or .dds)
Put them in Load\dol, and don't change their names. You can use folders inside dol to keep them sorted.
To make your own, turn on texture dumping in the graphics settings and play. The game's textures are saved in Dump. Edit the ones you want, then move them to Load\dol. Files left in Dump are not used.

If both methods change the same texture, the Dolphin one is used.
Only you see your custom textures. They work online.
)";
  for (size_t at = 0; (at = expected.find('\n', at)) != std::string::npos; at += 2)
    expected.insert(at, 1, '\r');
  EXPECT_EQ(Orca::Pf::MainReadme(), expected);
}

TEST(OrcaPf, GuideTextNamesTheFilesAndTheFolderForDolphinTextures)
{
  const std::string fighter = Orca::Pf::GuideText(
      "mario", false, {{"FitMario00.pac", "fighter/mario/FitMario00.pac"},
                       {"FitMario02.pac", "fighter/mario/FitMario02.pac"}});
  const std::string stage = Orca::Pf::GuideText(
      "Battlefield", true, {{"STGBATTLEFIELD.PAC", "stage/melee/STGBATTLEFIELD.PAC"}});
  const std::string parts = Orca::Pf::GuideText(
      "Flat Zone 2", true,
      {{"STGGW.PAC", "stage/melee/STGGW.PAC"}, {"STGGW_en.PAC", "stage/melee/STGGW_en.PAC"}});
  EXPECT_TRUE(fighter.starts_with("Custom mario costumes\r\n"));
  EXPECT_NE(fighter.find("\r\n  FitMario00.pac\r\n  FitMario02.pac\r\n"), std::string::npos);
  EXPECT_TRUE(stage.starts_with("Custom Battlefield textures\r\n"));
  EXPECT_NE(stage.find("\r\n  STGBATTLEFIELD.PAC\r\n"), std::string::npos);
  EXPECT_NE(parts.find("\r\n  STGGW.PAC\r\n  STGGW_en.PAC\r\n"), std::string::npos);
  for (const std::string& text : {fighter, stage, parts})
  {
    ExpectWindowsLines(text);
    EXPECT_NE(text.find("put them in Load\\dol and"), std::string::npos);
    EXPECT_EQ(text.find("anywhere else in the Textures folder"), std::string::npos);
    EXPECT_EQ(text.find("main texture"), std::string::npos);
  }
}

TEST(OrcaPf, CustomTexturesLoadUnlessSwitchedOff)
{
  EXPECT_TRUE(Config::GFX_HIRES_TEXTURES.GetDefaultValue());
}
