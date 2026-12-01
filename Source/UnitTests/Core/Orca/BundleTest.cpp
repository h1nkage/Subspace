// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <ed25519.h>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <picojson.h>

#include "Common/FileUtil.h"
#include "Common/Config/Config.h"
#include "Common/IOFile.h"
#include "Common/Logging/LogManager.h"
#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Common/Version.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Boot/Boot.h"
#include "Core/Boot/ElfReader.h"
#include "Core/BootManager.h"
#include "Core/ConfigManager.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Sandbox.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "Core/System.h"

namespace
{
using Orca::Mod::PublicKey;

[[maybe_unused]] constexpr char TEST_KEY_HEX[] =
    "afb9463d5c16f0f617432d76f75f37a8c649e36d7c626088ba00b19dea115a43";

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

class ScopedEnv
{
public:
  ScopedEnv(const char* name, const std::string& value) : m_name(name), m_old(Orca::GetEnv(name))
  {
    SetEnv(name, value);
  }
  ~ScopedEnv() { SetEnv(m_name, m_old); }

private:
  const char* m_name;
  std::string m_old;
};

std::string RepoPath(const std::string& relative)
{
  return (std::filesystem::path(__FILE__).parent_path() / "../../../../" / relative).string();
}

std::string Hex(const u8* data, size_t size)
{
  std::string hex;
  for (size_t i = 0; i < size; ++i)
    hex += fmt::format("{:02x}", data[i]);
  return hex;
}

std::vector<u8> FromHex(const std::string& hex)
{
  std::vector<u8> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back(static_cast<u8>(std::stoul(hex.substr(i, 2), nullptr, 16)));
  return out;
}

struct Signer
{
  unsigned char public_key[32]{};
  unsigned char private_key[64]{};

  explicit Signer(u8 fill)
  {
    unsigned char seed[32];
    std::fill(std::begin(seed), std::end(seed), fill);
    ed25519_create_keypair(public_key, private_key, seed);
  }
  PublicKey Key() const
  {
    PublicKey key;
    std::copy(std::begin(public_key), std::end(public_key), key.begin());
    return key;
  }
  std::string Sign(const std::string& message) const
  {
    unsigned char signature[64];
    ed25519_sign(signature, reinterpret_cast<const unsigned char*>(message.data()), message.size(),
                 public_key, private_key);
    return fmt::format("ed25519 {} {}\n", Hex(public_key, 32), Hex(signature, 64));
  }
};

constexpr char BRAWL_FLAT[] = R"({
  "format": 2,
  "engine": {"api": 1, "minOrca": "0.3.35"},
  "listing": "open-brawl",
  "serial": 1,
  "disc": {"id": "RSBE01", "revision": 2},
  "patches": ["RSBE01.patches"],
  "jitwarm": "RSBE01.jitwarm",
  "frameHook": {"address": "0x80017504", "word": "0x90170100"},
  "bootNandFrame": 1800,
  "builtin": "brawl-rev2",
  "rulesets": ["brawl"],
  "offers": ["results", "locks", "queue2"]
})";

const std::string PATCHES = "# A patch file with no patches.\n";

struct Flat
{
  std::string dir;
  std::map<std::string, std::string> files;
  std::string sd_name;

  void Put(const std::string& name, const std::string& contents)
  {
    files[name] = contents;
    ASSERT_TRUE(File::WriteStringToFile(dir + name, contents)) << name;
  }
  std::string Message() const
  {
    std::string text = "orca-flat-bundle 1\n";
    for (const auto& [name, contents] : files)
    {
      if (name != sd_name)
        text += fmt::format("{}\t{}\t{}\n", name, Orca::Mod::Sha256Hex(contents), contents.size());
    }
    return text;
  }
  void Sign(const Signer& signer)
  {
    ASSERT_TRUE(File::WriteStringToFile(dir + "mod.sig", signer.Sign(Message())));
  }
  std::optional<Orca::Mod::FlatBundle> Load(const Signer& signer, std::string* error,
                                            const Orca::Mod::BootLauncher* boot = nullptr,
                                            std::string_view listing = {}) const
  {
    const PublicKey key = signer.Key();
    return Orca::Mod::LoadFlatBundle(dir, std::span(&key, 1), error, boot, listing);
  }
};

Flat MakeBrawl(const std::string& dir, const Signer& signer)
{
  Flat f{dir, {}, ""};
  File::CreateFullPath(dir);
  f.Put("RSBE01.patches", PATCHES);
  f.Put("RSBE01.jitwarm", "warm");
  f.Put("mod.json", BRAWL_FLAT);
  f.Sign(signer);
  return f;
}

void PutBE32(std::string* out, u32 value)
{
  for (int shift = 24; shift >= 0; shift -= 8)
    out->push_back(static_cast<char>(value >> shift));
}

void PutBE16(std::string* out, u16 value)
{
  out->push_back(static_cast<char>(value >> 8));
  out->push_back(static_cast<char>(value));
}

std::string MinimalElf(u32 entry)
{
  constexpr u32 code_offset = 0x60, code_size = 0x20;
  std::string elf = "\x7f" "ELF";
  elf += '\x01';
  elf += '\x02';
  elf += '\x01';
  elf.resize(16, '\0');
  PutBE16(&elf, 2);
  PutBE16(&elf, 20);
  PutBE32(&elf, 1);
  PutBE32(&elf, entry);
  PutBE32(&elf, 52);
  PutBE32(&elf, 0);
  PutBE32(&elf, 0);
  PutBE16(&elf, 52);
  PutBE16(&elf, 32);
  PutBE16(&elf, 1);
  PutBE16(&elf, 40);
  PutBE16(&elf, 0);
  PutBE16(&elf, 0);
  PutBE32(&elf, 1);
  PutBE32(&elf, code_offset);
  PutBE32(&elf, entry);
  PutBE32(&elf, entry);
  PutBE32(&elf, code_size);
  PutBE32(&elf, code_size);
  PutBE32(&elf, 5);
  PutBE32(&elf, 4);
  elf.resize(code_offset, '\0');
  for (u32 i = 0; i < code_size / 4; ++i)
    PutBE32(&elf, 0x48000000);
  return elf;
}

std::string MinimalDol(u32 entry)
{
  std::string dol;
  for (u32 word = 0; word < 0x40; ++word)
  {
    const u32 offset = word * 4;
    PutBE32(&dol, offset == 0x00 ? 0x100u :
                      offset == 0x48 ? entry :
                      offset == 0x90 ? 0x20u :
                      offset == 0xe0 ? entry :
                                       0u);
  }
  for (u32 i = 0; i < 8; ++i)
    PutBE32(&dol, 0x48000000);
  return dol;
}

std::string TempDir()
{
  return File::CreateTempDir() + "/";
}

bool Refused(const std::string& json)
{
  std::string error;
  return !Orca::Mod::ParseManifest(json, &error) && !error.empty();
}

std::string With(std::string json, const std::string& key, const std::string& value)
{
  picojson::value v;
  picojson::parse(v, json);
  picojson::value field;
  EXPECT_EQ(picojson::parse(field, value), "") << value;
  v.get<picojson::object>()[key] = field;
  return v.serialize();
}

std::string Without(std::string json, const std::string& key)
{
  picojson::value v;
  picojson::parse(v, json);
  v.get<picojson::object>().erase(key);
  return v.serialize();
}
}

TEST(OrcaBundle, PinnedKey)
{
  std::vector<std::string> expected;
#ifdef ORCA_BUNDLE_PUBLIC_KEY
  expected.push_back(ORCA_BUNDLE_PUBLIC_KEY);
#endif
#ifdef ORCA_BUNDLE_TRUST_TEST_KEY
  if (std::find(expected.begin(), expected.end(), TEST_KEY_HEX) == expected.end())
    expected.push_back(TEST_KEY_HEX);
#endif
  std::vector<std::string> trusted;
  for (const PublicKey& key : Orca::Mod::TrustedKeys())
    trusted.push_back(Orca::Mod::KeyHex(key));
  EXPECT_EQ(trusted, expected);
  for (const PublicKey& key : Orca::Mod::TrustedKeys())
  {
#ifdef ORCA_BUNDLE_TRUST_TEST_KEY
    EXPECT_EQ(Orca::Mod::IsTestKey(key), Orca::Mod::KeyHex(key) == TEST_KEY_HEX);
#else
    EXPECT_FALSE(Orca::Mod::IsTestKey(key));
#endif
  }
  const Signer other(7);
  EXPECT_FALSE(Orca::Mod::IsTestKey(other.Key()));
  const PublicKey none{};
  Orca::Mod::TrustKeysForTests(std::span(&none, 0));
  EXPECT_TRUE(Orca::Mod::TrustedKeys().empty());
  Orca::Mod::ResetTrustedKeysForTests();
  EXPECT_EQ(Orca::Mod::TrustedKeys().size(), expected.size());
}

TEST(OrcaBundle, ChunkedSha256)
{
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(RepoPath("Tools/orca/mods/sd-hash-vector.json"), text));
  picojson::value v;
  ASSERT_EQ(picojson::parse(v, text), "");
  const u64 bytes = static_cast<u64>(v.get("bytes").get<double>());
  ASSERT_GT(bytes, Orca::Mod::SD_HASH_CHUNK_BYTES);
  std::string data(bytes, '\0');
  for (u64 i = 0; i < bytes; ++i)
    data[i] = static_cast<char>((i * 131 + 7) % 251);
  const std::string root = TempDir();
  ASSERT_TRUE(File::WriteStringToFile(root + "card", data));
  std::string written = fmt::format("orca-chunked-sha256 1\n{} {}\n", bytes,
                                    Orca::Mod::SD_HASH_CHUNK_BYTES);
  for (u64 at = 0; at < bytes; at += Orca::Mod::SD_HASH_CHUNK_BYTES)
  {
    const std::string_view piece =
        std::string_view(data).substr(at, Orca::Mod::SD_HASH_CHUNK_BYTES);
    written += Orca::Mod::Sha256Hex(piece);
    written += '\n';
  }
  const std::string hash = Orca::Mod::ChunkedSha256File(root + "card", bytes);
  EXPECT_EQ(hash, Orca::Mod::Sha256Hex(written));
  EXPECT_EQ(hash, v.get("chunkedSha256").get<std::string>());
  EXPECT_EQ(Orca::Mod::ChunkedSha256File(root + "card", 1000),
            Orca::Mod::Sha256Hex(fmt::format("orca-chunked-sha256 1\n1000 {}\n{}\n",
                                              Orca::Mod::SD_HASH_CHUNK_BYTES,
                                              Orca::Mod::Sha256Hex(data.substr(0, 1000)))));
  EXPECT_EQ(Orca::Mod::ChunkedSha256File(root + "card", bytes + 1), "");
  EXPECT_EQ(Orca::Mod::ChunkedSha256File(root + "missing", 10), "");
  EXPECT_EQ(Orca::Mod::ChunkedSha256File(root + "card", 0), "");
  File::DeleteDirRecursively(root);
}

TEST(OrcaBundle, SchemaKnowsTheFlatForm)
{
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(RepoPath("Tools/orca/mods/mod.schema.json"), text));
  picojson::value schema;
  ASSERT_EQ(picojson::parse(schema, text), "");
  const picojson::value& limits = schema.get("x-orca-limits");
  EXPECT_EQ(limits.get("flatMaxFiles").get<double>(),
            static_cast<double>(Orca::Mod::FLAT_MAX_FILES));
  EXPECT_EQ(limits.get("flatMaxPatches").get<double>(),
            static_cast<double>(Orca::Mod::FLAT_MAX_PATCHES));
  EXPECT_EQ(limits.get("minFlatSerial").get<double>(),
            static_cast<double>(Orca::Mod::MIN_FLAT_SERIAL));
  EXPECT_EQ(limits.get("sdHashChunkBytes").get<double>(),
            static_cast<double>(Orca::Mod::SD_HASH_CHUNK_BYTES));
  const picojson::value& properties = schema.get("properties");
  EXPECT_EQ(properties.get("patches").get("maxItems").get<double>(),
            static_cast<double>(Orca::Mod::FLAT_MAX_PATCHES));
  EXPECT_EQ(properties.get("sdImage").get("properties").get("bytes").get("maximum").get<double>(),
            static_cast<double>(Orca::Mod::SD_MAX_BYTES));
}

TEST(OrcaBundle, LocalTreeLoadsOfflineAndHasItsOwnKey)
{
  const ScopedEnv no_session("ORCA_SESSION", "0");
  const ScopedEnv no_dir("ORCA_MOD_DIR", "");
  SConfig::Init();
  const std::string root = TempDir();
  const Common::ScopeGuard done([&] {
    Orca::SetActiveProfile(std::nullopt);
    Orca::Mod::SetLocalPack({});
    SConfig::Shutdown();
    File::DeleteDirRecursively(root);
  });
  picojson::value manifest;
  ASSERT_TRUE(picojson::parse(manifest, BRAWL_FLAT).empty());
  auto& fields = manifest.get<picojson::object>();
  fields["format"] = picojson::value(1.0);
  for (const char* field : {"listing", "serial", "patches", "jitwarm"})
    fields.erase(field);
  const auto write_tree = [&] {
    const std::string json = manifest.serialize();
    ASSERT_TRUE(File::WriteStringToFile(root + "mod.json", json));
    const std::vector<Orca::Mod::TreeFile> files{
        {"mod.json", Orca::Mod::Sha256Hex(json), json.size()}};
    ASSERT_TRUE(File::WriteStringToFile(
        root + "tree.json",
        fmt::format(R"({{"tree":"{}","files":[{{"path":"mod.json","sha256":"{}","bytes":{}}}]}})",
                    Orca::Mod::TreeHash(files), files[0].sha256, json.size())));
  };
  write_tree();
  Orca::Mod::SetLocalPack(root);
  auto* output = std::tmpfile();
  ASSERT_NE(output, nullptr);
  const Common::ScopeGuard output_done([&] {
    Orca::Status::SetOutput(nullptr);
    std::fclose(output);
  });
  Orca::Status::SetOutput(output);
  EXPECT_TRUE(Orca::SessionActive());
  EXPECT_TRUE(Orca::Mod::Requested());
  Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
  ASSERT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Tree)
      << Orca::Mod::ResolvedError();
  std::rewind(output);
  char line[1024];
  ASSERT_NE(std::fgets(line, sizeof(line), output), nullptr);
  EXPECT_EQ(line, fmt::format("orca pack local {} (unsigned, offline)\n",
                             std::filesystem::path(root).parent_path().filename().string()));
  EXPECT_EQ(std::string(line).find(root), std::string::npos);
  std::string error;
  auto profile = Orca::LoadModProfile(Orca::Mod::Dir(), &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(profile);
  Orca::Mod::NoteGuards(true, 2);
  for (const char* cap : {"results", "locks", "queue2"})
    EXPECT_FALSE(Orca::Mod::Offers(cap));
  const std::string local_key = Orca::Online::CompatibilityKey();
  const std::string parts = Orca::Online::CompatibilityKeyParts();
  EXPECT_NE(parts.find("|tree=" + profile->mod->tree.hash + "|"), std::string::npos);
  EXPECT_FALSE(Orca::Online::Enabled());
  Orca::Mod::SetLocalPack({});
  {
    const ScopedEnv session("ORCA_SESSION", "1");
    const ScopedEnv dir("ORCA_MOD_DIR", root);
    Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
    EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Tree);
    EXPECT_TRUE(Orca::Mod::Offers("results"));
  }
  Orca::Mod::SetLocalPack(root);
  EXPECT_EQ(Orca::Online::CompatibilityKey(), local_key);
  fields["title"] = picojson::value(std::string("Changed pack"));
  write_tree();
  profile = Orca::LoadModProfile(root, &error);
  ASSERT_TRUE(profile) << error;
  Orca::SetActiveProfile(profile);
  EXPECT_NE(Orca::Online::CompatibilityKey(), local_key);
}

TEST(OrcaBundle, LocalPackRefusesPublicQueueAndFriendsRooms)
{
  const ScopedEnv dev_game("ORCA_TEST_DEV_GAME", "local-fixture");
  Orca::Mod::SetLocalPack("local-pack");
  const Common::ScopeGuard done([] { Orca::Mod::SetLocalPack({}); });
  ASSERT_EQ(Orca::Online::Transport(), nullptr);
  EXPECT_FALSE(Orca::Online::Enabled());
  Orca::Online::Start();
  EXPECT_EQ(Orca::Online::Transport(), nullptr);
  for (bool joining : {false, true})
  {
    for (bool friends_room : {false, true})
    {
      Orca::Online::StartRoom("queue123", joining, friends_room);
      EXPECT_EQ(Orca::Online::Transport(), nullptr);
      EXPECT_EQ(Orca::Online::RoomGeneration(), 0u);
    }
  }
  EXPECT_EQ(Orca::Online::RoomQueue(), "private");
  const std::string caps = " " + Orca::Status::OfferedCaps() + " ";
  for (const char* cap : {" join ", " host ", " direct "})
    EXPECT_EQ(caps.find(cap), std::string::npos);
}

TEST(OrcaBundle, UnsignedLocalFlatLoadsAndSignedLoaderStaysStrict)
{
  const std::string root = TempDir();
  const Common::ScopeGuard done([&] {
    Orca::Mod::SetLocalPack({});
    File::DeleteDirRecursively(root);
  });
  ASSERT_TRUE(File::WriteStringToFile(root + "mod.json", BRAWL_FLAT));
  ASSERT_TRUE(File::WriteStringToFile(root + "RSBE01.patches", PATCHES));
  ASSERT_TRUE(File::WriteStringToFile(root + "RSBE01.jitwarm", "warm"));
  Orca::Mod::SetLocalPack(root);
  auto* output = std::tmpfile();
  ASSERT_NE(output, nullptr);
  const Common::ScopeGuard output_done([&] {
    Orca::Status::SetOutput(nullptr);
    std::fclose(output);
  });
  Orca::Status::SetOutput(output);
  Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
  ASSERT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Flat)
      << Orca::Mod::ResolvedError();
  std::rewind(output);
  char line[1024];
  ASSERT_NE(std::fgets(line, sizeof(line), output), nullptr);
  EXPECT_EQ(line, fmt::format("orca pack local {} (unsigned, offline)\n",
                             std::filesystem::path(root).parent_path().filename().string()));
  EXPECT_EQ(std::string(line).find(root), std::string::npos);
  ASSERT_NE(Orca::Mod::ResolvedFlat(), nullptr);
  std::string error;
  EXPECT_TRUE(Orca::LoadFlatProfile(*Orca::Mod::ResolvedFlat(), &error)) << error;
  const PublicKey key{};
  EXPECT_FALSE(Orca::Mod::LoadFlatBundle(root, std::span(&key, 1), &error));
  EXPECT_EQ(error, "mod.sig is missing");
  ASSERT_TRUE(File::WriteStringToFile(root + "mod.sig", "invalid"));
  Orca::Mod::ResetResolvedBundle();
  Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
  EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Refused);
  EXPECT_NE(Orca::Mod::ResolvedError().find("--pack takes unsigned local packs"), std::string::npos);
}

TEST(OrcaBundle, MalformedLocalPacksHaveAReason)
{
  const std::string root = TempDir();
  const Common::ScopeGuard done([&] {
    Orca::Mod::SetLocalPack({});
    File::DeleteDirRecursively(root);
  });
  Orca::Mod::SetLocalPack(root);
  const auto refused = [&](std::string_view reason) {
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
    EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Refused);
    EXPECT_NE(Orca::Mod::ResolvedError().find(reason), std::string::npos)
        << Orca::Mod::ResolvedError();
  };
  refused("neither tree.json nor mod.json");
  ASSERT_TRUE(File::WriteStringToFile(root + "mod.json", "{"));
  refused("mod.json");
  ASSERT_TRUE(File::WriteStringToFile(root + "mod.json", BRAWL_FLAT));
  refused("missing");
  ASSERT_TRUE(File::WriteStringToFile(root + "tree.json", "{}"));
  refused("tree.json");
}

TEST(OrcaBundle, LocalPackConsoleStatusUsesOnlyTheFolderName)
{
  using namespace Common::Log;
  const std::string root = TempDir();
  const std::string old_user = File::GetUserPath(D_USER_IDX);
  File::SetUserPath(D_USER_IDX, root + "user/");
  Config::Init();
  struct BaseLayer final : Config::ConfigLayerLoader
  {
    BaseLayer() : ConfigLayerLoader(Config::LayerType::Base) {}
    void Load(Config::Layer*) override {}
    void Save(Config::Layer*) override {}
  };
  Config::AddLayer(std::make_unique<BaseLayer>());
  LogManager::Init();
  const Common::ScopeGuard done([&] {
    Orca::Status::SetOutput(nullptr);
    Orca::Mod::SetLocalPack({});
    LogManager::Shutdown();
    Config::Shutdown();
    File::SetUserPath(D_USER_IDX, old_user);
    File::DeleteDirRecursively(root);
  });
  struct FileCapture final : LogListener
  {
    void Log(LogLevel, const char* message) override { lines += message; }
    std::string lines;
  };
  struct StdoutConsole final : LogListener
  {
    void Log(LogLevel, const char* message) override { std::fputs(message, stdout); }
  };
  auto file = std::make_unique<FileCapture>();
  const auto* recorded = file.get();
  auto* logs = LogManager::GetInstance();
  logs->RegisterListener(LogListener::FILE_LISTENER, std::move(file));
  logs->RegisterListener(LogListener::CONSOLE_LISTENER, std::make_unique<StdoutConsole>());
  logs->EnableListener(LogListener::FILE_LISTENER, true);
  logs->EnableListener(LogListener::CONSOLE_LISTENER, true);
  logs->EnableListener(LogListener::LOG_WINDOW_LISTENER, false);
  logs->SetEnable(LogType::BOOT, true);
  ASSERT_TRUE(File::WriteStringToFile(root + "mod.json", BRAWL_FLAT));
  ASSERT_TRUE(File::WriteStringToFile(root + "RSBE01.patches", PATCHES));
  ASSERT_TRUE(File::WriteStringToFile(root + "RSBE01.jitwarm", "warm"));
  Orca::Mod::SetLocalPack(root);
  Orca::Status::SetOutput(stdout);
  testing::internal::CaptureStdout();
  Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
  const std::string terminal = testing::internal::GetCapturedStdout();
  ASSERT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Flat)
      << Orca::Mod::ResolvedError();
  const auto name = std::filesystem::path(root).parent_path().filename().string();
  EXPECT_NE(terminal.find("orca pack local " + name + " (unsigned, offline)\n"), std::string::npos);
  EXPECT_EQ(terminal.find(root), std::string::npos);
  EXPECT_EQ(terminal.find(std::filesystem::path(root).parent_path().string()), std::string::npos);
  EXPECT_NE(recorded->lines.find("orca pack local " + root + " (unsigned, offline)"),
            std::string::npos);
}

TEST(OrcaBundleDeathTest, LocalRefusalReturnsBootFailureWithoutAnAlert)
{
#if GTEST_HAS_DEATH_TEST
  const std::string old_style = testing::FLAGS_gtest_death_test_style;
  testing::FLAGS_gtest_death_test_style = "threadsafe";
  const Common::ScopeGuard restore_style(
      [&] { testing::FLAGS_gtest_death_test_style = old_style; });
  const std::string root = TempDir();
  const Common::ScopeGuard done([&] { File::DeleteDirRecursively(root); });
  for (const bool signed_pack : {false, true})
  {
    SCOPED_TRACE(signed_pack);
    if (signed_pack)
      ASSERT_TRUE(File::WriteStringToFile(root + "mod.sig", "invalid"));
    else
      ASSERT_TRUE(File::WriteStringToFile(root + "mod.json", "{"));
    EXPECT_EXIT(
        {
          File::SetUserPath(D_USER_IDX, root + "user/");
          Config::Init();
          SConfig::Init();
          Orca::Mod::SetLocalPack(root);
          Common::RegisterMsgAlertHandler(
              [](const char*, const char*, bool, Common::MsgType) -> bool { std::exit(2); });
          auto* output = std::tmpfile();
          if (!output)
            std::exit(3);
          Orca::Status::SetOutput(output);
          auto boot = std::make_unique<BootParameters>(
              BootParameters::Executable{"unused.dol", nullptr});
          const bool booted = BootManager::BootCore(Core::System::GetInstance(), std::move(boot),
                                                    WindowSystemInfo{});
          const int code = Orca::Status::Finish();
          std::rewind(output);
          char line[1024];
          std::string lines;
          while (std::fgets(line, sizeof(line), output))
            lines += line;
          std::fputs(lines.c_str(), stderr);
          std::exit(!booted && code == 1 &&
                            Orca::Mod::ResolvedKind() == Orca::Mod::BundleKind::Refused ? 1 : 3);
        },
        testing::ExitedWithCode(1), "orca error profile Subspace refused this game's pack:");
  }
#else
  GTEST_SKIP() << "Subprocess assertions are unavailable on this platform";
#endif
}

TEST(OrcaBundle, FlatRunsRequireAJailAndLegacyRunsKeepTheirBehavior)
{
  const ScopedEnv session("ORCA_SESSION", "1");
  const ScopedEnv no_dir("ORCA_MOD_DIR", "");
  const ScopedEnv game("SUBSPACE_GAME", "open-brawl");
  const std::string root = TempDir();
  ASSERT_FALSE(root.empty());
  const std::string old_user = File::GetUserPath(D_USER_IDX);
  File::SetUserPath(D_USER_IDX, root + "user/");
  File::CreateFullPath(root + "user/");
  const auto done = [&] {
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResetTrustedKeysForTests();
    File::SetUserPath(D_USER_IDX, old_user);
    File::DeleteDirRecursively(root);
  };
  struct Cleanup { std::function<void()> run; ~Cleanup() { run(); } } cleanup{done};
  const Signer signer(1);
  const PublicKey key = signer.Key();
  Orca::Mod::TrustKeysForTests(std::span(&key, 1));
  const Flat pack = MakeBrawl(root + "run/open-brawl/", signer);
  const auto refused = [&] {
    EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Refused);
    EXPECT_EQ(Orca::Mod::ResolvedError(),
              "Subspace refused this game's pack: this pack requires the desktop app's sandbox; "
              "open it through the desktop app");
    EXPECT_EQ(Orca::Mod::ResolvedFlat(), nullptr);
    EXPECT_TRUE(Orca::Mod::Requested());
  };
  Orca::Mod::ResetResolvedBundle();
  Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
  refused();
  {
    const ScopedEnv no_session("ORCA_SESSION", "0");
    const std::string launcher = pack.dir + "game.dol";
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundleForTests(&launcher, {}, false);
    EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Refused);
    EXPECT_EQ(Orca::Mod::ResolvedFlat(), nullptr);
  }
  {
    const ScopedEnv explicit_dir("ORCA_MOD_DIR", pack.dir);
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
    refused();
  }
  const bool jailed = Orca::Sandbox::PackJailed();
  {
    const ScopedEnv marker("ORCA_NET", "internet");
    EXPECT_EQ(Orca::Sandbox::PackJailed(), jailed);
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundle(nullptr);
    if (jailed)
      EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Flat);
    else
      refused();
  }
  Orca::Mod::ResetResolvedBundle();
  Orca::Mod::ResolveBundleForTests(nullptr, {}, true);
  EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Flat);
  ASSERT_TRUE(File::Delete(pack.dir + "mod.sig"));
  for (const bool keyed : {true, false})
  {
    SCOPED_TRACE(keyed);
    if (keyed)
      Orca::Mod::TrustKeysForTests(std::span(&key, 1));
    else
      Orca::Mod::TrustKeysForTests({});
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
    refused();
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundleForTests(nullptr, {}, true);
    EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::Flat)
        << Orca::Mod::ResolvedError();
    ASSERT_NE(Orca::Mod::ResolvedFlat(), nullptr);
    EXPECT_FALSE(Orca::Mod::ResolvedFlat()->signer);
  }
  Orca::Mod::TrustKeysForTests(std::span(&key, 1));
  {
    const ScopedEnv legacy_game("SUBSPACE_GAME", "legacy");
    Orca::Mod::ResetResolvedBundle();
    Orca::Mod::ResolveBundleForTests(nullptr, {}, false);
    EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::None);
    EXPECT_FALSE(Orca::Mod::Requested());
  }
  File::CreateFullPath(root + "legacy/");
  const std::string launcher = root + "legacy/game.dol";
  ASSERT_TRUE(File::WriteStringToFile(launcher, "legacy fixture"));
  Orca::Mod::ResetResolvedBundle();
  Orca::Mod::ResolveBundleForTests(&launcher, {}, false);
  EXPECT_EQ(Orca::Mod::ResolvedKind(), Orca::Mod::BundleKind::None);
  EXPECT_FALSE(Orca::Mod::Requested());
}
