// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include <OptionParser.h>
#include <gtest/gtest.h>

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/Launch.h"
#include "Core/Orca/Profile.h"
#include "UICommon/CommandLineParse.h"

namespace
{

bool Refused(const std::string& text)
{
  std::string error;
  const bool refused = !Orca::ParseLaunchIni(text, &error).has_value();
  return refused && !error.empty();
}
}

TEST(OrcaLaunch, SaysWhyTheDiscDidNotOpen)
{
  EXPECT_EQ(Orca::DiscOpenProblem(""), "no disc is set");
  const std::string dir = File::CreateTempDir();
  const std::string gone = Orca::DiscOpenProblem(dir + "/gone.iso");
  EXPECT_TRUE(gone.starts_with("its disc won't open: ")) << gone;
#ifndef _WIN32
  const std::string folder = Orca::DiscOpenProblem(dir);
  EXPECT_TRUE(folder.starts_with("its disc won't read: ")) << folder;
#endif
  const std::string short_file = dir + "/short.iso";
  ASSERT_TRUE(File::WriteStringToFile(short_file, "ab"));
  EXPECT_EQ(Orca::DiscOpenProblem(short_file), "its disc file is cut short");
  const std::string text = dir + "/notes.txt";
  ASSERT_TRUE(File::WriteStringToFile(text, std::string(64, 'x')));
  EXPECT_EQ(Orca::DiscOpenProblem(text),
            "its disc file (.txt, 64 bytes) isn't a disc image Orca reads");
  const std::string odd = dir + "/Super Smash Bros. Brawl (USA)";
  ASSERT_TRUE(File::WriteStringToFile(odd, std::string(64, 'x')));
  EXPECT_EQ(Orca::DiscOpenProblem(odd),
            "its disc file (no plain extension, 64 bytes) isn't a disc image Orca reads");
  File::DeleteDirRecursively(dir);
}

TEST(OrcaLaunch, DiscPathWithEqualsArrivesWhole)
{
  Config::Init();
  const auto parser =
      CommandLineParse::CreateParser(CommandLineParse::ParserOptions::OmitGUIOptions);
  CommandLineParse::ParseArguments(parser.get(),
                                   {"-C", "Dolphin.Core.DefaultISO=/games/brawl=rev2.iso"});
  EXPECT_EQ(Config::Get(Config::LayerType::CommandLine, Config::MAIN_DEFAULT_ISO),
            "/games/brawl=rev2.iso");
  Config::Shutdown();
}

TEST(OrcaLaunch, JitClearOnceABoot)
{
  Orca::Profile profile;
  profile.jit_clear_frame = 2;
  for (int boot = 0; boot < 2; ++boot)
  {
    Orca::SetActiveProfile(profile);
    EXPECT_FALSE(Orca::JitClearDue());
    EXPECT_FALSE(Orca::JitClearDue());
    EXPECT_TRUE(Orca::JitClearDue());
    for (int frame = 3; frame < 1000; ++frame)
      EXPECT_FALSE(Orca::JitClearDue()) << frame;
  }
  profile.jit_clear_frame.reset();
  Orca::SetActiveProfile(profile);
  for (int frame = 0; frame < 10; ++frame)
    EXPECT_FALSE(Orca::JitClearDue()) << frame;
  Orca::SetActiveProfile(std::nullopt);
  EXPECT_FALSE(Orca::JitClearDue());
}

TEST(OrcaLaunch, KeptGameCode)
{
  Orca::Profile profile;
  profile.kept_code = {{0x80023B88, 0x4182FF7C, 0x60000000}};
  Orca::SetActiveProfile(profile);
  EXPECT_EQ(Orca::KeptInstruction(0x00023B88, 0x60000000), 0x4182FF7Cu);
  EXPECT_EQ(Orca::KeptInstruction(0x00023B88, 0x4182FF7C), 0x4182FF7Cu);
  EXPECT_EQ(Orca::KeptInstruction(0x00023B88, 0x38600000), 0x38600000u);
  EXPECT_EQ(Orca::KeptInstruction(0x00023B8C, 0x60000000), 0x60000000u);
  Orca::SetActiveProfile(std::nullopt);
  EXPECT_EQ(Orca::KeptInstruction(0x00023B88, 0x60000000), 0x60000000u);
}
