// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/LoadCover.h"

#include <atomic>
#include <mutex>
#include <utility>

#include "AudioCommon/AudioCommon.h"
#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/System.h"

namespace Orca::UX::LoadCover
{
namespace
{
std::mutex s_mutex;
std::atomic<bool> s_active{false};
std::string s_text;
std::string s_note;
bool s_was_muted = false;
bool s_muting = false;
int s_frames = 0;
int s_limit = 0;
std::atomic<bool> s_play_scene_seen{false};
}

void Begin(std::string text, int limit_frames, std::string note)
{
  std::lock_guard lock(s_mutex);
  s_active = true;
  if (!s_muting)
  {
    s_muting = true;
    s_was_muted = Config::Get(Config::MAIN_AUDIO_MUTED);
    Config::SetCurrent(Config::MAIN_AUDIO_MUTED, true);
  }
  s_text = std::move(text);
  s_frames = 0;
  s_limit = limit_frames;
  s_note = std::move(note);
  SetJoinCard(s_text, s_note, true);
}

void RestoreSound(Core::System& system)
{
  if (!s_muting)
    return;
  s_muting = false;
  Config::SetCurrent(Config::MAIN_AUDIO_MUTED, s_was_muted);
  AudioCommon::UpdateSoundStream(system);
}

void End(Core::System& system, const char* why)
{
  std::lock_guard lock(s_mutex);
  const bool was_active = s_active.exchange(false);
  const bool was_muting = s_muting;
  if (!was_active && !was_muting)
    return;
  if (was_active)
    ClearJoinCard();
  RestoreSound(system);
  NOTICE_LOG_FMT(ROLLBACK, "Load cover: lifted after {} frames: {}", s_frames, why);
}

void Lift(const char* why)
{
  std::lock_guard lock(s_mutex);
  if (!s_active.exchange(false))
    return;
  ClearJoinCard();
  NOTICE_LOG_FMT(ROLLBACK, "Load cover: picture lifted after {} frames, still muted: {}", s_frames,
                 why);
}

void Unmute(Core::System& system, const char* why)
{
  std::lock_guard lock(s_mutex);
  if (!s_muting || s_active)
    return;
  RestoreSound(system);
  NOTICE_LOG_FMT(ROLLBACK, "Load cover: sound back: {}", why);
}

bool Muting()
{
  std::lock_guard lock(s_mutex);
  return s_muting;
}

void SetNote(std::string note)
{
  std::lock_guard lock(s_mutex);
  if (!s_active || note == s_note)
    return;
  s_note = std::move(note);
  SetJoinCard(s_text, s_note, true);
}

bool Active()
{
  return s_active;
}

void NotePlayScene()
{
  if (!s_play_scene_seen.exchange(true))
    NOTICE_LOG_FMT(ROLLBACK, "Load cover: controls unlocked, the players are past the menus");
}

bool PlaySceneSeen()
{
  return s_play_scene_seen;
}

std::string Text()
{
  std::lock_guard lock(s_mutex);
  return s_text;
}

void Tick(Core::System& system)
{
  bool expired = false;
  {
    std::lock_guard lock(s_mutex);
    if (!s_active)
      return;
    expired = s_limit > 0 && ++s_frames > s_limit;
  }
  if (expired)
    End(system, "it took too long");
}
}
