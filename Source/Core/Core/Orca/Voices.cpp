// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Voices.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/Profile.h"
#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"

namespace Orca::Voices
{
namespace
{
constexpr const char* ARCHIVE_PATH = "sound/smashbros_sound.brsar";
constexpr const char* JP_ARCHIVE_NAME = "jp-voices.brsar";
constexpr u8 WAVE_SOUND = 3;
constexpr u8 FORMAT_ADPCM = 2;

class Bytes
{
public:
  explicit Bytes(std::span<const u8> data) : m_data(data) {}

  bool Ok() const { return m_ok; }
  std::size_t Size() const { return m_data.size(); }

  u8 U8(std::size_t at)
  {
    if (at >= m_data.size())
      return Fail<u8>();
    return m_data[at];
  }

  u16 U16(std::size_t at)
  {
    if (at + 2 > m_data.size() || at + 2 < at)
      return Fail<u16>();
    return static_cast<u16>((m_data[at] << 8) | m_data[at + 1]);
  }

  u32 U32(std::size_t at)
  {
    if (at + 4 > m_data.size() || at + 4 < at)
      return Fail<u32>();
    return (u32(m_data[at]) << 24) | (u32(m_data[at + 1]) << 16) | (u32(m_data[at + 2]) << 8) |
           u32(m_data[at + 3]);
  }

private:
  template <typename T>
  T Fail()
  {
    m_ok = false;
    return 0;
  }

  std::span<const u8> m_data;
  bool m_ok = true;
};

struct WaveInfo
{
  u8 format = 0;
  u8 channels = 0;
  u32 rate = 0;
  u32 nibbles = 0;
  u32 location = 0;
  u32 data = 0;
  std::array<s16, 16> coefs{};
  s16 yn1 = 0;
  s16 yn2 = 0;
  std::span<const u8> bytes;
};

struct Rwsd
{
  std::vector<std::vector<u32>> notes;
  std::vector<WaveInfo> waves;
  std::span<const u8> wave_data;
};

struct Sound
{
  u32 name = 0;
  u32 file = 0;
  u8 type = 0;
  u32 sub = 0;
};

struct Item
{
  u32 file = 0;
  u32 offset = 0;
  u32 size = 0;
  u32 wave_offset = 0;
  u32 wave_size = 0;
};

struct Group
{
  u32 offset = 0;
  u32 wave_offset = 0;
  std::vector<Item> items;
};

class Archive
{
public:
  explicit Archive(std::vector<u8> data) : m_data(std::move(data)), m_bytes(m_data) {}

  bool Parse()
  {
    if (m_bytes.Size() < 0x40 || m_bytes.U32(0) != 0x52534152)
      return false;
    const u32 symb = m_bytes.U32(0x10);
    const u32 info = m_bytes.U32(0x18);
    ParseNames(symb + 8);
    return ParseInfo(info + 8) && m_bytes.Ok();
  }

  const std::string& Name(u32 id) const
  {
    static const std::string empty;
    return id < m_names.size() ? m_names[id] : empty;
  }

  const std::vector<Sound>& Sounds() const { return m_sounds; }

  const Rwsd* File(u32 id)
  {
    if (const auto it = m_rwsd.find(id); it != m_rwsd.end())
      return it->second.get();
    auto parsed = ParseRwsd(id);
    const Rwsd* result = parsed.get();
    m_rwsd.emplace(id, std::move(parsed));
    return result;
  }

private:
  std::vector<std::pair<u32, u32>> Table(u32 at, u32 base)
  {
    std::vector<std::pair<u32, u32>> out;
    const u32 count = m_bytes.U32(at);
    if (!m_bytes.Ok() || count > 0x100000)
      return out;
    for (u32 i = 0; i < count && m_bytes.Ok(); ++i)
      out.emplace_back(m_bytes.U8(at + 4 + 8 * i), base + m_bytes.U32(at + 4 + 8 * i + 4));
    return out;
  }

  u32 Ref(u32 at, u32 base)
  {
    return m_bytes.U8(at) == 1 ? base + m_bytes.U32(at + 4) : 0;
  }

  void ParseNames(u32 base)
  {
    const u32 table = base + m_bytes.U32(base);
    const u32 count = m_bytes.U32(table);
    if (!m_bytes.Ok() || count > 0x100000)
      return;
    m_names.reserve(count);
    for (u32 i = 0; i < count && m_bytes.Ok(); ++i)
    {
      const u32 at = base + m_bytes.U32(table + 4 + 4 * i);
      std::string name;
      for (u32 c = at; c < m_bytes.Size() && m_data[c] != 0 && name.size() < 256; ++c)
        name.push_back(static_cast<char>(m_data[c]));
      m_names.push_back(std::move(name));
    }
  }

  bool ParseInfo(u32 base)
  {
    const u32 sounds = Ref(base, base);
    const u32 files = Ref(base + 24, base);
    const u32 groups = Ref(base + 32, base);
    if (!sounds || !files || !groups)
      return false;
    for (const auto& [kind, at] : Table(sounds, base))
    {
      Sound s;
      s.name = m_bytes.U32(at);
      s.file = m_bytes.U32(at + 4);
      s.type = m_bytes.U8(at + 22);
      if (const u32 detail = Ref(at + 24, base))
        s.sub = m_bytes.U32(detail);
      m_sounds.push_back(s);
    }
    for (const auto& [kind, at] : Table(files, base))
    {
      std::vector<std::pair<u32, u32>> places;
      if (const u32 positions = Ref(at + 20, base))
      {
        for (const auto& [k, p] : Table(positions, base))
          places.emplace_back(m_bytes.U32(p), m_bytes.U32(p + 4));
      }
      m_file_places.push_back(std::move(places));
    }
    for (const auto& [kind, at] : Table(groups, base))
    {
      Group g;
      g.offset = m_bytes.U32(at + 16);
      g.wave_offset = m_bytes.U32(at + 24);
      if (const u32 items = Ref(at + 32, base))
      {
        for (const auto& [k, it] : Table(items, base))
        {
          g.items.push_back(Item{m_bytes.U32(it), m_bytes.U32(it + 4), m_bytes.U32(it + 8),
                                 m_bytes.U32(it + 12), m_bytes.U32(it + 16)});
        }
      }
      m_groups.push_back(std::move(g));
    }
    return true;
  }

  std::unique_ptr<Rwsd> ParseRwsd(u32 id)
  {
    if (id >= m_file_places.size() || m_file_places[id].empty())
      return nullptr;
    const auto [group_id, index] = m_file_places[id].front();
    if (group_id >= m_groups.size() || index >= m_groups[group_id].items.size())
      return nullptr;
    const Group& g = m_groups[group_id];
    const Item& item = g.items[index];
    const std::size_t header_at = std::size_t(g.offset) + item.offset;
    const std::size_t wave_at = std::size_t(g.wave_offset) + item.wave_offset;
    if (item.file != id || header_at + item.size > m_data.size() ||
        wave_at + item.wave_size > m_data.size())
    {
      return nullptr;
    }
    Bytes header(std::span<const u8>(m_data).subspan(header_at, item.size));
    const std::span<const u8> wave_data =
        std::span<const u8>(m_data).subspan(wave_at, item.wave_size);
    if (header.Size() < 32 || header.U32(0) != 0x52575344)
      return nullptr;

    auto out = std::make_unique<Rwsd>();
    out->wave_data = wave_data;
    const u32 data = header.U32(16);
    const u32 waves = header.U32(24);
    const u32 base = data + 8;
    const u32 count = header.U32(base);
    if (count > 0x10000)
      return nullptr;
    for (u32 i = 0; i < count && header.Ok(); ++i)
    {
      const u32 entry = base + header.U32(base + 4 + 8 * i + 4);
      const u32 notes = base + header.U32(entry + 20);
      const u32 note_count = header.U32(notes);
      std::vector<u32> indices;
      for (u32 k = 0; k < note_count && k < 64 && header.Ok(); ++k)
        indices.push_back(header.U32(base + header.U32(notes + 4 + 8 * k + 4)));
      out->notes.push_back(std::move(indices));
    }
    const u32 wave_count = header.U32(waves + 8);
    if (wave_count > 0x10000)
      return nullptr;
    for (u32 i = 0; i < wave_count && header.Ok(); ++i)
    {
      const u32 info = waves + header.U32(waves + 12 + 4 * i);
      WaveInfo w;
      w.format = header.U8(info);
      w.channels = header.U8(info + 2);
      w.rate = header.U16(info + 4);
      w.nibbles = header.U32(info + 12);
      const u32 channel_table = header.U32(info + 16);
      w.location = header.U32(info + 20);
      if (w.channels > 0)
      {
        const u32 channel = info + header.U32(info + channel_table);
        w.data = w.location + header.U32(channel);
        const u32 adpcm = info + header.U32(channel + 4);
        for (u32 c = 0; c < 16; ++c)
          w.coefs[c] = static_cast<s16>(header.U16(adpcm + 2 * c));
        w.yn1 = static_cast<s16>(header.U16(adpcm + 36));
        w.yn2 = static_cast<s16>(header.U16(adpcm + 38));
      }
      out->waves.push_back(w);
    }
    if (!header.Ok())
      return nullptr;
    std::vector<u32> starts;
    for (const WaveInfo& w : out->waves)
      starts.push_back(w.location);
    starts.push_back(static_cast<u32>(wave_data.size()));
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    for (WaveInfo& w : out->waves)
    {
      const auto next = std::upper_bound(starts.begin(), starts.end(), w.location);
      if (w.location <= wave_data.size() && next != starts.end())
        w.bytes = wave_data.subspan(w.location, *next - w.location);
    }
    return out;
  }

  std::vector<u8> m_data;
  Bytes m_bytes;
  std::vector<std::string> m_names;
  std::vector<Sound> m_sounds;
  std::vector<std::vector<std::pair<u32, u32>>> m_file_places;
  std::vector<Group> m_groups;
  std::map<u32, std::unique_ptr<Rwsd>> m_rwsd;
};

std::vector<u8> DecodeAdpcm(std::span<const u8> wave_data, const WaveInfo& w, u32* samples)
{
  std::vector<u8> out;
  s32 yn1 = w.yn1;
  s32 yn2 = w.yn2;
  *samples = 0;
  for (u32 n = 2; n <= w.nibbles; ++n)
  {
    if ((n & 15) < 2)
      continue;
    const std::size_t frame = std::size_t(w.data) + (n >> 4) * 8;
    const std::size_t at = frame + ((n & 15) >> 1);
    if (at >= wave_data.size())
      break;
    const u8 ps = wave_data[frame];
    s32 raw = (n & 1) ? (wave_data[at] & 15) : (wave_data[at] >> 4);
    if (raw >= 8)
      raw -= 16;
    const s32 c1 = w.coefs[((ps >> 4) & 7) * 2];
    const s32 c2 = w.coefs[((ps >> 4) & 7) * 2 + 1];
    const s32 value =
        std::clamp((1 << (ps & 15)) * raw + ((0x400 + c1 * yn1 + c2 * yn2) >> 11), -32768, 32767);
    yn2 = yn1;
    yn1 = value;
    out.push_back(static_cast<u8>(static_cast<u16>(value) >> 8));
    out.push_back(static_cast<u8>(static_cast<u16>(value) & 0xFF));
    ++*samples;
  }
  return out;
}

std::vector<u8> ReadDiscArchive(const std::string& path)
{
  std::unique_ptr<DiscIO::Volume> volume = DiscIO::CreateVolume(path);
  if (!volume)
    return {};
  const DiscIO::Partition partition = volume->GetGamePartition();
  const DiscIO::FileSystem* fs = volume->GetFileSystem(partition);
  if (!fs)
    return {};
  const std::unique_ptr<DiscIO::FileInfo> info = fs->FindFileInfo(ARCHIVE_PATH);
  if (!info || info->IsDirectory())
    return {};
  std::vector<u8> data(info->GetSize());
  if (DiscIO::ReadFile(*volume, partition, info.get(), data.data(), data.size()) != data.size())
    return {};
  return data;
}

std::vector<u8> ReadHostFile(const std::string& path)
{
  File::IOFile file(path, "rb");
  if (!file.IsOpen())
    return {};
  std::vector<u8> data(file.GetSize());
  if (!file.ReadBytes(data.data(), data.size()))
    return {};
  return data;
}

using Key = std::tuple<u32, std::array<u8, HEAD_BYTES>>;

Key KeyOf(const WaveInfo& w, std::span<const u8> wave_data)
{
  std::array<u8, HEAD_BYTES> head{};
  for (std::size_t i = 0; i < HEAD_BYTES && w.data + i < wave_data.size(); ++i)
    head[i] = wave_data[w.data + i];
  return {w.nibbles, head};
}

std::vector<Clip> Build(Archive& us, Archive& jp)
{
  std::vector<Clip> clips;
  if (us.Sounds().size() != jp.Sounds().size())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Voices: the two sound archives have different sound lists");
    return clips;
  }

  const auto hash = [](std::span<const u8> bytes) {
    return std::hash<std::string_view>{}(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
  };
  std::map<Key, std::set<std::size_t>> us_key_data;
  std::map<Key, std::size_t> us_key_uses;
  for (const Sound& s : us.Sounds())
  {
    if (s.type != WAVE_SOUND)
      continue;
    const Rwsd* file = us.File(s.file);
    if (!file)
      continue;
    for (const WaveInfo& w : file->waves)
    {
      if (w.format == FORMAT_ADPCM && !w.bytes.empty())
        us_key_data[KeyOf(w, file->wave_data)].insert(hash(w.bytes));
    }
    if (s.sub >= file->notes.size())
      continue;
    for (const u32 index : file->notes[s.sub])
    {
      if (index >= file->waves.size())
        continue;
      const WaveInfo& w = file->waves[index];
      if (w.format == FORMAT_ADPCM && w.channels == 1 && !w.bytes.empty())
        ++us_key_uses[KeyOf(w, file->wave_data)];
    }
  }

  struct Pending
  {
    std::string name;
    const WaveInfo* us = nullptr;
    const WaveInfo* jp = nullptr;
    std::span<const u8> us_data;
    std::span<const u8> jp_data;
  };
  std::map<Key, std::vector<Pending>> pending;

  for (std::size_t i = 0; i < us.Sounds().size(); ++i)
  {
    const Sound& a = us.Sounds()[i];
    const Sound& b = jp.Sounds()[i];
    if (a.type != WAVE_SOUND || b.type != WAVE_SOUND || us.Name(a.name) != jp.Name(b.name))
      continue;
    const Rwsd* ua = us.File(a.file);
    const Rwsd* jb = jp.File(b.file);
    if (!ua || !jb || a.sub >= ua->notes.size() || b.sub >= jb->notes.size())
      continue;
    const auto& un = ua->notes[a.sub];
    const auto& jn = jb->notes[b.sub];
    for (std::size_t k = 0; k < un.size() && k < jn.size(); ++k)
    {
      if (un[k] >= ua->waves.size() || jn[k] >= jb->waves.size())
        continue;
      const WaveInfo& uw = ua->waves[un[k]];
      const WaveInfo& jw = jb->waves[jn[k]];
      if (uw.format != FORMAT_ADPCM || jw.format != FORMAT_ADPCM || uw.channels != 1 ||
          jw.channels < 1 || uw.bytes.empty() || jw.bytes.empty())
      {
        continue;
      }
      if (std::equal(uw.bytes.begin(), uw.bytes.end(), jw.bytes.begin(), jw.bytes.end()) &&
          uw.nibbles == jw.nibbles && uw.rate == jw.rate)
      {
        continue;
      }
      pending[KeyOf(uw, ua->wave_data)].push_back(
          Pending{us.Name(a.name), &uw, &jw, ua->wave_data, jb->wave_data});
    }
  }

  u32 shared = 0;
  for (const auto& [key, list] : pending)
  {
    if (us_key_data[key].size() != 1 || us_key_uses[key] != list.size())
    {
      ++shared;
      continue;
    }
    bool same = true;
    for (const Pending& p : list)
    {
      same = same && std::equal(p.jp->bytes.begin(), p.jp->bytes.end(),
                                list.front().jp->bytes.begin(), list.front().jp->bytes.end());
    }
    if (!same)
    {
      ++shared;
      continue;
    }
    const Pending& p = list.front();
    Clip clip;
    clip.name = p.name;
    clip.nibbles = p.us->nibbles;
    clip.rate = p.us->rate;
    clip.samples = SamplesAt(p.us->nibbles + 1);
    const std::size_t us_bytes = p.us->nibbles / 2;
    if (us_bytes < HEAD_BYTES || std::size_t(p.us->data) + us_bytes > p.us_data.size())
      continue;
    const auto us_span = p.us_data.subspan(p.us->data, us_bytes);
    clip.us_data.assign(us_span.begin(), us_span.end());
    clip.jp_rate = p.jp->rate;
    clip.jp_pcm = DecodeAdpcm(p.jp_data, *p.jp, &clip.jp_samples);
    if (clip.rate == 0 || clip.jp_rate == 0 || clip.jp_samples < 2)
      continue;
    clips.push_back(std::move(clip));
  }
  NOTICE_LOG_FMT(ROLLBACK, "Voices: {} clips to swap, {} left as they are (shared by other sounds)",
                 clips.size(), shared);
  return clips;
}

std::mutex s_mutex;
std::string s_disc_path;
bool s_loading = false;
std::unique_ptr<const std::vector<Clip>> s_owned;
std::atomic<const std::vector<Clip>*> s_clips{nullptr};
std::atomic<u64> s_swaps{0};

std::atomic<bool>& OnFlag()
{
  static std::atomic<bool> on{GetEnv("SUBSPACE_JP_VOICES") == "on"};
  return on;
}

std::string JpArchivePath()
{
  const std::string from_lobby = GetEnv("SUBSPACE_JP_VOICES_FILE");
  return from_lobby.empty() ? File::GetUserPath(D_USER_IDX) + JP_ARCHIVE_NAME : from_lobby;
}

void Load(std::string disc_path, std::string jp_path,
          std::chrono::steady_clock::time_point started)
{
  Common::ScopeGuard done([] {
    std::lock_guard lock(s_mutex);
    s_loading = false;
  });
  std::vector<u8> us_data = ReadDiscArchive(disc_path);
  std::vector<u8> jp_data = ReadHostFile(jp_path);
  if (us_data.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Voices: couldn't read {} from the disc", ARCHIVE_PATH);
    return;
  }
  if (jp_data.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Voices: couldn't read the JP sound archive at {}", jp_path);
    return;
  }
  Archive us(std::move(us_data));
  Archive jp(std::move(jp_data));
  if (!us.Parse() || !jp.Parse())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Voices: a sound archive couldn't be read");
    return;
  }
  auto clips = std::make_unique<const std::vector<Clip>>(Build(us, jp));
  if (clips->empty())
    return;
  std::lock_guard lock(s_mutex);
  if (s_clips.load(std::memory_order_acquire))
    return;
  s_clips.store(clips.get(), std::memory_order_release);
  // How long the load took: lines that play before this are English (the match's sound check
  // counts the audio frames of a match that came before it).
  NOTICE_LOG_FMT(ROLLBACK, "Voices: JP voices ready, {} clips, {} ms after the load started",
                 clips->size(),
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - started)
                     .count());
  s_owned = std::move(clips);
}

void StartLoad()
{
  const std::string jp_path = JpArchivePath();
  std::string disc_path;
  {
    std::lock_guard lock(s_mutex);
    if (s_loading || s_disc_path.empty() || s_clips.load(std::memory_order_acquire) ||
        !File::Exists(jp_path))
    {
      return;
    }
    s_loading = true;
    disc_path = s_disc_path;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Voices: loading JP voices from {}", jp_path);
  std::thread(Load, std::move(disc_path), jp_path, std::chrono::steady_clock::now()).detach();
}
}

bool Active()
{
  return OnFlag().load(std::memory_order_relaxed) &&
         s_clips.load(std::memory_order_acquire) != nullptr;
}

bool On()
{
  return OnFlag().load(std::memory_order_relaxed);
}

void SetOn(bool on)
{
  if (OnFlag().exchange(on, std::memory_order_relaxed) == on)
    return;
  NOTICE_LOG_FMT(ROLLBACK, "Voices: JP voices {} on this machine", on ? "on" : "off");
  if (on)
    StartLoad();
}

const std::vector<Clip>& Clips()
{
  static const std::vector<Clip> none;
  const std::vector<Clip>* clips = s_clips.load(std::memory_order_acquire);
  return clips ? *clips : none;
}

void OnDisc(const std::string& path)
{
  if (path.empty())
    return;
  {
    std::lock_guard lock(s_mutex);
    s_disc_path = path;
  }
  if (On())
    StartLoad();
}

const Clip* Find(u32 end_nibble, u32 current_nibble, const std::function<u8(u32)>& read_byte,
                 u32* base)
{
  for (const Clip& clip : Clips())
  {
    for (const s32 delta : {0, 1, -1, 2, -2})
    {
      const u32 start = end_nibble - clip.nibbles + static_cast<u32>(delta);
      if ((start & 15) != 0 || current_nibble < start || current_nibble > end_nibble + 2)
        continue;
      const u32 at = start >> 1;
      const u32 size = static_cast<u32>(clip.us_data.size());
      const u32 middle = (size / 2) & ~7u;
      bool same = true;
      for (u32 i = middle; i < middle + HEAD_BYTES && i < size && same; ++i)
        same = read_byte(at + i) == clip.us_data[i];
      for (u32 i = 0; i < size && same; ++i)
        same = read_byte(at + i) == clip.us_data[i];
      if (same)
      {
        *base = start;
        return &clip;
      }
    }
  }
  return nullptr;
}

const Clip* NearMiss(u32 end_nibble, u32 current_nibble, const std::function<u8(u32)>& read_byte,
                     u32* same, u32* compared)
{
  const Clip* best = nullptr;
  u32 best_same = 0, best_compared = 0;
  for (const Clip& clip : Clips())
  {
    for (const s32 delta : {0, 1, -1, 2, -2})
    {
      const u32 start = end_nibble - clip.nibbles + static_cast<u32>(delta);
      if ((start & 15) != 0 || current_nibble < start || current_nibble > end_nibble + 2)
        continue;
      const u32 at = start >> 1;
      const u32 n = std::min<u32>(NEAR_BYTES, static_cast<u32>(clip.us_data.size()));
      u32 matched = 0;
      for (u32 i = 0; i < n; ++i)
        matched += read_byte(at + i) == clip.us_data[i] ? 1 : 0;
      // Find already ruled out a full match; a quarter or more (chance is 1 in 256 a byte) is
      // the same line stored a little differently.
      if (n != 0 && matched * 4 >= n && matched * best_compared >= best_same * n)
      {
        best = &clip;
        best_same = matched;
        best_compared = n;
      }
    }
  }
  *same = best_same;
  *compared = best_compared;
  return best;
}

u32 SamplesAt(u32 nibble_offset)
{
  const u32 within = nibble_offset & 15;
  return (nibble_offset >> 4) * 14 + (within > 2 ? within - 2 : 0);
}

void NoteSwap(const Clip& clip)
{
  const u64 n = ++s_swaps;
  if (n <= 30 || n % 100 == 0)
    NOTICE_LOG_FMT(ROLLBACK, "Voices: {} plays in JP ({} swaps so far)", clip.name, n);
}
}
