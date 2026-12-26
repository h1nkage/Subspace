// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Pf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <xxhash.h>

#include "Common/Align.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Image.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Orca/UX/Kit.h"
#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"
#include "VideoCommon/TextureDecoder.h"
#include "VideoCommon/TextureInfo.h"

namespace Orca::Pf
{
namespace
{
constexpr int VERSION = 1;
constexpr u64 MAX_FILE_BYTES = u64{64} << 20;
constexpr int MAX_DEPTH = 6;
constexpr std::string_view MANIFEST = "pf.txt";

std::mutex s_launcher_disc_lock;
std::string s_launcher_disc;

using Bytes = std::vector<u8>;

u16 Be16(const Bytes& b, std::size_t o)
{
  return o + 2 <= b.size() ? static_cast<u16>(b[o] << 8 | b[o + 1]) : 0;
}

u32 Be32(const Bytes& b, std::size_t o)
{
  return o + 4 <= b.size() ?
             static_cast<u32>(b[o]) << 24 | static_cast<u32>(b[o + 1]) << 16 |
                 static_cast<u32>(b[o + 2]) << 8 | b[o + 3] :
             0;
}

std::string Lower(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

std::optional<Bytes> Lz77(const Bytes& b)
{
  if (b.size() < 4 || (b[0] != 0x10 && b[0] != 0x11))
    return std::nullopt;
  const bool extended = b[0] == 0x11;
  const std::size_t size = b[1] | b[2] << 8 | b[3] << 16;
  if (size == 0 || size > MAX_FILE_BYTES)
    return std::nullopt;
  Bytes out;
  out.reserve(size);
  std::size_t o = 4;
  while (out.size() < size)
  {
    if (o >= b.size())
      return std::nullopt;
    const u8 flags = b[o++];
    for (int i = 0; i < 8 && out.size() < size; ++i)
    {
      if (!(flags & (0x80 >> i)))
      {
        if (o >= b.size())
          return std::nullopt;
        out.push_back(b[o++]);
        continue;
      }
      std::size_t count = 0;
      std::size_t distance = 0;
      if (o + 2 > b.size())
        return std::nullopt;
      if (!extended)
      {
        count = (b[o] >> 4) + 3;
        distance = ((b[o] & 0xF) << 8 | b[o + 1]) + 1;
        o += 2;
      }
      else
      {
        const int high = b[o] >> 4;
        if (high == 0)
        {
          if (o + 3 > b.size())
            return std::nullopt;
          count = ((b[o] & 0xF) << 4 | b[o + 1] >> 4) + 0x11;
          distance = ((b[o + 1] & 0xF) << 8 | b[o + 2]) + 1;
          o += 3;
        }
        else if (high == 1)
        {
          if (o + 4 > b.size())
            return std::nullopt;
          count = ((b[o] & 0xF) << 12 | b[o + 1] << 4 | b[o + 2] >> 4) + 0x111;
          distance = ((b[o + 2] & 0xF) << 8 | b[o + 3]) + 1;
          o += 4;
        }
        else
        {
          count = high + 1;
          distance = ((b[o] & 0xF) << 8 | b[o + 1]) + 1;
          o += 2;
        }
      }
      if (distance > out.size())
        return std::nullopt;
      for (std::size_t n = 0; n < count && out.size() < size; ++n)
        out.push_back(out[out.size() - distance]);
    }
  }
  return out;
}

struct Entry
{
  Bytes tex;
  Bytes plt;
};
using Entries = std::map<std::string, Entry>;

std::vector<std::pair<std::string, std::size_t>> Group(const Bytes& b, std::size_t group)
{
  std::vector<std::pair<std::string, std::size_t>> out;
  const u32 count = Be32(b, group + 4);
  for (u32 i = 1; i <= count && group + 8 + std::size_t{i} * 16 + 16 <= b.size(); ++i)
  {
    const std::size_t entry = group + 8 + std::size_t{i} * 16;
    const s64 name_at = static_cast<s64>(group) + static_cast<s32>(Be32(b, entry + 8));
    const s64 data_at = static_cast<s64>(group) + static_cast<s32>(Be32(b, entry + 12));
    if (name_at < 4 || static_cast<u64>(name_at) > b.size() || data_at <= 0 ||
        static_cast<u64>(data_at) >= b.size())
    {
      continue;
    }
    const u32 length = Be32(b, static_cast<std::size_t>(name_at) - 4);
    if (static_cast<u64>(name_at) + length > b.size())
      continue;
    out.emplace_back(std::string(reinterpret_cast<const char*>(b.data() + name_at), length),
                     static_cast<std::size_t>(data_at));
  }
  return out;
}

Bytes Section(const Bytes& b, std::size_t at)
{
  const u32 size = Be32(b, at + 4);
  if (size < 0x40 || at + size > b.size())
    return {};
  return Bytes(b.begin() + at, b.begin() + at + size);
}

void Brres(const Bytes& b, const std::string& prefix, Entries* out)
{
  const std::size_t root = std::size_t{Be16(b, 0x0C)} + 8;
  std::map<std::string, Bytes> palettes;
  std::vector<std::pair<std::string, Bytes>> textures;
  for (const auto& [name, at] : Group(b, root))
  {
    if (name == "Textures(NW4R)")
    {
      for (const auto& [tex_name, tex_at] : Group(b, at))
      {
        if (Be32(b, tex_at) == 0x54455830)
          textures.emplace_back(tex_name, Section(b, tex_at));
      }
    }
    else if (name == "Palettes(NW4R)")
    {
      for (const auto& [plt_name, plt_at] : Group(b, at))
      {
        if (Be32(b, plt_at) == 0x504C5430)
          palettes[plt_name] = Section(b, plt_at);
      }
    }
  }
  for (auto& [name, tex] : textures)
  {
    if (tex.empty())
      continue;
    Entry& e = (*out)[prefix + name];
    e.tex = std::move(tex);
    if (const auto it = palettes.find(name); it != palettes.end())
      e.plt = it->second;
  }
}

void Walk(Bytes b, const std::string& prefix, Entries* out, int depth)
{
  if (depth > MAX_DEPTH)
    return;
  if (!b.empty() && (b[0] == 0x10 || b[0] == 0x11))
  {
    std::optional<Bytes> plain = Lz77(b);
    if (!plain)
      return;
    b = std::move(*plain);
  }
  if (b.size() >= 0x10 && std::memcmp(b.data(), "bres", 4) == 0)
  {
    Brres(b, prefix, out);
    return;
  }
  if (b.size() < 0x40 || std::memcmp(b.data(), "ARC\0", 4) != 0)
    return;
  const u16 count = Be16(b, 6);
  std::size_t at = 0x40;
  for (u16 i = 0; i < count && at + 0x20 <= b.size(); ++i)
  {
    const u32 size = Be32(b, at + 4);
    if (at + 0x20 + size > b.size())
      return;
    Walk(Bytes(b.begin() + at + 0x20, b.begin() + at + 0x20 + size),
         fmt::format("{}{}/", prefix, i), out, depth + 1);
    at += 0x20 + Common::AlignUp(std::size_t{size}, std::size_t{0x20});
  }
}

struct Tex
{
  TextureFormat format;
  u32 width;
  u32 height;
  u32 levels;
  std::span<const u8> data;
  Bytes tlut;
  TLUTFormat tlut_format = TLUTFormat::IA8;
};

std::optional<Tex> ReadTex(const Entry& e)
{
  const Bytes& t = e.tex;
  const u32 format = Be32(t, 0x20);
  const u32 data_at = Be32(t, 0x10);
  const bool known = format <= 6 || (format >= 8 && format <= 10) || format == 14;
  if (!known || data_at < 0x20 || data_at >= t.size())
    return std::nullopt;
  Tex x{static_cast<TextureFormat>(format), Be16(t, 0x1C), Be16(t, 0x1E),
        std::max<u32>(Be32(t, 0x24), 1), std::span<const u8>(t).subspan(data_at), {},
        TLUTFormat::IA8};
  if (x.width == 0 || x.height == 0 || x.width > 4096 || x.height > 4096)
    return std::nullopt;
  if (IsColorIndexed(x.format))
  {
    const Bytes& p = e.plt;
    const u32 plt_at = Be32(p, 0x10);
    const u32 plt_format = Be32(p, 0x18);
    const std::size_t count = Be16(p, 0x1C);
    if (p.empty() || plt_format > 2 || plt_at + count * 2 > p.size())
      return std::nullopt;
    x.tlut.assign(p.begin() + plt_at, p.begin() + plt_at + count * 2);
    x.tlut.resize(std::max<std::size_t>(x.tlut.size(), TexDecoder_GetPaletteSize(x.format)), 0);
    x.tlut_format = static_cast<TLUTFormat>(plt_format);
  }
  return x;
}

std::vector<std::string> Ids(const Tex& t)
{
  std::vector<std::string> ids;
  for (const std::optional<u32> mips : {std::optional<u32>{}, std::optional<u32>{t.levels - 1}})
  {
    const TextureInfo info(0, t.data, t.tlut, 0, t.format, t.tlut_format, t.width, t.height,
                           false, {}, {}, mips);
    if (!info.IsDataValid())
      return {};
    ids.push_back(info.CalculateTextureName().GetFullName());
  }
  return ids;
}

bool WritePng(const Tex& t, const std::string& base)
{
  const u32 block_w = TexDecoder_GetBlockWidthInTexels(t.format);
  const u32 block_h = TexDecoder_GetBlockHeightInTexels(t.format);
  std::size_t at = 0;
  for (u32 level = 0; level < t.levels; ++level)
  {
    const u32 w = std::max(t.width >> level, 1u);
    const u32 h = std::max(t.height >> level, 1u);
    const u32 ew = Common::AlignUp(w, block_w);
    const u32 eh = Common::AlignUp(h, block_h);
    const std::size_t bytes =
        static_cast<std::size_t>(TexDecoder_GetTextureSizeInBytes(ew, eh, t.format));
    if (at + bytes > t.data.size())
      return level > 0;
    Bytes rgba(std::size_t{ew} * eh * 4);
    TexDecoder_Decode(rgba.data(), t.data.data() + at, ew, eh, t.format,
                      t.tlut.empty() ? nullptr : t.tlut.data(), t.tlut_format);
    const std::string path = level == 0 ? base + ".png" : fmt::format("{}_mip{}.png", base, level);
    if (!Common::SavePNG(path, rgba.data(), Common::ImageByteFormat::RGBA, w, h, ew * 4))
      return false;
    at += bytes;
    if (w == 1 && h == 1)
      break;
  }
  return true;
}

std::optional<Bytes> ReadLocal(const std::string& path)
{
  File::IOFile f(path, "rb");
  const u64 size = f.GetSize();
  if (!f || size < 4 || size > MAX_FILE_BYTES)
    return std::nullopt;
  Bytes b(size);
  if (!f.ReadBytes(b.data(), b.size()))
    return std::nullopt;
  return b;
}

void Collect(const File::FSTEntry& dir, std::vector<std::string>* out)
{
  for (const File::FSTEntry& child : dir.children)
  {
    if (child.isDirectory)
    {
      Collect(child, out);
      continue;
    }
    const std::string name = Lower(child.virtualName);
    if (name.ends_with(".pac") || name.ends_with(".pcs"))
      out->push_back(child.physicalName);
  }
}

void IndexDisc(const DiscIO::FileInfo& dir, const std::string& path,
               std::map<std::string, std::string>* index)
{
  for (const DiscIO::FileInfo& child : dir)
  {
    const std::string child_path = path + child.GetName();
    if (child.IsDirectory())
    {
      IndexDisc(child, child_path + "/", index);
      continue;
    }
    const std::string key = Lower(child.GetName());
    const auto [it, inserted] = index->try_emplace(key, child_path);
    if (!inserted && Lower(child_path).find("/melee/") != std::string::npos)
      it->second = child_path;
  }
}

std::string Hex(u64 v)
{
  return fmt::format("{:016x}", v);
}

std::optional<std::vector<Texture>> ReadManifest(const std::string& dir)
{
  std::string text;
  if (!File::ReadFileToString(dir + std::string(MANIFEST), text))
    return std::nullopt;
  std::vector<Texture> out;
  for (const std::string& line : SplitString(text, '\n'))
  {
    std::vector<std::string> parts = SplitString(line, '\t');
    if (parts.size() < 2)
      continue;
    Texture t;
    t.path = dir + parts[0];
    t.ids.assign(parts.begin() + 1, parts.end());
    out.push_back(std::move(t));
  }
  return out;
}

std::vector<Texture> Convert(const Bytes& original, const Bytes& pf, const std::string& dir,
                             const std::string& label)
{
  Entries before;
  Entries after;
  Walk(original, "", &before, 0);
  Walk(pf, "", &after, 0);
  std::map<std::string, int> name_counts;
  std::map<std::string, std::string> by_name;
  for (const auto& [key, e] : after)
  {
    const std::string name = key.substr(key.rfind('/') + 1);
    ++name_counts[name];
    by_name[name] = key;
  }
  std::vector<Texture> out;
  std::string manifest;
  std::set<std::string> seen;
  int index = 0;
  for (const auto& [key, old_entry] : before)
  {
    auto it = after.find(key);
    if (it == after.end())
    {
      const std::string name = key.substr(key.rfind('/') + 1);
      if (name_counts[name] != 1)
        continue;
      it = after.find(by_name[name]);
    }
    const Entry& new_entry = it->second;
    if (new_entry.tex == old_entry.tex && new_entry.plt == old_entry.plt)
      continue;
    const std::optional<Tex> old_tex = ReadTex(old_entry);
    const std::optional<Tex> new_tex = ReadTex(new_entry);
    if (!old_tex || !new_tex)
    {
      NOTICE_LOG_FMT(VIDEO, "Subspace pf: {}: {} can't be read", label, key);
      continue;
    }
    std::vector<std::string> ids = Ids(*old_tex);
    if (ids.empty() || !seen.insert(ids[0]).second)
      continue;
    const std::string file = fmt::format("t{}", index++);
    if (!WritePng(*new_tex, dir + file))
    {
      NOTICE_LOG_FMT(VIDEO, "Subspace pf: {}: {} can't be decoded", label, key);
      continue;
    }
    manifest += file + ".png";
    for (const std::string& id : ids)
      manifest += "\t" + id;
    manifest += "\n";
    out.push_back({std::move(ids), dir + file + ".png"});
  }
  File::WriteStringToFile(dir + std::string(MANIFEST), manifest);
  return out;
}
}  // namespace

void SetLauncherDisc(std::string path)
{
  std::lock_guard lk(s_launcher_disc_lock);
  s_launcher_disc = std::move(path);
}

std::vector<Texture> Build()
{
  std::string disc = Orca::UX::Kit::GameDisc();
  if (disc.empty())
  {
    std::lock_guard lk(s_launcher_disc_lock);
    disc = s_launcher_disc;
  }
  const auto start = std::chrono::steady_clock::now();
  const std::string root = File::GetExeDirectory() + "/Textures/RSBE01/Load/";
  std::vector<std::string> files;
  for (const char* folder : {"fighter", "stage"})
  {
    const std::string dir = root + folder;
    if (File::IsDirectory(dir))
      Collect(File::ScanDirectoryTree(dir, true), &files);
  }
  const std::string cache = File::GetUserPath(D_CACHE_IDX) + "Pf/";
  if (files.empty())
  {
    if (File::IsDirectory(cache))
      File::DeleteDirRecursively(cache);
    return {};
  }

  const std::unique_ptr<DiscIO::Volume> volume = disc.empty() ? nullptr : DiscIO::CreateVolume(disc);
  const DiscIO::Partition partition = volume ? volume->GetGamePartition() : DiscIO::Partition{};
  const DiscIO::FileSystem* fs = volume ? volume->GetFileSystem(partition) : nullptr;
  if (!fs)
  {
    NOTICE_LOG_FMT(VIDEO, "Subspace pf: can't open the disc '{}'", disc);
    return {};
  }
  std::map<std::string, std::string> index;
  IndexDisc(fs->GetRoot(), "", &index);

  std::vector<Texture> out;
  std::set<std::string> keep;
  for (const std::string& path : files)
  {
    std::string name = Lower(path.substr(path.find_last_of("/\\") + 1));
    auto it = index.find(name);
    if (it == index.end())
    {
      std::string other = name;
      other.replace(other.size() - 3, 3, name.ends_with(".pac") ? "pcs" : "pac");
      it = index.find(other);
    }
    if (it == index.end())
    {
      NOTICE_LOG_FMT(VIDEO, "Subspace pf: {} isn't a file on the disc", path);
      continue;
    }
    const std::optional<Bytes> pf = ReadLocal(path);
    if (!pf)
    {
      NOTICE_LOG_FMT(VIDEO, "Subspace pf: {} can't be read", path);
      continue;
    }
    const std::string key =
        fmt::format("{}-{}", Lower(it->second.substr(it->second.find_last_of('/') + 1)),
                    Hex(XXH64(pf->data(), pf->size(), VERSION)));
    const std::string dir = cache + key + "/";
    keep.insert(key);
    if (std::optional<std::vector<Texture>> cached = ReadManifest(dir))
    {
      out.insert(out.end(), cached->begin(), cached->end());
      continue;
    }
    const std::unique_ptr<DiscIO::FileInfo> info = fs->FindFileInfo(it->second);
    if (!info || info->GetSize() > MAX_FILE_BYTES)
      continue;
    Bytes original(info->GetSize());
    if (DiscIO::ReadFile(*volume, partition, info.get(), original.data(), original.size()) !=
        original.size())
    {
      NOTICE_LOG_FMT(VIDEO, "Subspace pf: {} can't be read from the disc", it->second);
      continue;
    }
    File::CreateFullPath(dir);
    std::vector<Texture> made = Convert(original, *pf, dir, it->second);
    NOTICE_LOG_FMT(VIDEO, "Subspace pf: {} changes {} texture(s) of {}", path, made.size(),
                   it->second);
    out.insert(out.end(), made.begin(), made.end());
  }

  if (File::IsDirectory(cache))
  {
    for (const File::FSTEntry& child : File::ScanDirectoryTree(cache, false).children)
    {
      if (child.isDirectory && !keep.contains(child.virtualName))
        File::DeleteDirRecursively(child.physicalName);
    }
  }
  NOTICE_LOG_FMT(VIDEO, "Subspace pf: {} file(s), {} texture(s) in {} ms", files.size(),
                 out.size(),
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count());
  return out;
}
namespace
{
bool CostumeName(const std::string& lower, const std::string& prefix)
{
  return lower.size() == prefix.size() + 6 && lower.starts_with(prefix) &&
         std::isdigit(static_cast<unsigned char>(lower[prefix.size()])) &&
         std::isdigit(static_cast<unsigned char>(lower[prefix.size() + 1])) &&
         lower.ends_with(".pac");
}

void IndexGuideFiles(const DiscIO::FileInfo& dir, const std::string& path,
                     std::map<std::string, std::string>* out)
{
  for (const DiscIO::FileInfo& child : dir)
  {
    const std::string child_path = path + child.GetName();
    if (child.IsDirectory())
    {
      IndexGuideFiles(child, child_path + "/", out);
      continue;
    }
    const std::string lower = Lower(child.GetName());
    if (!(lower.starts_with("fit") || lower.starts_with("stg")) || !lower.ends_with(".pac"))
      continue;
    const auto [it, inserted] = out->try_emplace(child.GetName(), child_path);
    if (!inserted && Lower(child_path).find("/melee/") != std::string::npos)
      it->second = child_path;
  }
}

// Written beside its place first, so that the app closing meanwhile leaves no cut picture.
bool WritePreview(const DiscIO::Volume& volume, const DiscIO::Partition& partition,
                  const DiscIO::FileSystem& fs, const std::string& disc_path,
                  const std::string& base)
{
  const std::unique_ptr<DiscIO::FileInfo> info = fs.FindFileInfo(disc_path);
  if (!info || info->GetSize() > MAX_FILE_BYTES)
    return false;
  Bytes data(info->GetSize());
  if (DiscIO::ReadFile(volume, partition, info.get(), data.data(), data.size()) != data.size())
    return false;
  Entries entries;
  Walk(std::move(data), "", &entries, 0);
  std::optional<Tex> best;
  for (const auto& [key, entry] : entries)
  {
    std::optional<Tex> tex = ReadTex(entry);
    if (tex && (!best || u64{tex->width} * tex->height > u64{best->width} * best->height))
      best = std::move(tex);
  }
  if (!best)
    return false;
  best->levels = 1;
  const std::string part = base + ".part";
  if (WritePng(*best, part) && File::Rename(part + ".png", base + ".png"))
    return true;
  File::Delete(part + ".png", File::IfAbsentBehavior::NoConsoleWarning);
  return false;
}
}  // namespace

bool StageName(const std::string& lower, const std::string& prefix)
{
  return lower == prefix + ".pac" ||
         (lower.starts_with(prefix + "_") && lower.ends_with(".pac"));
}

std::span<const StageFolder> StageFolders()
{
  // The names of Core/Orca/WatchList.cpp.
  static constexpr StageFolder FOLDERS[] = {
      {"battlefield", "Battlefield"},
      {"final", "Final Destination"},
      {"dolpic", "Delfino Plaza"},
      {"mansion", "Luigi's Mansion"},
      {"mariopast", "Mushroomy Kingdom"},
      {"kart", "Mario Circuit"},
      {"donkey", "75m"},
      {"jungle", "Rumble Falls"},
      {"pirates", "Pirate Ship"},
      {"norfair", "Norfair"},
      {"orpheon", "Frigate Orpheon"},
      {"crayon", "Yoshi's Island"},
      {"halberd", "Halberd"},
      {"starfox", "Lylat Cruise"},
      {"stadium", "Pokemon Stadium 2"},
      {"tengan", "Spear Pillar"},
      {"fzero", "Port Town Aero Dive"},
      {"ice", "Summit"},
      {"gw", "Flat Zone 2"},
      {"emblem", "Castle Siege"},
      {"madein", "WarioWare, Inc."},
      {"earth", "Distant Planet"},
      {"palutena", "Skyworld"},
      {"famicom", "Mario Bros."},
      {"newpork", "New Pork City"},
      {"village", "Smashville"},
      {"metalgear", "Shadow Moses Island"},
      {"greenhill", "Green Hill Zone"},
      {"pictchat", "PictoChat"},
      {"plankton", "Hanenbow"},
      {"dxshrine", "Temple"},
      {"dxyorster", "Yoshi's Island (Melee)"},
      {"dxgarden", "Jungle Japes"},
      {"dxonett", "Onett"},
      {"dxgreens", "Green Greens"},
      {"dxpstadium", "Pokemon Stadium"},
      {"dxrcruise", "Rainbow Cruise"},
      {"dxcorneria", "Corneria"},
      {"dxbigblue", "Big Blue"},
      {"dxzebes", "Brinstar"},
      {"oldin", "Bridge of Eldin"},
  };
  return FOLDERS;
}

// The owner's text (2026-12-26).
std::string MainReadme()
{
  return "Custom textures for Subspace\r\n"
         "\r\n"
         "You can use either method, or both. Restart the game after adding files.\r\n"
         "\r\n"
         "1. Costume and stage files (.pac)\r\n"
         "Put the file in its character's folder in Load\\fighter, or its stage's folder in "
         "Load\\stage. It must have the same name as the game file it replaces, such as "
         "FitMario00.pac. The readme in each folder lists the names. Only the textures are used, "
         "not custom models.\r\n"
         "\r\n"
         "2. Dolphin textures (tex1_... .png or .dds)\r\n"
         "Put them in Load\\dol, and don't change their names. You can use folders inside dol to "
         "keep them sorted.\r\n"
         "To make your own, turn on texture dumping in the graphics settings and play. The game's "
         "textures are saved in Dump. Edit the ones you want, then move them to Load\\dol. Files "
         "left in Dump are not used.\r\n"
         "\r\n"
         "If both methods change the same texture, the Dolphin one is used.\r\n"
         "Only you see your custom textures. They work online.\r\n";
}

std::string GuideText(const std::string& title, bool stages,
                      const std::vector<std::pair<std::string, std::string>>& files)
{
  std::string text;
  if (stages)
  {
    text = fmt::format(
        "Custom {} textures\r\n\r\n"
        "Put the stage's .pac file in this folder. Its file name has to be the name the game\r\n"
        "uses for this stage, so rename it to {}:\r\n\r\n",
        title, files.size() == 1 ? "this" : "the one it replaces");
  }
  else
  {
    text = fmt::format(
        "Custom {} costumes\r\n\r\n"
        "Put a costume's .pac file in this folder. Its file name has to be the name of the\r\n"
        "costume it replaces, so rename it to one of these:\r\n\r\n",
        title);
  }
  for (const auto& [name, disc_path] : files)
    text += "  " + name + "\r\n";
  text += "\r\n";
  if (stages)
  {
    if (files.size() > 1)
    {
      text += "This stage is made of more than one file. The Previews folder shows each file's\r\n"
              "largest texture, so you can see which part is which.\r\n\r\n";
    }
    else
    {
      text += "The Previews folder shows the stage's largest texture.\r\n\r\n";
    }
    text += "Only the stage's textures are used. Its model, collisions and everything else are\r\n"
            "ignored, so it works online and the other player never sees it.\r\n";
  }
  else
  {
    text += "00 is the default costume. The Previews folder shows each costume's largest "
            "texture. For\r\nmost characters that tells you which number is which color.\r\n\r\n"
            "Only the costume's textures are used. Its model, bones and animations are\r\n"
            "ignored, so it works online and the other player never sees it.\r\n";
  }
  text += "\r\n"
          "Textures dumped from Subspace (files named tex1_...) work too: put them in "
          "Load\\dol and\r\ndon't change their names.\r\n";
  return text;
}

namespace
{
struct Guide
{
  std::string dir;
  std::string title;
  std::string prefix;
  bool stage;
  std::vector<std::pair<std::string, std::string>> files;
};
}  // namespace

void WriteTextureFolders(const std::string& disc, const std::string& load,
                         const std::function<bool()>& may_preview)
{
  const auto start = std::chrono::steady_clock::now();
  const std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(disc);
  const DiscIO::Partition partition = volume ? volume->GetGamePartition() : DiscIO::Partition{};
  const DiscIO::FileSystem* fs = volume ? volume->GetFileSystem(partition) : nullptr;
  if (!fs)
  {
    NOTICE_LOG_FMT(COMMON, "Textures: can't open the disc '{}'", disc);
    return;
  }
  std::map<std::string, std::string> index;
  IndexGuideFiles(fs->GetRoot(), "", &index);

  std::vector<Guide> guides;
  const std::unique_ptr<DiscIO::FileInfo> fighters = fs->FindFileInfo("fighter");
  if (fighters && fighters->IsDirectory())
  {
    for (const DiscIO::FileInfo& child : *fighters)
    {
      const std::string name = Lower(child.GetName());
      if (child.IsDirectory())
        guides.push_back({load + "/fighter/" + name + "/", name, "fit" + name, false, {}});
    }
  }
  for (const StageFolder& stage : StageFolders())
  {
    const std::string name(stage.folder);
    guides.push_back(
        {load + "/stage/" + name + "/", std::string(stage.title), "stg" + name, true, {}});
  }

  // Every folder and readme first: the previews take a while.
  int readmes = 0;
  for (Guide& guide : guides)
  {
    for (const auto& [name, disc_path] : index)
    {
      const std::string lower = Lower(name);
      if (guide.stage ? StageName(lower, guide.prefix) : CostumeName(lower, guide.prefix))
        guide.files.emplace_back(name, disc_path);
    }
    if (guide.files.empty())
    {
      NOTICE_LOG_FMT(COMMON, "Textures: no disc files for {}", guide.title);
      continue;
    }
    const std::string readme = guide.dir + "readme.txt";
    File::CreateFullPath(readme);
    if (!File::Exists(readme) &&
        File::WriteStringToFile(readme, GuideText(guide.title, guide.stage, guide.files)))
    {
      ++readmes;
    }
  }

  int previews = 0;
  bool stopped = false;
  for (const Guide& guide : guides)
  {
    const std::string dir = guide.dir + "Previews/";
    for (const auto& [name, disc_path] : guide.files)
    {
      const std::string base = dir + name.substr(0, name.size() - 4);
      if (File::Exists(base + ".png"))
        continue;
      stopped = !may_preview();
      if (stopped)
        break;
      File::CreateFullPath(dir);
      if (WritePreview(*volume, partition, *fs, disc_path, base))
        ++previews;
    }
    if (stopped)
      break;
  }
  NOTICE_LOG_FMT(COMMON, "Textures: {} folders, {} new readmes, {} new previews{} in {} ms",
                 guides.size(), readmes, previews, stopped ? " (stopped: a game runs)" : "",
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count());
}
}  // namespace Orca::Pf
