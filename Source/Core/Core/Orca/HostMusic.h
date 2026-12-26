// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

// Host-side match music (port guide, "Host-side match music"). In a match (scMelee) Brawl's music
// functions on g_sndSystem are replaced: the song is never streamed from the emulated disc, the
// emulator decodes its .brstm itself and mixes it into this machine's speakers, after the game's
// own master volume. Guest memory sees what vanilla would (the music id in sndSystem), but no
// stream voice, no stream disc reads and nothing the rollback has to rewind.
//
// ORCA_HOST_MUSIC: unset or "1" host music; "0" off; "calibrate" leaves Brawl's music as it is (muted on the
// speakers) and plays the host music next to it, logging the game's music gain against the host's
// every audio frame, so the host's volume chain can be checked to be the game's. Both modes hook
// the music functions (Replace hooks change emulated timing), so every peer needs the same
// setting; it is in the room's compatibility key.

#pragma once

#include <span>
#include <string>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::HostMusic
{
// sndSystem (decomp: include/snd/snd_system.h) and its music functions, rev 2.
inline constexpr u32 SND_SYSTEM_POINTER = 0x805A01D0;  // g_sndSystem
inline constexpr u32 BGM_HANDLE = 0x6E0;   // nw4r::snd::SoundHandle: BasicSound* first
inline constexpr u32 BGM_ID = 0x6E4;
inline constexpr u32 BGM_ENABLE = 0x6EC;   // bool
inline constexpr u32 LOAD_FINISHED = 0x6EF;  // bool
inline constexpr u32 BGM_VOLUME = 0x700;   // f32
inline constexpr u32 BGM_DUCK = 0x704;     // f32: 1, 0.2 or 0 under announcer voices
inline constexpr u32 BGM_FADE = 0x708;     // f32: 0.5 while paused
inline constexpr u32 BGM_BALANCE = 0x714;  // f32

inline constexpr u32 PLAY_BGM = 0x80073DB0;  // playBGM(id, fade, interrupt)
inline constexpr u32 PLAY_BGM_WORD = 0x9421FFE0;
inline constexpr u32 STOP_BGM = 0x80073F84;  // stopBGM(fade)
inline constexpr u32 STOP_BGM_WORD = 0x9421FFF0;
inline constexpr u32 GET_BGM_ID = 0x80073FE8;  // getBGMId()
inline constexpr u32 GET_BGM_ID_WORD = 0x880306EF;
inline constexpr u32 PREPARE_BGM = 0x80074018;  // prepareBGM(id, cut)
inline constexpr u32 PREPARE_BGM_WORD = 0x9421FFE0;
inline constexpr u32 IS_PREPARED_BGM = 0x80074184;  // isPreparedBGM(id)
inline constexpr u32 IS_PREPARED_BGM_WORD = 0x9421FFF0;
inline constexpr u32 START_BGM = 0x800741EC;  // startBGM(id, fadeInFrames)
inline constexpr u32 START_BGM_WORD = 0x9421FFF0;

enum class Mode
{
  Off,
  Host,
  Calibrate,
};

// Read once. Needs an online session in gameplay-rollback mode, like the other timing switches.
Mode GetMode();
bool On();
const char* ModeText();
// How many music calls of a match were left to the game's own code since boot because the music
// handle still held a sound (host mode; "the music handle still holds a sound" lines). Over 0:
// the game streams music itself. CPU thread. Read by the one-copy rollback benchmark (TEST ONLY).
u64 GameOwnCalls();
// ORCA_TEST_BENCH_HOST_MUSIC=1 (TEST ONLY, 2026-12-25; the sound rollback crash test). OFF unless
// set; needs host mode, ORCA_TEST_BENCH_ROLLBACK, a pending replay playback and no online play.
// With it, playBGM and prepareBGM outside the match are answered as the game answers them with
// its music off, so the menu song never enters the music handle and the match's music calls take
// the host's way, as in a live fight (GameOwnCalls() stays 0). What still differs from live: the
// menu song was never played at all (live: played, then stopped before the match).
bool BenchSwitch();
u64 MenuMusicSkipped();     // such calls answered
u64 MenuMusicNotSkipped();  // such calls left to the game: the handle held a sound after all
// Audio frames of this match with a game music stream voice running (host mode; needs Frame).
u64 StrayStreamFrames();
// Frame has seen the match scene (the benchmark's playback calls Frame only with the switch).
bool InMatch();

void OnDisc(const std::string& path);

// The six hooks (HLE_Misc), one entry point: the hook address says which function it is.
void Hook(const Core::CPUThreadGuard& guard, u32 address);

// Each frame boundary: reads the scene and the music fields. Live frames only.
void Frame(const Core::CPUThreadGuard& guard, bool resimulating);

// AXWii, once per audio frame (96 samples, 3 ms), before the speaker frame is made: adds the host
// music to the speaker mix (as a negative "minus", Orca/Music.h's speaker split). Does nothing in
// re-run frames, so the music keeps real time. Returns whether anything was added.
bool MixAudioFrame(std::span<int, 96> minus_left, std::span<int, 96> minus_right);

// The game's running music stream voices this audio frame (AX voice volume and mixer volumes,
// 0x8000 = 1), from AXWii::ProcessPBList. Calibration compares them with the host's gain; in
// host mode one in a match means the game streamed music after all (logged).
struct VoiceMix
{
  u32 pb = 0;
  u16 volume = 0;
  u16 main_left = 0, main_right = 0;
  u16 aux_a_left = 0, aux_a_right = 0;
  u16 aux_b_left = 0, aux_b_right = 0;
};
void NoteGameVoice(const VoiceMix& voice);
bool Calibrating();
// Calibration in a match: the game's music is kept off the speakers (the host's plays instead).
bool MutesGameMusic();
// The player now (CPU thread): playing, its song, and samples played since boot (a whole audio
// frame, 96, per live audio frame while it plays; re-run frames add none).
struct PlayState
{
  bool playing = false;
  u32 id = 0;
  u64 played = 0;
};
PlayState GetPlayState();
}
