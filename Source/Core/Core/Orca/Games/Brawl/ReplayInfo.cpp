// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayInfo.h"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/FileUtil.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"

namespace Orca::UX::ReplayInfo
{
namespace
{
struct StockEntry
{
  u8 number;
  u8 character;
  u8 alternate;
};

struct StageEntry
{
  u8 stage;
  u8 frame;
};

constexpr std::array<StockEntry, 61> STOCKS{{
    {0, 0x00, 0xFF}, {1, 0x01, 0xFF}, {2, 0x02, 0xFF}, {3, 0x03, 0xFF}, {4, 0x05, 0xFF},
    {5, 0x06, 0xFF}, {6, 0x07, 0xFF}, {7, 0x08, 0xFF}, {8, 0x09, 0xFF}, {9, 0x0A, 0xFF},
    {10, 0x0B, 0xFF}, {11, 0x0C, 0x2C}, {12, 0x0D, 0xFF}, {13, 0x0E, 0xFF}, {14, 0x0F, 0xFF},
    {15, 0x10, 0xFF}, {16, 0x13, 0xFF}, {17, 0x14, 0xFF}, {18, 0x15, 0xFF}, {19, 0x16, 0xFF},
    {37, 0x17, 0x2D}, {21, 0x18, 0xFF}, {22, 0x19, 0xFF}, {23, 0x04, 0xFF}, {24, 0x1A, 0xFF},
    {25, 0x1B, 0xFF}, {26, 0x1C, 0xFF}, {27, 0xFF, 0xFF}, {28, 0x1D, 0x1E}, {29, 0x1F, 0x20},
    {30, 0x21, 0x22}, {31, 0x23, 0xFF}, {32, 0x24, 0xFF}, {33, 0x25, 0xFF}, {34, 0x26, 0xFF},
    {36, 0x27, 0xFF}, {39, 0xFF, 0xFF}, {40, 0x28, 0xFF}, {41, 0xFF, 0xFF}, {43, 0x29, 0xFF},
    {45, 0x2A, 0xFF}, {46, 0x2B, 0xFF}, {50, 0xFF, 0xFF}, {60, 0xFF, 0xFF}, {61, 0xFF, 0xFF},
    {99, 0x33, 0xFF}, {100, 0x34, 0xFF}, {101, 0x35, 0xFF}, {102, 0x36, 0xFF}, {103, 0x37, 0xFF},
    {104, 0x38, 0xFF}, {105, 0x39, 0xFF}, {106, 0x3A, 0xFF}, {107, 0x3B, 0xFF}, {108, 0x3C, 0xFF},
    {109, 0x3D, 0xFF}, {62, 0x2E, 0xFF}, {64, 0x2F, 0xFF}, {63, 0x30, 0xFF}, {65, 0x31, 0xFF},
    {98, 0xFF, 0xFF},
}};
constexpr std::array<std::pair<u8, std::string_view>, 39> CHARACTER_NAMES{{
    {0, "Mario"},        {1, "DonkeyKong"},  {2, "Link"},           {3, "Samus"},
    {4, "Yoshi"},        {5, "Kirby"},       {6, "Fox"},            {7, "Pikachu"},
    {8, "Luigi"},        {9, "CaptainFalcon"}, {10, "Ness"},        {11, "Bowser"},
    {12, "Peach"},       {13, "Zelda"},      {14, "Sheik"},         {15, "IceClimbers"},
    {16, "Marth"},       {17, "MrGameAndWatch"}, {18, "Falco"},     {19, "Ganondorf"},
    {37, "Wario"},       {21, "MetaKnight"}, {22, "Pit"},           {23, "ZeroSuitSamus"},
    {24, "Olimar"},      {25, "Lucas"},      {26, "DiddyKong"},     {28, "PkMnTrainer"},
    {29, "PkMnTrainer"},    {30, "PkMnTrainer"},    {31, "KingDedede"},    {32, "Lucario"},
    {33, "Ike"},         {34, "ROB"},        {36, "Jigglypuff"},    {40, "ToonLink"},
    {43, "Wolf"},        {45, "Snake"},      {46, "Sonic"},
}};
// The match server's REPLAY_CHARACTER_NAMES (Tools/subspace-server/subspace-server.py), where they
// differ from CHARACTER_NAMES.
constexpr std::array<std::pair<u8, std::string_view>, 13> SHOWN_NAMES{{
    {1, "Donkey Kong"},      {9, "Captain Falcon"},   {15, "Ice Climbers"},
    {17, "Mr. Game & Watch"}, {21, "Meta Knight"},    {23, "Zero Suit Samus"},
    {26, "Diddy Kong"},      {28, "Pokemon Trainer"}, {29, "Pokemon Trainer"},
    {30, "Pokemon Trainer"}, {31, "King Dedede"},     {34, "R.O.B."},
    {40, "Toon Link"},
}};
// The game's own table of colours (0x80455458 of Rev 2): six for every other fighter. It is what
// decides, not the disc's pictures: Jigglypuff has five colours and six pictures.
constexpr int COSTUMES = 6;
constexpr std::array<std::pair<int, int>, 9> OTHER_COSTUMES{{
    {7, 4},                                // Pikachu
    {27, 5}, {28, 5}, {29, 5}, {30, 5},    // the trainer and his three Pokemon
    {32, 5}, {36, 5}, {46, 5},             // Lucario, Jigglypuff, Sonic
    {37, 12},                              // Wario
}};
constexpr std::array<StageEntry, 41> STAGES{{
    {0x01, 1}, {0x02, 2}, {0x03, 3}, {0x04, 4}, {0x05, 5}, {0x06, 6},
    {0x07, 7}, {0x08, 8}, {0x09, 9}, {0x33, 10}, {0x0B, 11}, {0x0C, 12},
    {0x0D, 13}, {0x0E, 14}, {0x13, 15}, {0x14, 16}, {0x15, 17}, {0x16, 18},
    {0x17, 19}, {0x18, 20}, {0x19, 21}, {0x1C, 22}, {0x1D, 23}, {0x1E, 24},
    {0x1F, 25}, {0x20, 26}, {0x21, 27}, {0x22, 28}, {0x23, 29}, {0x24, 30},
    {0x25, 31}, {0x29, 50}, {0x2A, 51}, {0x2B, 52}, {0x2C, 53}, {0x2D, 54},
    {0x2F, 55}, {0x30, 56}, {0x31, 57}, {0x32, 58}, {0x2E, 59},
}};
constexpr std::array<std::array<u8, 2>, 10> STAGE_OVERRIDES{{
    {0x00, 0},  {0x0F, 13}, {0x10, 13}, {0x11, 13}, {0x12, 41},
    {0x1B, 20}, {0x26, 41}, {0x27, 41}, {0x28, 41}, {0x3A, 41},
}};

constexpr u32 FILE_HEADER = 0x20;
constexpr u64 TICKS_PER_SECOND = 60750000;
constexpr u32 BODY_FRAMES = 0x06;
constexpr u32 BODY_SETTINGS = 0x18;
constexpr u32 SETTINGS_TEAMS = 0x13;
constexpr u32 SETTINGS_STAGE = 0x1A;
constexpr u32 SETTINGS_PLAYERS = 0x98;
constexpr u32 PLAYER_SIZE = 0x5C;
constexpr u32 PLAYER_CHARACTER = 0x00;
constexpr u32 PLAYER_SLOT = 0x01;
constexpr u32 PLAYER_COLOUR = 0x06;
constexpr u32 PLAYER_TEAM = 0x0B;
constexpr u8 SLOT_HUMAN = 0;
constexpr u8 SLOT_CPU = 1;
constexpr int CHARACTER_LIMIT = 0x3E;
constexpr std::size_t RESULT_SIZE = 8;
constexpr u8 RESULT_HAS_GAME_TIME = 0x80;

u32 Get32(const std::vector<u8>& b, std::size_t at)
{
  if (at + 4 > b.size())
    return 0;
  return u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
}

u16 Get16(const std::vector<u8>& b, std::size_t at)
{
  return at + 2 <= b.size() ? static_cast<u16>(b[at] << 8 | b[at + 1]) : 0;
}

u64 Get64(const std::vector<u8>& b, std::size_t at)
{
  return u64(Get32(b, at)) << 32 | Get32(b, at + 4);
}

// `at`: where the result trailer ends. The checks and the seeds come first, if there are any.
Orca::Engine::PlayerStats ReadStats(const std::vector<u8>& file, std::size_t at)
{
  using namespace ReplayPlayback;
  const std::string_view bytes(reinterpret_cast<const char*>(file.data()), file.size());
  const auto is_at = [&](std::string_view magic, u8 version, std::size_t size) {
    return at + magic.size() + 1 + size <= file.size() && bytes.substr(at).starts_with(magic) &&
           file[at + magic.size()] == version;
  };
  if (is_at(CHECKS_MAGIC, CHECKS_VERSION, 2))
  {
    at += CHECKS_MAGIC.size() + 1;
    at += 2 + std::size_t{Get16(file, at)} * CHECK_BYTES;
  }
  if (is_at(SEEDS_MAGIC, SEEDS_VERSION, SEEDS_BYTES))
    at += SEEDS_MAGIC.size() + 1 + SEEDS_BYTES;
  Orca::Engine::PlayerStats stats;
  if (!is_at(STATS_MAGIC, STATS_VERSION, STATS_BYTES))
    return stats;
  at += STATS_MAGIC.size() + 1;
  const auto value = [&](std::size_t offset) {
    const u16 word = Get16(file, at + offset);
    return word == 0xFFFF ? -1 : int{word};
  };
  for (std::size_t port = 0; port < stats.percent.size(); ++port)
  {
    stats.percent[port] = value(port * 4);
    stats.edge_grabs[port] = value(port * 4 + 2);
  }
  return stats;
}

std::optional<Result> ReadResult(const std::vector<u8>& file)
{
  std::size_t at = (FILE_HEADER + std::size_t{Get32(file, 0x1C)} + 0x1F) & ~std::size_t{0x1F};
  const std::string_view bytes(reinterpret_cast<const char*>(file.data()), file.size());
  const std::string_view names = ReplayPlayback::NAMES_MAGIC;
  if (at >= file.size() || !bytes.substr(at).starts_with(names))
    return std::nullopt;
  at += names.size() + 1;
  for (int i = 0; i < 4; ++i)
  {
    if (at >= file.size())
      return std::nullopt;
    at += 1 + std::size_t{file[at]};
  }
  const std::string_view magic = ReplayPlayback::RESULT_MAGIC;
  if (at > file.size() || !bytes.substr(at).starts_with(magic) ||
      at + magic.size() + 1 + RESULT_SIZE > file.size() ||
      file[at + magic.size()] != ReplayPlayback::RESULT_VERSION)
  {
    return std::nullopt;
  }
  at += magic.size() + 1;
  Result r;
  r.kind = file[at] == 0 ? Result::Kind::Win :
           file[at] == 1 ? Result::Kind::Draw :
                           Result::Kind::Void;
  r.winners = file[at + 1] & 0xF;
  if ((file[at + 1] & RESULT_HAS_GAME_TIME) != 0)
    r.game_seconds = file[at + 2] | ((file[at + 1] >> 4 & 3) << 8);
  else
    r.timeout = file[at + 2] != 0;
  for (int i = 0; i < 4; ++i)
    r.stocks[i] = static_cast<s8>(file[at + 4 + i]);
  r.mode = file[at + 3];
  r.stops_at_game_set =
      file[at] < 2 && (file[at + 1] & ReplayCapture::RESULT_STOPS_AT_GAME_SET) != 0;
  r.stats = ReadStats(file, at + RESULT_SIZE);
  return r;
}
}

Info FromBody(const std::vector<u8>& body)
{
  Info info;
  const std::size_t settings = BODY_SETTINGS;
  if (body.size() < settings + SETTINGS_PLAYERS + 4 * PLAYER_SIZE)
    return info;
  info.readable = true;
  info.frames = Get16(body, BODY_FRAMES);
  info.stage = Get16(body, settings + SETTINGS_STAGE);
  info.teams = body[settings + SETTINGS_TEAMS] != 0;
  for (std::size_t i = 0; i < 4; ++i)
  {
    const std::size_t p = settings + SETTINGS_PLAYERS + i * PLAYER_SIZE;
    const u8 character = body[p + PLAYER_CHARACTER];
    const u8 slot = body[p + PLAYER_SLOT];
    Player& player = info.players[i];
    player.present = (slot == SLOT_HUMAN || slot == SLOT_CPU) && character < CHARACTER_LIMIT;
    player.cpu = slot == SLOT_CPU;
    player.character = character;
    player.colour = body[p + PLAYER_COLOUR];
    player.team = body[p + PLAYER_TEAM];
  }
  return info;
}

Info Read(const std::string& path)
{
  Info info;
  std::string error;
  const std::optional<std::vector<u8>> body = ReplayPlayback::ReadReplay(path, &error);
  if (!body)
    return info;
  std::string bytes;
  if (!File::ReadFileToString(path, bytes))
    return info;
  const std::vector<u8> file(bytes.begin(), bytes.end());
  info = FromBody(*body);
  if (!info.readable)
    return info;
  info.os_time = Get64(file, 0x08);
  const std::array<std::string, 4> names = ReplayPlayback::ReadNames(path);
  for (std::size_t i = 0; i < 4; ++i)
    info.players[i].name = names[i];
  info.result = ReadResult(file);
  return info;
}

s64 SecondsSince2000(u64 os_time)
{
  return static_cast<s64>(os_time / TICKS_PER_SECOND);
}

int IconNumber(int character)
{
  for (const StockEntry& e : STOCKS)
  {
    if (e.character == character || e.alternate == character)
      return e.number;
  }
  return STOCKS[0].number;
}

std::string CharacterName(int character)
{
  if (character < 0 || character >= CHARACTER_LIMIT)
    return {};
  for (const StockEntry& e : STOCKS)
  {
    if (e.character != character && e.alternate != character)
      continue;
    for (const auto& [number, name] : CHARACTER_NAMES)
    {
      if (number == e.number)
        return std::string(name);
    }
  }
  return {};
}

std::string FighterName(int character)
{
  std::string name = CharacterName(character);
  if (name.empty())
    return name;
  const int icon = IconNumber(character);
  for (const auto& [number, shown] : SHOWN_NAMES)
  {
    if (number == icon)
      return std::string(shown);
  }
  return name;
}

int CostumeCount(int icon)
{
  for (const auto& [number, costumes] : OTHER_COSTUMES)
  {
    if (number == icon)
      return costumes;
  }
  return COSTUMES;
}

int BodyCharacter(const std::vector<u8>& body, int port)
{
  if (port < 0 || port > 3)
    return -1;
  const std::size_t at = BODY_SETTINGS + SETTINGS_PLAYERS +
                         static_cast<std::size_t>(port) * PLAYER_SIZE + PLAYER_CHARACTER;
  return at < body.size() ? body[at] : -1;
}

int StageFrame(int stage)
{
  if (stage == CUSTOM_STAGE)
    return CUSTOM_STAGE_FRAME;
  std::size_t mu = STAGES.size();
  const auto over = std::ranges::find_if(STAGE_OVERRIDES, [stage](const auto& o) {
    return o[0] == stage;
  });
  if (over != STAGE_OVERRIDES.end())
  {
    mu = (*over)[1];
  }
  else
  {
    const auto it = std::ranges::find_if(STAGES, [stage](const StageEntry& e) {
      return e.stage == stage;
    });
    mu = static_cast<std::size_t>(it - STAGES.begin());
  }
  return mu < STAGES.size() ? STAGES[mu].frame : 0;
}
}
