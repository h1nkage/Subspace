// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/HostMusic.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "DiscIO/DiscExtractor.h"
#include "DiscIO/Filesystem.h"
#include "DiscIO/Volume.h"

namespace Orca::HostMusic
{
namespace
{
constexpr const char* ARCHIVE_PATH = "sound/smashbros_sound.brsar";
constexpr const char* SOUND_DIR = "sound/";
constexpr u8 STREAM_SOUND = 2;
constexpr u32 FRAME_SAMPLES = 96;
// Game frame counter (JitWarm's GAME_FRAME_COUNTER), for logs.
constexpr u32 GAME_FRAME_COUNTER = 0x901812A4;
// Songs kept decoded, in this PC's RAM (never guest memory). The cap drops the oldest songs, never
// the one playing or the one prepared. Measured on the rev 2 disc (decoded 16-bit stereo): the
// largest song 28.1 MB, typical 12 MB; the most one match switches between is WarioWare's main
// theme plus ten 0.7 MB microgame songs (~25 MB) and Mushroomy Kingdom's two (16.4 MB).
constexpr std::size_t KEPT_BYTES = std::size_t(32) << 20;
constexpr std::size_t KEPT_SONGS = 16;
// nw4r fades count sound-thread frames, one per AX frame (snd_SoundThread.cpp: every
// MSG_AX_CALLBACK updates each BasicSound's MoveValues).
// The duck (sndSystem::playSE, decomp snd_system.cpp): a kind-1 sound (Final Smash jingles; the
// music goes to 0) over 0x2D frames, a kind-2 sound (to 0.2) over 6. Its release: 0x2D in
// finalOffState (Peach, Dedede, Donkey Kong's Final Smash ends); stopSE1 and allStopSE pass their
// caller's fade, which host mode doesn't see (SetVolume is skipped on an empty handle), so 0x2D.
constexpr u32 DUCK_MUTE_FRAMES = 0x2D;
constexpr u32 DUCK_LOWER_FRAMES = 6;
constexpr u32 DUCK_RELEASE_FRAMES = 0x2D;
// A song cut by leaving the match, or by a rollback that took its start back.
constexpr u32 CUT_FADE_FRAMES = 30;
// Calibration: a frame whose game and host gain differ by more than this is logged.
constexpr double CAL_TOLERANCE_DB = 0.25;
constexpr u32 CAL_SUMMARY_FRAMES = 3333;  // ~10 s of audio frames

// ---------------------------------------------------------------------------------------------
// Big-endian reads over a byte vector, failing soft.
class Bytes
{
public:
  explicit Bytes(std::span<const u8> data) : m_data(data) {}
  bool Ok() const { return m_ok; }
  std::size_t Size() const { return m_data.size(); }
  u8 U8(std::size_t at)
  {
    if (at >= m_data.size())
      return Fail();
    return m_data[at];
  }
  u16 U16(std::size_t at)
  {
    if (at + 2 > m_data.size())
      return Fail();
    return static_cast<u16>((m_data[at] << 8) | m_data[at + 1]);
  }
  u32 U32(std::size_t at)
  {
    if (at + 4 > m_data.size())
      return Fail();
    return (u32(m_data[at]) << 24) | (u32(m_data[at + 1]) << 16) | (u32(m_data[at + 2]) << 8) |
           u32(m_data[at + 3]);
  }

private:
  u8 Fail()
  {
    m_ok = false;
    return 0;
  }
  std::span<const u8> m_data;
  bool m_ok = true;
};

// One stream sound of the archive.
struct StreamEntry
{
  std::string sound_name;
  std::string path;  // on the disc, e.g. sound/strm/X01.brstm
  u8 volume = 127;   // the sound's own volume (nw4r: initial volume = volume / 127)
};

struct Song
{
  u32 id = 0;
  std::string name;
  std::vector<s16> pcm;  // interleaved left, right
  u32 samples = 0;
  u32 loop_start = 0;
  bool loops = false;
  float gain = 1.0f;  // the sound's volume times the stream track's volume
  u8 sound_volume = 127;
  u8 track_volume = 127;
  u8 track_pan = 64;
  u32 rate = 0;
  u32 channels = 0;
  double decode_ms = 0;
  std::chrono::steady_clock::time_point decoded_at;
};

// ---------------------------------------------------------------------------------------------
// Shared with the decode threads.
std::mutex s_mutex;
std::string s_disc_path;
bool s_index_tried = false;
std::map<u32, StreamEntry> s_index;
std::map<u32, std::shared_ptr<const Song>> s_songs;
std::list<u32> s_song_order;  // least recently asked first
std::set<u32> s_decoding;
// The decode queue and its one worker; the current match's songs (Partners), which the cap keeps.
std::deque<u32> s_queue;
bool s_worker = false;
std::set<u32> s_family;
// When the whole set (s_family) was decoded, by the worker; reset by each prepare.
std::optional<std::chrono::steady_clock::time_point> s_family_done;
// Set while the match's song plays, for the "decoded during play" warning on the worker.
std::atomic<bool> s_in_play{false};
std::atomic<u32> s_play_frame{0};
// The songs the cap must not drop, set on the CPU thread.
std::atomic<u32> s_keep_playing{0xFFFFFFFF};
std::atomic<u32> s_keep_prepared{0xFFFFFFFF};
std::vector<std::string> s_thread_logs;  // logged on the CPU thread, in order

void QueueLog(std::string text)
{
  std::lock_guard lock(s_mutex);
  s_thread_logs.push_back(std::move(text));
}

struct Disc
{
  std::unique_ptr<DiscIO::Volume> volume;
  DiscIO::Partition partition;
  const DiscIO::FileSystem* fs = nullptr;
};

std::optional<Disc> OpenDisc(const std::string& path)
{
  Disc d;
  d.volume = DiscIO::CreateVolume(path);
  if (!d.volume)
    return std::nullopt;
  d.partition = d.volume->GetGamePartition();
  d.fs = d.volume->GetFileSystem(d.partition);
  if (!d.fs)
    return std::nullopt;
  return d;
}

std::vector<u8> ReadDiscFile(const Disc& d, const std::string& path, u64 offset, u64 size)
{
  const std::unique_ptr<DiscIO::FileInfo> info = d.fs->FindFileInfo(path);
  if (!info || info->IsDirectory() || offset >= info->GetSize())
    return {};
  if (size == 0 || offset + size > info->GetSize())
    size = info->GetSize() - offset;
  std::vector<u8> data(size);
  if (DiscIO::ReadFile(*d.volume, d.partition, info.get(), data.data(), size, offset) != size)
    return {};
  return data;
}

// The archive's stream sounds: SYMB (names) and INFO (sounds, files). Only those two chunks are
// read, not the whole archive. Layout as Orca/Voices.cpp's Archive::ParseInfo; a sound's volume is
// at +20, its type at +22; a file's external name reference at +12.
std::map<u32, StreamEntry> ReadIndex(const Disc& d)
{
  std::map<u32, StreamEntry> out;
  const std::vector<u8> head = ReadDiscFile(d, ARCHIVE_PATH, 0, 0x40);
  Bytes h(head);
  if (h.Size() < 0x40 || h.U32(0) != 0x52534152)  // RSAR
    return out;
  const u32 symb_at = h.U32(0x10), symb_size = h.U32(0x14);
  const u32 info_at = h.U32(0x18), info_size = h.U32(0x1C);
  const std::vector<u8> symb_data = ReadDiscFile(d, ARCHIVE_PATH, symb_at, symb_size);
  const std::vector<u8> info_data = ReadDiscFile(d, ARCHIVE_PATH, info_at, info_size);
  if (symb_data.empty() || info_data.empty())
    return out;
  Bytes s(symb_data);
  Bytes i(info_data);
  const auto name_of = [&](u32 id) {
    const u32 table = 8 + s.U32(8);
    const u32 count = s.U32(table);
    if (!s.Ok() || id >= count)
      return std::string();
    const u32 at = 8 + s.U32(table + 4 + 4 * id);
    std::string name;
    for (u32 c = at; c < symb_data.size() && symb_data[c] != 0 && name.size() < 256; ++c)
      name.push_back(static_cast<char>(symb_data[c]));
    return name;
  };
  const u32 base = 8;
  const auto ref = [&](u32 at) { return i.U8(at) == 1 ? base + i.U32(at + 4) : 0u; };
  const auto table = [&](u32 at) {
    std::vector<u32> entries;
    const u32 count = i.U32(at);
    if (!i.Ok() || count > 0x100000)
      return entries;
    for (u32 k = 0; k < count && i.Ok(); ++k)
      entries.push_back(base + i.U32(at + 4 + 8 * k + 4));
    return entries;
  };
  const u32 sounds = ref(base);
  const u32 files = ref(base + 24);
  if (!sounds || !files)
    return out;
  const std::vector<u32> file_entries = table(files);
  const std::vector<u32> sound_entries = table(sounds);
  for (u32 id = 0; id < sound_entries.size() && i.Ok(); ++id)
  {
    const u32 at = sound_entries[id];
    if (i.U8(at + 22) != STREAM_SOUND)
      continue;
    const u32 file = i.U32(at + 4);
    if (file >= file_entries.size())
      continue;
    const u32 ext = ref(file_entries[file] + 12);
    if (!ext)
      continue;
    std::string path;
    for (u32 c = ext; c < info_data.size() && info_data[c] != 0 && path.size() < 256; ++c)
      path.push_back(static_cast<char>(info_data[c]));
    if (path.empty())
      continue;
    StreamEntry e;
    e.sound_name = name_of(i.U32(at));
    e.path = SOUND_DIR + path;
    e.volume = i.U8(at + 20);
    out.emplace(id, std::move(e));
  }
  return out;
}

// .brstm to 16-bit stereo. HEAD part 1 (stream), part 2 (tracks: volume and pan), part 3
// (channels: DSP-ADPCM coefficients and start history); DATA holds the blocks, each channel's
// block in turn. Decoded straight through, so each block starts from the last one's history.
std::optional<std::string> DecodeBrstm(std::span<const u8> file, Song* song)
{
  Bytes b(file);
  if (b.Size() < 0x40 || b.U32(0) != 0x5253544D)  // RSTM
    return "not an RSTM file";
  const u32 head = b.U32(0x10);
  const u32 data = b.U32(0x20);
  if (b.U32(head) != 0x48454144)  // HEAD
    return "no HEAD chunk";
  const u32 base = head + 8;
  const auto ref = [&](u32 at) { return base + b.U32(at + 4); };
  const u32 p1 = ref(base), p2 = ref(base + 8), p3 = ref(base + 16);
  const u8 codec = b.U8(p1);
  const bool loops = b.U8(p1 + 1) != 0;
  const u32 channels = b.U8(p1 + 2);
  const u32 rate = b.U16(p1 + 4);
  const u32 loop_start = b.U32(p1 + 8);
  const u32 total = b.U32(p1 + 12);
  const u32 blocks = b.U32(p1 + 20);
  const u32 block_size = b.U32(p1 + 24);
  const u32 block_samples = b.U32(p1 + 28);
  const u32 last_samples = b.U32(p1 + 36);
  const u32 last_padded = b.U32(p1 + 40);
  if (!b.Ok())
    return "HEAD can't be read";
  if (codec != 2)
    return fmt::format("codec {} (only DSP-ADPCM is decoded)", codec);
  if (channels < 1 || channels > 2 || blocks == 0 || block_samples == 0)
    return fmt::format("{} channels, {} blocks", channels, blocks);
  // DATA: magic, size, then the offset of the first block from +8.
  const u32 audio = data + 8 + b.U32(data + 8);

  u8 track_volume = 127, track_pan = 64;
  if (b.U8(p2) > 0 && b.U8(p2 + 1) == 1)
  {
    const u32 track = ref(p2 + 4);
    track_volume = b.U8(track);
    track_pan = b.U8(track + 1);
  }

  struct Channel
  {
    std::array<s32, 16> coefs{};
    s32 yn1 = 0, yn2 = 0;
  };
  std::array<Channel, 2> ch{};
  for (u32 c = 0; c < channels; ++c)
  {
    const u32 info = ref(p3 + 4 + 8 * c);
    const u32 adpcm = ref(info);
    for (u32 k = 0; k < 16; ++k)
      ch[c].coefs[k] = static_cast<s16>(b.U16(adpcm + 2 * k));
    ch[c].yn1 = static_cast<s16>(b.U16(adpcm + 36));
    ch[c].yn2 = static_cast<s16>(b.U16(adpcm + 38));
  }
  if (!b.Ok())
    return "channel table can't be read";

  song->pcm.assign(std::size_t(total) * 2, 0);
  for (u32 c = 0; c < channels; ++c)
  {
    Channel& k = ch[c];
    u32 n = 0;
    for (u32 blk = 0; blk < blocks && n < total; ++blk)
    {
      const bool last = blk + 1 == blocks;
      const u32 stride = last ? last_padded : block_size;
      const u32 count = last ? last_samples : block_samples;
      const std::size_t at = std::size_t(audio) + std::size_t(blk) * block_size * channels +
                             std::size_t(c) * stride;
      for (u32 s = 0; s < count && n < total; ++s, ++n)
      {
        const std::size_t frame = at + (s / 14) * 8;
        const u32 within = s % 14;
        const std::size_t byte = frame + 1 + within / 2;
        if (byte >= file.size())
          return fmt::format("data ends early (block {} of {})", blk, blocks);
        const u8 ps = file[frame];
        s32 raw = (within & 1) ? (file[byte] & 15) : (file[byte] >> 4);
        if (raw >= 8)
          raw -= 16;
        const s32 c1 = k.coefs[((ps >> 4) & 7) * 2];
        const s32 c2 = k.coefs[((ps >> 4) & 7) * 2 + 1];
        // As Dolphin's accelerator (and Orca/Voices.cpp's DecodeAdpcm).
        const s32 value = std::clamp(
            (1 << (ps & 15)) * raw + ((0x400 + c1 * k.yn1 + c2 * k.yn2) >> 11), -32768, 32767);
        k.yn2 = k.yn1;
        k.yn1 = value;
        song->pcm[std::size_t(n) * 2 + c] = static_cast<s16>(value);
      }
    }
  }
  if (channels == 1)
  {
    for (u32 n = 0; n < total; ++n)
      song->pcm[std::size_t(n) * 2 + 1] = song->pcm[std::size_t(n) * 2];
  }
  song->samples = total;
  song->loops = loops && loop_start < total;
  song->loop_start = song->loops ? loop_start : 0;
  song->rate = rate;
  song->channels = channels;
  song->track_volume = track_volume;
  song->track_pan = track_pan;
  return std::nullopt;
}

void Decode(const Disc& disc, u32 id)
{
  const auto started = std::chrono::steady_clock::now();
  const auto finish = [id](std::shared_ptr<const Song> song) {
    std::lock_guard lock(s_mutex);
    s_decoding.erase(id);
    if (!song)
      return;
    s_songs[id] = std::move(song);
    s_song_order.remove(id);
    s_song_order.push_back(id);
    const auto bytes = [] {
      std::size_t total = 0;
      for (const auto& [kept_id, kept] : s_songs)
        total += kept->pcm.size() * sizeof(s16);
      return total;
    };
    // Oldest first; the song playing and the one prepared stay.
    std::vector<u32> dropped;
    for (auto it = s_song_order.begin();
         it != s_song_order.end() && (s_songs.size() > KEPT_SONGS || bytes() > KEPT_BYTES);)
    {
      const u32 old = *it;
      if (old == s_keep_playing.load() || old == s_keep_prepared.load() ||
          s_family.contains(old))
      {
        ++it;
        continue;
      }
      s_songs.erase(old);
      it = s_song_order.erase(it);
      dropped.push_back(old);
    }
    std::string text = fmt::format("Host music: {} song(s) kept, {:.1f} MB (cap {} MB)",
                                   s_songs.size(), bytes() / 1048576.0, KEPT_BYTES >> 20);
    if (!dropped.empty())
    {
      text += "; dropped the oldest:";
      for (const u32 old : dropped)
        text += fmt::format(" {:#x}", old);
    }
    s_thread_logs.push_back(std::move(text));
    // Check 2: the set is done when every song of it is in; a decode during play is a warning.
    if (s_in_play.load())
    {
      s_thread_logs.push_back(fmt::format(
          "Host music: WARNING: {:#x} finished decoding during play (near game frame {}); "
          "the pre-decode didn't cover it",
          id, s_play_frame.load()));
    }
    if (!s_family_done && !s_family.empty() &&
        std::ranges::all_of(s_family, [](u32 f) { return s_songs.contains(f); }))
    {
      s_family_done = std::chrono::steady_clock::now();
    }
  };
  const Disc* const d = &disc;
  StreamEntry entry;
  {
    // One thread reads the index; the others wait for it.
    static std::mutex s_index_mutex;
    std::lock_guard index_lock(s_index_mutex);
    bool read_index;
    {
      std::lock_guard lock(s_mutex);
      read_index = !s_index_tried;
      s_index_tried = true;
    }
    if (read_index)
    {
      std::map<u32, StreamEntry> index = ReadIndex(*d);
      std::lock_guard lock(s_mutex);
      s_thread_logs.push_back(
          index.empty() ? fmt::format("Host music: couldn't read the stream sounds of {}",
                                      ARCHIVE_PATH) :
                          fmt::format("Host music: {} stream sounds in {}", index.size(),
                                      ARCHIVE_PATH));
      s_index = std::move(index);
    }
  }
  {
    std::lock_guard lock(s_mutex);
    const auto it = s_index.find(id);
    if (it == s_index.end())
    {
      s_thread_logs.push_back(
          fmt::format("Host music: sound {:#x} is not a stream sound of the archive; silent", id));
      s_decoding.erase(id);
      return;
    }
    entry = it->second;
  }
  const std::vector<u8> file = ReadDiscFile(*d, entry.path, 0, 0);
  if (file.empty())
  {
    QueueLog(fmt::format("Host music: couldn't read {} for {:#x}", entry.path, id));
    finish(nullptr);
    return;
  }
  auto song = std::make_shared<Song>();
  song->id = id;
  song->name = entry.sound_name;
  song->sound_volume = entry.volume;
  if (const std::optional<std::string> error = DecodeBrstm(file, song.get()))
  {
    QueueLog(fmt::format("Host music: {} ({}): {}", entry.path, entry.sound_name, *error));
    finish(nullptr);
    return;
  }
  song->gain = (entry.volume / 127.0f) * (song->track_volume / 127.0f);
  song->decoded_at = std::chrono::steady_clock::now();
  song->decode_ms =
      std::chrono::duration<double, std::milli>(song->decoded_at - started).count();
  QueueLog(fmt::format(
      "Host music: decoded {:#x} {} ({}): {} samples at {} Hz, {} channel(s), {}, sound volume "
      "{}/127, track volume {}/127, track pan {}, {:.1f} MB of samples, {:.0f} ms",
      id, entry.sound_name, entry.path, song->samples, song->rate, song->channels,
      song->loops ? fmt::format("loops from sample {}", song->loop_start) : "no loop",
      song->sound_volume, song->track_volume, song->track_pan, song->pcm.size() * 2 / 1e6,
      song->decode_ms));
  finish(std::move(song));
}

// One decode thread works through the queue, so a match's songs (WarioWare: eleven) don't all read
// the disc at once and only one core is ever busy decoding. It opens the disc once per batch.
void Worker(std::string disc_path)
{
  const std::optional<Disc> disc = OpenDisc(disc_path);
  while (true)
  {
    u32 id;
    {
      std::lock_guard lock(s_mutex);
      if (s_queue.empty())
      {
        s_worker = false;
        return;
      }
      id = s_queue.front();
      s_queue.pop_front();
    }
    if (!disc)
    {
      std::lock_guard lock(s_mutex);
      s_thread_logs.push_back(
          fmt::format("Host music: couldn't open the disc for song {:#x}", id));
      s_decoding.erase(id);
      continue;
    }
    Decode(*disc, id);
  }
}

// Queues a decode unless the song is kept or already queued. A song needed now goes to the front;
// a pre-decode (a song the match can switch to) to the back. CPU thread.
void Want(u32 id, bool now = true)
{
  std::lock_guard lock(s_mutex);
  if (s_disc_path.empty())
    return;
  if (s_songs.contains(id))
  {
    s_song_order.remove(id);
    s_song_order.push_back(id);
    return;
  }
  if (s_decoding.contains(id))
  {
    // Already queued as a pre-decode and needed now: move it up (unless it is being decoded).
    const auto queued = std::find(s_queue.begin(), s_queue.end(), id);
    if (now && queued != s_queue.end())
    {
      s_queue.erase(queued);
      s_queue.push_front(id);
    }
    return;
  }
  s_decoding.insert(id);
  if (now)
    s_queue.push_front(id);
  else
    s_queue.push_back(id);
  if (!s_worker)
  {
    s_worker = true;
    std::thread(Worker, s_disc_path).detach();
  }
}

// The songs a match can switch to from its song (sndBgmRateSystem::bgmStateChange: it keys on
// the song, not the stage). Mushroomy Kingdom's E02/E07 swap; WarioWare's main theme hands off to
// one song per microgame (0x27A9-0x27B2) and back.
std::vector<u32> Partners(u32 id)
{
  if (id == 0x2751)
    return {0x2756};
  if (id == 0x2756)
    return {0x2751};
  if (id == 0x27A1 || (id >= 0x27A9 && id <= 0x27B2))
  {
    std::vector<u32> out;
    if (id != 0x27A1)
      out.push_back(0x27A1);
    for (u32 m = 0x27A9; m <= 0x27B2; ++m)
    {
      if (m != id)
        out.push_back(m);
    }
    return out;
  }
  return {};
}

// The match's songs: kept through the cap until the next prepare names another set. They fit: the
// largest set is WarioWare's (~25 MB).
void SetFamily(u32 id, const std::vector<u32>& partners)
{
  std::lock_guard lock(s_mutex);
  s_family.clear();
  s_family.insert(id);
  s_family.insert(partners.begin(), partners.end());
  s_family_done.reset();
  if (std::ranges::all_of(s_family, [](u32 f) { return s_songs.contains(f); }))
    s_family_done = std::chrono::steady_clock::now();
}

bool InFamily(u32 id)
{
  std::lock_guard lock(s_mutex);
  return s_family.contains(id);
}

std::optional<std::chrono::steady_clock::time_point> FamilyDone()
{
  std::lock_guard lock(s_mutex);
  return s_family_done;
}

// Check 3: the kept songs, their size, and which the cap protects.
std::string KeptText()
{
  std::lock_guard lock(s_mutex);
  std::size_t total = 0;
  std::string list;
  for (const u32 id : s_song_order)
  {
    const auto it = s_songs.find(id);
    if (it == s_songs.end())
      continue;
    const std::size_t bytes = it->second->pcm.size() * sizeof(s16);
    total += bytes;
    const bool kept = id == s_keep_playing.load() || id == s_keep_prepared.load() ||
                      s_family.contains(id);
    list += fmt::format(" {:#x} {:.1f} MB{}", id, bytes / 1048576.0, kept ? " (protected)" : "");
  }
  return fmt::format("{} song(s), {:.1f} MB of {} MB:{}", s_songs.size(), total / 1048576.0,
                     KEPT_BYTES >> 20, list);
}

std::shared_ptr<const Song> Kept(u32 id)
{
  std::lock_guard lock(s_mutex);
  const auto it = s_songs.find(id);
  return it == s_songs.end() ? nullptr : it->second;
}

void FlushThreadLogs()
{
  std::vector<std::string> logs;
  {
    std::lock_guard lock(s_mutex);
    logs.swap(s_thread_logs);
  }
  for (const std::string& line : logs)
    NOTICE_LOG_FMT(ROLLBACK, "{}", line);
}

// ---------------------------------------------------------------------------------------------
// A value moving to a target over a number of AX frames (nw4r's MoveValue).
struct Move
{
  float value = 1.0f;
  float target = 1.0f;
  u32 left = 0;
  void Set(float to, u32 frames)
  {
    target = to;
    left = frames;
    if (frames == 0)
      value = to;
  }
  void Step()
  {
    if (left == 0)
    {
      value = target;
      return;
    }
    value += (target - value) / static_cast<float>(left);
    --left;
  }
};

// The player. CPU thread only (the HLE DSP runs on it).
struct Player
{
  u32 id = 0xFFFFFFFF;  // the song playing or stopping
  bool playing = false;
  bool stopping = false;
  u64 position = 0;      // sample index into the song
  u64 late_samples = 0;  // played while the song wasn't decoded yet
  u32 prepared = 0xFFFFFFFF;
  Move fade{0.0f, 0.0f, 0};  // FadeIn / FadeOut
  Move ext;                  // the sndSystem fields' product (SetVolume)
  float fields = 1.0f;
  float duck = 1.0f;
  bool fields_seen = false;
  // A song a stop took away; a rollback can take the stop back (Frame).
  u32 stopped_id = 0xFFFFFFFF;
  u64 stopped_position = 0;
  std::shared_ptr<const Song> song;
  bool waiting_logged = false;
};
Player s_player;
// Samples the player has played since boot (sound rollback check: it must move on by a whole
// audio frame per live audio frame, a rollback included).
u64 s_played_samples = 0;

bool s_in_match = false;
u32 s_game_frame = 0;
u64 s_fallbacks = 0;
u64 s_hook_calls = 0;
// ORCA_TEST_BENCH_HOST_MUSIC (TEST ONLY): music calls outside the match that were answered as
// the game answers them with its music off, and such calls left to the game after all because
// the handle held a sound.
u64 s_menu_skipped = 0;
u64 s_menu_not_skipped = 0;
u32 s_last_prepare_frame = 0;

// Calibration sums for the current audio frame and the run.
struct Calibration
{
  double game_left = 0, game_right = 0;
  u32 voices = 0;
  bool voice_logged = false;
  u64 frames = 0;
  u64 off_frames = 0;
  double sum_db = 0;
  double max_db = 0;
  bool off = false;
  u64 since_summary = 0;
};
Calibration s_cal;
// This audio frame's game music voices, for the per-voice log.
std::array<VoiceMix, 4> s_voice_mix{};
u32 s_voice_mix_count = 0;

using Clock = std::chrono::steady_clock;

// Log 1: the music's share of the black screen. Armed at the prepare; each readiness check
// (stOperatorBgm calls isPreparedBGM every update until it says yes) moves the end; logged at the
// start. The last check is the one that said ready.
struct Wait
{
  bool armed = false;
  u32 id = 0;
  u32 frame = 0;
  Clock::time_point start;
  Clock::time_point last;
  u32 last_frame = 0;
  u32 checks = 0;
};
Wait s_wait;

// Check 2: the match's song set (song and partners), from its prepare to its last decode.
struct SetCheck
{
  bool armed = false;
  u32 id = 0;
  std::size_t count = 0;
  Clock::time_point prepared_at;
  std::optional<Clock::time_point> start_at;
  bool logged = false;
};
SetCheck s_set;

// Check 4: the host's last fade choice, compared with the game's own fade (calibration).
struct HostRamp
{
  bool set = false;
  u32 frame = 0;
  u32 frames = 0;
  float target = 0;
};
HostRamp s_host_ramp;

// Log 2: music played against wall time, per song.
struct RealTime
{
  bool on = false;
  Clock::time_point start;
  u64 samples = 0;
  u64 since = 0;
};
RealTime s_real;

// Logs 3 and 4, per match.
struct MatchCounts
{
  u64 live_frames = 0;    // audio frames the host music played
  u64 rerun_frames = 0;   // audio frames in re-runs it skipped while playing
  u64 stray_frames = 0;   // host mode: audio frames with a game music stream running
  u64 stray_logged = 0;
};
MatchCounts s_counts;

// Log 6: the factors of the game's music sound (nw4r BasicSound, decomp snd_BasicSound.h).
constexpr u32 BS_PLAYER = 0x10;           // SoundPlayer*
constexpr u32 BS_EXT_PLAYER = 0x14;       // ExternalSoundPlayer*
constexpr u32 BS_AMBIENT_VOLUME = 0x28;   // mAmbientParam.volume
constexpr u32 BS_FADE = 0x44;             // MoveValue<f32,int>: origin, target, frame, counter
constexpr u32 BS_PAUSE_FADE = 0x54;
constexpr u32 BS_PAUSE_FLAG = 0x67;
constexpr u32 BS_FADE_OUT_FLAG = 0x69;
constexpr u32 BS_EXT_MOVE = 0x7C;         // SetVolume's MoveValue
constexpr u32 BS_INIT_VOLUME = 0x8C;
constexpr u32 BS_MAIN_OUT = 0xA4;
constexpr u32 SP_VOLUME = 0x28;           // SoundPlayer::mVolume
constexpr u32 SP_MAIN_OUT = 0x34;         // SoundPlayer::mMainOutVolume

struct MoveSeen
{
  float origin = 0, target = 0;
  s32 frames = 0, counter = 0;
  float Value() const
  {
    return counter >= frames ? target :
                               origin + static_cast<float>(counter) * (target - origin) / frames;
  }
  bool SameRamp(const MoveSeen& o) const
  {
    return target == o.target && frames == o.frames;
  }
};

struct Factors
{
  u32 sound = 0;
  float init = 0, player = 0, player_main_out = 0, main_out = 0, ambient = 0;
  u32 ext_player = 0;
  MoveSeen fade, pause_fade, ext;
  u8 pause = 0, fade_out = 0;
  bool Same(const Factors& o) const
  {
    return sound == o.sound && init == o.init && player == o.player &&
           player_main_out == o.player_main_out && main_out == o.main_out &&
           ambient == o.ambient && ext_player == o.ext_player && fade.SameRamp(o.fade) &&
           pause_fade.SameRamp(o.pause_fade) && ext.SameRamp(o.ext) && pause == o.pause &&
           fade_out == o.fade_out;
  }
};
Factors s_factors;

void LogMatchCounts(const char* when)
{
  NOTICE_LOG_FMT(ROLLBACK,
                 "Host music, {}: {} audio frames played live, {} re-run audio frames skipped "
                 "while playing{}",
                 when, s_counts.live_frames, s_counts.rerun_frames,
                 GetMode() == Mode::Host ?
                     fmt::format(", {} audio frames with a game music stream running",
                                 s_counts.stray_frames) :
                     std::string());
}

double Db(double a, double b)
{
  return 20.0 * std::log10(std::max(a, 1e-9) / std::max(b, 1e-9));
}

float TrimFromEnv()
{
  const std::string text = GetEnv("ORCA_HOST_MUSIC_TRIM_DB");
  if (text.empty())
    return 1.0f;
  return static_cast<float>(std::pow(10.0, std::atof(text.c_str()) / 20.0));
}

float Trim()
{
  static const float trim = TrimFromEnv();
  return trim;
}

u32 Read32(const Core::CPUThreadGuard& guard, u32 address)
{
  return PowerPC::MMU::HostRead<u32>(guard, address);
}

float ReadF32(const Core::CPUThreadGuard& guard, u32 address)
{
  return std::bit_cast<float>(Read32(guard, address));
}

u8 Read8(const Core::CPUThreadGuard& guard, u32 address)
{
  return PowerPC::MMU::HostRead<u8>(guard, address);
}

u32 GameFrame(const Core::CPUThreadGuard& guard)
{
  return Read32(guard, GAME_FRAME_COUNTER);
}

const char* Where()
{
  return Rollback::IsResimulating() ? "re-run" : "live";
}

// Tells the memory cap which songs stay: the player's song (playing, or stopped and able to come
// back through a rollback) and the prepared one.
void SyncKeep()
{
  s_keep_playing.store(s_player.id);
  s_keep_prepared.store(s_player.prepared);
}

// --- Player commands. Each is safe to repeat: a re-run calls them again. ---
void Prepare(u32 id, u32 frame)
{
  if (s_player.prepared == id)
  {
    Want(id);
    return;
  }
  s_player.prepared = id;
  SyncKeep();
  Want(id);
  // Pre-decode the songs this one can switch to, after it, so nothing decodes during play.
  const std::vector<u32> partners = Partners(id);
  SetFamily(id, partners);
  s_set = {true, id, 1 + partners.size(), Clock::now(), std::nullopt, false};
  s_in_play.store(false);
  for (const u32 partner : partners)
    Want(partner, false);
  if (!partners.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Host music: {:#x} can switch to {} other song(s) mid-match; decoding them "
                   "now, after it",
                   id, partners.size());
  }
  // A new prepare (sudden death prepares the song again) is no stop for a rollback to undo.
  s_player.stopped_id = 0xFFFFFFFF;
  s_last_prepare_frame = frame;
  NOTICE_LOG_FMT(ROLLBACK, "Host music: prepare {:#x} at game frame {} ({})", id, frame, Where());
}

void StartSong(u32 id, u32 fade_in, u32 frame, const char* why)
{
  if (s_player.playing && !s_player.stopping && s_player.id == id)
    return;
  s_player.id = id;
  SyncKeep();
  Want(id);
  s_player.playing = true;
  s_player.stopping = false;
  s_player.position = 0;
  s_player.late_samples = 0;
  s_player.waiting_logged = false;
  s_player.song = Kept(id);
  s_real = {};
  s_cal.voice_logged = false;
  // Check 1: was it decoded in time? Check 3: a song of the match's set should never be missing
  // once the set was done.
  const Clock::time_point now = Clock::now();
  std::string ready;
  if (s_player.song)
  {
    ready = fmt::format("; ready, decoded {:.1f} s before",
                        std::chrono::duration<double>(now - s_player.song->decoded_at).count());
  }
  else
  {
    ready = "; NOT decoded yet, it starts as soon as it is ready";
    if (FamilyDone() && InFamily(id))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: WARNING: {:#x} is in the match's song set, which was all "
                     "decoded, but it isn't kept now (the memory cap dropped it?); kept: {}",
                     id, KeptText());
    }
  }
  if (s_set.armed && !s_set.start_at)
  {
    s_set.start_at = now;
    NOTICE_LOG_FMT(ROLLBACK, "Host music: kept at the match song's start: {}", KeptText());
  }
  if (!Rollback::IsResimulating())
  {
    s_in_play.store(true);
    s_play_frame.store(frame);
  }
  // nw4r: a new sound's fade volume starts at 0 and FadeIn(frames) moves it to 1; with 0 frames
  // the constructor's SetTarget(1, 1) still takes one frame.
  s_player.fade.value = 0.0f;
  s_player.fade.Set(1.0f, std::max<u32>(fade_in, 1));
  s_player.ext.Set(s_player.fields, 0);
  // startBGM/playBGM set the game's volume at once too (SetVolume(v, 0)): the fade check's pair.
  s_host_ramp = {true, frame, 0, s_player.fields};
  s_player.stopped_id = 0xFFFFFFFF;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Host music: {} {:#x} at game frame {} ({}), fade-in {} audio frames{}{}", why, id,
                 frame, Where(), fade_in, ready,
                 s_last_prepare_frame && frame >= s_last_prepare_frame ?
                     fmt::format("; {} game frames after the prepare",
                                 frame - s_last_prepare_frame) :
                     std::string());
}

void StopSong(u32 fade_out, u32 frame, const char* why)
{
  if (!s_player.playing || s_player.stopping)
    return;
  s_player.stopping = true;
  // nw4r FadeOut: the remaining frames scale with the fade volume.
  s_player.fade.Set(0.0f, static_cast<u32>(fade_out * s_player.fade.value));
  s_player.stopped_id = s_player.id;
  s_player.stopped_position = s_player.position;
  s_player.prepared = 0xFFFFFFFF;
  SyncKeep();
  NOTICE_LOG_FMT(ROLLBACK, "Host music: {} {:#x} at game frame {} ({}), fade-out {} audio frames",
                 why, s_player.id, frame, Where(), fade_out);
}

// A rollback's re-run calls the game's music functions again, and the player is not rewound with
// the game. Until 2026-12-21 a re-run's start and stop went straight to the player, which was
// wrong for a swap: WarioWare's bgmStateChange stops the song and plays the next in one call, so
// its re-run stopped the song the first pass had just started and started it again from 0;
// Yoshi's Island's Obstacle Course (stop, then playBGM 120 frames later) restarted the same way
// through PLAY_BGM's "replace" when a re-run crossed the playBGM frame (a player heard that song
// restart during a rollback). Now a re-run's starts and stops only leave their last one here, and
// the first live call after it (ApplyRerun) acts on it only if the player isn't already there.
struct RerunIntent
{
  bool any = false;
  bool start = false;
  u32 id = 0xFFFFFFFF;
  u32 fade = 0;
  u32 frame = 0;
  u32 calls = 0;
};
RerunIntent s_rerun;
u64 s_rerun_logged = 0;

bool RerunLogNow()
{
  ++s_rerun_logged;
  return s_rerun_logged <= 80 || s_rerun_logged % 50 == 0;
}

void CmdStart(u32 id, u32 fade_in, u32 frame, const char* why)
{
  if (!Rollback::IsResimulating())
    return StartSong(id, fade_in, frame, why);
  s_rerun = {true, true, id, fade_in, frame, s_rerun.calls + 1};
  if (RerunLogNow())
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Host music: re-run call: {} {:#x} at game frame {}, fade-in {}; held for the "
                   "re-run's end (player: {:#x}{}{}; {} such calls so far)",
                   why, id, frame, fade_in, s_player.id, s_player.playing ? " playing" : " off",
                   s_player.stopping ? " stopping" : "", s_rerun_logged);
  }
}

void CmdStop(u32 fade_out, u32 frame, const char* why)
{
  if (!Rollback::IsResimulating())
    return StopSong(fade_out, frame, why);
  s_rerun = {true, false, 0xFFFFFFFF, fade_out, frame, s_rerun.calls + 1};
  if (RerunLogNow())
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Host music: re-run call: {} at game frame {}, fade-out {}; held for the "
                   "re-run's end (player: {:#x}{}{}; {} such calls so far)",
                   why, frame, fade_out, s_player.id, s_player.playing ? " playing" : " off",
                   s_player.stopping ? " stopping" : "", s_rerun_logged);
  }
}

// Live only: what the last re-run's music calls came to.
void ApplyRerun(u32 frame)
{
  if (!s_rerun.any || Rollback::IsResimulating())
    return;
  const RerunIntent r = std::exchange(s_rerun, RerunIntent{});
  const bool on = s_player.playing && !s_player.stopping;
  const char* did;
  if (r.start && on && s_player.id == r.id)
    did = "the same song is playing: a repeat of the first pass, nothing done";
  else if (r.start)
    did = "the player was not on that song: started";
  else if (on)
    did = "the player was still playing: stopped";
  else
    did = "the player was stopped or stopping already: a repeat, nothing done";
  NOTICE_LOG_FMT(ROLLBACK,
                 "Host music: after a re-run with {} music call(s), the last a {} at game frame {} "
                 "({:#x}); now game frame {}, player {:#x}{}{} at sample {}: {}",
                 r.calls, r.start ? "start" : "stop", r.frame, r.id, frame, s_player.id,
                 s_player.playing ? " playing" : " off", s_player.stopping ? " stopping" : "",
                 s_player.position, did);
  if (r.start && !(on && s_player.id == r.id))
    StartSong(r.id, r.fade, frame, "re-run's start");
  else if (!r.start && on)
    StopSong(r.fade, frame, "re-run's stop");
}

// Log 1. Loads don't run in re-runs, so these are live calls.
void NoteWait(u32 address, u32 frame, u32 arg1)
{
  const Clock::time_point now = Clock::now();
  if (address == PREPARE_BGM && arg1 != 0xFFFFFFFF)
  {
    s_wait = {true, arg1, frame, now, now, frame, 0};
    return;
  }
  if (!s_wait.armed)
    return;
  if (address == IS_PREPARED_BGM)
  {
    ++s_wait.checks;
    s_wait.last = now;
    s_wait.last_frame = frame;
    return;
  }
  if (address != START_BGM && address != PLAY_BGM)
    return;
  s_wait.armed = false;
  const double ready_ms =
      std::chrono::duration<double, std::milli>(s_wait.last - s_wait.start).count();
  const double start_ms = std::chrono::duration<double, std::milli>(now - s_wait.start).count();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Host music, music wait ({}): {:#x} prepared at game frame {}; ready at the "
                 "last of {} readiness checks, {:.0f} ms and {} game frames later; started at "
                 "game frame {}, {:.0f} ms after the prepare",
                 GetMode() == Mode::Host ? "host, the game's stream is never loaded" :
                                           "calibration, the game streams it from the disc",
                 s_wait.id, s_wait.frame, s_wait.checks, ready_ms,
                 s_wait.last_frame - s_wait.frame, frame, start_ms);
}

// --- Hooks. ---
// The hook replaced the first instruction: do it, then the guest goes on from the second.
void RunVanilla(const Core::CPUThreadGuard& guard, u32 address)
{
  auto& ppc = guard.GetSystem().GetPPCState();
  if (address == GET_BGM_ID)
  {
    ppc.gpr[0] = Read8(guard, ppc.gpr[3] + LOAD_FINISHED);  // lbz r0,0x6EF(r3)
  }
  else
  {
    // stwu r1,-N(r1)
    const u32 frame_size = (address == PLAY_BGM || address == PREPARE_BGM) ? 0x20 : 0x10;
    const u32 old_sp = ppc.gpr[1];
    PowerPC::MMU::HostWrite<u32>(guard, old_sp, old_sp - frame_size);
    ppc.gpr[1] = old_sp - frame_size;
  }
  ppc.npc = address + 4;
}

void Return(const Core::CPUThreadGuard& guard, std::optional<u32> r3)
{
  auto& ppc = guard.GetSystem().GetPPCState();
  if (r3)
    ppc.gpr[3] = *r3;
  ppc.npc = LR(ppc);
}
}  // namespace

Mode GetMode()
{
  static const Mode mode = [] {
    if (!SessionActive() || !GameplayRollback())
      return Mode::Off;
    const std::string v = GetEnv("ORCA_HOST_MUSIC");
    if (v.empty() || v == "1" || v == "on")
      return Mode::Host;
    if (v == "calibrate")
      return Mode::Calibrate;
    return Mode::Off;
  }();
  return mode;
}

bool On()
{
  return GetMode() != Mode::Off;
}

u64 GameOwnCalls()
{
  return s_fallbacks;
}

bool BenchSwitch()
{
  // The benchmark's own conditions (BenchRollback.cpp, Resolve), asked here without its one-time
  // decision: this can be called before the benchmark's first call.
  return Orca::TestBenchHostMusic() && GetMode() == Mode::Host && !Orca::Online::Enabled() &&
         Orca::UX::ReplayPlayback::Pending();
}

u64 MenuMusicSkipped()
{
  return s_menu_skipped;
}

u64 MenuMusicNotSkipped()
{
  return s_menu_not_skipped;
}

u64 StrayStreamFrames()
{
  return s_counts.stray_frames;
}

bool InMatch()
{
  return s_in_match;
}

bool Calibrating()
{
  return GetMode() == Mode::Calibrate;
}

bool MutesGameMusic()
{
  // Only in the match, where the host plays the song instead; menus keep the game's own music.
  return Calibrating() && s_in_match;
}

PlayState GetPlayState()
{
  return {s_player.playing, s_player.id, s_played_samples};
}

const char* ModeText()
{
  switch (GetMode())
  {
  case Mode::Host:
    return "1";
  case Mode::Calibrate:
    return "calibrate";
  default:
    return "0";
  }
}

void OnDisc(const std::string& path)
{
  if (path.empty())
    return;
  std::lock_guard lock(s_mutex);
  s_disc_path = path;
}

void Hook(const Core::CPUThreadGuard& guard, u32 address)
{
  auto& ppc = guard.GetSystem().GetPPCState();
  const u32 sys = ppc.gpr[3];
  ++s_hook_calls;
  const bool ours = On() && sys == Read32(guard, SND_SYSTEM_POINTER) && sys != 0 &&
                    Orca::UX::ReadSceneName(Orca::UX::GuardMemory(guard)) == "scMelee";
  if (!ours)
  {
    // ORCA_TEST_BENCH_HOST_MUSIC=1 (TEST ONLY; false unless set, see BenchSwitch): replay playback
    // goes from the main menu straight to the fight, so the menu song's sound is still in the
    // music handle when the match prepares its song, and every music call of the match is then
    // left to the game (the fallback below): the game streams the song. A live fight comes
    // through the character and stage screens, the menu song is stopped there and the handle is
    // empty. Here the calls that can put a sound into the handle outside the match (playBGM,
    // prepareBGM) are answered as the game answers them with its music off and an empty handle,
    // so no song ever enters the handle and the match takes the host's way, as live. The other
    // four functions run the game's own code (with an empty handle they start nothing).
    if ((address == PLAY_BGM || address == PREPARE_BGM) && BenchSwitch() && sys != 0 &&
        sys == Read32(guard, SND_SYSTEM_POINTER))
    {
      if (Read32(guard, sys + BGM_HANDLE) != 0)
      {
        if (++s_menu_not_skipped <= 20)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "Host music, benchmark switch: WARNING: the music handle holds a sound "
                         "at {:08x} outside the match, game frame {}; the game's own code runs",
                         address, GameFrame(guard));
        }
        RunVanilla(guard, address);
        return;
      }
      if (++s_menu_skipped <= 20)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music, benchmark switch (TEST ONLY): {} of song {:#x} outside the "
                       "match at game frame {} is answered as with the game's music off; no song "
                       "enters the music handle ({} such calls so far)",
                       address == PLAY_BGM ? "playBGM" : "prepareBGM", ppc.gpr[4],
                       GameFrame(guard), s_menu_skipped);
      }
      // Both functions, music off, empty handle (decomp snd_system.cpp; the host cases below):
      // not loaded: false; the same id: true; else the id is cleared and the answer is false.
      if (Read8(guard, sys + LOAD_FINISHED) == 0)
        return Return(guard, 0);
      if (ppc.gpr[4] == Read32(guard, sys + BGM_ID))
        return Return(guard, 1);
      PowerPC::MMU::HostWrite<u32>(guard, 0xFFFFFFFF, sys + BGM_ID);
      return Return(guard, 0);
    }
    RunVanilla(guard, address);
    return;
  }
  const u32 frame = GameFrame(guard);
  const bool load_finished = Read8(guard, sys + LOAD_FINISHED) != 0;
  const bool enabled = Read8(guard, sys + BGM_ENABLE) != 0;
  const u32 bgm_id = Read32(guard, sys + BGM_ID);
  const u32 arg1 = ppc.gpr[4], arg2 = ppc.gpr[5], arg3 = ppc.gpr[6];
  if (!Rollback::IsResimulating())
  {
    ApplyRerun(frame);
    NoteWait(address, frame, arg1);
  }

  if (Calibrating())
  {
    // The game's own music runs as always (muted on the speakers); the host follows it.
    if (load_finished && enabled)
    {
      if (address == PREPARE_BGM && arg1 != 0xFFFFFFFF)
        Prepare(arg1, frame);
      else if (address == START_BGM && bgm_id != 0xFFFFFFFF)
        CmdStart(bgm_id, arg2, frame, "start");
      else if (address == PLAY_BGM && arg1 != 0xFFFFFFFF && arg1 != bgm_id)
        CmdStart(arg1, arg2, frame, "play");
      else if (address == STOP_BGM)
        CmdStop(arg1, frame, "stop");
    }
    RunVanilla(guard, address);
    return;
  }

  // Host mode. A sound still in the music handle (a song vanilla started) keeps vanilla's way.
  if (Read32(guard, sys + BGM_HANDLE) != 0)
  {
    if (++s_fallbacks <= 20)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: the music handle still holds a sound at {:08x}, game frame {}; "
                     "the game's own code runs",
                     address, frame);
    }
    RunVanilla(guard, address);
    return;
  }
  const auto write_id = [&](u32 id) { PowerPC::MMU::HostWrite<u32>(guard, id, sys + BGM_ID); };
  // Each case is the decomp's function (src/sora/snd/snd_system.cpp) with an empty handle, the
  // handle's sound replaced by the host player. Guest memory changes exactly as vanilla's would.
  switch (address)
  {
  case PREPARE_BGM:
  {
    if (!load_finished)
      return Return(guard, 0);
    if (arg1 == bgm_id)
      return Return(guard, 1);
    // An empty handle: vanilla's cut of the old sound touches only the id.
    write_id(0xFFFFFFFF);
    if (!enabled || arg1 == 0xFFFFFFFF)
      return Return(guard, 0);
    write_id(arg1);
    Prepare(arg1, frame);
    return Return(guard, 1);
  }
  case IS_PREPARED_BGM:
    // Vanilla: true with the music off, else whether the handle's sound is prepared. The host
    // song is "prepared" as soon as the id is in: the match never waits on it.
    return Return(guard, (!enabled || bgm_id != 0xFFFFFFFF) ? 1 : 0);
  case START_BGM:
    if (load_finished && enabled && bgm_id != 0xFFFFFFFF)
      CmdStart(bgm_id, arg2, frame, "start");
    return Return(guard, std::nullopt);
  case PLAY_BGM:
  {
    if (!load_finished)
      return Return(guard, 0);
    if (arg1 == bgm_id)
      return Return(guard, 1);
    if (bgm_id != 0xFFFFFFFF && arg3 != 0 && enabled)
      CmdStop(0, frame, "cut");
    write_id(0xFFFFFFFF);
    if (arg1 == 0xFFFFFFFF || !enabled)
      return Return(guard, 0);
    // A new sound in the handle takes the old one's place. Not when it is the song already
    // playing (the guest's id can be behind the player only after a rollback): that would
    // restart it.
    if (s_player.playing && !s_player.stopping && s_player.id != arg1)
      CmdStop(0, frame, "replace");
    write_id(arg1);
    if (!Rollback::IsResimulating())
      s_player.prepared = arg1;
    CmdStart(arg1, arg2, frame, "play");
    return Return(guard, 1);
  }
  case STOP_BGM:
    if (load_finished && enabled)
    {
      CmdStop(arg1, frame, "stop");
      write_id(0xFFFFFFFF);
    }
    return Return(guard, std::nullopt);
  case GET_BGM_ID:
    // Vanilla would clear the id here because the handle is empty; the host song stands in for
    // the handle's sound, so the id stays (WarioWare reads it every frame).
    return Return(guard, load_finished ? bgm_id : 0xFFFFFFFF);
  default:
    RunVanilla(guard, address);
    return;
  }
}

// A guest pointer into MEM1 (0x8...) or MEM2 (0x9...): Brawl's sound heap is in MEM2.
bool GuestPointer(u32 p)
{
  return p != 0 && ((p >> 28) == 8 || (p >> 28) == 9);
}

void Frame(const Core::CPUThreadGuard& guard, bool resimulating)
{
  if (!On() || resimulating)
    return;
  FlushThreadLogs();
  const bool in_match = Orca::UX::ReadSceneName(Orca::UX::GuardMemory(guard)) == "scMelee";
  const u32 frame = GameFrame(guard);
  s_game_frame = frame;
  if (in_match != s_in_match)
  {
    s_in_match = in_match;
    if (in_match)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Host music ({}): match scene at game frame {}",
                     Calibrating() ? "calibration" : "host", frame);
      s_cal = {};
      s_counts = {};
      s_factors = {};
    }
    else
    {
      LogMatchCounts("match end");
      s_in_play.store(false);
      if (s_player.playing)
        StopSong(CUT_FADE_FRAMES, frame, "left the match:");
      s_player.prepared = 0xFFFFFFFF;
      s_player.stopped_id = 0xFFFFFFFF;
      if (Calibrating() && s_cal.frames)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music calibration, match end: {} audio frames compared, mean "
                       "difference {:+.2f} dB, largest {:.2f} dB, {} frames off by more than "
                       "{:.2f} dB",
                       s_cal.frames, s_cal.sum_db / s_cal.frames, s_cal.max_db, s_cal.off_frames,
                       CAL_TOLERANCE_DB);
      }
    }
  }
  // Check 2: once the whole set is decoded and the song has started, say which came first.
  if (s_set.armed && !s_set.logged && s_set.start_at)
  {
    if (const auto done = FamilyDone())
    {
      s_set.logged = true;
      const double after_prepare =
          std::chrono::duration<double, std::milli>(*done - s_set.prepared_at).count();
      const double before_start =
          std::chrono::duration<double, std::milli>(*s_set.start_at - *done).count();
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: {}the match's song set ({:#x} and {} other(s)) was decoded "
                     "{:.0f} ms after the prepare, {:.0f} ms {} the song's start",
                     before_start < 0 ? "WARNING: " : "", s_set.id, s_set.count - 1,
                     after_prepare, std::abs(before_start), before_start < 0 ? "after" : "before");
    }
  }
  if (!in_match)
    return;
  const u32 sys = Read32(guard, SND_SYSTEM_POINTER);
  if (!GuestPointer(sys))
  {
    static bool s_warned = false;
    if (!s_warned)
    {
      s_warned = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: WARNING: g_sndSystem is {:08x} at game frame {}; the music "
                     "volume, ducking and pause fade can't be read",
                     sys, frame);
    }
    return;
  }
  const float volume = ReadF32(guard, sys + BGM_VOLUME);
  const float duck = ReadF32(guard, sys + BGM_DUCK);
  const float fade = ReadF32(guard, sys + BGM_FADE);
  const float balance = ReadF32(guard, sys + BGM_BALANCE);
  const float fields = volume * duck * fade * balance;
  if (!s_player.fields_seen || fields != s_player.fields)
  {
    // A duck change fades as the game's: to 0 over 0x2D, to 0.2 over 6, back to 1 over 0x2D.
    // Other fields (pause fade, volume, balance) are set with 0 frames.
    u32 frames = 0;
    if (s_player.fields_seen && duck != s_player.duck)
    {
      frames = duck >= 1.0f ? DUCK_RELEASE_FRAMES :
               duck <= 0.0f ? DUCK_MUTE_FRAMES :
                              DUCK_LOWER_FRAMES;
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Host music: music volume {:.3f} (volume {:.3f} duck {:.3f} pause fade {:.3f} "
                   "balance {:.3f}) at game frame {}, over {} audio frames",
                   fields, volume, duck, fade, balance, frame, frames);
    s_player.ext.Set(fields, frames);
    s_host_ramp = {true, frame, frames, fields};
    s_player.fields = fields;
    s_player.duck = duck;
    s_player.fields_seen = true;
  }
  // Log 6: the game's own music sound, when the handle holds one (calibration; in host mode only
  // a vanilla fallback). Logged when a factor or a ramp's target or length changes.
  if (const u32 sound = Read32(guard, sys + BGM_HANDLE); GuestPointer(sound))
  {
    const auto move = [&](u32 at) {
      MoveSeen m;
      m.origin = ReadF32(guard, sound + at);
      m.target = ReadF32(guard, sound + at + 4);
      m.frames = static_cast<s32>(Read32(guard, sound + at + 8));
      m.counter = static_cast<s32>(Read32(guard, sound + at + 12));
      return m;
    };
    Factors f;
    f.sound = sound;
    f.init = ReadF32(guard, sound + BS_INIT_VOLUME);
    const u32 player = Read32(guard, sound + BS_PLAYER);
    if (GuestPointer(player))
    {
      f.player = ReadF32(guard, player + SP_VOLUME);
      f.player_main_out = ReadF32(guard, player + SP_MAIN_OUT);
    }
    f.ext_player = Read32(guard, sound + BS_EXT_PLAYER);
    f.ambient = ReadF32(guard, sound + BS_AMBIENT_VOLUME);
    f.main_out = ReadF32(guard, sound + BS_MAIN_OUT);
    f.fade = move(BS_FADE);
    f.pause_fade = move(BS_PAUSE_FADE);
    f.ext = move(BS_EXT_MOVE);
    f.pause = Read8(guard, sound + BS_PAUSE_FLAG);
    f.fade_out = Read8(guard, sound + BS_FADE_OUT_FLAG);
    // Check 4: a new fade on the game's music (its SetVolume ramp) next to the host's choice.
    if (Calibrating() && s_factors.sound == sound && !f.ext.SameRamp(s_factors.ext))
    {
      const bool host_now = s_host_ramp.set && frame - s_host_ramp.frame <= 1;
      const bool match = host_now && s_host_ramp.frames == static_cast<u32>(f.ext.frames) &&
                         std::abs(s_host_ramp.target - f.ext.target) < 1e-3f;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music fade check at game frame {}: game to {:.3f} over {} audio "
                     "frames, host {}{}",
                     frame, f.ext.target, f.ext.frames,
                     host_now ? fmt::format("to {:.3f} over {} audio frames", s_host_ramp.target,
                                            s_host_ramp.frames) :
                                std::string("made no change this frame"),
                     match ? " (same)" : " (DIFFERENT)");
    }
    if (!f.Same(s_factors))
    {
      const auto ramp = [](const MoveSeen& m) {
        return fmt::format("{:.3f} (to {:.3f} over {} audio frames, {} done)", m.Value(),
                           m.target, m.frames, m.counter);
      };
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music, game's music sound {:08x} at game frame {}: initial volume "
                     "{:.3f}, player volume {:.3f}, external player {:08x}, set volume {}, fade "
                     "{}, pause fade {}, ambient volume {:.3f}, main out {:.3f} (player's "
                     "{:.3f}), paused {}, fading out {}; product {:.4f}",
                     sound, frame, f.init, f.player, f.ext_player, ramp(f.ext), ramp(f.fade),
                     ramp(f.pause_fade), f.ambient, f.main_out, f.player_main_out, f.pause,
                     f.fade_out,
                     f.init * f.player * f.ext.Value() * f.fade.Value() * f.pause_fade.Value() *
                         f.ambient);
      s_factors = f;
    }
  }
  // A rollback can take back a start or a stop: the guest's music id says which song should be
  // on. (A prepared song isn't started yet: its id is in, but nothing should play.)
  const u32 bgm_id = Read32(guard, sys + BGM_ID);
  ApplyRerun(frame);
  // The player on a song the game no longer names: a start a rollback took back, with another
  // song's id in its place. Not handled (the id alone can't tell a prepared song from a started
  // one); said, so a run shows whether it ever happens.
  if (s_player.playing && !s_player.stopping && bgm_id != 0xFFFFFFFF && bgm_id != s_player.id)
  {
    static u32 s_said = 0;
    if (++s_said <= 20)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: WARNING: at game frame {} the player plays {:#x} and the game's "
                     "music id is {:#x}",
                     frame, s_player.id, bgm_id);
    }
  }
  if (s_player.playing && !s_player.stopping && bgm_id == 0xFFFFFFFF)
  {
    StopSong(CUT_FADE_FRAMES, frame, "rollback took the song back:");
  }
  else if (bgm_id != 0xFFFFFFFF && bgm_id == s_player.stopped_id &&
           (!s_player.playing || s_player.stopping) && !Calibrating())
  {
    const u64 at = s_player.stopped_position;
    StartSong(bgm_id, CUT_FADE_FRAMES, frame, "rollback took the stop back; resume");
    s_player.position = at;
  }
}

bool MixAudioFrame(std::span<int, 96> minus_left, std::span<int, 96> minus_right)
{
  const bool calibrating = Calibrating();
  const double game_left = s_cal.game_left, game_right = s_cal.game_right;
  const u32 game_voices = s_cal.voices;
  const std::array<VoiceMix, 4> voice_mix = s_voice_mix;
  const u32 voice_mix_count = std::min<u32>(s_voice_mix_count, static_cast<u32>(voice_mix.size()));
  s_cal.game_left = s_cal.game_right = 0;
  s_cal.voices = 0;
  s_voice_mix_count = 0;
  // Log 4: in host mode the game shouldn't stream match music at all.
  if (GetMode() == Mode::Host && s_in_match && game_voices)
  {
    ++s_counts.stray_frames;
    if (s_counts.stray_logged < 10 || s_counts.stray_frames % 1000 == 0)
    {
      ++s_counts.stray_logged;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: WARNING: {} game music stream voice(s) running in the match "
                     "(host mode) near game frame {}, voice {:08x}; the game streamed music after "
                     "all ({} such audio frames this match)",
                     game_voices, s_game_frame, voice_mix[0].pb, s_counts.stray_frames);
    }
  }
  if (!On() || !s_player.playing)
    return false;
  // Log 3: re-run audio frames neither play nor advance the music.
  if (Rollback::IsResimulating())
  {
    ++s_counts.rerun_frames;
    return false;
  }
  Player& p = s_player;
  if (!p.song)
  {
    p.song = Kept(p.id);
    if (!p.song)
    {
      p.late_samples += FRAME_SAMPLES;
      return false;
    }
    if (p.late_samples)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music: {:#x} was decoded {:.0f} ms after its start; it starts there",
                     p.id, p.late_samples / 32.0);
      p.position = p.late_samples;
    }
  }
  const Song& song = *p.song;
  if (song.samples == 0)
  {
    p.playing = false;
    return false;
  }
  const float trim = Trim();
  const float g0 = song.gain * p.ext.value * p.fade.value * trim;
  p.ext.Step();
  p.fade.Step();
  const float g1 = song.gain * p.ext.value * p.fade.value * trim;

  if (calibrating)
  {
    // Game: each music voice's volume times its main mix, at the frame's start. Host: g0 on
    // the left from channel 0, on the right from channel 1 (the model to check).
    if (game_voices && !s_cal.voice_logged)
    {
      s_cal.voice_logged = true;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music calibration: {} game music voice(s); game gain L {:.4f} R "
                     "{:.4f}, host {:.4f} (sound {}/127, track {}/127, fields {:.3f}, fade "
                     "{:.3f})",
                     game_voices, game_left, game_right, g0, song.sound_volume,
                     song.track_volume, p.ext.value, p.fade.value);
      // Log 5: each voice's own mix, for the stereo split and any effect send.
      for (u32 v = 0; v < voice_mix_count; ++v)
      {
        const VoiceMix& m = voice_mix[v];
        const auto f = [](u16 x) { return x / 32768.0; };
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music calibration: game voice {:08x}: volume {:.4f}, main L {:.4f} "
                       "R {:.4f}, aux A L {:.4f} R {:.4f}, aux B L {:.4f} R {:.4f}",
                       m.pb, f(m.volume), f(m.main_left), f(m.main_right), f(m.aux_a_left),
                       f(m.aux_a_right), f(m.aux_b_left), f(m.aux_b_right));
      }
    }
    if (game_voices && g0 > 0 && game_left + game_right > 0)
    {
      const double host = g0;
      const double d = Db(host, (game_left + game_right) / 2.0);
      ++s_cal.frames;
      s_cal.sum_db += d;
      s_cal.max_db = std::max(s_cal.max_db, std::abs(d));
      const bool off = std::abs(d) > CAL_TOLERANCE_DB;
      if (off)
        ++s_cal.off_frames;
      if (off != s_cal.off)
      {
        s_cal.off = off;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music calibration at game frame {}: host {} the game's gain (game "
                       "L {:.4f} R {:.4f}, host {:.4f}, {:+.2f} dB; fields {:.3f}, fade {:.3f})",
                       s_game_frame, off ? "leaves" : "is back at", game_left, game_right, host,
                       d, p.ext.value, p.fade.value);
      }
      if (++s_cal.since_summary >= CAL_SUMMARY_FRAMES)
      {
        s_cal.since_summary = 0;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Host music calibration: {} audio frames, mean {:+.2f} dB, largest "
                       "{:.2f} dB, {} off; now game L {:.4f} R {:.4f}, host {:.4f}",
                       s_cal.frames, s_cal.sum_db / s_cal.frames, s_cal.max_db,
                       s_cal.off_frames, game_left, game_right, host);
      }
    }
  }

  const bool audible = Orca::Music::On();
  u32 advanced = 0;
  for (u32 i = 0; i < FRAME_SAMPLES; ++i)
  {
    if (p.position >= song.samples)
    {
      if (!song.loops)
      {
        p.playing = false;
        NOTICE_LOG_FMT(ROLLBACK, "Host music: {:#x} ended", p.id);
        break;
      }
      p.position = song.loop_start + (p.position - song.samples);
      if (p.position >= song.samples)
        p.position = song.loop_start;
    }
    if (audible)
    {
      const float g = g0 + (g1 - g0) * static_cast<float>(i + 1) / FRAME_SAMPLES;
      const s16 l = song.pcm[std::size_t(p.position) * 2];
      const s16 r = song.pcm[std::size_t(p.position) * 2 + 1];
      minus_left[i] -= static_cast<int>(std::lround(l * g));
      minus_right[i] -= static_cast<int>(std::lround(r * g));
    }
    ++p.position;
    ++advanced;
  }
  s_played_samples += advanced;
  // Logs 2 and 3: music played against wall time. 32000 samples a second is real time.
  ++s_counts.live_frames;
  {
    const Clock::time_point now = Clock::now();
    if (!s_real.on)
    {
      s_real.on = true;
      s_real.start = now;
    }
    s_real.samples += advanced;
    if (++s_real.since >= CAL_SUMMARY_FRAMES)
    {
      s_real.since = 0;
      const double wall = std::chrono::duration<double>(now - s_real.start).count();
      const double music = s_real.samples / 32000.0;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Host music real time: {:#x} played {:.2f} s of music in {:.2f} s ({:.4f} "
                     "of real time); this match {} audio frames live, {} re-run audio frames "
                     "skipped",
                     p.id, music, wall, wall > 0 ? music / wall : 0.0, s_counts.live_frames,
                     s_counts.rerun_frames);
    }
  }
  if (p.stopping && p.fade.left == 0 && p.fade.value <= 0.0f)
  {
    p.playing = false;
    p.stopping = false;
  }
  return audible;
}

void NoteGameVoice(const VoiceMix& voice)
{
  const double v = voice.volume / 32768.0;
  s_cal.game_left += v * (voice.main_left / 32768.0);
  s_cal.game_right += v * (voice.main_right / 32768.0);
  ++s_cal.voices;
  if (s_voice_mix_count < s_voice_mix.size())
    s_voice_mix[s_voice_mix_count] = voice;
  ++s_voice_mix_count;
}
}  // namespace Orca::HostMusic
