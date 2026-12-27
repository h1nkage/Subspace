// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayArt.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"
#include "VideoCommon/TextureDecoder.h"

namespace Orca::UX::ReplayArt
{
namespace
{
constexpr std::string_view STAGE_FILE = "menu/collection/Replay_en.brres";
// The stage select screen's pictures of the stages: 176x176, where the replay list's are 112x88.
// A picture's number is the replay list's number of the same stage. Read and used only with
// STAGE_ART_PREVIEWS (ReplayArt.h).
constexpr std::string_view PREVIEW_FILE = "menu/selmap_common/Selmap_common_en.brres";
constexpr std::string_view PREVIEW_PREFIX = "MenSelmapPrevbase.";
// A number the stage select screen has no picture for holds an empty one of this size.
constexpr int PREVIEW_EMPTY_SIDE = 4;
// From this number on the file's pictures are not stages (.100 is the main menu's).
constexpr int PREVIEW_NOT_A_STAGE = 100;
constexpr std::string_view STOCK_FILE = "menu/common/StockFaceTex_en.brres";
constexpr std::string_view INFO_FILE = "info2/info_en.pac";
constexpr std::string_view PORT_STOCK_FIRST = "InfStcCol.0";
constexpr std::string_view FACE_PREFIX = "MenReplayChr.";
constexpr std::string_view NO_FACE = "MenReplayChr.000";
constexpr std::string_view MENU_FILE = "menu/main/MenuMain_en.pac";
constexpr std::string_view MENU_CIRCLE = "MenMainSg11";
constexpr std::string_view AVATAR_FILE = "menu/wifi/wifi_friend_list_en.brres";
constexpr std::string_view AVATAR_PREFIX = "MenWifiListIcn.";
constexpr int PORT_STOCKS = 5;
constexpr u8 LZ10_MARK = 0x10;
constexpr std::size_t MOST_UNPACKED = 16 * 1024 * 1024;
constexpr std::size_t ARC_HEADER = 0x40;
constexpr std::size_t ARC_ENTRY = 0x20;
constexpr std::size_t ARC_COUNT = 0x06;
constexpr std::size_t ARC_ENTRY_SIZE = 0x04;
constexpr int MOST_ARC_FILES = 256;
constexpr std::string_view TEXTURES = "Textures(NW4R)";
constexpr std::string_view PALETTES = "Palettes(NW4R)";
constexpr u32 ROOT_OFFSET = 0x0C;
constexpr u32 ROOT_GROUP = 0x08;
constexpr u32 GROUP_ENTRY = 0x10;
constexpr u32 ENTRY_NAME = 0x08;
constexpr u32 ENTRY_DATA = 0x0C;
constexpr u32 TEX_DATA = 0x10;
constexpr u32 TEX_WIDTH = 0x1C;
constexpr u32 TEX_HEIGHT = 0x1E;
constexpr u32 TEX_FORMAT = 0x20;
constexpr u32 PLT_DATA = 0x10;
constexpr u32 PLT_FORMAT = 0x18;
constexpr u32 PLT_COUNT = 0x1C;
constexpr int MAX_SIDE = 1024;

std::mutex s_mutex;
bool s_loaded = false;
std::vector<u8> s_stages;
std::vector<u8> s_previews;
std::vector<u8> s_stocks;
std::vector<u8> s_port_stocks;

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

std::vector<u8> ReadDiscFile(const DiscIO::Volume& volume, const DiscIO::Partition& partition,
                             const DiscIO::FileSystem& fs, std::string_view path)
{
  const std::unique_ptr<DiscIO::FileInfo> info = fs.FindFileInfo(path);
  if (!info || info->IsDirectory())
    return {};
  std::vector<u8> data(info->GetSize());
  if (DiscIO::ReadFile(volume, partition, info.get(), data.data(), data.size()) != data.size())
    return {};
  return data;
}

std::optional<std::size_t> Find(const std::vector<u8>& b, std::size_t group, std::string_view name)
{
  const u32 count = Get32(b, group + 4);
  if (group + 8 + GROUP_ENTRY * (std::size_t{count} + 1) > b.size())
    return std::nullopt;
  for (u32 i = 1; i <= count; ++i)
  {
    const std::size_t entry = group + 8 + GROUP_ENTRY * i;
    const s32 name_at = static_cast<s32>(Get32(b, entry + ENTRY_NAME));
    const s32 data_at = static_cast<s32>(Get32(b, entry + ENTRY_DATA));
    if (name_at <= 0 || data_at <= 0)
      continue;
    const std::size_t n = group + static_cast<std::size_t>(name_at);
    if (n >= b.size())
      continue;
    const char* text = reinterpret_cast<const char*>(b.data() + n);
    if (std::string_view(text, strnlen(text, b.size() - n)) == name)
      return group + static_cast<std::size_t>(data_at);
  }
  return std::nullopt;
}

std::optional<std::size_t> Entry(const std::vector<u8>& b, std::string_view folder,
                                 std::string_view name)
{
  const std::size_t root = Get16(b, ROOT_OFFSET);
  const std::optional<std::size_t> group = Find(b, root + ROOT_GROUP, folder);
  return group ? Find(b, *group, name) : std::nullopt;
}

// How many textures have a name starting like this; only for the log.
int CountTextures(const std::vector<u8>& b, std::string_view prefix)
{
  const std::size_t root = Get16(b, ROOT_OFFSET);
  const std::optional<std::size_t> group = Find(b, root + ROOT_GROUP, TEXTURES);
  if (!group)
    return 0;
  const u32 count = Get32(b, *group + 4);
  if (*group + 8 + GROUP_ENTRY * (std::size_t{count} + 1) > b.size())
    return 0;
  int found = 0;
  for (u32 i = 1; i <= count; ++i)
  {
    const s32 name_at = static_cast<s32>(Get32(b, *group + 8 + GROUP_ENTRY * i + ENTRY_NAME));
    if (name_at <= 0)
      continue;
    const std::size_t n = *group + static_cast<std::size_t>(name_at);
    if (n >= b.size())
      continue;
    const char* text = reinterpret_cast<const char*>(b.data() + n);
    if (std::string_view(text, strnlen(text, b.size() - n)).starts_with(prefix))
      ++found;
  }
  return found;
}

std::optional<Image> Decode(const std::vector<u8>& b, std::string_view name)
{
  const std::optional<std::size_t> tex = Entry(b, TEXTURES, name);
  if (!tex)
    return std::nullopt;
  const int width = Get16(b, *tex + TEX_WIDTH);
  const int height = Get16(b, *tex + TEX_HEIGHT);
  const auto format = static_cast<TextureFormat>(Get32(b, *tex + TEX_FORMAT));
  if (width <= 0 || height <= 0 || width > MAX_SIDE || height > MAX_SIDE)
    return std::nullopt;
  if (format != TextureFormat::CMPR && format != TextureFormat::C4 &&
      format != TextureFormat::C8 && format != TextureFormat::I4 &&
      format != TextureFormat::IA4 && format != TextureFormat::IA8 &&
      format != TextureFormat::RGB5A3 && format != TextureFormat::RGBA8 &&
      format != TextureFormat::RGB565 && format != TextureFormat::I8)
  {
    return std::nullopt;
  }
  const std::size_t data = *tex + Get32(b, *tex + TEX_DATA);
  const int block_w = TexDecoder_GetBlockWidthInTexels(format);
  const int block_h = TexDecoder_GetBlockHeightInTexels(format);
  const int full_w = (width + block_w - 1) / block_w * block_w;
  const int full_h = (height + block_h - 1) / block_h * block_h;
  const std::size_t bytes = TexDecoder_GetTextureSizeInBytes(full_w, full_h, format);
  if (data + bytes > b.size())
    return std::nullopt;
  std::vector<u8> palette;
  TLUTFormat tlut_format = TLUTFormat::RGB5A3;
  if (format == TextureFormat::C4 || format == TextureFormat::C8)
  {
    const std::optional<std::size_t> plt = Entry(b, PALETTES, name);
    if (!plt)
      return std::nullopt;
    const std::size_t at = *plt + Get32(b, *plt + PLT_DATA);
    const std::size_t count = Get16(b, *plt + PLT_COUNT);
    const u32 pf = Get32(b, *plt + PLT_FORMAT);
    if (pf > 2 || at + count * 2 > b.size())
      return std::nullopt;
    tlut_format = static_cast<TLUTFormat>(pf);
    palette.assign(b.begin() + at, b.begin() + at + count * 2);
    palette.resize(512, 0);
  }
  std::vector<u8> full(std::size_t(full_w) * full_h * 4);
  TexDecoder_Decode(full.data(), b.data() + data, full_w, full_h, format,
                    palette.empty() ? nullptr : palette.data(), tlut_format);
  Image image;
  image.width = width;
  image.height = height;
  image.rgba.resize(std::size_t(width) * height * 4);
  for (int y = 0; y < height; ++y)
  {
    std::memcpy(image.rgba.data() + std::size_t(y) * width * 4,
                full.data() + std::size_t(y) * full_w * 4, std::size_t(width) * 4);
  }
  return image;
}
}

std::vector<u8> Lz10Unpacked(const std::vector<u8>& packed)
{
  if (packed.size() < 4 || packed[0] != LZ10_MARK)
    return {};
  const std::size_t size = packed[1] | std::size_t{packed[2]} << 8 | std::size_t{packed[3]} << 16;
  if (size == 0 || size > MOST_UNPACKED)
    return {};
  std::vector<u8> out;
  out.reserve(size);
  std::size_t at = 4;
  while (out.size() < size)
  {
    if (at >= packed.size())
      return {};
    const u8 flags = packed[at++];
    for (int bit = 0; bit < 8 && out.size() < size; ++bit)
    {
      if ((flags & (0x80 >> bit)) == 0)
      {
        if (at >= packed.size())
          return {};
        out.push_back(packed[at++]);
        continue;
      }
      if (at + 2 > packed.size())
        return {};
      const u32 pair = u32{packed[at]} << 8 | packed[at + 1];
      at += 2;
      const std::size_t count = (pair >> 12) + 3;
      const std::size_t back = (pair & 0xFFF) + 1;
      if (back > out.size())
        return {};
      for (std::size_t n = 0; n < count && out.size() < size; ++n)
        out.push_back(out[out.size() - back]);
    }
  }
  return out;
}

// The file in an archive that holds this texture.
static std::vector<u8> FileWithTexture(const std::vector<u8>& arc, std::string_view texture)
{
  if (arc.size() < ARC_HEADER)
    return {};
  const int count = std::min<int>(Get16(arc, ARC_COUNT), MOST_ARC_FILES);
  std::size_t at = ARC_HEADER;
  for (int i = 0; i < count && at + ARC_ENTRY <= arc.size(); ++i)
  {
    const std::size_t size = Get32(arc, at + ARC_ENTRY_SIZE);
    const std::size_t data = at + ARC_ENTRY;
    if (size > arc.size() - data)
      return {};
    std::vector<u8> file(arc.begin() + data, arc.begin() + data + size);
    if (Entry(file, TEXTURES, texture))
      return file;
    at = (data + size + ARC_ENTRY - 1) / ARC_ENTRY * ARC_ENTRY;
  }
  return {};
}

std::vector<u8> PortStockFile(const std::vector<u8>& packed)
{
  return FileWithTexture(Lz10Unpacked(packed), PORT_STOCK_FIRST);
}

bool Load(const std::string& disc_path)
{
  std::lock_guard lock(s_mutex);
  if (s_loaded)
    return !s_stages.empty() || !s_stocks.empty();
  s_loaded = true;
  const std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(disc_path);
  if (!volume)
  {
    NOTICE_LOG_FMT(COMMON, "Replays: no portraits: the disc can't be opened: {}", disc_path);
    return false;
  }
  const DiscIO::Partition partition = volume->GetGamePartition();
  const DiscIO::FileSystem* fs = volume->GetFileSystem(partition);
  if (!fs)
  {
    NOTICE_LOG_FMT(COMMON, "Replays: no portraits: the disc's files can't be listed: {}",
                   disc_path);
    return false;
  }
  s_stages = ReadDiscFile(*volume, partition, *fs, STAGE_FILE);
  s_stocks = ReadDiscFile(*volume, partition, *fs, STOCK_FILE);
  s_port_stocks = PortStockFile(ReadDiscFile(*volume, partition, *fs, INFO_FILE));
  if (s_stages.empty())
  {
    NOTICE_LOG_FMT(COMMON, "Replays: no portraits: {} is not on the disc {}", STAGE_FILE,
                   disc_path);
  }
  else
  {
    NOTICE_LOG_FMT(COMMON, "Replays: {} portraits loaded from {} on the disc {}",
                   CountTextures(s_stages, FACE_PREFIX), STAGE_FILE, disc_path);
  }
  // The stages' larger pictures, when the build is switched to them. Without them Stage() gives
  // the replay list's: what Load() answers does not depend on them.
  s_previews.clear();
  if (STAGE_ART_PREVIEWS)
  {
    s_previews = ReadDiscFile(*volume, partition, *fs, PREVIEW_FILE);
    NOTICE_LOG_FMT(COMMON, "Replays: {} stage previews found in {} on the disc ({} bytes)",
                   CountTextures(s_previews, PREVIEW_PREFIX), PREVIEW_FILE, s_previews.size());
  }
  return !s_stages.empty() || !s_stocks.empty();
}

std::optional<Image> Stage(int frame)
{
  std::lock_guard lock(s_mutex);
  if (frame <= 0)
    return std::nullopt;
  // With the switch: the stage select screen's picture of it; the replay list's smaller one where
  // that file or that number is missing (the custom stage, the special modes).
  if (STAGE_ART_PREVIEWS && frame < PREVIEW_NOT_A_STAGE)
  {
    if (auto image = Decode(s_previews, fmt::format("{}{:02}", PREVIEW_PREFIX, frame));
        image && image->width > PREVIEW_EMPTY_SIDE && image->height > PREVIEW_EMPTY_SIDE)
    {
      return image;
    }
  }
  return Decode(s_stages, fmt::format("MenCollReplaySt.{:02}", frame));
}

int StockPictureNumber(int number, int colour)
{
  if (colour < 0 || colour >= ReplayInfo::CostumeCount(number))
    colour = 0;
  return number * 10 + 1 + colour;
}

std::optional<Image> Stock(int number, int colour)
{
  std::lock_guard lock(s_mutex);
  if (number < 0)
    return std::nullopt;
  if (auto image = Decode(s_stocks, fmt::format("InfStc.{:03}", StockPictureNumber(number, colour))))
    return image;
  return Decode(s_stocks, fmt::format("InfStc.{:03}", number * 10 + 1));
}

std::optional<Image> Face(int number)
{
  std::lock_guard lock(s_mutex);
  if (number >= 0)
  {
    if (auto image = Decode(s_stages, fmt::format("{}{:03}", FACE_PREFIX, number * 10 + 1)))
      return image;
  }
  return Decode(s_stages, NO_FACE);
}

std::optional<Image> PortStock(int index)
{
  std::lock_guard lock(s_mutex);
  if (index < 0 || index >= PORT_STOCKS)
    return std::nullopt;
  return Decode(s_port_stocks, fmt::format("InfStcCol.{}", index));
}

HomeImages Home(const std::string& disc_path)
{
  const std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(disc_path);
  if (!volume)
    return {};
  const DiscIO::Partition partition = volume->GetGamePartition();
  const DiscIO::FileSystem* fs = volume->GetFileSystem(partition);
  if (!fs)
    return {};
  return {Decode(FileWithTexture(ReadDiscFile(*volume, partition, *fs, MENU_FILE), MENU_CIRCLE),
                 MENU_CIRCLE),
          std::nullopt};  // the background is the app's own picture now, not read from the disc
}

std::vector<std::optional<Image>> Avatars(const std::string& disc_path,
                                          const std::vector<int>& numbers)
{
  const std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(disc_path);
  if (!volume)
    return {};
  const DiscIO::Partition partition = volume->GetGamePartition();
  const DiscIO::FileSystem* fs = volume->GetFileSystem(partition);
  if (!fs)
    return {};
  // A plain BRRES: no archive around it and not packed.
  const std::vector<u8> file = ReadDiscFile(*volume, partition, *fs, AVATAR_FILE);
  if (file.empty())
    return {};
  std::vector<std::optional<Image>> images;
  images.reserve(numbers.size());
  for (const int number : numbers)
    images.push_back(Decode(file, fmt::format("{}{:03}", AVATAR_PREFIX, number)));
  return images;
}
}
