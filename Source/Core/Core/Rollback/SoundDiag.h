// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

// Sound rollback checks (port guide, "Sound: rolling back the sound engine"), active in
// gameplay-rollback matches with or without ORCA_SOUND_ROLLBACK, so the two can be compared:
// 1. voices before a rollback against the same game frame after its re-run (exact, one audio
//    frame off, drifted, looped or restarted, too new to measure, cut, new);
// 2. a sound started while another voice plays the same sample data, started within
//    DOUBLE_WINDOW audio frames: across a load (the earlier one started in the rewound span: the
//    doubled sound effect, the first ten in full) or ordinary; voices a restore put back are not
//    starts;
// 6. the speaker join after a re-run (the first sample against where the last two were heading),
//    against ordinary joins and joins after catch-up; each click put down to an audio-frame
//    mismatch, a sound the re-run changed, or neither (the first ten in full);
// 7. audio frames in a rollback's re-run against the span's last run, and the audio-frame phase
//    at the load against the restored frame's;
// 8. sndSystem's music fields (volume, duck, pause fade, balance) changed by a rollback;
// and host music moving on by one audio frame (96 samples) per live audio frame, rollbacks
// included.
// Everything runs on the CPU thread (the HLE DSP runs there).

#pragma once

#include <array>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Memory
{
class MemoryManager;
}

namespace Rollback::SoundDiag
{
// Region mode on or off (match start and end); the summary is logged at the end.
void SetRegion(bool on);
bool Active();

// Sound rollback's audio-frame alignment (run 211222: about half the re-runs mixed one audio frame
// more or fewer than the run they replace, so every voice landed 3 ms off and clicked). AXWii asks
// before each audio frame's voice pass how many passes to run: 1 normally; 0 in a re-run that has
// already advanced the voices as far as the replaced run did; 1 + n on the first live audio frame
// after a re-run that came up n short (the n extra passes are mixed and thrown away).
int VoicePasses();

// AXWii, per voice of each audio frame, after the voice is processed.
void NoteVoice(u32 pb, bool running, bool stream, u32 current, u32 end);
// Check 9: the re-run's voices against the audio they replaced. One voice's share of the dry main
// mix in this voice pass (the buses before and after it, 96 samples each) with its settings as the
// pass began (running, pitch, volume, mix levels) and its place after it; then the pass's end.
void NoteVoiceMix(u32 pb, bool running, bool stream, u32 current, u32 end, u32 ratio, u16 volume,
                  u16 main_l, u16 main_r, const int* before_left, const int* before_right,
                  const int* after_left, const int* after_right);
void EndVoicePass();

// Sound rollback, the speaker join (a fix, not a check; it lives here beside the checks that
// measure it). The speakers are fed by the audio DMA, two to three audio frames behind the mix.
// A re-run mixes those buffers again, and its audio frames carry no host music and no held JP
// voices, so playing on from the DMA after a re-run put a gap of 3-9 ms into the music at every
// rollback and jumped to another place in the buffer. Instead:
// - at a load, the audio already mixed live but not yet played is kept (the rest of the buffer
//   being played and the buffers after it);
// - at the first block after the re-run, the kept audio goes to the speakers in one piece, and
//   the DMA's blocks are left out until it reaches the first buffer mixed live.
// Called for every audio DMA block: false = leave this block out. ORCA_SPEAKER_JOIN=0 turns it off.
bool OnSpeakerBlock(Core::System& system, u32 source, const short* block);
// AXWii, when it reads an effect bus back from the game (MixAUXSamples): the sum of the absolute
// samples it adds to the main mix, after the bus volume, and how many there were; and its first,
// second-to-last and last added samples (left, right), for the effects' own join.
void NoteAux(int aux_id, u64 abs_sum, u32 samples, const std::array<int, 2>& first,
             const std::array<int, 2>& prev_last, const std::array<int, 2>& last);
// AXWii, JP voices: per swapped voice and audio frame, whether the line just started, whether
// this is its first frame with effect sends, the English sends taken out and the JP sends put in
// (absolute sums per bus A, B, C), and the samples per bus.
void NoteJpSwap(bool line_start, bool first_fx, const std::array<u64, 3>& english,
                const std::array<u64, 3>& japanese, u32 samples_per_bus);
// AXWii, JP voices: a voice-pack line playing unswapped; what it sent the effects (absolute sum
// over all buses) and the samples.
void NoteJpLeak(u64 english, u32 samples);
// AXWii, JP voices, each audio frame (SetupProcessing): JP voices switched on on this PC, and
// ready (loaded); frames on but not ready play every line in English.
void NoteJpReady(bool on, bool ready);
// AXWii, JP voices: a line swapped in (its sound name, grouped by character), and whether the
// same line was already playing in JP on another voice (heard twice).
void NoteJpLine(const std::string& name, bool overlap);
// AXWii, JP voices: a playing JP line jumped to follow its English voice, back (replayed) or
// ahead (skipped).
void NoteJpJump(bool back);
// AXWii, JP voices: a JP line stopped before its end.
void NoteJpCut();
// AXWii, JP voices held through a re-run and put back: at the first live audio frame, a line
// carried on from where it was heard (0), moved back with its English voice (1), moved ahead (2),
// or stopped or was replaced (3). Jumps and cuts above are counted outside re-runs only (a
// re-run's mix is thrown away).
// distance: samples (JP clip) between the held JP voice and where its English voice put it (0
// when stopped).
void NoteJpPutBack(int outcome, u32 distance);
// AXWii: JP voices held at a re-run's first audio frame (put_back false) and put back at the
// first live one (true); and, at a put-back, a line the re-run started that plays on into live
// play, joined ms_in milliseconds into it.
void NoteJpHold(bool put_back);
void NoteJpRerunLine(double ms_in);
// AXWii, JP voices: a new sound with a voice clip's length whose bytes mostly but not wholly
// matched it, so it played in English: the clip's name and the bytes that matched of those
// compared.
void NoteJpNearMiss(const std::string& name, u32 same, u32 compared);
// Desync checks (any time, not only in a match). AXWii: where each audio frame hands sound to game
// memory: an effect bus's buffers (aux 0-2 = A, B, C; written for the game's effects, read back),
// and the main output and surround buffers.
void NoteAuxAddresses(int aux_id, u32 write_addr, u32 read_addr);
// AXUCode::HandleMail: the game mailed the DSP a command list (one audio frame) at this address.
void NoteCommandList(const Memory::MemoryManager& memory, u32 address);
// An effect bus's hand-off buffers (DSP addresses) as the last audio frame used them: [0] the one
// the DSP just wrote (the game's effects process it in place), [1] the one it just read, [2] the
// third (0 if not known: AX turns three in a ring, by counters the rollback set leaves out, so a
// re-run's audio frames turn them on). Each is AUX_HANDOFF_SIZE bytes.
constexpr u32 AUX_HANDOFF_SIZE = 3 * 3 * 32 * 4;
std::array<u32, 3> AuxHandOffRoles(int aux_id);
void NoteOutAddresses(u32 lr_addr, u32 surround_addr, bool upload_auxc);
// AXWii, JP voices outside a gameplay-rollback fight (where game memory must stay the same on both
// PCs): per swapped voice and audio frame, whether the line just started, and whether anything JP
// went into the effect buses (must never happen: the buses are game memory).
void NoteJpOutside(const std::string& name, bool line_start, bool sent);
// Voices swapped in, in a fight or not, for the desync report: the last few lines.
void NoteJpRecent(const std::string& name, bool in_fight);
// A desync (or a failed drop-in check): log the sound side (buffer addresses, effects, JP lines
// outside fights, the last JP lines), and return the sound memory as named ranges (guest address,
// size, name) for the block comparison.
struct NamedRange
{
  u32 address = 0;
  u32 size = 0;
  std::string name;
};
std::vector<NamedRange> DesyncReport(const Memory::MemoryManager& memory);
// AXWii, at each audio frame's end: whether it is live, and its first, second-to-last and last
// speaker samples (left, right), for the join check, and the frame's mean absolute level.
void EndAxFrame(bool live, const std::array<s16, 2>& first, const std::array<s16, 2>& prev_last,
                const std::array<s16, 2>& last, u32 level);

// SnapshotRing::LoadRegionSlot, before and after the restore.
void BeforeLoad(const Memory::MemoryManager& memory);
void AfterLoad(const Memory::MemoryManager& memory);
// The gameplay loop top: compares at the first live one after a load.
void OnLoopTop(const Memory::MemoryManager& memory, bool live);
}  // namespace Rollback::SoundDiag
