// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Music.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

#include "Common/Logging/Log.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/UX.h"

namespace Orca::Music
{
namespace
{
std::atomic<bool>& OnFlag()
{
  static std::atomic<bool> on{Orca::GetEnv("ORCA_MUSIC") != "off"};
  return on;
}

constexpr u32 Physical(u32 address)
{
  return address & 0x1FFFFFFF;
}

void PutBE16(u8* out, s32 value)
{
  const s16 sample = static_cast<s16>(std::clamp<s32>(value, -32768, 32767));
  out[0] = static_cast<u8>(static_cast<u16>(sample) >> 8);
  out[1] = static_cast<u8>(static_cast<u16>(sample) & 0xFF);
}
}

bool Supported()
{
  const auto* profile = ActiveProfile();
  const bool brawl_disc = profile &&
      (profile->IsLauncher() ? profile->disc : profile->game_id) == "RSBE01";
  return brawl_disc || Orca::UX::Game().Describe().music;
}

std::atomic<bool>& StartUpHold()
{
  static std::atomic<bool> hold{Orca::SessionActive()};
  return hold;
}

std::atomic<bool>& MenuSongHold()
{
  static std::atomic<bool> hold{false};
  return hold;
}

bool On()
{
  return OnFlag().load(std::memory_order_relaxed) &&
         !StartUpHold().load(std::memory_order_relaxed) &&
         !MenuSongHold().load(std::memory_order_relaxed);
}

void SetMenuSongHold(bool hold)
{
  if (MenuSongHold().exchange(hold, std::memory_order_relaxed) != hold)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Music: {}", hold ? "held while the menu song is still the game's "
                                                 "current song" :
                                                 "the menu song hold is over");
  }
}

std::atomic<bool>& MenuSongWait()
{
  static std::atomic<bool> wait{false};
  return wait;
}

void NoteScene(std::string_view scene)
{
  static constexpr std::array<std::string_view, 6> START_UP_SCENES = {
      "", "scStrap", "scMemoryChange", "scBoot", "scTitle", "muMenuMain"};
  if (std::ranges::find(START_UP_SCENES, scene) != START_UP_SCENES.end())
    return;
  if (!StartUpHold().load(std::memory_order_relaxed))
    return;
  if (scene == "scSelctCharacter")
  {
    if (!MenuSongWait().exchange(true, std::memory_order_relaxed))
      NOTICE_LOG_FMT(ROLLBACK, "Music: the start-up silence waits for the menu song at {}", scene);
    return;
  }
  MenuSongWait().store(false, std::memory_order_relaxed);
  if (StartUpHold().exchange(false, std::memory_order_relaxed))
    NOTICE_LOG_FMT(ROLLBACK, "Music: the start-up silence ends at {}", scene);
}

bool WaitingForMenuSong()
{
  return MenuSongWait().load(std::memory_order_relaxed);
}

void NoteMenuSong(bool playing)
{
  constexpr int FRAMES_AFTER_SONG_STARTS = 3;
  constexpr int MOST_FRAMES_WAITED = 240;
  static int s_frames_waited = 0;
  static int s_frames_playing = 0;
  if (!MenuSongWait().load(std::memory_order_relaxed))
    return;
  ++s_frames_waited;
  s_frames_playing = playing ? s_frames_playing + 1 : 0;
  if (s_frames_playing < FRAMES_AFTER_SONG_STARTS && s_frames_waited < MOST_FRAMES_WAITED)
    return;
  MenuSongWait().store(false, std::memory_order_relaxed);
  if (StartUpHold().exchange(false, std::memory_order_relaxed))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Music: the start-up silence ends {} frames into the character "
                             "select ({})",
                   s_frames_waited,
                   s_frames_playing >= FRAMES_AFTER_SONG_STARTS ? "the menu song is playing" :
                                                                  "the wait ran out");
  }
}

void SetOn(bool on)
{
  if (OnFlag().exchange(on, std::memory_order_relaxed) != on)
    NOTICE_LOG_FMT(ROLLBACK, "Music: {} on this machine", on ? "on" : "off");
}

Frame MixFrame(std::span<const int, FRAME_SAMPLES> main_left,
               std::span<const int, FRAME_SAMPLES> main_right,
               std::span<const int, FRAME_SAMPLES> music_left,
               std::span<const int, FRAME_SAMPLES> music_right,
               std::span<const u16, FRAME_SAMPLES> ramp)
{
  Frame out{};
  for (std::size_t i = 0; i < FRAME_SAMPLES; ++i)
  {
    const s64 left = (s64(main_left[i]) - music_left[i]) * ramp[i] >> 15;
    const s64 right = (s64(main_right[i]) - music_right[i]) * ramp[i] >> 15;
    PutBE16(&out[4 * i], static_cast<s32>(std::clamp<s64>(right, -32768, 32767)));
    PutBE16(&out[4 * i + 2], static_cast<s32>(std::clamp<s64>(left, -32768, 32767)));
  }
  return out;
}

bool StreamVoices::IsMusic(u32 pb, u16 is_stream, u32 loop, u32 end, u32 current)
{
  Ring* ring = nullptr;
  for (Ring& r : m_rings)
  {
    if (r.used && r.pb == pb)
      ring = &r;
  }
  if (IsMusicVoice(is_stream))
  {
    if (!ring)
    {
      ring = &m_rings[m_next];
      m_next = (m_next + 1) % KEPT;
    }
    *ring = Ring{pb, std::min(loop, end), std::max(loop, end), true};
    return true;
  }
  if (!ring)
    return false;
  if (current >= ring->low && current <= ring->high)
    return true;
  *ring = Ring{};
  return false;
}

void StreamVoices::Clear()
{
  m_rings = {};
  m_next = 0;
}

void Shadow::Put(u32 address, const Frame& written, const Frame& quiet)
{
  Entry& e = m_entries[m_next];
  m_next = (m_next + 1) % KEPT;
  e.address = Physical(address);
  e.used = true;
  e.written = written;
  e.quiet = quiet;
}

const u8* Shadow::Find(u32 address, const u8* ram)
{
  if (++m_reads % (1u << 17) == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Music: off, {} of {} AI blocks played without it", m_quiet_reads,
                   m_reads);
  }
  address = Physical(address);
  for (std::size_t n = 1; n <= KEPT; ++n)
  {
    const Entry& e = m_entries[(m_next + KEPT - n) % KEPT];
    if (!e.used || address < e.address || address - e.address > FRAME_BYTES - DMA_BYTES)
      continue;
    const std::size_t offset = address - e.address;
    if (std::memcmp(ram, &e.written[offset], DMA_BYTES) == 0)
    {
      ++m_quiet_reads;
      return &e.quiet[offset];
    }
  }
  return nullptr;
}

void Shadow::Clear()
{
  m_entries = {};
  m_next = 0;
  m_reads = 0;
  m_quiet_reads = 0;
}

Shadow& GetShadow()
{
  static Shadow shadow;
  return shadow;
}
}
