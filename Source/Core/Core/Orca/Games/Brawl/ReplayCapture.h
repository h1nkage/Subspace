// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/MatchTypes.h"
#include "Core/Orca/Session/Events.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::UX::ReplayCapture
{
constexpr const char* EXTENSION = ".sse";

void Frame(const Core::CPUThreadGuard& guard, int frame,
           const std::vector<Orca::Events::PortInfo>& ports);
// The fight is over: the game's finished file. For a game decided at game set (`result.early`) this
// is the FULL file: the take is found by `result.end_frame`, the result bytes are those of the first
// version without RESULT_STOPS_AT_GAME_SET, the first version's path is written over, and it is
// written and uploaded also with no room left (by the room held on the take).
void GameEnded(const Orca::Engine::GameResult& result);
// A game was decided at game set (`result.early`): the first version of its finished file, with the
// records written at frames up to `result.decided_frame` + DECIDED_TAIL_FRAMES. The take is found by
// decided_frame, never by `frame`, and is kept for GameEnded. Written and uploaded on the writer
// thread as soon as those records are final (SetFinalEnd), without PARTIAL_MIN_RECORDS.
void GameDecided(const Orca::Engine::GameResult& result);
// The session ends or the game closes: a first version still waiting for its last records is written
// now, with those written at frames below `bound` (PartialCut::bound's meaning; -1: no session, the
// SetFinalEnd of the last boundary that had one counts). `sync`: return when every file handed to the
// writer is on disk, this one or an earlier one. Nothing to do otherwise.
void FlushDecided(int bound, const char* why, bool sync);
// What the launcher is told of each counted game ("replay" messages, chat and saving, 2026-12-22):
// began, finished, written, uploaded, upload-failed. A game is (room, "g<start>"). GameBegan: beside
// Online::ReportGameStart, with the same number. GameEndedWithoutRoom: a counted game that ended
// with no room, for which GameEnded is not called. Host memory only; nothing of a recording, a
// file or an upload depends on it.
void GameBegan(int start);
void GameEndedWithoutRoom(const Orca::Engine::GameResult& result);

// Partial replays (2026-12-22): a counted game that did not finish on this PC still leaves a
// replay of the part every PC had confirmed. The file is a normal .sse (the body is patched as a
// finished game's is, with the smaller record count); only the result trailer says it was cut:
// kind 2 (void), byte 1 bit RESULT_UNFINISHED, winners 0, stocks -1.
constexpr u8 RESULT_UNFINISHED = 0x40;
// The same bit with kind 0 (win) or 1 (draw): the game finished and its result stands, but this
// recording stops at game set (GameDecided). Never set with kind 2, where it means "cut short".
constexpr u8 RESULT_STOPS_AT_GAME_SET = 0x40;
// Playback runs one record behind: it must have reached game set before the records end.
constexpr int DECIDED_TAIL_FRAMES = 2;
// Fewer records than this (10 seconds of play) leave no file.
constexpr int PARTIAL_MIN_RECORDS = 600;
struct PartialCut
{
  std::string why;     // why the game was cut
  std::string caller;  // the function that asked
  bool had_session = false;
  // The first session frame NOT confirmed by every PC, read while the session exists; -1 with no
  // session (the bound stored on the take by NoteSessionBound is used then).
  int bound = -1;
  // The counted game's start (the upload's game id), -1 when no counted game is open.
  int start = -1;
  std::string start_source;
  // This PC's own frame the counted game began at (never the local-menus agreed number), to tell
  // the game's recording from one an earlier fight left behind: the take must have recorded at
  // or after it. -1: not known as a frame.
  int game_frame = -1;
  int running = -1;  // the match's last frame
  // Write on the calling thread and return when the file is on disk (the shutdown path).
  bool sync = false;
};
void WritePartial(const PartialCut& cut);
// This process plays a replay (a file, or a feed it watches): it never writes one.
bool PlaybackNow();
// A session is ending at `bound` (as PartialCut::bound): kept on the take that is recording, so a
// later cut with no session never counts frames played alone. Only the open counted game's own
// recording takes it (`game_open`, `game_frame` as PartialCut::game_frame): a take an earlier
// fight left behind is never stamped.
void NoteSessionBound(int bound, int running, const char* why, bool game_open, int game_frame);

// The replay library upload runs on one worker thread. This stops it and joins it: an upload still
// on its way gets up to 2 s to finish, then is abandoned (logged). Call it on the emulation stop
// path while the room and the log still exist. Safe when no upload ever ran and when called twice.
void ShutdownUploads();
std::string ReplayFolder();
void MoveOldReplays();

u32 RecordSize(u8 flag);

// Live feed (spectating, 2026-12-21): the same header and pad records the .sse will hold, written
// to a growing file as each record becomes final. ORCA_REPLAY_FEED_DIR=<folder> turns it on.
// ORCA_REPLAY_FEED_ROOM=1 also (or instead) sends each block to the room server from seat 0, one
// message {"t":"fd","b":"<base64 of the block>"} per block; the file's 8-byte start is not sent.
// File: "SSLF", u32 version 1, then blocks {tag[4], u32 length, payload, u32 low half of
// Harness::HashBytes(payload)}; all numbers big-endian.
//   HEAD: u32 stream offset, u32 section, then the header as captured at the take's start
//         (0x388 bytes and its blobs; the four count/size fields are not final).
//   RECS: u32 index of the first record (0-based), u32 count, the records' bytes.
//   ENDF: u32 total records, u32 reason (0 the game ended and was saved; else FEED_END_* below),
//         8 result bytes, u32 seeds record, 3 x u32 seeds.
constexpr u32 FEED_MAGIC = 0x53534C46;
constexpr u32 FEED_VERSION = 1;
constexpr u32 FEED_HEAD = 0x48454144;
constexpr u32 FEED_RECS = 0x52454353;
constexpr u32 FEED_ENDF = 0x454E4446;
// CHKS (spectator slice 2): gameplay checksums beside the records, for the server and the watcher.
// Only ever in a room message: never in the .sse and not in the .sslf test files.
//   payload: u32 version, u32 from, u32 to, u32 count, then count entries of {u32 record (1-based
//   count), u32 game frame, u32 low half of Harness::ReplayCheckSum}. Covers records from+1 .. to,
//   both multiples of HASH_STEP, at most CHKS_MAX_STEPS steps. Missing samples are left out.
constexpr u32 FEED_CHKS = 0x43484B53;
constexpr u32 CHKS_VERSION = 1;
constexpr int CHKS_EVERY = 15;
constexpr int HASH_STEP = 60;
constexpr int CHKS_MAX_STEPS = 16;
// Playback compatibility. Raise PLAYBACK_COMPAT when a build would play the same records
// differently (gameplay codes, disc or loop-top changes that alter the simulation, ReplayCheckSum,
// the meaning of HEAD / RECS); not for UI, network, sound or menus. A watcher plays a game whose
// number is 0 (unknown) or from PLAYBACK_COMPAT_MIN to PLAYBACK_COMPAT.
constexpr int PLAYBACK_COMPAT = 1;
constexpr int PLAYBACK_COMPAT_MIN = 1;
constexpr u32 FEED_END_SAVED = 0;
constexpr u32 FEED_END_ABANDONED = 1;
constexpr u32 FEED_END_RESTARTED = 2;
constexpr u32 FEED_END_NOT_SAVED = 3;
// The game was cut short (a partial replay): the ENDF block has the same layout, its total is
// the number of records every PC confirmed and its result bytes carry RESULT_UNFINISHED.
constexpr u32 FEED_END_CUT = 4;
// Live feed, protocol v2 (spectator slice, build A, 2026-12-22). Against a room server whose
// welcome advertised "feed":{"v":2,"accept":true} every seat prepares the feed: the game thread
// appends each final record to a SHADOW (host memory, its own mutex, never guest memory) and the
// ROOM thread builds the RECS blocks it sends from it, so a takeover never waits for the game
// thread. A feed's identity is (u, n): u = FeedProcessTag(), n = the feed's number in this
// process. The open shadow and the last ended one are kept.
// ORCA_REPLAY_FEED_ROOM: unset = fed when the server's welcome says so; "0" = never; "1" = today's
// legacy sender (seat 0, no extra field) whatever the server says.
std::string FeedProcessTag();
// 0 = no switch, 1 = "1", -1 = "0".
int FeedRoomSwitch();
struct FeedShadowView
{
  bool found = false;  // a shadow with this identity is held
  bool last = false;   // it is the last ended one, not the open one
  int next = 0;        // the record after the last one in the returned blocks (`from` when none)
  int have = 0;        // final records in the shadow
  bool ended = false;
  u32 total = 0;       // the ENDF's total (valid when ended)
  u32 reason = 0;
  std::vector<u8> endf;  // the ENDF block (when ended)
  bool over = false;     // the shadow passed its cap: this seat can't send this feed
  std::size_t bytes = 0;
  // The newest whole hash step (HASH_STEP records) held final, 0 when none: the first 8 bytes in
  // hex of its input chain and of its state hash, and how many of its 4 state samples are missing.
  int hk = 0;
  std::string hi, hs;
  int hh = 0;
};
// Called by the ROOM thread. Whole RECS blocks (tag, length, first, count, records, hash) for the
// records [from, have) of the feed (u, n), at most about `max_bytes` of blocks; none while fewer
// than `min_records` wait (unless the feed has ended). After the end only records below the
// ENDF's total are served. `max_bytes` 0 only fills `view`.
std::vector<std::vector<u8>> FeedShadowBlocks(const std::string& u, int n, int from,
                                              std::size_t max_bytes, int min_records,
                                              FeedShadowView* view);
// Called by the ROOM thread. One CHKS block for the hash steps after `step` (0-based count of steps
// already sent) whose record 60k + 1 is among the first `sent_records`; empty when there is none.
// About `max_bytes` at most, but at least one step. `next_step`: the steps sent once it is.
std::vector<u8> FeedShadowChecks(const std::string& u, int n, int step, int sent_records,
                                 std::size_t max_bytes, int* next_step);
// The session's running totals (they start again at 0 with a new session), for the room thread's
// struggle rules. SetHealth: the game thread, each live boundary. Read only, nothing in the session
// or the game depends on them.
struct HealthCounts
{
  int rollbacks = 0;
  int resimulated_frames = 0;
  int stalls = 0;
  int hitches = 0;
};
void SetHealth(const HealthCounts& counts);
HealthCounts Health();
// Tests only (test\phase0\feed-sender-test.cpp): a v2 feed without a game. The records and samples
// go through the same functions as a game's; nothing calls these in the program.
struct FeedTestSample
{
  int record = 0;
  u32 game_frame = 0;
  u32 sum = 0;
};
void FeedTestOpen(int n, const std::string& key, int records_at_start);
void FeedTestAppend(const std::vector<std::vector<u8>>& records,
                    const std::vector<FeedTestSample>& samples);
void FeedTestEnd(u32 reason, int total);
// Every record written at a frame below this is final (Session::FinalFrame, or everything when
// there is no session). Set by the match before each boundary's Frame().
void SetFinalEnd(int final_end);
// The replay trace (2026-12-21, step 4): one text line per record on the recording side ("R"),
// per confirmed session frame ("C") and per played record ("P"). Written to ORCA_REPLAY_TRACE, or
// beside ORCA_DESYNC_BLOCKS ("-blocks.txt" -> "-replay.txt"); off when neither is set.
bool Tracing();
void Trace(const std::string& line);
void TraceFlush();
std::string TraceHex(const u8* data, std::size_t size);
std::vector<u8> Lz11(const std::vector<u8>& src);
std::vector<u8> BuildFile(const std::vector<u8>& body, u64 os_time);
}
