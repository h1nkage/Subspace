// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <regex>
#include <span>
#include <set>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <picojson.h>
#include <xxh3.h>

#include "Common/FileUtil.h"
#include "Common/CommonPaths.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Common/Version.h"
#include "Core/ConfigManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SessionSettings.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/UX.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/OnlineRules.h"
#include "Core/Orca/Games/Brawl/Results.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/CharOrder.h"
#include "Core/Orca/Games/Brawl/FreeSpace.h"
#include "Core/Orca/UX/MenuEvents.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/Search.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/InputGate.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"

namespace
{
using Orca::Mod::Builtin;

void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

std::string RepoPath(const std::string& relative)
{
  return (std::filesystem::path(__FILE__).parent_path() / "../../../../" / relative).string();
}

picojson::value ReadJson(const std::string& path)
{
  std::string text;
  EXPECT_TRUE(File::ReadFileToString(path, text)) << path;
  picojson::value v;
  EXPECT_EQ(picojson::parse(v, text), "") << path;
  return v;
}

constexpr char BRAWL_MOD[] = R"({
  "format": 1,
  "engine": {"api": 1, "minOrca": "0.3.35"},
  "disc": {"id": "RSBE01", "revision": 2},
  "frameHook": {"address": "0x80017504", "word": "0x90170100"},
  "bootNandFrame": 1800,
  "builtin": "brawl-rev2",
  "offers": ["results", "locks", "queue2"]
})";

std::string BrawlWith(const std::string& key, const std::string& json)
{
  picojson::value v;
  picojson::parse(v, BRAWL_MOD);
  picojson::value field;
  const std::string err = picojson::parse(field, json);
  EXPECT_EQ(err, "") << json;
  v.get<picojson::object>()[key] = field;
  return v.serialize();
}

std::string BrawlWithout(const std::string& key)
{
  picojson::value v;
  picojson::parse(v, BRAWL_MOD);
  v.get<picojson::object>().erase(key);
  return v.serialize();
}

bool Refused(const std::string& json)
{
  std::string error;
  const bool refused = !Orca::Mod::ParseManifest(json, &error).has_value();
  return refused && !error.empty();
}

struct Bundle
{
  std::string dir;
  std::vector<Orca::Mod::TreeFile> files;

  void Add(const std::string& path, const std::string& contents)
  {
    const std::string full = dir + path;
    File::CreateFullPath(full);
    ASSERT_TRUE(File::WriteStringToFile(full, contents));
    files.push_back({path, Orca::Mod::Sha256Hex(contents), contents.size()});
  }

  void WriteTree()
  {
    std::ranges::sort(files, {}, &Orca::Mod::TreeFile::path);
    picojson::array list;
    for (const auto& f : files)
    {
      picojson::object o;
      o["path"] = picojson::value(f.path);
      o["sha256"] = picojson::value(f.sha256);
      o["bytes"] = picojson::value(static_cast<double>(f.bytes));
      list.emplace_back(o);
    }
    picojson::object tree;
    tree["tree"] = picojson::value(Orca::Mod::TreeHash(files));
    tree["files"] = picojson::value(list);
    ASSERT_TRUE(File::WriteStringToFile(dir + "tree.json", picojson::value(tree).serialize()));
  }
};

Bundle MakeBundle(const std::string& mod_json)
{
  Bundle b{File::CreateTempDir() + "/", {}};
  b.Add("mod.json", mod_json);
  return b;
}
}

TEST(OrcaMod, TreeHashVector)
{
  const picojson::value vector = ReadJson(RepoPath("Tools/orca/mods/tree-hash-vector.json"));
  const picojson::array& cases = vector.get("cases").get<picojson::array>();
  ASSERT_EQ(cases.size(), 1u);
  for (const picojson::value& c : cases)
  {
    std::vector<Orca::Mod::TreeFile> files;
    for (const picojson::value& f : c.get("files").get<picojson::array>())
    {
      files.push_back({f.get("path").get<std::string>(), f.get("sha256").get<std::string>(),
                       static_cast<u64>(f.get("bytes").get<double>())});
    }
    EXPECT_EQ(Orca::Mod::TreeHash(files), c.get("treeHash").get<std::string>())
        << c.get("name").get<std::string>();
    EXPECT_EQ(Orca::Mod::Sha256Hex(c.get("hashedText").get<std::string>()),
              c.get("treeHash").get<std::string>());
    picojson::object tree;
    tree["tree"] = c.get("treeHash");
    tree["files"] = c.get("files");
    std::string error;
    const auto parsed = Orca::Mod::ParseTree(picojson::value(tree).serialize(), &error);
    ASSERT_TRUE(parsed) << error;
    EXPECT_EQ(parsed->files, files);
  }
  EXPECT_EQ(Orca::Mod::TreeHash(std::vector<Orca::Mod::TreeFile>{
                {"mod.json", "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a", 2},
                {"orca/jitwarm", "2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881",
                 1},
                {"sd/a.txt", "ca978112ca1bbdcafac231b39a23dc4da786eff8147c4e72b9807785afee48bb",
                 1}}),
            "86a7f6c4a959028c0334ee254622d453a7993337703b41262080e1f1524abc1a");
}

TEST(OrcaMod, TreeRefusals)
{
  const auto tree_json = [](const std::vector<Orca::Mod::TreeFile>& files,
                            std::optional<std::string> hash = std::nullopt) {
    picojson::array list;
    for (const auto& f : files)
    {
      picojson::object o;
      o["path"] = picojson::value(f.path);
      o["sha256"] = picojson::value(f.sha256);
      o["bytes"] = picojson::value(static_cast<double>(f.bytes));
      list.emplace_back(o);
    }
    picojson::object t;
    t["tree"] = picojson::value(hash.value_or(Orca::Mod::TreeHash(files)));
    t["files"] = picojson::value(list);
    return picojson::value(t).serialize();
  };
  const std::string h(64, 'a');
  std::string error;
  EXPECT_TRUE(Orca::Mod::ParseTree(tree_json({{"a", h, 1}, {"b", h, 2}}), &error)) << error;
  const auto refused = [&](const std::string& json) {
    std::string why;
    return !Orca::Mod::ParseTree(json, &why) && !why.empty();
  };
  EXPECT_TRUE(refused(tree_json({{"b", h, 1}, {"a", h, 2}})));
  EXPECT_TRUE(refused(tree_json({{"a", h, 1}, {"a", h, 2}})));
  EXPECT_TRUE(refused(tree_json({{"A", h, 1}, {"a", h, 2}})));
  EXPECT_TRUE(refused(tree_json({{"a", h, 1}, {"a/b", h, 2}})));
  EXPECT_TRUE(refused(tree_json({{"A", h, 1}, {"a/b", h, 2}})));
  EXPECT_TRUE(refused(tree_json({{"tree.json", h, 1}})));
  EXPECT_TRUE(refused(tree_json({{"../a", h, 1}})));
  EXPECT_TRUE(refused(tree_json({{"a", std::string(64, 'A'), 1}})));
  EXPECT_TRUE(refused(tree_json({{"a", h, 1}}, std::string(64, '0'))));
  EXPECT_TRUE(refused(tree_json({{"a", h, 0x100000000}})));
  EXPECT_TRUE(refused(R"({"tree": ")" + Orca::Mod::TreeHash({}) + R"(", "files": [], "x": 1})"));
  EXPECT_TRUE(refused(R"({"tree": ")" + Orca::Mod::TreeHash({}) +
                      R"(", "files": [{"path": "a", "sha256": ")" + h + R"(", "bytes": 1.5}]})"));
  EXPECT_TRUE(refused("[]"));
  EXPECT_TRUE(refused("{"));
}

TEST(OrcaMod, ThreeDigitPatchComparesNumerically)
{
  using Orca::Mod::VersionAtLeast;
  EXPECT_TRUE(VersionAtLeast("0.3.100", "0.3.99"));
  EXPECT_FALSE(VersionAtLeast("0.3.99", "0.3.100"));
  EXPECT_TRUE(VersionAtLeast("0.3.100", "0.3.100"));
  EXPECT_TRUE(VersionAtLeast("0.3.0100", "0.3.0099"));
  std::string error;
  EXPECT_TRUE(Orca::Mod::ParseManifest(BrawlWith("engine", R"({"api": 1, "minOrca": "0.3.99"})"),
                                       &error)) << error;
  EXPECT_TRUE(Orca::Mod::ParseManifest(BrawlWith("engine", R"({"api": 1, "minOrca": "0.3.100"})"),
                                       &error)) << error;
}

TEST(OrcaMod, MinOrcaAboveThisBuildRefuses)
{
  using Orca::Mod::VersionAtLeast;
  EXPECT_TRUE(VersionAtLeast("0.3.47", "0.3.47"));
  EXPECT_TRUE(VersionAtLeast("0.3.47", "0.3.9"));
  EXPECT_TRUE(VersionAtLeast("0.3.10", "0.3.9"));
  EXPECT_TRUE(VersionAtLeast("1.0.0", "0.99.99"));
  EXPECT_TRUE(VersionAtLeast("0.3.047", "0.3.47"));
  EXPECT_TRUE(VersionAtLeast("10.0.0", "9.99.999"));
  EXPECT_FALSE(VersionAtLeast("0.3.9", "0.3.10"));
  EXPECT_FALSE(VersionAtLeast("0.3.47", "0.3.48"));
  EXPECT_FALSE(VersionAtLeast("0.3.47", "0.4.0"));
  EXPECT_FALSE(VersionAtLeast("0.3.47", "1.0.0"));
  EXPECT_FALSE(VersionAtLeast("0.3.47", "0.3.100000000000000000"));
  const std::string running(Orca::Mod::EngineVersion());
  ASSERT_EQ(std::count(running.begin(), running.end(), '.'), 2) << running;
  std::string error;
  EXPECT_TRUE(Orca::Mod::ParseManifest(
      BrawlWith("engine", fmt::format(R"({{"api": 1, "minOrca": "{}"}})", running)), &error))
      << error;
  EXPECT_TRUE(Orca::Mod::ParseManifest(BrawlWith("engine", R"({"api": 1, "minOrca": "0.0.1"})"),
                                       &error))
      << error;
  const size_t dot = running.rfind('.');
  const std::string next =
      running.substr(0, dot + 1) + std::to_string(std::stoull(running.substr(dot + 1)) + 1);
  const std::string message =
      fmt::format("This pack needs Subspace {} or newer. Update the desktop app and try again.",
                  next);
  for (const auto& [json, api] : std::vector<std::pair<std::string, double>>{
           {BRAWL_MOD, 1}, {BRAWL_MOD, 2}, {BrawlWith("laterKey", "1"), 1},
           {BrawlWith("builtin", R"("brawl-rev3")"), 1}})
  {
    picojson::value value;
    ASSERT_EQ(picojson::parse(value, json), "");
    value.get<picojson::object>()["engine"] = picojson::value(picojson::object{
        {"api", picojson::value(api)}, {"minOrca", picojson::value(next)}});
    error.clear();
    EXPECT_FALSE(Orca::Mod::ParseManifest(value.serialize(), &error));
    EXPECT_EQ(error, message) << value.serialize();
  }
  EXPECT_FALSE(Orca::Mod::ParseManifest(
      BrawlWith("engine", R"({"api": 1, "minOrca": "999999999999.0.0"})"), &error));
  EXPECT_EQ(error, "This pack needs Subspace 999999999999.0.0 or newer. Update the desktop app "
                   "and try again.");
  EXPECT_FALSE(
      Orca::Mod::ParseManifest(BrawlWith("engine", R"({"api": 1, "minOrca": "9.9"})"), &error));
  EXPECT_NE(error.find("engine.minOrca must be a version"), std::string::npos) << error;
}

#ifndef _WIN32

TEST(OrcaMod, LocalTreeRefusesLinkedDirectoryEscape)
{
  const std::string root = File::CreateTempDir() + "/";
  Bundle b{root + "pack/", {}};
  const Common::ScopeGuard done([&] {
    Orca::Mod::SetLocalPack({});
    File::DeleteDirRecursively(root);
  });
  b.Add("mod.json", BRAWL_MOD);
  b.Add("sd/codes.txt", "codes");
  b.WriteTree();
  ASSERT_TRUE(File::Rename(b.dir + "sd", root + "pack-other"));
  std::error_code ec;
  std::filesystem::create_directory_symlink(root + "pack-other", b.dir + "sd", ec);
  ASSERT_FALSE(ec) << ec.message();
  Orca::Mod::SetLocalPack(b.dir);
  Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
  EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Refused);
  EXPECT_NE(Orca::Mod::ResolvedError().find("sd/codes.txt leads outside the pack folder"),
            std::string::npos) << Orca::Mod::ResolvedError();
  Orca::Mod::SetLocalPack({});
  std::string error;
  EXPECT_TRUE(Orca::LoadModProfile(b.dir, &error)) << error;
}

TEST(OrcaMod, LocalTreeRefusesSpecialFiles)
{
  for (const char* name : {"tree.json", "mod.json", "sd/codes.txt"})
  {
    SCOPED_TRACE(name);
    Bundle b = MakeBundle(BRAWL_MOD);
    const Common::ScopeGuard done([&] {
      Orca::Mod::SetLocalPack({});
      File::DeleteDirRecursively(b.dir);
    });
    b.Add("sd/codes.txt", "");
    b.WriteTree();
    ASSERT_TRUE(File::Delete(b.dir + name));
    ASSERT_EQ(mkfifo((b.dir + name).c_str(), 0600), 0);
    Orca::Mod::SetLocalPack(b.dir);
    std::string error;
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find(std::string(name) + " is not a regular file"), std::string::npos) << error;
  }
}

TEST(OrcaMod, LocalSdSourcesCheckedAtBuildTime)
{
  for (const bool linked_directory : {false, true})
  {
    SCOPED_TRACE(linked_directory);
    Bundle b = MakeBundle(BrawlWith("sd", R"({"bytes": 67108864})"));
    const std::string outside = File::CreateTempDir() + "/";
    const Common::ScopeGuard done([&] {
      Orca::Mod::SetLocalPack({});
      File::DeleteDirRecursively(b.dir);
      File::DeleteDirRecursively(outside);
    });
    b.Add("sd/codes.txt", "codes");
    b.WriteTree();
    Orca::Mod::SetLocalPack(b.dir);
    std::string error;
    const auto profile = Orca::LoadModProfile(b.dir, &error);
    ASSERT_TRUE(profile) << error;
    const std::string name = linked_directory ? "sd" : "sd/codes.txt";
    ASSERT_TRUE(File::Rename(b.dir + name, outside + "source"));
    std::error_code ec;
    if (linked_directory)
      std::filesystem::create_directory_symlink(outside + "source", b.dir + name, ec);
    else
      std::filesystem::create_symlink(outside + "source", b.dir + name, ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_FALSE(Orca::Mod::PrepareSdImage(*profile->mod, outside + "cache", &error));
    EXPECT_NE(error.find(linked_directory ? "leads outside the pack folder" : "is a link"),
              std::string::npos) << error;
    EXPECT_EQ(error.find(outside), std::string::npos);
  }
}
#endif

TEST(OrcaMod, RefusesABundleThatDiffersFromItsTree)
{
  std::string error;
  {
    Bundle b = MakeBundle(BRAWL_MOD);
    b.Add("orca/patches/a.patches", "# x\n");
    b.WriteTree();
    ASSERT_TRUE(File::WriteStringToFile(b.dir + "orca/patches/a.patches", "# xy\n"));
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find("size"), std::string::npos) << error;
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BRAWL_MOD);
    b.Add("orca/patches/a.patches", "# x\n");
    b.WriteTree();
    ASSERT_TRUE(File::WriteStringToFile(b.dir + "orca/patches/a.patches", "# y\n"));
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find("sha256"), std::string::npos) << error;
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BRAWL_MOD);
    b.Add("orca/textures/tex1_1x1_0.png", "png");
    b.WriteTree();
    File::Delete(b.dir + "orca/textures/tex1_1x1_0.png");
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BrawlWith("launcher", R"("launcher.dol")"));
    b.WriteTree();
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BRAWL_MOD);
    b.Add("orca/patches/a.patches", "not a patch\n");
    b.WriteTree();
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find("a.patches"), std::string::npos) << error;
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BrawlWith("launcher", R"("BOOT.DOL")"));
    b.Add("BOOT.DOL", std::string(64, '\x01'));
    b.WriteTree();
    ASSERT_TRUE(Orca::LoadModProfile(b.dir, &error)) << error;
    ASSERT_TRUE(File::WriteStringToFile(b.dir + "BOOT.DOL", std::string(64, '\x02')));
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find("sha256"), std::string::npos) << error;
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BRAWL_MOD);
    b.WriteTree();
    std::string edited = BRAWL_MOD;
    edited.replace(edited.find("1800"), 4, "1801");
    ASSERT_TRUE(File::WriteStringToFile(b.dir + "mod.json", edited));
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find("sha256"), std::string::npos) << error;
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle(BRAWL_MOD);
    b.Add("orca/patches/big.patches", std::string(Orca::Mod::MAX_PATCHES_BYTES + 1, '\n'));
    b.WriteTree();
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    EXPECT_NE(error.find("over"), std::string::npos) << error;
    File::DeleteDirRecursively(b.dir);
  }
  {
    Bundle b = MakeBundle("{}");
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    b.WriteTree();
    EXPECT_FALSE(Orca::LoadModProfile(b.dir, &error));
    File::DeleteDirRecursively(b.dir);
  }
}

TEST(OrcaMod, RefusesOversizedOrDeepJson)
{
  std::string error;
  const auto deep = [](int levels) {
    return R"({"format":)" + std::string(levels, '[') + std::string(levels, ']') + "}";
  };
  EXPECT_FALSE(Orca::Mod::ParseManifest(deep(20000), &error));
  EXPECT_NE(error.find("nested"), std::string::npos) << error;
  EXPECT_FALSE(Orca::Mod::ParseTree(deep(50000), &error));
  EXPECT_NE(error.find("nested"), std::string::npos) << error;
  const auto nest = [](int levels) {
    return R"({"format":)" + std::string(levels - 1, '[') + std::string(levels - 1, ']') + "}";
  };
  EXPECT_FALSE(Orca::Mod::ParseManifest(nest(17), &error));
  EXPECT_NE(error.find("nested"), std::string::npos) << error;
  EXPECT_FALSE(Orca::Mod::ParseManifest(nest(16), &error));
  EXPECT_EQ(error.find("nested"), std::string::npos) << error;
  EXPECT_TRUE(Orca::Mod::ParseManifest(BrawlWith("title", R"("[[[[[[[[[[[[[[[[[[[[\"[[[[")"), &error))
      << error;
  EXPECT_FALSE(Orca::Mod::ParseManifest(BRAWL_MOD + std::string(Orca::Mod::MAX_MOD_JSON_BYTES, ' '),
                                        &error));
  EXPECT_NE(error.find("over"), std::string::npos) << error;
}

TEST(OrcaMod, RefusesHugeJsonNumbersAndTrailingValues)
{
  std::string error;
  for (const auto& number : {std::string("1e999"), std::string(400, '9')})
  {
    EXPECT_FALSE(Orca::Mod::ParseManifest(R"({"format":)" + number + "}", &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(Orca::Mod::ParseTree(R"({"files":[{"bytes":)" + number + "}]}", &error));
    EXPECT_FALSE(error.empty());
  }
  EXPECT_FALSE(Orca::Mod::ParseManifest(std::string(BRAWL_MOD) + " {}", &error));
  EXPECT_NE(error.find("after the JSON value"), std::string::npos);
}

TEST(OrcaMod, SdImageCache)
{
  Bundle b = MakeBundle(BrawlWith("sd", R"({"bytes": 67108864})"));
  b.Add("sd/RSBE01.txt", "codes");
  b.WriteTree();
  std::string error;
  auto profile = Orca::LoadModProfile(b.dir, &error);
  ASSERT_TRUE(profile) << error;
  const std::string cache = File::CreateTempDir() + "/sd";
  const auto first = Orca::Mod::PrepareSdImage(*profile->mod, cache, &error);
  ASSERT_TRUE(first) << error;
  EXPECT_TRUE(first->built);
  EXPECT_EQ(first->hash, Orca::HashFile(first->path));
  EXPECT_NE(first->path.find(Orca::Mod::SdTreeHash(profile->mod->tree, 67108864)),
            std::string::npos);
  const auto again = Orca::Mod::PrepareSdImage(*profile->mod, cache, &error);
  ASSERT_TRUE(again) << error;
  EXPECT_FALSE(again->built);
  EXPECT_EQ(again->hash, first->hash);
  {
    File::IOFile f(first->path, "r+b");
    f.Seek(1 << 20, File::SeekOrigin::Begin);
    f.WriteBytes("damage", 6);
  }
  const auto rebuilt = Orca::Mod::PrepareSdImage(*profile->mod, cache, &error);
  ASSERT_TRUE(rebuilt) << error;
  EXPECT_TRUE(rebuilt->built);
  EXPECT_EQ(rebuilt->hash, first->hash);
  for (const char* size : {"67141632", "67174400"})
  {
    Bundle other = MakeBundle(BrawlWith("sd", fmt::format(R"({{"bytes": {}}})", size)));
    other.WriteTree();
    auto p = Orca::LoadModProfile(other.dir, &error);
    ASSERT_TRUE(p) << error;
    ASSERT_TRUE(Orca::Mod::PrepareSdImage(*p->mod, cache, &error)) << error;
    File::DeleteDirRecursively(other.dir);
  }
  int images = 0;
  for (const auto& e : std::filesystem::directory_iterator(cache))
    images += e.path().extension() == ".raw";
  EXPECT_EQ(images, 2);
  EXPECT_FALSE(File::Exists(first->path));
  EXPECT_FALSE(Orca::Mod::PrepareSdImage(*profile->mod, "", &error));
  File::DeleteDirRecursively(b.dir);
  File::DeleteDirRecursively(cache);
}

namespace
{
}

TEST(OrcaMod, ModeGates)
{
  Bundle b = MakeBundle(BRAWL_MOD);
  b.WriteTree();
  std::string error;
  auto profile = Orca::LoadModProfile(b.dir, &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(profile);
  ASSERT_NE(Orca::Mod::ActiveMod(), nullptr);
  EXPECT_EQ(Orca::Mod::DeclaredBuiltin(), Builtin::BrawlRev2);
  EXPECT_FALSE(Orca::Mod::BuiltinOn(Builtin::BrawlRev2));
  EXPECT_EQ(Orca::UX::Rules::ProfileRuleset(), Orca::UX::Rules::Ruleset::None);
  EXPECT_FALSE(Orca::UX::ResultsVerified());
  EXPECT_TRUE(Orca::UX::FreshMove::Supported());
  const std::string tail = fmt::format(" {} {} {} {}", Orca::Status::TALK_CAP,
                                       Orca::Status::RUMBLE_CAP, Orca::Status::RECORD_CAP,
                                       Orca::Status::HOSTUI_CAP);
  const std::string base =
      std::string(Orca::Status::CAPS) + " " + Orca::Status::MUSIC_CAP + tail;
  const std::string all = std::string(Orca::Status::CAPS) + " " + Orca::Status::MUSIC_CAP +
                          " results locks queue2 " + Orca::Status::PICK_CAPS + tail;
  EXPECT_EQ(Orca::Status::OfferedCaps(), base);
  EXPECT_FALSE(Orca::Mod::GuardsDecided());
  Orca::Mod::NoteGuards(false, 1);
  EXPECT_FALSE(Orca::Mod::GuardsDecided());
  EXPECT_EQ(Orca::Status::OfferedCaps(), base);
  Orca::Mod::NoteGuards(true, 2);
  EXPECT_TRUE(Orca::Mod::GuardsDecided());
  EXPECT_TRUE(Orca::Mod::BuiltinOn(Builtin::BrawlRev2));
  EXPECT_EQ(Orca::Status::OfferedCaps(), all);
  Orca::Mod::NoteGuards(false, 500);
  EXPECT_TRUE(Orca::Mod::GuardsFailed());
  EXPECT_FALSE(Orca::Mod::BuiltinOn(Builtin::BrawlRev2));
  EXPECT_EQ(Orca::Status::OfferedCaps(), base);
  Orca::Mod::NoteGuards(true, 501);
  EXPECT_TRUE(Orca::Mod::BuiltinOn(Builtin::BrawlRev2));
  EXPECT_TRUE(Orca::Mod::GuardsFailed());
  EXPECT_EQ(Orca::Status::OfferedCaps(), base);
  Orca::SetActiveProfile(profile);
  EXPECT_FALSE(Orca::Mod::GuardsDecided());
  Orca::Mod::NoteGuards(false, 299);
  EXPECT_FALSE(Orca::Mod::GuardsDecided());
  Orca::Mod::NoteGuards(false, 300);
  EXPECT_TRUE(Orca::Mod::GuardsDecided());
  EXPECT_TRUE(Orca::Mod::GuardsFailed());
  EXPECT_EQ(Orca::Status::OfferedCaps(), base);
  Orca::SetActiveProfile(profile);
  EXPECT_EQ(Orca::UX::FriendsMove::FirstFriendFrame(), 300);

  picojson::value plain;
  picojson::parse(plain, BRAWL_MOD);
  plain.get<picojson::object>().erase("builtin");
  plain.get<picojson::object>().erase("offers");
  plain.get<picojson::object>()["firstKeyframeFrame"] = picojson::value(600.0);
  Bundle n = MakeBundle(plain.serialize());
  n.WriteTree();
  auto none = Orca::LoadModProfile(n.dir, &error);
  ASSERT_TRUE(none) << error;
  Orca::SetActiveProfile(none);
  EXPECT_EQ(Orca::Mod::DeclaredBuiltin(), Builtin::None);
  EXPECT_FALSE(Orca::UX::FreshMove::Supported());
  EXPECT_EQ(Orca::Status::OfferedCaps(), base);
  EXPECT_TRUE(Orca::Mod::GuardsDecided());
  EXPECT_EQ(Orca::Mod::FirstKeyframeFrame(), 600u);
  EXPECT_EQ(Orca::UX::FriendsMove::FirstFriendFrame(), 600);

  const auto legacy = Orca::LoadProfileFrom(RepoPath("Data/Sys/"), "RSBE01", 2, &error);
  ASSERT_TRUE(legacy) << error;
  Orca::SetActiveProfile(legacy);
  EXPECT_EQ(Orca::Mod::ActiveMod(), nullptr);
  EXPECT_TRUE(Orca::Mod::GuardsDecided());
  EXPECT_EQ(Orca::UX::Rules::ProfileRuleset(), Orca::UX::Rules::Ruleset::Brawl);
  EXPECT_TRUE(Orca::UX::ResultsVerified());
  EXPECT_EQ(Orca::Status::OfferedCaps(), all);
  EXPECT_EQ(Orca::UX::FriendsMove::FirstFriendFrame(), Orca::UX::FriendsMove::FIRST_FRIEND_FRAME);
  EXPECT_TRUE(Orca::UX::FreshMove::Supported());
  Orca::SetActiveProfile(std::nullopt);
  File::DeleteDirRecursively(b.dir);
  File::DeleteDirRecursively(n.dir);
}

TEST(OrcaMod, ModuleWritesAreRecordedNotRefused)
{
  using Orca::Engine::Region;
  using Orca::Engine::RegionKind;
  const std::span<const Region> builtin = Orca::UX::Builtin().Regions();
  ASSERT_FALSE(builtin.empty());
  for (size_t i = 0; i < builtin.size(); ++i)
  {
    EXPECT_LT(builtin[i].begin, builtin[i].end) << builtin[i].name;
    if (i > 0)
      EXPECT_LE(builtin[i - 1].end, builtin[i].begin) << builtin[i].name;
  }
  static constexpr std::array<Region, 1> regions{{{0x80001000, 0x80001010, RegionKind::Data, "a"}}};
  Orca::Engine::SetWriteRegions("test", regions);
  Orca::Engine::NoteWrite(0x80001000, 4);
  Orca::Engine::NoteWrite(0x8000100C, 4);
  EXPECT_EQ(Orca::Engine::Writes().writes, 2u);
  EXPECT_EQ(Orca::Engine::Writes().outside, 0u);
  Orca::Engine::NoteWrite(0x8000100E, 4);
  Orca::Engine::NoteWrite(0x80000FFF, 1);
  Orca::Engine::NoteWrite(0x80002000, 2);
  EXPECT_EQ(Orca::Engine::Writes().writes, 5u);
  EXPECT_EQ(Orca::Engine::Writes().outside, 3u);
  Orca::Engine::SetWriteRegions({}, {});
  Orca::Engine::NoteWrite(0x80002000, 2);
  EXPECT_EQ(Orca::Engine::Writes().writes, 0u);
  Orca::Engine::SetModule(&Orca::UX::Builtin());
  Orca::Engine::NoteWrite(0x806F2380, 4);
  Orca::Engine::NoteWrite(0x80004000, 4);
  EXPECT_EQ(Orca::Engine::Writes().writes, 2u);
  EXPECT_EQ(Orca::Engine::Writes().outside, 1u);
  Orca::Engine::SetModule(nullptr);
  EXPECT_EQ(Orca::Engine::Writes().writes, 0u);
}

TEST(OrcaMod, CapsWaitForTheGuards)
{
  const std::string session = Orca::GetEnv("ORCA_SESSION");
  SetEnv("ORCA_SESSION", "1");
  Bundle b = MakeBundle(BRAWL_MOD);
  b.WriteTree();
  std::string error;
  auto profile = Orca::LoadModProfile(b.dir, &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(profile);
  EXPECT_FALSE(Orca::Status::CapsSettled());
  Orca::Status::SetAppCaps("join results locks queue2");
  EXPECT_FALSE(Orca::Status::Cap("results"));
  Orca::Mod::NoteGuards(true, 2);
  Orca::Status::UpdateCaps();
  EXPECT_TRUE(Orca::Status::Cap("results"));
  EXPECT_TRUE(Orca::Status::CapsSettled());
  Orca::Status::PrintCaps();
  Orca::Status::SetAppCaps("join results locks queue2");
  EXPECT_TRUE(Orca::Status::Cap("results"));
  EXPECT_TRUE(Orca::Status::Cap("join"));
  Orca::Mod::NoteGuards(false, 400);
  Orca::Status::UpdateCaps();
  EXPECT_FALSE(Orca::Status::Cap("results"));
  EXPECT_FALSE(Orca::Status::Cap("locks"));
  EXPECT_TRUE(Orca::Status::Cap("join"));
  Orca::Status::SetAppCaps("");
  Orca::SetActiveProfile(std::nullopt);
  EXPECT_TRUE(Orca::Status::CapsSettled());
  SetEnv("ORCA_SESSION", session);
  File::DeleteDirRecursively(b.dir);
}

namespace
{
std::string WithOrigin(const std::string& origin, int format = 1,
                       const picojson::object& extra = {})
{
  picojson::value root;
  picojson::parse(root, BRAWL_MOD);
  auto& object = root.get<picojson::object>();
  object.erase("builtin");
  object.erase("offers");
  object.erase("bootNandFrame");
  object["format"] = picojson::value(static_cast<double>(format));
  if (format == 2)
  {
    object["listing"] = picojson::value("generic-game");
    object["serial"] = picojson::value(1.0);
  }
  picojson::value decl;
  EXPECT_EQ(picojson::parse(decl, origin), "");
  object["origin"] = decl;
  for (const auto& [key, value] : extra)
    object[key] = value;
  return root.serialize();
}
}

TEST(OrcaMod, OriginAcceptedBoundsInBothFormats)
{
  for (const int format : {1, 2})
  {
    for (const u32 frame : {1u, 36000u})
    {
      std::string error;
      const auto m = Orca::Mod::ParseManifest(
          WithOrigin(fmt::format(R"({{"frame":{}}})", frame), format), &error);
      ASSERT_TRUE(m) << error;
      ASSERT_TRUE(m->origin);
      EXPECT_EQ(m->origin->frame, frame);
      EXPECT_EQ(m->origin->settle, 30u);
      EXPECT_TRUE(m->origin->words.empty());
    }
    for (const std::string& address : {"0x80000000", "0x817FFFFC", "0x90000000", "0x93FFFFFC"})
    {
      for (const int settle : {1, 600})
      {
        std::string error;
        const auto m = Orca::Mod::ParseManifest(WithOrigin(fmt::format(
            R"({{"frame":1,"words":[{{"address":"{}","word":"0xFFFFFFFF"}}],"settle":{}}})",
            address, settle), format), &error);
        ASSERT_TRUE(m) << error;
        EXPECT_EQ(m->origin->settle, static_cast<u32>(settle));
        ASSERT_EQ(m->origin->words.size(), 1u);
        EXPECT_EQ(m->origin->words[0].word, 0xFFFFFFFFu);
      }
    }
    EXPECT_FALSE(Refused(WithOrigin(R"({"frame":1,"words":[],"settle":1})", format)));
    picojson::array words;
    for (int i = 0; i < 8; ++i)
      words.emplace_back(picojson::object{{"address", picojson::value(fmt::format("0x{:08x}", 0x80000000u + i * 4))},
                                          {"word", picojson::value("0x00000000")}});
    const picojson::object decl{{"frame", picojson::value(1.0)}, {"words", picojson::value(words)}};
    EXPECT_FALSE(Refused(WithOrigin(picojson::value(decl).serialize(), format)));
    words.push_back(words.back());
    EXPECT_TRUE(Refused(WithOrigin(picojson::value(picojson::object{
        {"frame", picojson::value(1.0)}, {"words", picojson::value(words)}}).serialize(), format)));
  }
}

TEST(OrcaMod, OriginRefusesMalformedFields)
{
  for (const int format : {1, 2})
  {
    for (const char* decl : {"null", "[]", "1", "{}", R"({"frame":0})", R"({"frame":36001})",
                             R"({"frame":-1})", R"({"frame":1.5})", R"({"frame":"1"})",
                             R"({"frame":true})", R"({"frame":1,"ram":"x"})",
                             R"({"frame":1,"words":null})", R"({"frame":1,"words":{}})",
                             R"({"frame":1,"words":[[]]})", R"({"frame":1,"words":[{}]})",
                             R"({"frame":1,"settle":1})", R"({"frame":1,"words":[],"settle":0})",
                             R"({"frame":1,"words":[],"settle":601})",
                             R"({"frame":1,"words":[],"settle":1.5})",
                             R"({"frame":1,"words":[],"settle":"1"})",
                             R"({"frame":1,"words":[{"address":"0x80000000","word":0}]})",
                             R"({"frame":1,"words":[{"address":"0x80000000","word":"0x100000000"}]})",
                             R"({"frame":1,"words":[{"address":"0x80000000","word":"0xzz"}]})",
                             R"({"frame":1,"words":[{"address":"0x80000000","word":"0x0","x":1}]})",
                             R"({"frame":1,"words":[{"address":"0x80000000","word":"0x0"},{"address":"0x80000000","word":"0x1"}]})"})
      EXPECT_TRUE(Refused(WithOrigin(decl, format))) << decl;
    for (const char* address : {"0x7FFFFFFC", "0x81800000", "0x80000002", "0x8FFFFFFC",
                               "0x94000000", "0x90000001", "80000000", "0x180000000"})
      EXPECT_TRUE(Refused(WithOrigin(fmt::format(
          R"({{"frame":1,"words":[{{"address":"{}","word":"0x0"}}]}})", address), format))) << address;
  }
}

TEST(OrcaMod, OriginFollowsBootFramesAndBuiltinVerdict)
{
  for (const int format : {1, 2})
  {
    for (const char* key : {"jitClearFrame", "bootNandFrame"})
    {
      for (const int boot : {9, 10, 11})
      {
        EXPECT_EQ(Refused(WithOrigin(R"({"frame":10})", format,
            {{key, picojson::value(static_cast<double>(boot))}})), boot >= 10);
      }
    }
    const picojson::object builtin{{"builtin", picojson::value("brawl-rev2")},
                                   {"firstKeyframeFrame", picojson::value(600.0)}};
    EXPECT_TRUE(Refused(WithOrigin(R"({"frame":599})", format, builtin)));
    EXPECT_FALSE(Refused(WithOrigin(R"({"frame":600})", format, builtin)));
    EXPECT_FALSE(Refused(WithOrigin(R"({"frame":601})", format, builtin)));
  }
}

TEST(OrcaMod, OriginChangesOnlyThePacksTreeHash)
{
  const std::string before = WithOrigin(R"({"frame":1801})");
  const std::string after = WithOrigin(R"({"frame":1802})");
  const auto hash = [](const std::string& json) {
    const std::vector<Orca::Mod::TreeFile> files{
        {"mod.json", Orca::Mod::Sha256Hex(json), json.size()}};
    return Orca::Mod::TreeHash(files);
  };
  EXPECT_NE(hash(before), hash(after));
}

TEST(OrcaMod, NoOriginWithdrawsOnlineForOnlyThisBoot)
{
  Orca::Profile profile;
  profile.game_id = "GALE01";
  profile.mod.emplace();
  Orca::SetActiveProfile(profile);
  SetEnv("ORCA_SESSION", "1");
  Orca::Status::SetAppCaps("join host direct leave pause");
  EXPECT_TRUE(Orca::Status::Cap("join"));
  Orca::Status::WithdrawOnline();
  EXPECT_FALSE(Orca::Status::Cap("join"));
  EXPECT_FALSE(Orca::Status::Cap("host"));
  EXPECT_FALSE(Orca::Status::Cap("direct"));
  EXPECT_TRUE(Orca::Status::Cap("leave"));
  Orca::Status::SetAppCaps("join host direct leave");
  EXPECT_FALSE(Orca::Status::Cap("join"));
  Orca::SetActiveProfile(profile);
  Orca::Status::SetAppCaps("join host direct leave");
  EXPECT_TRUE(Orca::Status::Cap("join"));
  EXPECT_TRUE(Orca::Status::Cap("host"));
  EXPECT_TRUE(Orca::Status::Cap("direct"));
  Orca::Status::SetAppCaps("");
  SetEnv("ORCA_SESSION", "");
  Orca::SetActiveProfile(std::nullopt);
}

TEST(OrcaMod, GoldenLegacyCompatibilityKey)
{
  const std::string dir = File::CreateTempDir();
  ASSERT_FALSE(dir.empty());
  const std::string old_disc = Orca::GetEnv("ORCA_DISC_SHA1");
  const std::string old_session = Orca::GetEnv("ORCA_SESSION");
  const int old_ux = Orca::Events::UXCompatVersion();
  const u64 old_save = Orca::GetSeedSaveHash();
  const auto done = [&] {
    Orca::SetActiveProfile(std::nullopt);
    Orca::Engine::SetModule(nullptr);
    Orca::Events::SetUXCompatVersion(old_ux);
    Orca::SetSeedSaveHash(old_save);
    Config::Shutdown();
    SetEnv("ORCA_DISC_SHA1", old_disc);
    SetEnv("ORCA_SESSION", old_session);
    File::DeleteDirRecursively(dir);
  };
  struct Cleanup { std::function<void()> run; ~Cleanup() { run(); } } cleanup{done};
  File::SetUserPath(D_USER_IDX, dir + "/user/");
  ASSERT_TRUE(File::CreateFullPath(dir + "/user/GameSettings/RSBE01.ini"));
  ASSERT_TRUE(File::WriteStringToFile(dir + "/user/GameSettings/RSBE01.ini",
                                    "fixed local game settings\n"));
  SetEnv("ORCA_SESSION", "0");
  SetEnv("ORCA_DISC_SHA1", "0123456789abcdef0123456789abcdef01234567");
  Config::Init();
  std::string error;
  const auto loaded = Orca::LoadProfileFrom(RepoPath("Data/Sys/"), "RSBE01", 2, &error);
  ASSERT_TRUE(loaded) << error;
  const auto& profile = *loaded;
  Config::AddLayer(Orca::GenerateConfigLoader(profile));
  Config::Set(Config::LayerType::Netplay, Config::SESSION_USE_FMA, false);
  Orca::SetActiveProfile(profile);
  Orca::Engine::SetModule(&Orca::UX::Builtin());
  Orca::Events::SetUXCompatVersion(Orca::UX::kCompatVersion);
  Orca::SetSeedSaveHash(0x1122334455667788);
  std::string parts = Orca::Online::CompatibilityKeyParts();
  EXPECT_EQ(Orca::Online::CompatibilityKey(),
            fmt::format("orca2:{:016x}", XXH3_64bits(parts.data(), parts.size())));
  const std::string revision = Common::GetScmRevGitStr();
  ASSERT_TRUE(parts.starts_with("orca|" + revision + "|"));
  // The commit and the version text change with every release: fixed texts take their place.
  const std::string head = "orca|" + revision + "|" + Common::GetScmDescStr() + "|";
  ASSERT_TRUE(parts.starts_with(head)) << parts;
  parts.replace(0, head.size(), "orca|fixture-engine-revision|fixture-engine-version|");
  // Gameplay rollback is read once in a process: an earlier test with a session leaves it on, and
  // its switches are then in the key. They are not this test's (ReadHoldTest has them).
  if (Orca::GameplayRollback())
  {
    const size_t from = parts.find("|gprb=1|");
    const size_t to = parts.find("thread=");
    ASSERT_TRUE(from != std::string::npos && to != std::string::npos && from < to) << parts;
    parts.erase(from, to - from);
  }
  ASSERT_TRUE(parts.ends_with(
      "|ux=32.3|hostport=0|boundary=refresh|padsample=0|pads=anchor|stagedisc=real"))
      << parts;
  // Covers the shipped Sys files of RSBE01 too (Subspace/ .ini and .patches, GameSettings/ RSB.ini
  // and RSBE01.ini). When one of them or the key changes on purpose, read the printed parts against
  // CompatibilityKeyParts() before renewing the hash.
  EXPECT_EQ(fmt::format("orca2:{:016x}", XXH3_64bits(parts.data(), parts.size())),
            "orca2:bd679e498ca02173")  // 2026-12-26: a comment in RSBE01.patches was reworded
      << parts;
}

namespace
{
std::string ResultsMod()
{
  picojson::value value;
  picojson::parse(value, BRAWL_MOD);
  auto& object = value.get<picojson::object>();
  object["builtin"] = picojson::value("brawl-rev2-results");
  object["offers"] = picojson::value(picojson::array{picojson::value("results")});
  picojson::value rules;
  picojson::parse(rules, R"({"stocks":3,"timeMinutes":8,"items":"off"})");
  object["rankedRules"] = rules;
  return value.serialize();
}

std::string UnruledResultsMod()
{
  picojson::value value;
  picojson::parse(value, ResultsMod());
  auto& object = value.get<picojson::object>();
  object.erase("rankedRules");
  object["offers"] = picojson::value(picojson::array{});
  return value.serialize();
}

std::string ResultsWith(std::string_view key, const std::string& json)
{
  picojson::value value, field;
  picojson::parse(value, ResultsMod());
  EXPECT_EQ(picojson::parse(field, json), "");
  value.get<picojson::object>()[std::string(key)] = field;
  return value.serialize();
}
}

TEST(OrcaMod, ResultsOnlyBuiltinIsValidated)
{
  EXPECT_EQ(Orca::Mod::BuiltinFromName("brawl-rev2-results"), Builtin::BrawlRev2Results);
  EXPECT_EQ(Orca::Mod::BuiltinName(Builtin::BrawlRev2Results), "brawl-rev2-results");
  std::string error;
  const auto plain = Orca::Mod::ParseManifest(ResultsMod(), &error);
  ASSERT_TRUE(plain) << error;
  EXPECT_EQ(plain->builtin, Builtin::BrawlRev2Results);
  EXPECT_EQ(plain->offers, std::vector<std::string>{"results"});
  const auto unruled = Orca::Mod::ParseManifest(UnruledResultsMod(), &error);
  ASSERT_TRUE(unruled) << error;
  EXPECT_FALSE(unruled->ranked_rules);
  EXPECT_TRUE(unruled->offers.empty());
  picojson::value value;
  picojson::parse(value, UnruledResultsMod());
  value.get<picojson::object>()["offers"] =
      picojson::value(picojson::array{picojson::value("results")});
  EXPECT_FALSE(Orca::Mod::ParseManifest(value.serialize(), &error));
  EXPECT_NE(error.find("offers \"results\" only with \"rankedRules\""), std::string::npos) << error;
  EXPECT_TRUE(Refused(ResultsWith("builtin", R"("brawl-rev2-result")")));
  for (const char* offers : {R"(["locks"])", R"(["queue2"])", R"(["pick-ranked"])",
                             R"(["pick-casual"])", R"(["results","locks"])"})
    EXPECT_TRUE(Refused(ResultsWith("offers", offers))) << offers;
  EXPECT_FALSE(Refused(ResultsWith("offers", "[]")));
  EXPECT_TRUE(Refused(ResultsWith("disc", R"({"id":"RSBE01","revision":1})")));
  EXPECT_TRUE(Refused(ResultsWith("disc", R"({"id":"RSBP01","revision":2})")));
}

namespace
{
struct ResultsGuest
{
  ResultsGuest()
  {
    old_user = File::GetUserPath(D_USER_IDX);
    directory = File::CreateTempDir();
    File::SetUserPath(D_USER_IDX, directory + DIR_SEP);
    Config::Init();
    SConfig::Init();
    system.Initialize();
    old_wii = system.IsWii();
    system.SetIsWii(true);
    system.GetMemory().Init();
    auto& ppc = system.GetPPCState();
    ppc.spr[SPR_DBAT0U] = 0x80001fff;
    ppc.spr[SPR_DBAT0L] = 0x00000002;
    ppc.spr[SPR_DBAT4U] = 0x90001fff;
    ppc.spr[SPR_DBAT4L] = 0x10000002;
    HID4(ppc).SBE = 1;
    system.GetMMU().DBATUpdated();
    ppc.msr.DR = 1;
    system.GetPowerPC().MSRUpdated();
    Core::DeclareAsCPUThread();
  }
  ~ResultsGuest()
  {
    Core::UndeclareAsCPUThread();
    Orca::Status::SetAppCaps("");
    Orca::UX::AnnounceMenuCancel();
    Orca::UX::Builtin().Header().SetWanted(Orca::UX::Rules::Mode::None);
    Orca::UX::Tracker().Reset();
    Orca::SetActiveProfile(std::nullopt);
    auto& ppc = system.GetPPCState();
    for (const int spr : {SPR_DBAT0U, SPR_DBAT0L, SPR_DBAT4U, SPR_DBAT4L})
      ppc.spr[spr] = 0;
    HID4(ppc).SBE = 0;
    ppc.msr.DR = 0;
    system.GetPowerPC().MSRUpdated();
    system.GetMMU().DBATUpdated();
    system.GetMemory().Shutdown();
    system.SetIsWii(old_wii);
    SConfig::Shutdown();
    Config::Shutdown();
    File::SetUserPath(D_USER_IDX, old_user);
    File::DeleteDirRecursively(directory);
  }
  Core::System& system = Core::System::GetInstance();
  std::string old_user, directory;
  bool old_wii = false;
};

void ResultsScreen(Orca::UX::GuestMemory& m, std::string_view scene)
{
  m.Write32(0x805A0060, 0x80900000);
  m.Write32(0x80900004, 0x80901000);
  m.Write32(0x80901000, 0x80902000);
  for (u32 i = 0; i <= scene.size(); ++i)
    m.Write8(0x80902000 + i, i == scene.size() ? u8{0} : static_cast<u8>(scene[i]));
  m.Write32(0x805A00E0, 0x80903000);
  m.Write32(0x80903018, 0x80904000);
  m.Write32(0x8090301C, 0x80905000);
  m.Write8(0x80904001, 1);
  m.Write16(0x8090400E, 1);
  for (u32 port = 0; port < 4; ++port)
  {
    const u32 record = 0x80904024 + port * 0x2AC;
    m.Write8(record + 0x01, port < 2 ? 0 : 3);
    m.Write8(record + 0x0A, port == 0 ? 2 : 0);
    m.Write8(record + 0x0E, static_cast<u8>(port));
  }
  m.Write8(0x80905002, 1);
  m.Write8(0x80905004, 3);
  m.Write8(0x80905005, 0);
  m.Write8(0x80905006, 10);
  m.Write8(0x80905008, 8);
  m.Write8(0x9017BE50, 0);
}
}

TEST(OrcaMod, ResultsOnlyKeyEndsWithItsOwnGameCompat)
{
  SConfig::Init();
  struct Done
  {
    int ux;
    ~Done()
    {
      Orca::Engine::SetModule(nullptr);
      Orca::Events::SetUXCompatVersion(ux);
      Orca::SetActiveProfile(std::nullopt);
      SConfig::Shutdown();
    }
  } done{Orca::Events::UXCompatVersion()};
  Orca::Events::SetUXCompatVersion(Orca::UX::kCompatVersion);
  Orca::Engine::SetModule(&Orca::UX::Builtin());
  std::string error;
  Bundle results = MakeBundle(ResultsMod());
  results.WriteTree();
  const auto profile = Orca::LoadModProfile(results.dir, &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(profile);
  EXPECT_EQ(Orca::UX::Builtin().Describe().compat, 2);
  const std::string parts = Orca::Online::CompatibilityKeyParts();
  EXPECT_TRUE(parts.starts_with("orca2|")) << parts;
  EXPECT_TRUE(parts.ends_with(fmt::format(
      "|ux={}.2|hostport=0|boundary=refresh|padsample=0|pads=anchor|stagedisc=real",
      Orca::UX::kCompatVersion)))
      << parts;
  File::DeleteDirRecursively(results.dir);
}

TEST(OrcaMod, SchemaKnowsRankedRules)
{
  const picojson::value schema = ReadJson(RepoPath("Tools/orca/mods/mod.schema.json"));
  const picojson::value& ranked = schema.get("properties").get("rankedRules");
  std::vector<std::string> required;
  for (const auto& key : ranked.get("required").get<picojson::array>())
    required.push_back(key.get<std::string>());
  EXPECT_EQ(required, (std::vector<std::string>{"stocks", "timeMinutes", "items"}));
  const picojson::value& rules = ranked.get("properties");
  for (const char* key : {"stocks", "timeMinutes"})
  {
    EXPECT_EQ(rules.get(key).get("minimum").get<double>(), 1.0) << key;
    EXPECT_EQ(rules.get(key).get("maximum").get<double>(), 99.0) << key;
  }
  EXPECT_EQ(rules.get("items").get("const").get<std::string>(), "off");
  bool results_need_rules = false;
  for (const auto& rule : schema.get("allOf").get<picojson::array>())
  {
    if (!rule.get("then").contains("required"))
      continue;
    const auto& then = rule.get("then").get("required").get<picojson::array>();
    const picojson::value& when = rule.get("if").get("properties");
    if (then.size() == 1 && then[0].get<std::string>() == "rankedRules" &&
        when.get("builtin").get("const").get<std::string>() == "brawl-rev2-results" &&
        when.get("offers").get("contains").get("const").get<std::string>() == "results")
    {
      results_need_rules = true;
    }
  }
  EXPECT_TRUE(results_need_rules);
}

TEST(OrcaMod, BuiltinFixedWritersHaveExactRegions)
{
  const auto regions = Orca::UX::Builtin().Regions();
  const auto contains = [&](u32 address, u32 bytes) {
    return std::any_of(regions.begin(), regions.end(),
                       [&](const auto& region) { return region.Contains(address, bytes); });
  };
  for (const u32 address : {0x805B8E24u, 0x805B8E28u})
    EXPECT_TRUE(contains(address, 4)) << std::hex << address;
  // Project+'s writers (My Music and the pause word) went with its support: no region left there.
  for (const u32 address : {0x80002810u, 0x80002818u, 0x8000281Cu, 0x80002820u,
                            0x80002824u, 0x80002828u, 0x80002830u, 0x80002834u,
                            0x80002838u, 0x8000283Cu, 0x805B8A08u})
    EXPECT_FALSE(contains(address, 4)) << std::hex << address;
  for (const u32 address : {0x8000280Cu, 0x80002814u, 0x8000282Cu, 0x80002840u,
                            0x805B8A04u, 0x805B8A0Cu, 0x805B8E20u, 0x805B8E2Cu})
    EXPECT_FALSE(contains(address, 4)) << std::hex << address;
  EXPECT_FALSE(contains(0x805B8A08, 5));
  EXPECT_FALSE(contains(0x805B8E28, 5));
}
