// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <fstream>
#include <map>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/StringUtil.h"

namespace Orca::UX::ReplayVideoInfo
{
namespace
{
constexpr std::size_t MOST_TEXT = 4096;
constexpr std::size_t MOST_NAME = 64;
constexpr std::size_t MOST_MODE = 24;
constexpr u64 MOST_MOOV = 4 * 1024 * 1024;
constexpr int MOST_BOXES = 64;
constexpr int MOST_FRAMES = 60 * 60 * 60 * 4;
constexpr int MOST_SIDE = 16384;
constexpr int MOST_GAME_SECONDS = 601;
constexpr int MOST_STAT = 9999;
constexpr std::string_view SAFE = " _-.";

bool Plain(char c)
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
         SAFE.find(c) != std::string_view::npos;
}

std::string Escaped(std::string_view text)
{
  constexpr std::string_view DIGITS = "0123456789ABCDEF";
  std::string out;
  for (const char c : text.substr(0, MOST_NAME))
  {
    if (Plain(c))
    {
      out += c;
      continue;
    }
    const u8 byte = static_cast<u8>(c);
    out += '%';
    out += DIGITS[byte >> 4];
    out += DIGITS[byte & 15];
  }
  return out;
}

int HexValue(char c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  return -1;
}

std::optional<std::string> Unescaped(std::string_view text, std::size_t most)
{
  std::string out;
  for (std::size_t i = 0; i < text.size(); ++i)
  {
    if (text[i] != '%')
    {
      out += text[i];
      continue;
    }
    if (i + 2 >= text.size())
      return std::nullopt;
    const int high = HexValue(text[i + 1]);
    const int low = HexValue(text[i + 2]);
    if (high < 0 || low < 0 || (high == 0 && low == 0))
      return std::nullopt;
    out += static_cast<char>(high * 16 + low);
    i += 2;
  }
  if (out.size() > most)
    return std::nullopt;
  return out;
}

template <typename T>
std::optional<T> Number(std::string_view text)
{
  T value{};
  const auto end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc{} || stop != end || text.empty())
    return std::nullopt;
  return value;
}

std::vector<std::string_view> Split(std::string_view text, char mark)
{
  std::vector<std::string_view> parts;
  while (true)
  {
    const std::size_t at = text.find(mark);
    parts.push_back(text.substr(0, at));
    if (at == std::string_view::npos)
      return parts;
    text.remove_prefix(at + 1);
  }
}

bool InRange(int value, int low, int high)
{
  return value >= low && value <= high;
}

bool ParsePlayer(std::string_view text, ReplayInfo::Player* player)
{
  const std::vector<std::string_view> fields = Split(text, ',');
  if (fields.size() != 5)
    return false;
  const std::optional<int> character = Number<int>(fields[0]);
  const std::optional<int> colour = Number<int>(fields[1]);
  const std::optional<int> team = Number<int>(fields[2]);
  const std::optional<int> cpu = Number<int>(fields[3]);
  const std::optional<std::string> name = Unescaped(fields[4], MOST_NAME);
  if (!character || !colour || !team || !cpu || !name || !InRange(*character, -1, 255) ||
      !InRange(*colour, 0, 255) || !InRange(*team, 0, 255) || !InRange(*cpu, 0, 1))
  {
    return false;
  }
  player->present = true;
  player->character = *character;
  player->colour = *colour;
  player->team = *team;
  player->cpu = *cpu == 1;
  player->name = *name;
  return true;
}

bool ParseResult(std::string_view text, ReplayInfo::Info* match)
{
  const std::vector<std::string_view> fields = Split(text, ',');
  if (fields.size() != 7)
    return false;
  const std::optional<int> kind = Number<int>(fields[0]);
  const std::optional<unsigned> winners = Number<unsigned>(fields[1]);
  const std::optional<int> seconds = Number<int>(fields[2]);
  if (!kind || !winners || !seconds || !InRange(*kind, 0, 2) || *winners > 15 ||
      !InRange(*seconds, -1, MOST_GAME_SECONDS))
  {
    return false;
  }
  ReplayInfo::Result result;
  result.kind = static_cast<ReplayInfo::Result::Kind>(*kind);
  result.winners = *winners;
  result.game_seconds = *seconds;
  for (std::size_t port = 0; port < result.stocks.size(); ++port)
  {
    const std::optional<int> stocks = Number<int>(fields[3 + port]);
    if (!stocks || !InRange(*stocks, -1, 127))
      return false;
    result.stocks[port] = *stocks;
  }
  match->result = result;
  return true;
}

// Four percents, then four counts of edge grabs. Anything odd leaves them not known.
Orca::Engine::PlayerStats ParseStats(std::string_view text)
{
  Orca::Engine::PlayerStats stats;
  const std::vector<std::string_view> fields = Split(text, ',');
  if (fields.size() != stats.percent.size() + stats.edge_grabs.size())
    return {};
  for (std::size_t i = 0; i < fields.size(); ++i)
  {
    const std::optional<int> value = Number<int>(fields[i]);
    if (!value || !InRange(*value, -1, MOST_STAT))
      return {};
    (i < 4 ? stats.percent[i] : stats.edge_grabs[i - 4]) = *value;
  }
  return stats;
}

u32 Big32(std::span<const u8> bytes, std::size_t at)
{
  return (static_cast<u32>(bytes[at]) << 24) | (static_cast<u32>(bytes[at + 1]) << 16) |
         (static_cast<u32>(bytes[at + 2]) << 8) | static_cast<u32>(bytes[at + 3]);
}

struct Box
{
  u32 type = 0;
  std::span<const u8> body;
};

constexpr u32 Type(const char (&name)[5])
{
  return (static_cast<u32>(static_cast<u8>(name[0])) << 24) |
         (static_cast<u32>(static_cast<u8>(name[1])) << 16) |
         (static_cast<u32>(static_cast<u8>(name[2])) << 8) |
         static_cast<u32>(static_cast<u8>(name[3]));
}

constexpr u32 COMMENT_TYPE = 0xA9636D74;

std::vector<Box> Children(std::span<const u8> bytes)
{
  std::vector<Box> boxes;
  std::size_t at = 0;
  while (at + 8 <= bytes.size() && static_cast<int>(boxes.size()) < MOST_BOXES)
  {
    const u32 size = Big32(bytes, at);
    if (size < 8 || size > bytes.size() - at)
      break;
    boxes.push_back({Big32(bytes, at + 4), bytes.subspan(at + 8, size - 8)});
    at += size;
  }
  return boxes;
}

std::optional<std::span<const u8>> Child(std::span<const u8> bytes, u32 type)
{
  for (const Box& box : Children(bytes))
  {
    if (box.type == type)
      return box.body;
  }
  return std::nullopt;
}

std::optional<std::string> DataText(std::span<const u8> item)
{
  const std::optional<std::span<const u8>> data = Child(item, Type("data"));
  if (!data || data->size() < 8 || data->size() - 8 > MOST_TEXT)
    return std::nullopt;
  return std::string(reinterpret_cast<const char*>(data->data()) + 8, data->size() - 8);
}

std::optional<std::string> TagInMeta(std::span<const u8> meta)
{
  const std::optional<std::span<const u8>> list = Child(meta, Type("ilst"));
  if (!list)
    return std::nullopt;
  u32 wanted = 0;
  if (const std::optional<std::span<const u8>> keys = Child(meta, Type("keys"));
      keys && keys->size() >= 8)
  {
    const u32 count = std::min<u32>(Big32(*keys, 4), MOST_BOXES);
    std::size_t at = 8;
    const std::string_view key = TAG_KEY;
    for (u32 index = 1; index <= count && at + 8 <= keys->size(); ++index)
    {
      const u32 size = Big32(*keys, at);
      if (size < 8 || size > keys->size() - at)
        break;
      const std::string_view name(reinterpret_cast<const char*>(keys->data()) + at + 8, size - 8);
      if (name == key)
        wanted = index;
      at += size;
    }
  }
  std::optional<std::string> comment;
  for (const Box& item : Children(*list))
  {
    if (wanted != 0 && item.type == wanted)
      return DataText(item.body);
    if (item.type == COMMENT_TYPE)
      comment = DataText(item.body);
  }
  if (comment && comment->starts_with("v=") && comment->find(";kind=") != std::string::npos)
    return comment;
  return std::nullopt;
}

std::optional<std::string> TagInMoov(std::span<const u8> moov)
{
  std::vector<std::span<const u8>> places{moov};
  if (const std::optional<std::span<const u8>> user = Child(moov, Type("udta")))
    places.push_back(*user);
  for (const std::span<const u8> place : places)
  {
    const std::optional<std::span<const u8>> meta = Child(place, Type("meta"));
    if (!meta)
      continue;
    if (meta->size() > 4)
    {
      if (std::optional<std::string> text = TagInMeta(meta->subspan(4)))
        return text;
    }
    if (std::optional<std::string> text = TagInMeta(*meta))
      return text;
  }
  return std::nullopt;
}
}

std::string Build(const VideoInfo& video)
{
  const ReplayInfo::Info& match = video.match;
  std::string text = "v=" + std::to_string(VERSION);
  text += video.render ? ";kind=render" : ";kind=clip";
  text += ";from=" + std::to_string(video.from_frame) + ";to=" + std::to_string(video.to_frame);
  text += ";mode=" + Escaped(std::string_view(video.mode).substr(0, MOST_MODE));
  text += ";time=" + std::to_string(match.os_time);
  text += ";frames=" + std::to_string(match.frames);
  text += ";stage=" + std::to_string(match.stage);
  text += match.teams ? ";teams=1" : ";teams=0";
  for (std::size_t port = 0; port < match.players.size(); ++port)
  {
    const ReplayInfo::Player& player = match.players[port];
    if (!player.present)
      continue;
    text += ";p" + std::to_string(port) + "=" + std::to_string(player.character) + "," +
            std::to_string(player.colour) + "," + std::to_string(player.team) + "," +
            (player.cpu ? "1," : "0,") + Escaped(player.name);
  }
  if (match.result)
  {
    text += ";win=" + std::to_string(static_cast<int>(match.result->kind)) + "," +
            std::to_string(match.result->winners) + "," +
            std::to_string(std::clamp(match.result->game_seconds, -1, MOST_GAME_SECONDS));
    for (const int stocks : match.result->stocks)
      text += "," + std::to_string(std::clamp(stocks, -1, 127));
    if (const Orca::Engine::PlayerStats& stats = match.result->stats;
        stats != Orca::Engine::PlayerStats{})
    {
      std::string values;
      for (const auto& four : {stats.percent, stats.edge_grabs})
      {
        for (const int value : four)
          values += (values.empty() ? "" : ",") + std::to_string(std::clamp(value, -1, MOST_STAT));
      }
      text += ";stats=" + values;
    }
  }
  if (video.width > 0 && video.height > 0)
    text = WithSize(text, video.width, video.height);
  return text;
}

std::string WithSize(std::string_view text, int width, int height)
{
  return std::string(text) + ";w=" + std::to_string(width) + ";h=" + std::to_string(height);
}

std::optional<VideoInfo> Parse(std::string_view text)
{
  if (text.size() > MOST_TEXT)
    return std::nullopt;
  std::map<std::string_view, std::string_view> fields;
  for (const std::string_view part : Split(text, ';'))
  {
    const std::size_t at = part.find('=');
    if (at != std::string_view::npos)
      fields[part.substr(0, at)] = part.substr(at + 1);
  }
  const auto field = [&fields](std::string_view name) {
    const auto found = fields.find(name);
    return found == fields.end() ? std::string_view() : found->second;
  };
  const std::optional<int> version = Number<int>(field("v"));
  if (!version || *version < 1 || *version > VERSION)
    return std::nullopt;
  const std::string_view kind = field("kind");
  if (kind != "clip" && kind != "render")
    return std::nullopt;
  VideoInfo video;
  video.render = kind == "render";
  video.from_frame = Number<int>(field("from")).value_or(0);
  video.to_frame = Number<int>(field("to")).value_or(0);
  video.width = Number<int>(field("w")).value_or(0);
  video.height = Number<int>(field("h")).value_or(0);
  const std::optional<std::string> mode = Unescaped(field("mode"), MOST_MODE);
  const std::optional<u64> time = Number<u64>(field("time"));
  const std::optional<int> frames = Number<int>(field("frames"));
  const std::optional<int> stage = Number<int>(field("stage"));
  if (!mode || !time || !frames || !stage || !InRange(*frames, 0, MOST_FRAMES) ||
      !InRange(*stage, -1, 255) || !InRange(video.from_frame, 0, MOST_FRAMES) ||
      !InRange(video.to_frame, video.from_frame, MOST_FRAMES) ||
      !InRange(video.width, 0, MOST_SIDE) || !InRange(video.height, 0, MOST_SIDE))
  {
    return std::nullopt;
  }
  video.mode = *mode;
  video.match.readable = true;
  video.match.os_time = *time;
  video.match.frames = *frames;
  video.match.stage = *stage;
  video.match.teams = field("teams") == "1";
  constexpr std::array<std::string_view, 4> PLAYER_KEYS{"p0", "p1", "p2", "p3"};
  for (std::size_t port = 0; port < PLAYER_KEYS.size(); ++port)
  {
    const std::string_view player = field(PLAYER_KEYS[port]);
    if (!player.empty() && !ParsePlayer(player, &video.match.players[port]))
      return std::nullopt;
  }
  if (const std::string_view result = field("win");
      !result.empty() && !ParseResult(result, &video.match))
  {
    return std::nullopt;
  }
  if (video.match.result)
    video.match.result->stats = ParseStats(field("stats"));
  return video;
}

std::optional<std::string> ReadTag(const std::string& path)
{
  std::ifstream file(StringToPath(path), std::ios::binary);
  if (!file)
    return std::nullopt;
  u64 at = 0;
  for (int count = 0; count < MOST_BOXES; ++count)
  {
    std::array<u8, 16> head{};
    file.seekg(static_cast<std::streamoff>(at));
    if (!file.read(reinterpret_cast<char*>(head.data()), 8))
      return std::nullopt;
    u64 size = Big32(head, 0);
    u64 head_size = 8;
    if (size == 1)
    {
      if (!file.read(reinterpret_cast<char*>(head.data()) + 8, 8))
        return std::nullopt;
      size = (static_cast<u64>(Big32(head, 8)) << 32) | Big32(head, 12);
      head_size = 16;
    }
    const bool to_end = size == 0;
    if (!to_end && size < head_size)
      return std::nullopt;
    if (Big32(head, 4) == Type("moov"))
    {
      if (to_end || size - head_size > MOST_MOOV)
        return std::nullopt;
      std::vector<u8> moov(static_cast<std::size_t>(size - head_size));
      if (!file.read(reinterpret_cast<char*>(moov.data()),
                     static_cast<std::streamsize>(moov.size())))
      {
        return std::nullopt;
      }
      return TagInMoov(moov);
    }
    if (to_end)
      return std::nullopt;
    at += size;
  }
  return std::nullopt;
}
}
