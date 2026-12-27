// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/ReplayCapture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <optional>
#include <random>
#include <string_view>
#include <thread>
#include <utility>

#include <curl/curl.h>
#include <fmt/format.h>
#include <picojson.h>
#include <zlib.h>

#include "Common/Crypto/SHA1.h"
#include "Common/CurlTLS.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Network.h"
#include "Common/StringUtil.h"
#include "Common/TimeUtil.h"
#include "Core/Core.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Games/Brawl/ResultsSave.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "Core/Rollback/GameplayRegion.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Orca::UX::ReplayCapture
{
namespace
{
constexpr u32 PAD_SYSTEM = 0x805A00D0;
constexpr u32 PAD_RECORDER = 0x18;
constexpr u32 REC_STATE = 0x00;
constexpr u32 REC_BUFFER = 0x24;
constexpr u32 REC_CURSOR = 0x28;
constexpr u32 REC_END = 0x2C;
constexpr u32 REC_COUNT = 0x30;
constexpr u32 REC_SECTION = 0x38;
constexpr u32 STATE_RECORDING = 2;
constexpr u32 HEADER_SIZE = 0x388;
constexpr u32 HEADER_FRAMES = 0x06;
constexpr u32 HEADER_LENGTH = 0x10;
constexpr u32 HEADER_BLOB_A = 0x33A;
constexpr u32 HEADER_BLOB_B = 0x33E;
constexpr u32 HEADER_SECTIONS = 0x340;
constexpr u32 SECTION_SIZE = 12;
constexpr u32 MAX_SECTIONS = 4;
constexpr u32 REWIND_ROOM = 0x8000;
constexpr int MAX_RECORDS = 0xFFFF;
constexpr int KEEP_FRAMES = 60 * 60;
constexpr u32 MAGIC = 0x50523035;
constexpr u32 CLOCK_FRAMES_PER_SECOND = 60;
constexpr u32 MOST_GAME_SECONDS = 601;
constexpr u8 RESULT_HAS_GAME_TIME = 0x80;

struct Snap
{
  int take = -1;
  bool recording = false;
  int count = 0;
  u32 cursor = 0;
  u32 clock = 0;
};

// One gameplay sample for the feed's state hash: the game frame and the low half of
// ReplayCheckSum, taken at this PC's session frame `frame`.
struct StateSample
{
  u32 game_frame = 0;
  u32 sum = 0;
  int frame = 0;
};

// The first version of a game decided at game set, between the two file writes: the full file's
// writer waits until the first one is done (its upload queued, too) and writes over its path.
struct DecidedFile
{
  std::mutex mutex;
  std::condition_variable done;
  bool finished = false;
  bool written = false;
  std::filesystem::path path;
  int records = 0;
  std::vector<u8> unsent;  // the file, when it is not uploaded yet (Take::decided_unsent)
};

struct Take
{
  int id = -1;
  bool broken = false;
  bool capped = false;
  std::vector<u8> header;
  u32 stream_offset = 0;
  u32 section = 0;
  std::map<int, std::vector<u8>> records;
  std::map<int, u64> sums;
  // Every CHKS_EVERY records, only while a v2 feed is wanted (never in the .sse): the last pass at
  // a record wins, and a rollback drops the samples it is about to take again.
  std::map<int, StateSample> states;
  // The game's three random-number words at the take's first record (a re-run of that frame
  // stores them again).
  int seeds_record = 0;
  std::array<u32, 3> seeds{};
  // Recording under rollback (trace items 7-9): the frame each record was last written at, the
  // records a rollback has yet to write again, and counts for the summary at the save.
  std::map<int, int> frame_of;
  std::set<int> stale;
  bool in_rerun = false;
  int first_frame = -1;
  // The last frame the game's recorder was recording this take at (partial replays: a take that
  // last recorded before the open game began is an earlier fight's).
  int last_frame = -1;
  int records_at_start = 0;
  u64 rewritten = 0, rewritten_changed = 0, left_stale = 0, frames_no_record = 0,
      frames_many_records = 0, rerun_passes = 0;
  std::vector<std::string> names;
  std::vector<int> name_ports;
  std::array<std::string, 4> hud_names;
  // The replay id and link the room had announced when this take (the game's recording) began:
  // the ones that belong to this game ("" when the room had named none, or there was no room).
  // Read then and not at the game's end, because the room announces the NEXT game's id as soon as
  // any player's upload of this game is stored, which can be before this player's game end runs.
  std::string announced_id, announced_link;
  // Partial replays. `room_code`: the room this game was in when the take began ("" for none).
  // `bound`: the first session frame not confirmed by every PC, as last read from a live session
  // (-1: never read); frames played alone after the session are at or past it. `partial_written`:
  // the record count of the partial file already written for this take (0: none); the take
  // stays, so a game that does finish here still writes its finished file. `feed_cut`: the live
  // feed of this take was ended as cut and is not started again.
  std::string room_code;
  int bound = -1;
  std::string bound_source;
  int partial_written = 0;
  bool feed_cut = false;
  // Decided at game set (GameDecided). `decided_waiting`: the first version's last records are not
  // final yet. `decided_bytes`: its result bytes. `decided_room`: what an upload needs of the room,
  // which may be gone when the full file comes. `decided_file`: set once the first version was
  // handed to a writer. `decided_unsent`: that one is on disk only. The server keeps a no contest's
  // file as final, so its first version is uploaded only when no full file will come.
  bool decided = false;
  bool decided_waiting = false;
  Orca::Engine::GameResult decided_result;
  std::array<u8, 8> decided_bytes{};
  u32 decided_clock = 0;
  Orca::Online::HeldRoom decided_room;
  std::shared_ptr<DecidedFile> decided_file;
  bool decided_unsent = false;
};

std::map<int, Snap> s_snaps;
std::map<int, Take> s_takes;
int s_next_take = 0;

// ---- Live feed (see ReplayCapture.h) ----
struct Feed
{
  bool open = false;
  int take = -1;
  int sent = 0;
  int last_write_frame = 0;
  int idle = 0;
  std::ofstream file;
  std::string path;
  std::vector<u8> header;
  u32 stream_offset = 0;
  u32 section = 0;
  std::vector<u8> stream;  // every record sent, for the prefix test and the end hash
  u64 blocks = 0;
  // The room output (ORCA_REPLAY_FEED_ROOM=1): on from an accepted HEAD until a block can't go.
  bool room = false;
  u64 room_generation = 0;
  u64 room_blocks = 0;   // queued for the room
  u64 room_refused = 0;  // offered to the room and not taken
  u64 room_skipped = 0;  // not offered: the room output was off
  u64 room_bytes = 0;
  // Protocol v2 (the server's welcome advertised the feed): the records go to the shadow and the
  // room thread sends them; `room` above stays false.
  bool v2 = false;
  int number = 0;
  std::string key;
};
Feed s_feed;

// The v2 shadow (ReplayCapture.h): host memory only, under its own mutex. The game thread appends,
// the room thread reads (FeedShadowBlocks).
struct FeedShadow
{
  bool used = false;
  std::string u;
  int n = 0;
  std::string key;
  u64 generation = 0;
  std::vector<u8> records;
  std::vector<u32> ends;  // the offset after each record
  bool ended = false;
  std::vector<u8> endf_block;
  u32 total = 0;
  u32 reason = 0;
  bool over = false;
  // The hashes (plan 2, section 2.5). steps[k - 1] is step k; it is made when record 60k + 1 is
  // appended, so every record and sample in it is final and it never changes again.
  struct Entry
  {
    u32 record = 0;
    u32 game_frame = 0;
    u32 sum = 0;
  };
  struct Step
  {
    Common::SHA1::Digest input{};
    Common::SHA1::Digest state{};
    std::array<Entry, HASH_STEP / CHKS_EVERY> entries{};
    int count = 0;
  };
  Common::SHA1::Digest chain{};  // I0, then the newest step's input chain
  std::vector<Step> steps;
  Step open_step;  // the samples of the step being filled
  int missing = 0;
};
constexpr std::size_t FEED_SHADOW_CAP = 4u << 20;
std::mutex s_shadow_mutex;
FeedShadow s_shadow;
FeedShadow s_shadow_last;
int s_final_end = std::numeric_limits<int>::max();
int s_feed_number = 0;

// What the samples and the hashes cost the game thread, for the feed that is open.
struct StateCost
{
  u64 samples = 0, steps = 0;
  double sample_us = 0, sample_most = 0, step_us = 0, step_most = 0;
};
StateCost s_state_cost;
int s_missing_said = 0;

std::atomic<int> s_health_rollbacks{0}, s_health_resimulated{0}, s_health_stalls{0},
    s_health_hitches{0};

double MicrosSince(std::chrono::steady_clock::time_point from)
{
  return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - from).count();
}

int TestRecord(const char* name)
{
  const char* v = std::getenv(name);
  return v ? std::max(std::atoi(v), 0) : 0;
}

// ORCA_TEST_FEED_FLIP=<record>: one bit of that record is changed in the SENT copy only.
int TestFlipRecord()
{
  static const int s_record = TestRecord("ORCA_TEST_FEED_FLIP");
  return s_record;
}

// ORCA_TEST_FEED_STATE=<record>: the feed's gameplay sums are altered from that record on.
int TestStateRecord()
{
  static const int s_record = TestRecord("ORCA_TEST_FEED_STATE");
  return s_record;
}

std::string Hex8(const Common::SHA1::Digest& digest)
{
  std::string out;
  for (std::size_t i = 0; i < 8; ++i)
    out += fmt::format("{:02x}", digest[i]);
  return out;
}

int FeedProcessId()
{
  // Two copies run on one PC in the tests: each writes its own files.
  static const int s_id = static_cast<int>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() %
      1000000);
  return s_id;
}

const std::string& FeedDir()
{
  static const std::string s_dir = [] {
    const char* v = std::getenv("ORCA_REPLAY_FEED_DIR");
    return std::string(v ? v : "");
  }();
  return s_dir;
}

void FeedPut32(std::vector<u8>& b, u32 v)
{
  b.push_back(u8(v >> 24));
  b.push_back(u8(v >> 16));
  b.push_back(u8(v >> 8));
  b.push_back(u8(v));
}

// ORCA_REPLAY_FEED_ROOM=1: the feed's blocks also go to the room server, from seat 0 only (today's
// legacy sender). Unset: the room is fed when the server's welcome advertised the feed. 0: never.
bool FeedRoomOn()
{
  return FeedRoomSwitch() == 1;
}

// Whether this game's feed should go to the room at all. `by` says who decided.
bool FeedRoomWanted(std::string* by)
{
  const int choice = FeedRoomSwitch();
  if (choice == 1)
  {
    *by = "the switch ORCA_REPLAY_FEED_ROOM=1";
    return true;
  }
  if (choice == -1)
  {
    *by = "off: the switch ORCA_REPLAY_FEED_ROOM=0";
    return false;
  }
  if (Online::FeedAccept())
  {
    *by = "the server's default (its welcome advertised the feed)";
    return true;
  }
  *by = "off: the server's welcome does not advertise the feed and ORCA_REPLAY_FEED_ROOM is not 1";
  return false;
}

// One block is one room message {"t":"fd","b":"<base64>"}, which must stay under 60000
// characters (the test server closes a socket on a frame over 65536 bytes).
constexpr std::size_t FEED_ROOM_TEXT_LIMIT = 60000;
// A RECS payload is cut at this size, which keeps its message well under the limit above.
constexpr std::size_t FEED_RECS_PAYLOAD_LIMIT = 40000;

std::size_t FeedRoomTextSize(std::size_t block_bytes)
{
  return 17 + (block_bytes + 2) / 3 * 4;
}

// Closes step k of the shadow (its records and samples are all there). s_shadow_mutex is held.
void CloseShadowStep(FeedShadow& shadow, int k)
{
  const std::size_t begin =
      k == 1 ? 0 : shadow.ends[static_cast<std::size_t>(HASH_STEP) * (k - 1) - 1];
  const std::size_t end = shadow.ends[static_cast<std::size_t>(HASH_STEP) * k - 1];
  std::vector<u8> text(shadow.chain.begin(), shadow.chain.end());
  text.insert(text.end(), shadow.records.begin() + static_cast<std::ptrdiff_t>(begin),
              shadow.records.begin() + static_cast<std::ptrdiff_t>(end));
  FeedShadow::Step step = std::exchange(shadow.open_step, {});
  step.input = Common::SHA1::CalculateDigest(text);
  shadow.chain = step.input;
  text.assign({'S', 'S', 'S', '1'});
  text.insert(text.end(), step.input.begin(), step.input.end());
  for (int i = 0; i < step.count; ++i)
  {
    FeedPut32(text, step.entries[i].record);
    FeedPut32(text, step.entries[i].game_frame);
    FeedPut32(text, step.entries[i].sum);
  }
  step.state = Common::SHA1::CalculateDigest(text);
  shadow.steps.push_back(step);
}

const char* FeedTagName(u32 tag)
{
  return tag == FEED_HEAD ? "HEAD" : tag == FEED_RECS ? "RECS" : tag == FEED_ENDF ? "ENDF" : "?";
}

// At a feed's HEAD block: whether this feed goes to the room. Logs the feed's outputs once.
void FeedRoomDecide(std::size_t head_bytes)
{
  std::string why;
  std::string by;
  const int seat = Online::Seat();
  const bool v2 = Online::FeedV2();
  // The v2 message carries "u", "n" and "k" beside the block.
  const std::size_t text_size = FeedRoomTextSize(head_bytes) + (v2 ? 64 : 0);
  if (!FeedRoomWanted(&by))
    why = by;
  else if (!Online::InRoom())
    why = "no room is connected";
  else if (PlaybackNow())
    why = "this process plays a replay";
  else if (text_size >= FEED_ROOM_TEXT_LIMIT)
    why = fmt::format("the HEAD block is too large for a room message ({} bytes, {} characters, "
                      "limit {})",
                      head_bytes, text_size, FEED_ROOM_TEXT_LIMIT);
  else if (!v2 && seat != 0)
    why = fmt::format("a legacy server and this PC is seat {}, only seat 0 sends", seat);
  s_feed.room = why.empty() && !v2;
  s_feed.v2 = why.empty() && v2;
  s_feed.room_generation = Online::RoomGeneration();
  const bool file = s_feed.file.is_open();
  const bool room = s_feed.room || s_feed.v2;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay feed: outputs: {}{}{}; room {} (queue {}{}, seat {}, generation {}), "
                 "HEAD block {} bytes; wanted by {}; protocol {}; feed u {} n {}",
                 file ? "file" : "", file && room ? " + " : "", room ? "room" : "",
                 room ? "on" : "off: " + why, Online::RoomQueue(),
                 Online::RoomQueueKnown() ? "" : " (not yet known)", seat, s_feed.room_generation,
                 head_bytes, by.empty() ? "nobody" : by,
                 s_feed.v2 ? "v2 (every seat prepares, the room thread sends from the shadow)" :
                 v2        ? "v2 on the server, not used" :
                             "legacy (seat 0 sends every block)",
                 FeedProcessTag(), s_feed.number);
}

// `kept`: the whole block as written, for the caller (the v2 HEAD and ENDF go to the room thread).
void FeedBlock(u32 tag, const std::vector<u8>& payload, std::vector<u8>* kept = nullptr)
{
  struct Keep
  {
    std::vector<u8>& block;
    std::vector<u8>* to;
    ~Keep()
    {
      if (to)
        *to = std::move(block);
    }
  };
  std::vector<u8> out;
  const Keep keep{out, kept};
  out.reserve(payload.size() + 12);
  FeedPut32(out, tag);
  FeedPut32(out, static_cast<u32>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  FeedPut32(out, static_cast<u32>(Rollback::Harness::HashBytes(payload.data(), payload.size())));
  if (s_feed.file.is_open())
  {
    s_feed.file.write(reinterpret_cast<const char*>(out.data()),
                      static_cast<std::streamsize>(out.size()));
    s_feed.file.flush();
  }
  ++s_feed.blocks;
  if (tag == FEED_HEAD)
    FeedRoomDecide(out.size());
  // v2: the room thread sends this feed (the HEAD through Online::FeedOpen, RECS from the shadow).
  if (s_feed.v2)
    return;
  if (!s_feed.room)
  {
    if (FeedRoomOn())
      ++s_feed.room_skipped;
    return;
  }
  // Checked for each block: a block that can't go leaves a hole, so the room output stops there.
  std::string why;
  bool offered = false;
  if (!Online::InRoom())
    why = "the room is no longer connected";
  else if (Online::RoomGeneration() != s_feed.room_generation)
    why = fmt::format("the room changed (generation {} at the HEAD, now {})",
                      s_feed.room_generation, Online::RoomGeneration());
  else if (Online::Seat() != 0)
    why = fmt::format("this PC is now seat {}", Online::Seat());
  else if (offered = true; !Online::SendFeedBlock(out))
    why = "the room refused the block";
  if (why.empty())
  {
    ++s_feed.room_blocks;
    s_feed.room_bytes += out.size();
    return;
  }
  ++(offered ? s_feed.room_refused : s_feed.room_skipped);
  s_feed.room = false;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay feed: WARNING: the room output stops at block {} ({}, {} bytes): {}; {} "
                 "blocks went to the room before it",
                 s_feed.blocks, FeedTagName(tag), out.size(), why, s_feed.room_blocks);
}

// Records [from, upto) of the take as RECS blocks, cut so that each fits one room message.
void FeedRecords(Take& take, int from, int upto)
{
  int first = from;
  std::vector<u8> records;
  const auto emit = [&](int end) {
    std::vector<u8> payload;
    payload.reserve(records.size() + 8);
    FeedPut32(payload, static_cast<u32>(first));
    FeedPut32(payload, static_cast<u32>(end - first));
    payload.insert(payload.end(), records.begin(), records.end());
    FeedBlock(FEED_RECS, payload);
    first = end;
    records.clear();
  };
  for (int i = from; i < upto; ++i)
  {
    const std::vector<u8>& bytes = take.records[i];
    if (!records.empty() && 8 + records.size() + bytes.size() > FEED_RECS_PAYLOAD_LIMIT)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay feed: records {}-{} are cut into more than one RECS block ({} bytes "
                     "at record {})",
                     from + 1, upto, records.size(), i);
      emit(i);
    }
    records.insert(records.end(), bytes.begin(), bytes.end());
    s_feed.stream.insert(s_feed.stream.end(), bytes.begin(), bytes.end());
  }
  if (first < upto)
    emit(upto);
  if (!s_feed.v2)
    return;
  // v2: the same records, in order, into the shadow the room thread sends from.
  bool went_over = false;
  std::size_t bytes = 0;
  std::vector<std::string> notes;
  {
    std::lock_guard lock(s_shadow_mutex);
    if (!s_shadow.used || s_shadow.n != s_feed.number || s_shadow.over ||
        static_cast<int>(s_shadow.ends.size()) != from)
    {
      return;
    }
    for (int i = from; i < upto; ++i)
    {
      const std::vector<u8>& record = take.records[i];
      if (s_shadow.records.size() + record.size() > FEED_SHADOW_CAP)
      {
        s_shadow.over = true;
        went_over = true;
        break;
      }
      // This is record i + 1, so the state seen at count i (which depends on this record's pads)
      // is final now, and so is the step that ends at i.
      if (i > 0 && i % CHKS_EVERY == 0)
      {
        const auto sample = take.states.find(i);
        if (sample != take.states.end() && sample->second.frame < s_final_end)
        {
          FeedShadow::Step& step = s_shadow.open_step;
          step.entries[step.count++] = {static_cast<u32>(i), sample->second.game_frame,
                                        sample->second.sum};
        }
        else
        {
          ++s_shadow.missing;
          // The first records of a take are always written before this session's first frame.
          if (i > take.records_at_start && ++s_missing_said <= 5)
          {
            notes.push_back(fmt::format(
                "state sample missing at record {} (take {}, {})", i, take.id,
                sample == take.states.end() ?
                    std::string("none was taken") :
                    fmt::format("taken at frame {}, final end {}", sample->second.frame,
                                s_final_end)));
          }
        }
      }
      if (i > 0 && i % HASH_STEP == 0)
      {
        const auto began = std::chrono::steady_clock::now();
        const int k = i / HASH_STEP;
        CloseShadowStep(s_shadow, k);
        const double us = MicrosSince(began);
        ++s_state_cost.steps;
        s_state_cost.step_us += us;
        s_state_cost.step_most = std::max(s_state_cost.step_most, us);
        if (k <= 3 || k % 10 == 0)
        {
          const FeedShadow::Step& step = s_shadow.steps.back();
          notes.push_back(fmt::format("chain: step {} (records to {}): input {}, state {}, {} "
                                      "sample(s) missing",
                                      k, i, Hex8(step.input), Hex8(step.state),
                                      static_cast<int>(step.entries.size()) - step.count));
        }
      }
      s_shadow.records.insert(s_shadow.records.end(), record.begin(), record.end());
      s_shadow.ends.push_back(static_cast<u32>(s_shadow.records.size()));
    }
    bytes = s_shadow.records.size();
  }
  for (const std::string& note : notes)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay feed: {}; feed u {} n {}", note, FeedProcessTag(),
                   s_feed.number);
  }
  if (went_over)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay feed: WARNING: the shadow of feed u {} n {} passed its cap ({} bytes, "
                   "cap {}) at records {}-{}; this seat can no longer send this feed (role off)",
                   FeedProcessTag(), s_feed.number, bytes, FEED_SHADOW_CAP, from + 1, upto);
  }
}

// The header without the four fields only the save fills in.
std::vector<u8> FeedHeaderKey(std::vector<u8> header, u32 section)
{
  if (header.size() < HEADER_SIZE)
    return header;
  const u32 entry = HEADER_SECTIONS + section * SECTION_SIZE;
  // 0x08-0x0F: the header's four idle-frame counts, which grow with every record (decomp
  // ip_padrec.h, ip_replay.cpp record()).
  // 0x1A: byte 2 of the match setup's head (gmGlobalModeMelee unk2, gm_common.cpp). Each game sets
  // it for itself from its own last results (the loser; at random on a tie), so the two PCs can differ
  // after a tie or a cut fight (run 103944), and the other seat was refused as a stand-in. The
  // file and the HEAD that is sent keep it as it is.
  // 0x370: initialProcessCount (decomp ip_padrec.h), how many processes ran when the recording
  // began; run 053328-mu30-ww had 10 on one PC and 2 on the other. The server zeroes this same
  // list before it compares two HEADs: change both or neither.
  const u32 fields[7][2] = {
      {HEADER_FRAMES, 2}, {0x08, 8},      {HEADER_LENGTH, 4}, {0x1A, 1},
      {0x370, 2},         {entry + 4, 4}, {entry + 8, 2}};
  for (const auto& field : fields)
  {
    for (u32 i = 0; i < field[1]; ++i)
      header[field[0] + i] = 0;
  }
  return header;
}

void FeedEnd(u32 reason, int total, const std::array<u8, 8>& result, int seeds_record,
             const std::array<u32, 3>& seeds, int frame)
{
  if (!s_feed.open)
    return;
  std::vector<u8> payload;
  FeedPut32(payload, static_cast<u32>(total));
  FeedPut32(payload, reason);
  payload.insert(payload.end(), result.begin(), result.end());
  FeedPut32(payload, static_cast<u32>(seeds_record));
  for (const u32 seed : seeds)
    FeedPut32(payload, seed);
  std::vector<u8> endf;
  FeedBlock(FEED_ENDF, payload, &endf);
  std::string shadow = "none (not a v2 feed)";
  if (s_feed.v2)
  {
    std::size_t shadow_records = 0, shadow_bytes = 0, steps = 0;
    int missing = 0;
    std::string input, state;
    bool over = false, stored = false;
    {
      std::lock_guard lock(s_shadow_mutex);
      if (s_shadow.used && s_shadow.n == s_feed.number && !s_shadow.ended)
      {
        s_shadow.ended = true;
        s_shadow.endf_block = std::move(endf);
        s_shadow.total = static_cast<u32>(std::max(total, 0));
        s_shadow.reason = reason;
        shadow_records = s_shadow.ends.size();
        shadow_bytes = s_shadow.records.size();
        over = s_shadow.over;
        stored = true;
        steps = s_shadow.steps.size();
        missing = s_shadow.missing;
        if (steps > 0)
        {
          input = Hex8(s_shadow.steps.back().input);
          state = Hex8(s_shadow.steps.back().state);
        }
      }
    }
    const StateCost& cost = s_state_cost;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay feed: chain at the end: feed u {} n {}: {} step(s), input {}, state {}, "
                   "{} state sample(s) missing in all; cost of samples on the game thread: {} "
                   "taken, mean {:.1f} us, longest {:.1f} us; of steps: {}, mean {:.1f} us, longest "
                   "{:.1f} us{}",
                   FeedProcessTag(), s_feed.number, steps, input.empty() ? "none" : input,
                   state.empty() ? "none" : state, missing, cost.samples,
                   cost.samples ? cost.sample_us / static_cast<double>(cost.samples) : 0.0,
                   cost.sample_most, cost.steps,
                   cost.steps ? cost.step_us / static_cast<double>(cost.steps) : 0.0,
                   cost.step_most,
                   cost.samples && cost.sample_us / static_cast<double>(cost.samples) > 50.0 ?
                       "; OVER THE LIMIT of 50 us mean" :
                       "");
    shadow = fmt::format("u {} n {}: {} records {} bytes{}{}; the room thread sends the end",
                         FeedProcessTag(), s_feed.number, shadow_records, shadow_bytes,
                         over ? ", OVER ITS CAP" : "", stored ? "" : ", END NOT STORED");
    Online::FeedClosed(FeedProcessTag(), s_feed.number);
  }
  // The stream hash over the first `total` records, to set beside the save's own
  // "pad stream N bytes, hash" line.
  std::size_t bytes = 0;
  for (int i = 0; i < total && bytes < s_feed.stream.size(); ++i)
    bytes += RecordSize(s_feed.stream[bytes]);
  bytes = std::min(bytes, s_feed.stream.size());
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay feed: ended at frame {} (reason {}): {} records in the game, {} sent, {} "
                 "blocks; pad stream {} bytes, hash {:016x}; room: {} blocks ({} bytes) queued, {} "
                 "refused, {} not offered; {}; v2 shadow: {}",
                 frame, reason, total, s_feed.sent, s_feed.blocks, bytes,
                 bytes ? Rollback::Harness::HashBytes(s_feed.stream.data(), bytes) : 0,
                 s_feed.room_blocks, s_feed.room_bytes, s_feed.room_refused, s_feed.room_skipped,
                 s_feed.path, shadow);
  s_feed.file.close();
  s_feed = Feed{};
}

void FeedStart(const Take& take, int frame)
{
  s_feed = Feed{};
  // No feed at all (not even the HEAD is built): no feed folder, and nothing for a room.
  {
    std::string by;
    const char* why = nullptr;
    if (!FeedDir().empty())
      why = nullptr;
    else if (!Online::InRoom())
      why = "no feed folder and no room is connected (offline play)";
    else if (PlaybackNow())
      why = "this process plays a replay";
    else if (!FeedRoomWanted(&by))
      why = by.c_str();
    if (why)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay feed: not opened for take {} at frame {}: {}", take.id,
                     frame, why);
      return;
    }
  }
  ++s_feed_number;
  s_feed.number = s_feed_number;
  if (!FeedDir().empty())
  {
    std::error_code ec;
    std::filesystem::create_directories(StringToPath(FeedDir()), ec);
    s_feed.path = fmt::format("{}/feed-{}-{}.sslf", FeedDir(), FeedProcessId(), s_feed_number);
    s_feed.file.open(StringToPath(s_feed.path), std::ios::binary | std::ios::trunc);
    if (!s_feed.file.is_open())
    {
      std::string by;
      const bool room = Online::InRoom() && !PlaybackNow() && FeedRoomWanted(&by);
      NOTICE_LOG_FMT(ROLLBACK, "Replay feed: WARNING: can't write {}{}", s_feed.path,
                     room ? "; the feed goes on without a file" : "");
      if (!room)
        return;
      s_feed.path = fmt::format("(no file: can't write feed {})", s_feed_number);
    }
  }
  else
  {
    s_feed.path = fmt::format("(no file: feed {} for the room only)", s_feed_number);
  }
  s_feed.open = true;
  s_feed.take = take.id;
  s_feed.header = take.header;
  s_feed.stream_offset = take.stream_offset;
  s_feed.section = take.section;
  s_feed.last_write_frame = frame;
  std::vector<u8> start;
  FeedPut32(start, FEED_MAGIC);
  FeedPut32(start, FEED_VERSION);
  // The file's start is not a block: a room watcher gets blocks only, the first one a HEAD.
  if (s_feed.file.is_open())
  {
    s_feed.file.write(reinterpret_cast<const char*>(start.data()),
                      static_cast<std::streamsize>(start.size()));
  }
  std::vector<u8> payload;
  FeedPut32(payload, take.stream_offset);
  FeedPut32(payload, take.section);
  payload.insert(payload.end(), take.header.begin(), take.header.end());
  std::vector<u8> head;
  FeedBlock(FEED_HEAD, payload, &head);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay feed: started at frame {} for take {}: header {} bytes, pad stream at "
                 "{:#x}, section {}; {}",
                 frame, take.id, take.header.size(), take.stream_offset, take.section,
                 s_feed.path);
  if (!s_feed.v2)
    return;
  // v2: the key two seats' HEADs of one game share (the header without the fields that grow,
  // then where the pad stream starts and its section).
  std::vector<u8> keyed = FeedHeaderKey(take.header, take.section);
  FeedPut32(keyed, take.stream_offset);
  FeedPut32(keyed, take.section);
  s_feed.key = fmt::format("{:016x}", Rollback::Harness::HashBytes(keyed.data(), keyed.size()));
  {
    std::lock_guard lock(s_shadow_mutex);
    if (s_shadow.used)
      s_shadow_last = std::move(s_shadow);
    s_shadow = FeedShadow{};
    s_shadow.used = true;
    s_shadow.u = FeedProcessTag();
    s_shadow.n = s_feed.number;
    s_shadow.key = s_feed.key;
    s_shadow.generation = s_feed.room_generation;
    s_shadow.chain = Common::SHA1::CalculateDigest(std::string_view("SSI1" + s_feed.key));
  }
  s_state_cost = {};
  s_missing_said = 0;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay feed: HEAD handed to the room: u {} n {} key {}, raw HEAD hash {:016x}, "
                 "{} bytes, {} record(s) at the take's start (take {}, frame {}), announced replay "
                 "id {}, seat {}, generation {}",
                 FeedProcessTag(), s_feed.number, s_feed.key,
                 Rollback::Harness::HashBytes(head.data(), head.size()), head.size(),
                 take.records_at_start, take.id, frame,
                 take.announced_id.empty() ? "none" : take.announced_id, Online::Seat(),
                 s_feed.room_generation);
  Online::FeedOpen(FeedProcessTag(), s_feed.number, s_feed.key, head);
}

// Called on every pass while a take records. Sends, in order, each record that can no longer
// change: written at a frame below the final end, and not waiting for a rollback's re-run.
void FeedPump(Take& take, int frame, int count_now)
{
  static int s_failed_take = -1;
  // Whether a feed is wanted is decided once per take, in FeedStart (the server's welcome can
  // turn the room output on without any switch).
  if (Rollback::IsResimulating())
    return;
  // A cut game's feed has ended: what this PC plays on alone is not sent as that game.
  if (take.feed_cut)
    return;
  if (take.broken)
  {
    FeedEnd(FEED_END_NOT_SAVED, s_feed.sent, {}, 0, {}, frame);
    return;
  }
  if (!s_feed.open && s_failed_take == take.id)
    return;
  if (!s_feed.open || s_feed.take != take.id)
  {
    // Local menus starts a second take for the same fight when the session's frames jump (the
    // records already in the buffer are the same ones): that is one feed.
    bool same = s_feed.open && s_feed.stream_offset == take.stream_offset &&
                FeedHeaderKey(s_feed.header, s_feed.section) ==
                    FeedHeaderKey(take.header, take.section);
    std::size_t at = 0;
    for (int i = 0; same && i < s_feed.sent; ++i)
    {
      const u32 size = RecordSize(s_feed.stream[at]);
      const auto had = take.records.find(i);
      if (had == take.records.end() || had->second.size() != size ||
          !std::equal(had->second.begin(), had->second.end(), s_feed.stream.begin() + at))
      {
        same = false;
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay feed: WARNING: take {} has other bytes at record {} than were "
                       "sent; the feed starts over",
                       take.id, i + 1);
      }
      at += size;
    }
    if (same)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay feed: take {} continues the feed of take {} ({} sent)",
                     take.id, s_feed.take, s_feed.sent);
      s_feed.take = take.id;
    }
    else
    {
      FeedEnd(FEED_END_RESTARTED, s_feed.sent, {}, 0, {}, frame);
      FeedStart(take, frame);
      if (!s_feed.open)
      {
        s_failed_take = take.id;
        return;
      }
    }
  }
  s_feed.idle = 0;
  int upto = s_feed.sent;
  for (;; ++upto)
  {
    const auto written = take.frame_of.find(upto);
    if (upto >= count_now || written == take.frame_of.end() || written->second >= s_final_end ||
        take.stale.contains(upto) || !take.records.contains(upto) || upto - s_feed.sent >= 600)
    {
      break;
    }
    // Once the take has a bound (its session ended or was cut), a record written at or past it
    // was played alone: never sent, whatever the final end says (it is "everything" once the
    // session is gone).
    if (take.bound >= 0 && written->second >= take.bound)
    {
      static int s_bound_take = -1;
      if (std::exchange(s_bound_take, take.id) != take.id)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Replay feed: record {} not sent: written at frame {}, at or past the "
                       "take's bound {} ({}); take {}, {} sent, final end {}",
                       upto + 1, written->second, take.bound, take.bound_source, take.id,
                       s_feed.sent, s_final_end);
      }
      break;
    }
  }
  const int count = upto - s_feed.sent;
  if (count == 0 || (count < 6 && frame - s_feed.last_write_frame < 6))
    return;
  FeedRecords(take, s_feed.sent, upto);
  s_feed.sent = upto;
  s_feed.last_write_frame = frame;
}

// The game ended and its file is being saved with `count` records: the rest of them, then the end.
void FeedGameEnded(Take& take, int count, const std::array<u8, 8>& result, int frame)
{
  if (!s_feed.open || s_feed.take != take.id)
    return;
  if (s_feed.sent < count)
  {
    FeedRecords(take, s_feed.sent, count);
    s_feed.sent = count;
  }
  else if (s_feed.sent > count)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay feed: {} records were sent, the saved game has {}: the end "
                             "tells the reader to drop the rest",
                   s_feed.sent, count);
  }
  FeedEnd(FEED_END_SAVED, count, result, take.seeds_record <= count ? take.seeds_record : 0,
          take.seeds, frame);
}

// The game was cut short with `count` records every PC confirmed: the rest of those, then the
// end with its own reason (a watcher stops at `count`). The feed of this take is not started again.
void FeedCut(Take& take, int count, const std::array<u8, 8>& result, int frame)
{
  take.feed_cut = true;
  if (!s_feed.open || s_feed.take != take.id)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay feed: cut end not sent for take {}: {} (cut at {} records)",
                   take.id, s_feed.open ? fmt::format("the open feed is take {}'s", s_feed.take) :
                                          std::string("no feed is open"),
                   count);
    return;
  }
  const int sent_before = s_feed.sent;
  if (s_feed.sent < count)
  {
    FeedRecords(take, s_feed.sent, count);
    s_feed.sent = count;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay feed: cut end sent with count {} (reason {}; {} records were "
                           "sent before it, {} now{}), take {}, frame {}",
                 count, FEED_END_CUT, sent_before, s_feed.sent,
                 sent_before > count ? "; WARNING: more than the cut keeps, the end tells the "
                                       "reader to drop the rest" : "",
                 take.id, frame);
  FeedEnd(FEED_END_CUT, count, result, take.seeds_record <= count ? take.seeds_record : 0,
          take.seeds, frame);
}

// A cut was asked for and skipped before FeedCut with this take's feed still open: the feed ends
// here (not saved) with what was sent, so what this PC plays on alone is never fed as the game.
void FeedEndSkippedCut(Take& take, const std::string& why, int frame)
{
  if (!s_feed.open || s_feed.take != take.id)
    return;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay feed: ended with reason {}: the cut was skipped ({}) with the feed open; "
                 "take {}, {} records sent, frame {}; the feed of this take is not started again",
                 FEED_END_NOT_SAVED, why, take.id, s_feed.sent, frame);
  take.feed_cut = true;
  FeedEnd(FEED_END_NOT_SAVED, s_feed.sent, {}, 0, {}, frame);
}

u32 RewindRoom()
{
  static const u32 s_room = [] {
    const char* v = std::getenv("ORCA_TEST_REPLAY_REWIND");
    const long n = v ? std::strtol(v, nullptr, 0) : 0;
    return n > 0x100 ? static_cast<u32>(n) : REWIND_ROOM;
  }();
  return s_room;
}

std::string CleanName(std::string name)
{
  for (char& c : name)
  {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u < 0x20 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos)
      c = '_';
  }
  while (!name.empty() && (name.back() == ' ' || name.back() == '.'))
    name.pop_back();
  return name;
}

std::array<std::string, 4> HudNames(const std::vector<Orca::Events::PortInfo>& ports)
{
  std::array<std::string, 4> out;
  for (const Orca::Events::PortInfo& p : ports)
  {
    if (p.port >= 0 && p.port <= 3)
      out[p.port] = p.name.empty() ? fmt::format("Player {}", p.port + 1) : p.name;
  }
  return out;
}

void AppendNames(std::vector<u8>* file, const std::array<std::string, 4>& names)
{
  constexpr std::size_t MAX_BYTES = 255;
  file->insert(file->end(), UX::ReplayPlayback::NAMES_MAGIC.begin(),
               UX::ReplayPlayback::NAMES_MAGIC.end());
  file->push_back(UX::ReplayPlayback::NAMES_VERSION);
  for (const std::string& name : names)
  {
    std::size_t n = std::min(name.size(), MAX_BYTES);
    while (n > 0 && n < name.size() && (static_cast<unsigned char>(name[n]) & 0xC0) == 0x80)
      --n;
    file->push_back(static_cast<u8>(n));
    file->insert(file->end(), name.begin(), name.begin() + static_cast<std::ptrdiff_t>(n));
  }
}

u8 ModeCode()
{
  if (Orca::Online::TournamentBestOf() != 0)
    return 4;
  const char* kind = std::getenv("ORCA_REPLAY_KIND");
  const std::string_view value = kind ? kind : "";
  if (value == "friends")
    return 1;
  if (value == "casual")
    return 2;
  if (value == "ranked")
    return 3;
  return 0;
}

std::array<u8, 8> ResultBytes(const Orca::Engine::GameResult& r, u32 clock_frames)
{
  std::array<u8, 8> out{};
  out[0] = r.kind == Orca::Engine::GameResult::Kind::Win  ? 0 :
           r.kind == Orca::Engine::GameResult::Kind::Draw ? 1 :
                                                            2;
  unsigned winners = r.winning_ports;
  if (winners == 0 && r.kind == Orca::Engine::GameResult::Kind::Win && r.winner_port >= 0 &&
      r.winner_port < 4)
  {
    winners = 1u << r.winner_port;
  }
  const u32 seconds = std::min(clock_frames / CLOCK_FRAMES_PER_SECOND, MOST_GAME_SECONDS);
  out[1] = static_cast<u8>((winners & 0xF) | RESULT_HAS_GAME_TIME | ((seconds >> 8 & 3) << 4));
  out[2] = static_cast<u8>(seconds & 0xFF);
  out[3] = ModeCode();
  for (int i = 0; i < 4; ++i)
    out[4 + i] = static_cast<u8>(static_cast<s8>(std::clamp(r.stocks[i], -1, 127)));
  return out;
}

// A cut game's result trailer: kind 2 (void), no winners, the unfinished mark, stocks -1.
std::array<u8, 8> PartialResultBytes(u32 clock_frames)
{
  std::array<u8, 8> out{};
  out[0] = 2;
  const u32 seconds = std::min(clock_frames / CLOCK_FRAMES_PER_SECOND, MOST_GAME_SECONDS);
  out[1] = static_cast<u8>(RESULT_UNFINISHED | RESULT_HAS_GAME_TIME | ((seconds >> 8 & 3) << 4));
  out[2] = static_cast<u8>(seconds & 0xFF);
  out[3] = ModeCode();
  for (int i = 0; i < 4; ++i)
    out[4 + i] = 0xFF;
  return out;
}

void AppendResult(std::vector<u8>* file, const std::array<u8, 8>& result)
{
  file->insert(file->end(), UX::ReplayPlayback::RESULT_MAGIC.begin(),
               UX::ReplayPlayback::RESULT_MAGIC.end());
  file->push_back(UX::ReplayPlayback::RESULT_VERSION);
  file->insert(file->end(), result.begin(), result.end());
}

void AppendChecks(std::vector<u8>* file, const std::vector<std::pair<u32, u64>>& sums)
{
  constexpr std::size_t MAX_CHECKS = 0xFFFF;
  if (sums.empty())
    return;
  const std::size_t count = std::min(sums.size(), MAX_CHECKS);
  file->insert(file->end(), UX::ReplayPlayback::CHECKS_MAGIC.begin(),
               UX::ReplayPlayback::CHECKS_MAGIC.end());
  file->push_back(UX::ReplayPlayback::CHECKS_VERSION);
  file->push_back(static_cast<u8>(count >> 8));
  file->push_back(static_cast<u8>(count));
  for (std::size_t i = 0; i < count; ++i)
  {
    for (int shift = 24; shift >= 0; shift -= 8)
      file->push_back(static_cast<u8>(sums[i].first >> shift));
    for (int shift = 56; shift >= 0; shift -= 8)
      file->push_back(static_cast<u8>(sums[i].second >> shift));
  }
}

void AppendSeeds(std::vector<u8>* file, int record, const std::array<u32, 3>& seeds)
{
  if (record <= 0)
    return;
  file->insert(file->end(), UX::ReplayPlayback::SEEDS_MAGIC.begin(),
               UX::ReplayPlayback::SEEDS_MAGIC.end());
  file->push_back(UX::ReplayPlayback::SEEDS_VERSION);
  const auto put = [file](u32 value) {
    for (int shift = 24; shift >= 0; shift -= 8)
      file->push_back(static_cast<u8>(value >> shift));
  };
  put(static_cast<u32>(record));
  for (const u32 seed : seeds)
    put(seed);
}

void AppendStats(std::vector<u8>* file, const Orca::Engine::PlayerStats& stats)
{
  if (stats == Orca::Engine::PlayerStats{})
    return;
  file->insert(file->end(), UX::ReplayPlayback::STATS_MAGIC.begin(),
               UX::ReplayPlayback::STATS_MAGIC.end());
  file->push_back(UX::ReplayPlayback::STATS_VERSION);
  const auto put = [file](int value) {
    const u16 word = value >= 0 && value < 0xFFFF ? static_cast<u16>(value) : u16(0xFFFF);
    file->push_back(static_cast<u8>(word >> 8));
    file->push_back(static_cast<u8>(word));
  };
  for (std::size_t port = 0; port < stats.percent.size(); ++port)
  {
    put(stats.percent[port]);
    put(stats.edge_grabs[port]);
  }
}

std::vector<std::string> PortNames(const std::vector<Orca::Events::PortInfo>& ports)
{
  std::vector<std::pair<int, std::string>> named;
  for (const Orca::Events::PortInfo& p : ports)
  {
    if (p.port < 0 || p.port > 3)
      continue;
    std::string name = CleanName(p.name);
    if (name.empty())
      name = fmt::format("P{}", p.port + 1);
    named.emplace_back(p.port, std::move(name));
  }
  std::sort(named.begin(), named.end());
  std::vector<std::string> out;
  for (auto& [port, name] : named)
    out.push_back(std::move(name));
  return out;
}

std::vector<int> NamePorts(const std::vector<Orca::Events::PortInfo>& ports)
{
  std::vector<int> out;
  for (const Orca::Events::PortInfo& p : ports)
  {
    if (p.port >= 0 && p.port <= 3)
      out.push_back(p.port);
  }
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<u8> ReadBytes(const GuestMemory& m, u32 address, u32 size)
{
  std::vector<u8> out(size);
  for (u32 i = 0; i < size; ++i)
    out[i] = m.Read8(address + i);
  return out;
}

u32 Get32(const std::vector<u8>& b, u32 at)
{
  return u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
}

u16 Get16(const std::vector<u8>& b, u32 at)
{
  return static_cast<u16>(b[at] << 8 | b[at + 1]);
}

void Put32(std::vector<u8>& b, u32 at, u32 v)
{
  b[at] = u8(v >> 24);
  b[at + 1] = u8(v >> 16);
  b[at + 2] = u8(v >> 8);
  b[at + 3] = u8(v);
}

void Put16(std::vector<u8>& b, u32 at, u16 v)
{
  b[at] = u8(v >> 8);
  b[at + 1] = u8(v);
}

void Put64(std::vector<u8>& b, u32 at, u64 v)
{
  Put32(b, at, u32(v >> 32));
  Put32(b, at + 4, u32(v));
}

bool CaptureHeader(const GuestMemory& m, u32 buffer, u32 section, Take* take)
{
  if (!m.Valid(buffer) || !m.Valid(buffer + HEADER_SIZE - 1))
    return false;
  std::vector<u8> header = ReadBytes(m, buffer, HEADER_SIZE);
  if (Get32(header, 0) != MAGIC || section >= MAX_SECTIONS)
    return false;
  const u32 blobs = u32(Get16(header, HEADER_BLOB_A)) + Get16(header, HEADER_BLOB_B);
  const u32 stream = Get32(header, HEADER_SECTIONS + section * SECTION_SIZE);
  if (stream < HEADER_SIZE + blobs || !m.Valid(buffer + stream))
    return false;
  if (blobs)
  {
    const std::vector<u8> extra = ReadBytes(m, buffer + HEADER_SIZE, blobs);
    header.insert(header.end(), extra.begin(), extra.end());
  }
  take->header = std::move(header);
  take->stream_offset = stream;
  take->section = section;
  return true;
}

bool ParseRecords(const GuestMemory& m, u32 from, u32 to, int first, int count, Take* take)
{
  u32 at = from;
  for (int i = 0; i < count; ++i)
  {
    if (at >= to || !m.Valid(at))
      return false;
    const u32 size = RecordSize(m.Read8(at));
    if (at + size > to)
      return false;
    std::vector<u8> bytes = ReadBytes(m, at, size);
    if (const auto had = take->records.find(first + i); had != take->records.end())
    {
      ++take->rewritten;
      if (had->second != bytes)
        ++take->rewritten_changed;
    }
    take->records[first + i] = std::move(bytes);
    at += size;
  }
  return at == to;
}

// Trace items 1-4 and 7-9: called on every pass (live or re-run) while a take records.
void NoteRecords(const Core::CPUThreadGuard& guard, const GuestMemory& m, Take& take, int frame,
                 int before, int seen, bool fresh)
{
  const bool rerun = Rollback::IsResimulating();
  if (rerun)
    ++take.rerun_passes;
  if (rerun && !take.in_rerun)
  {
    // A rollback starts here: every record written at this frame or later has to come again.
    for (auto it = take.frame_of.rbegin(); it != take.frame_of.rend() && it->second >= frame; ++it)
      take.stale.insert(it->first);
  }
  else if (!rerun && take.in_rerun && !take.stale.empty())
  {
    take.left_stale += take.stale.size();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay: WARNING: {} record(s) written before a rollback were not written again "
                   "by its re-run (first record {}, last {}; live again at frame {}): the file "
                   "keeps what a rolled-back frame wrote",
                   take.stale.size(), *take.stale.begin(), *take.stale.rbegin(), frame);
    take.stale.clear();
  }
  take.in_rerun = rerun;
  const int from = fresh ? 0 : before;
  const int added = seen - from;
  if (!fresh && added != 1)
  {
    u64& counter = added <= 0 ? take.frames_no_record : take.frames_many_records;
    if (++counter <= 10)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay: frame {}{} added {} records (count {} -> {}); one a frame is "
                     "expected",
                     frame, rerun ? " (re-run)" : "", added, before, seen);
    }
  }
  for (int r = from; r < seen; ++r)
  {
    take.frame_of[r] = frame;
    take.stale.erase(r);
  }
  if (!Tracing() || seen <= 0)
    return;
  const std::array<u32, 3> seeds = Rollback::Harness::GameSeeds(guard.GetSystem());
  const u32 game_frame =
      Rollback::Region::ReadMatchEnd(guard.GetSystem().GetMemory()).game_frame;
  const u32 clock = RankedSet::ReadFightClock(m).value_or(0);
  std::string pads;
  for (int r = std::max(from, seen - 4); r < seen; ++r)
  {
    const auto rec = take.records.find(r);
    pads += fmt::format("{}{}", pads.empty() ? "" : "/",
                        rec == take.records.end() ? std::string("missing") :
                                                    TraceHex(rec->second.data(), rec->second.size()));
  }
  Trace(fmt::format("R take={} rec={} frame={} rerun={} added={} gf={} clock={} seeds={:08x},{:08x},"
                    "{:08x} pads={} | {}",
                    take.id, seen, frame, rerun ? 1 : 0, added, game_frame, clock, seeds[0],
                    seeds[1], seeds[2], pads.empty() ? "-" : pads,
                    Rollback::Harness::ReplayCheckLine(guard.GetSystem())));
}

// The feed's gameplay sample at this boundary (only read from guest memory).
void NoteState(Core::System& system, Take& take, int frame, int before, int seen)
{
  // What was sampled at this frame or later belongs to a timeline that is being run again.
  while (!take.states.empty() && std::prev(take.states.end())->second.frame >= frame)
    take.states.erase(std::prev(take.states.end()));
  if (seen <= 0 || seen % CHKS_EVERY != 0 || seen == before || take.broken || take.capped ||
      take.feed_cut || !(s_feed.v2 || Online::FeedV2()))
  {
    return;
  }
  const auto began = std::chrono::steady_clock::now();
  StateSample sample;
  sample.game_frame = Rollback::Region::ReadMatchEnd(system.GetMemory()).game_frame;
  sample.sum = static_cast<u32>(Rollback::Harness::ReplayCheckSum(system));
  sample.frame = frame;
  if (const int from = TestStateRecord(); from > 0 && seen >= from)
  {
    static bool s_said = false;
    if (!std::exchange(s_said, true))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay feed: TEST switch: the feed's gameplay sums are altered from "
                               "record {} on (ORCA_TEST_FEED_STATE={}); the game and the .sse are not",
                     seen, from);
    }
    sample.sum ^= 0x5A5A5A5A;
  }
  take.states[seen] = sample;
  const double us = MicrosSince(began);
  ++s_state_cost.samples;
  s_state_cost.sample_us += us;
  s_state_cost.sample_most = std::max(s_state_cost.sample_most, us);
}

void SendFirstVersion(Take& take, const char* why);

void Prune(int frame)
{
  s_snaps.erase(s_snaps.begin(), s_snaps.lower_bound(frame - KEEP_FRAMES));
  int newest_take = -1;
  for (const auto& [f, snap] : s_snaps)
    newest_take = std::max(newest_take, snap.take);
  int oldest_take = newest_take;
  for (const auto& [f, snap] : s_snaps)
  {
    if (snap.take >= 0)
      oldest_take = std::min(oldest_take, snap.take);
  }
  for (auto& [id, take] : s_takes)
  {
    if (id < oldest_take && take.decided_unsent)
      SendFirstVersion(take, "its game is no longer followed");
  }
  std::erase_if(s_takes, [oldest_take](const auto& e) { return e.first < oldest_take; });
}

std::filesystem::path ReplayDir()
{
  return StringToPath(File::GetExeDirectory()) / "Replays";
}

std::filesystem::path KindFolder()
{
  if (Orca::Online::TournamentBestOf() != 0)
    return "Tournament";
  const char* kind = std::getenv("ORCA_REPLAY_KIND");
  const std::string_view value = kind ? kind : "";
  if (value == "friends")
    return "Friends";
  if (value == "casual")
    return std::filesystem::path("Anyone") / "Casual";
  if (value == "ranked")
    return std::filesystem::path("Anyone") / "Ranked";
  return {};
}

std::string FileName(const std::vector<std::string>& names, const std::vector<int>& ports,
                     const std::vector<u8>& body, const std::optional<std::tm>& t)
{
  std::string base;
  for (std::size_t i = 0; i < names.size(); ++i)
  {
    const int port = i < ports.size() ? ports[i] : -1;
    const std::string character =
        ReplayInfo::CharacterName(ReplayInfo::BodyCharacter(body, port));
    base += (base.empty() ? "" : "-") + names[i];
    if (!character.empty())
      base += "(" + character + ")";
  }
  if (base.empty())
    base = "replay";
  if (t)
  {
    base += fmt::format("-{:02}-{:02}-{:04}-{:02}{:02}", t->tm_mon + 1, t->tm_mday,
                        t->tm_year + 1900, t->tm_hour, t->tm_min);
  }
  return base;
}

u64 OsTimeNow()
{
  constexpr u64 TICKS_PER_SECOND = 60750000;
  const std::optional<std::tm> t = Common::LocalTime(std::time(nullptr));
  if (!t || t->tm_year < 100)
    return 0;
  const std::chrono::year_month_day ymd{std::chrono::year{t->tm_year + 1900},
                                        std::chrono::month{unsigned(t->tm_mon + 1)},
                                        std::chrono::day{unsigned(t->tm_mday)}};
  const std::chrono::sys_days days{ymd};
  const std::chrono::sys_days epoch{std::chrono::year{2000} / 1 / 1};
  const s64 seconds = s64((days - epoch).count()) * 86400 + t->tm_hour * 3600 + t->tm_min * 60 +
                      t->tm_sec;
  return u64(seconds) * TICKS_PER_SECOND;
}

// The replay library upload (2026-12-22). On by default; ORCA_REPLAY_UPLOAD=0 turns it off. After
// the .sse of any online room's game (ranked, casual, tournament, With Friends) is on disk, the
// same bytes are compressed with zlib and sent with
// PUT {site}/api/replays/{matchId}/{gameId}?ticket={room ticket}, Content-Type
// application/x-subspace-replay, from the upload worker's thread. Never during replay playback.
// The server's id is kept beside the replay in "<replay file name>.server" (text lines id=, site=,
// expires=, match=, game=, link=, saved=, uploaded=, announced=) for a later "Save replay".
// announced= is the id the room named for this game when it started (may be empty). The ticket is
// never logged or written.
constexpr std::size_t UPLOAD_MAX_RAW = 1024 * 1024;
constexpr std::size_t UPLOAD_MAX_PACKED = 256 * 1024;
constexpr std::size_t UPLOAD_MAX_REPLY = 64 * 1024;
constexpr int UPLOAD_TRIES = 3;
constexpr auto UPLOAD_RETRY_WAIT = std::chrono::seconds(5);

constexpr auto UPLOAD_SHUTDOWN_GRACE = std::chrono::seconds(2);

struct Upload
{
  bool wanted = false;
  int frame = 0;
  // `room` is the room's code at the game's end: a ticket is only used while the room is that one.
  std::string match, game, site, room;
  // The replay id and link the room announced for this game: the pair the room had when the
  // game's recording began ("" if it had none then). This is the id the upload is compared with.
  std::string announced_id, announced_link;
  // Used only when nothing was captured at the start (announced_id is ""; e.g. this player joined
  // the room after the game began): the room's pair at the game's end, and the id that pair
  // replaced. If another player's upload was already stored, the room's pair is the NEXT game's
  // and `before_id` is this game's; if not, `end_id` is this game's.
  std::string end_id, end_link, before_id;
  // Partial replays: the game was cut short and this is its part (`records` records). The room
  // may be gone before the upload runs, so the ticket this player held at the cut travels with
  // it (never logged or written). `room_gone`: no connected room with this code at the cut.
  // `held`: sent also when the room is gone (a partial, and both files of a game decided at game
  // set). `version`: 1 the first version of a game decided at game set, 2 its full file, else 0.
  bool partial = false;
  bool held = false;
  int version = 0;
  bool held_back = false;  // a first version that is not uploaded now (Take::decided_unsent)
  int records = 0;
  std::string held_ticket;
  bool room_gone = false;
  // The room the launcher knows this game by (also when nothing is uploaded).
  std::string ui_room;
};

// ---- What the launcher is told ("replay" messages; ReplayCapture.h, GameBegan) ----
struct UiGame
{
  std::string room, g, id, site;
  bool finished = false;       // a "finished" was said
  bool upload_said = false;    // ... with "upload":true
  bool cut_said = false;       // the last one said was of a cut game
  std::string why_said;
};
constexpr std::size_t UI_GAMES_KEPT = 8;
std::mutex s_ui_mutex;
std::deque<UiGame> s_ui_games;

// The record of (room, g); with no room known, the newest one named g. Under s_ui_mutex.
UiGame* UiFind(const std::string& room, const std::string& g)
{
  for (auto it = s_ui_games.rbegin(); it != s_ui_games.rend(); ++it)
  {
    if (it->g == g && (room.empty() || it->room == room))
      return &*it;
  }
  return nullptr;
}

// Under s_ui_mutex.
UiGame& UiMake(const std::string& room, const std::string& g)
{
  if (UiGame* const known = UiFind(room, g))
    return *known;
  if (s_ui_games.size() >= UI_GAMES_KEPT)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay record: the oldest game ({} in room '{}', finished {}) makes "
                             "room for a new one",
                   s_ui_games.front().g, s_ui_games.front().room,
                   s_ui_games.front().finished ? 1 : 0);
    s_ui_games.pop_front();
  }
  s_ui_games.push_back({room, g});
  return s_ui_games.back();
}

void UiReplay(const char* event, const std::string& room, const std::string& g, picojson::object o)
{
  o["ev"] = picojson::value(std::string(event));
  o["g"] = picojson::value(g);
  o["room"] = picojson::value(room);
  const bool printed = Orca::Status::Ui("replay", picojson::value(o).serialize());
  NOTICE_LOG_FMT(ROLLBACK, "Replay record: {} for game {} in room '{}': {}", event, g, room,
                 printed ? "the launcher was told" : "no launcher is listening");
}

std::string UiGameName(int start)
{
  return start >= 0 ? fmt::format("g{}", start) : std::string();
}

// A counted game ended. `upload`: its file will be written and sent; else `why` says why not
// (broken, too-short, switched-off, no-room, not-written). `id` "": the one named at the start.
// Returns the room the launcher knows the game by (`room` can be empty once the room was left).
std::string UiFinished(const std::string& room, const std::string& g, const std::string& id,
                       const std::string& site, bool cut, bool upload, const std::string& why)
{
  if (g.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay record: a game ended without a start number (cut {}, upload "
                             "{}): the launcher can't be told of it",
                   cut ? 1 : 0, upload ? 1 : 0);
    return room;
  }
  UiGame said;
  {
    std::lock_guard lock(s_ui_mutex);
    UiGame& game = UiMake(room, g);
    if (game.finished && (game.upload_said || (game.cut_said == cut && game.why_said == why)) &&
        !upload)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay record: game {} (cut {}, not uploaded: {}): not said again: "
                               "{}",
                     g, cut ? 1 : 0, why,
                     game.upload_said ? "a part of it is already on its way" : "nothing new");
      return game.room;
    }
    if (!id.empty())
      game.id = id;
    if (!site.empty())
      game.site = site;
    game.finished = true;
    game.upload_said = game.upload_said || upload;
    game.cut_said = cut;
    game.why_said = why;
    said = game;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay record: game {} finished{}: upload {}{}; announced id {}", g,
                 cut ? " (cut short)" : "", upload ? "wanted" : "NOT wanted: ",
                 upload ? "" : why, said.id.empty() ? "not known" : said.id);
  picojson::object o;
  if (!said.id.empty())
    o["id"] = picojson::value(said.id);
  if (!said.site.empty())
    o["site"] = picojson::value(said.site);
  o["cut"] = picojson::value(cut);
  o["upload"] = picojson::value(upload);
  o["why"] = picojson::value(why);
  UiReplay("finished", said.room, g, std::move(o));
  return said.room;
}

void UiWritten(const Upload& u, const std::filesystem::path& path)
{
  if (u.game.empty())
    return;
  picojson::object o;
  o["file"] = picojson::value(PathToString(path));
  UiReplay("written", u.ui_room, u.game, std::move(o));
}

void UiUploadFailed(const Upload& u, long status, const std::string& why)
{
  if (u.game.empty())
    return;
  picojson::object o;
  o["status"] = picojson::value(static_cast<double>(status));
  o["why"] = picojson::value(why);
  UiReplay("upload-failed", u.ui_room, u.game, std::move(o));
}

void UiUploaded(const Upload& u, const std::string& id, const std::string& uploaded, bool saved,
                bool unfinished)
{
  if (u.game.empty())
    return;
  {
    std::lock_guard lock(s_ui_mutex);
    if (UiGame* const game = UiFind(u.ui_room, u.game))
    {
      if (game->id != id)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay record: game {}: the id is now {} (announced: {})", u.game,
                       id, game->id.empty() ? "none" : game->id);
      }
      game->id = id;
      game->site = u.site;
    }
  }
  picojson::object o;
  o["id"] = picojson::value(id);
  o["site"] = picojson::value(u.site);
  // A number, as the server's save request takes it back; left out when the server sent none.
  u64 number = 0;
  if (TryParse(uploaded, &number) && number > 0)
    o["uploaded"] = picojson::value(static_cast<double>(number));
  o["saved"] = picojson::value(saved);
  o["unfinished"] = picojson::value(unfinished);
  UiReplay("uploaded", u.ui_room, u.game, std::move(o));
}

// The end of one upload: said as failed at whatever return UploadFile takes, unless it was sent.
struct UiUploadOutcome
{
  const Upload& upload;
  long status = 0;
  std::string why = "failed";
  bool sent = false;
  ~UiUploadOutcome()
  {
    if (!sent)
      UiUploadFailed(upload, status, why);
  }
};

// Which announced id an upload's reply is held against, and how the "done" line words it.
struct Announced
{
  // The id taken as this game's announced one ("" when none was announced); it goes into the
  // sidecar's announced= line. `link` is the link announced with it ("" when not known).
  std::string id, link;
  std::string text;
};

Announced UploadAnnounced(const Upload& u, const std::string& id)
{
  if (!u.announced_id.empty())
  {
    return {u.announced_id, u.announced_link,
            u.announced_id == id ? "as announced" : "NOT the announced id " + u.announced_id};
  }
  if (u.end_id.empty() && u.before_id.empty())
    return {"", "", "none was announced"};
  if (!u.end_id.empty() && u.end_id == id)
    return {u.end_id, u.end_link, "as announced (taken from the id current at the game's end)"};
  if (!u.before_id.empty() && u.before_id == id)
    return {u.before_id, "", "as announced (taken from the id before the current one)"};
  return {u.end_id.empty() ? u.before_id : u.end_id, u.end_id.empty() ? "" : u.end_link,
          fmt::format("NOT the announced id (none was captured at the game's start; at its end "
                      "the room's was {}, the one before it {})",
                      u.end_id.empty() ? "none" : u.end_id,
                      u.before_id.empty() ? "none" : u.before_id)};
}

struct UploadJob
{
  Upload upload;
  std::vector<u8> file;
  std::filesystem::path path;
};

// One worker thread sends the uploads, one at a time. ShutdownUploads() stops and joins it.
struct UploadWorker
{
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<UploadJob> queue;
  std::thread thread;
  // Games that were decided for upload and are not finished (file being written, queued, sending).
  int pending = 0;
  bool closing = false;
  std::atomic<bool> stop{false};
};

UploadWorker& TheUploads()
{
  // Never destroyed: no static destructor runs under a thread that may still hold it.
  static UploadWorker* const s_worker = new UploadWorker;
  return *s_worker;
}

bool UploadStopping()
{
  return TheUploads().stop.load();
}

// The wait before a retry. False when the shutdown came during it.
bool UploadWait(std::chrono::seconds time)
{
  UploadWorker& w = TheUploads();
  std::unique_lock lock(w.mutex);
  return !w.wake.wait_for(lock, time, [&w] { return w.stop.load(); });
}

// One game is no longer on its way to the server (sent, failed, or given up).
void UploadFinished()
{
  UploadWorker& w = TheUploads();
  {
    std::lock_guard lock(w.mutex);
    w.pending = std::max(0, w.pending - 1);
  }
  w.wake.notify_all();
}

const std::string& UploadSwitch()
{
  static const std::string value = [] {
    const char* v = std::getenv("ORCA_REPLAY_UPLOAD");
    return std::string(v ? v : "");
  }();
  return value;
}

// On the game thread, at the game's end: every condition, read while the room still has the match.
// `start_id` / `start_link`: the room's announced replay pair when the game's recording began.
Upload UploadDecision(const Orca::Engine::GameResult& result, const std::string& start_id,
                      const std::string& start_link)
{
  Upload u;
  u.frame = result.frame;
  const char* kind_env = std::getenv("ORCA_REPLAY_KIND");
  const std::string kind = kind_env ? kind_env : "";
  const int tournament = Orca::Online::TournamentBestOf();
  const bool playback = Common::OfflineReplay() || UX::ReplayPlayback::Requested();
  const bool in_room = Orca::Online::InRoom();
  const std::string room_match = Orca::Online::RoomMatchId();
  // The path's match id is a label: a ranked room's must be its set's id (the room's match id);
  // for every other room the server keys the replay by the room (which it takes from the ticket),
  // and a room with no match id sends the fixed text "casual".
  u.match = room_match.empty() ? "casual" : room_match;
  u.game = result.start >= 0 ? fmt::format("g{}", result.start) : "";
  u.site = Orca::Online::RoomSite();
  u.room = Orca::Online::Code();
  // The id the room named for this game is the one it had at the game's start. The room's pair
  // now may already be the next game's (another player's upload of this game was stored first),
  // so it is read only when the start gave nothing, together with the id it replaced.
  u.announced_id = start_id;
  u.announced_link = start_link;
  const std::string now_id = Orca::Online::RoomReplayId();
  const std::string before_id = Orca::Online::RoomReplayIdBefore();
  if (u.announced_id.empty())
  {
    u.end_id = now_id;
    u.end_link = Orca::Online::RoomReplayLink();
    u.before_id = before_id;
  }
  const std::string source =
      !u.announced_id.empty() ?
          fmt::format("'{}' ({}), source: captured at the game's start; the room's now is {}, "
                      "the one before it {}",
                      u.announced_id, u.announced_link.empty() ? "no link" : u.announced_link,
                      now_id.empty() ? "none" : "'" + now_id + "'",
                      before_id.empty() ? "none" : "'" + before_id + "'") :
      u.end_id.empty() && u.before_id.empty() ?
          std::string("none, source: none at the game's start, none in the room now") :
          fmt::format("not captured at the game's start, source: the fallback, the room's id "
                      "now {} ({}) or the one before it {}, whichever the upload's reply names",
                      u.end_id.empty() ? "none" : "'" + u.end_id + "'",
                      u.end_link.empty() ? "no link" : u.end_link,
                      u.before_id.empty() ? "none" : "'" + u.before_id + "'");
  const bool switched_off = UploadSwitch() == "0";
  u.wanted = !switched_off && !playback && in_room && !u.game.empty() && !u.site.empty() &&
             !u.room.empty();
  bool closing = false;
  if (u.wanted)
  {
    // A new game after a shutdown (the emulation was started again) lets the worker run again.
    UploadWorker& w = TheUploads();
    std::lock_guard lock(w.mutex);
    closing = w.closing;
    if (closing)
      u.wanted = false;
    else
    {
      w.stop = false;
      ++w.pending;
    }
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay upload: the game at frame {} {}: ORCA_REPLAY_UPLOAD='{}' (on unless 0), "
                 "playback {} (needs 0), in a room {} (needs 1), game id '{}' (from the game's "
                 "start {}; needed), site '{}' (needed), room code '{}' (needed); not conditions: "
                 "kind '{}', tournament best-of {}, room queue '{}', match id sent '{}' (the room "
                 "gave '{}'; a room with none sends 'casual'); the room's announced replay id "
                 "for this game: {}{}",
                 u.frame, u.wanted ? "WILL be uploaded once its file is written" :
                                     "will NOT be uploaded",
                 UploadSwitch(), playback ? 1 : 0, in_room ? 1 : 0, u.game, result.start, u.site,
                 u.room, kind, tournament, Orca::Online::RoomQueue(), u.match, room_match,
                 source, closing ? "; the uploads are shutting down" : "");
  u.ui_room = u.room;
  if (!playback)
  {
    u.ui_room = UiFinished(u.room, u.game, u.announced_id, u.site, false, u.wanted,
                           u.wanted ? "" : switched_off ? "switched-off" : "no-room");
  }
  return u;
}

// A cut game's part (WritePartial; `version` 0), or a file of a game decided at game set
// (`version` 1 or 2), on the thread that writes or cuts it. The room may already be gone:
// the code, site, match id and ticket are the ones last held for the game's room
// (Online::ReplayRoomHeld), and being in a room is not a condition. `kept`: what was held at game
// set; it gives the match id, so both files of the game go under one key, and the rest when
// nothing newer is held.
Upload UploadDecisionHeld(int version, int frame, int start, int records,
                          const std::string& take_room, const std::string& start_id,
                          const std::string& start_link,
                          const Orca::Online::HeldRoom* kept = nullptr)
{
  Upload u;
  u.partial = version == 0;
  u.held = true;
  u.version = version;
  u.frame = frame;
  u.records = records;
  const std::string now_room = Orca::Online::Code();
  const std::string wanted_room = kept && !kept->code.empty() ? kept->code :
                                  take_room.empty()           ? now_room :
                                                                take_room;
  Orca::Online::HeldRoom held =
      wanted_room.empty() ? Orca::Online::HeldRoom{} : Orca::Online::ReplayRoomHeld(wanted_room);
  if (kept && !kept->code.empty())
  {
    if (held.code != kept->code || held.ticket.empty() || held.site.empty())
    {
      held = *kept;
      held.live = false;
    }
    held.match = kept->match;
  }
  const bool playback = Common::OfflineReplay() || UX::ReplayPlayback::Requested();
  const bool in_room = Orca::Online::InRoom();
  u.match = held.match.empty() ? "casual" : held.match;
  u.game = start >= 0 ? fmt::format("g{}", start) : "";
  u.site = held.site;
  u.room = held.code;
  u.held_ticket = held.ticket;
  u.room_gone = !held.live || !in_room || now_room != held.code;
  u.announced_id = start_id;
  u.announced_link = start_link;
  if (u.announced_id.empty() && !u.room_gone)
  {
    u.end_id = Orca::Online::RoomReplayId();
    u.end_link = Orca::Online::RoomReplayLink();
    u.before_id = Orca::Online::RoomReplayIdBefore();
  }
  const bool switched_off = UploadSwitch() == "0";
  u.wanted = !switched_off && !playback && !u.game.empty() && !u.site.empty() && !u.room.empty() &&
             !u.held_ticket.empty();
  bool closing = false;
  if (u.wanted)
  {
    UploadWorker& w = TheUploads();
    std::lock_guard lock(w.mutex);
    closing = w.closing;
    if (closing)
      u.wanted = false;
    else
    {
      w.stop = false;
      ++w.pending;
    }
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay upload: the {} at frame {}, {} records) {}: "
                 "ORCA_REPLAY_UPLOAD='{}' (on unless 0), playback {} (needs 0), game id '{}' (from "
                 "the game's start {}; needed), site '{}' (needed), room code '{}' (needed; the "
                 "take began in room '{}', this PC is now in {}), ticket: {} (needed); the room is "
                 "{}; match id sent '{}'; the room's announced replay id for this game: {}{}",
                 version == 0 ? "partial (game cut short" :
                 version == 1 ? "first version (game decided at game set, reported" :
                                "full file (game decided at game set, reported",
                 u.frame, u.records, u.wanted ? "WILL be uploaded once its file is written" :
                                                "will NOT be uploaded",
                 UploadSwitch(), playback ? 1 : 0, u.game, start, u.site, u.room, take_room,
                 now_room.empty() ? std::string("no room") : "room '" + now_room + "'",
                 u.held_ticket.empty() ? "none held" :
                 held.live             ? "the room's current one, read now" :
                                         "the one this player last held for that room (kept when "
                                         "the room was left)",
                 u.room_gone ? fmt::format("GONE (connected {}, room object {}): the server takes "
                                           "this room's uploads for 10 minutes after it closes or "
                                           "the player leaves; the ticket can't be renewed",
                                           in_room ? 1 : 0, held.live ? "still here" : "gone") :
                               std::string("still here and connected"),
                 u.match, u.announced_id.empty() ? std::string("none captured at the start") :
                                                   "'" + u.announced_id + "'",
                 closing ? "; the uploads are shutting down" : "");
  u.ui_room = wanted_room;
  if (!playback)
  {
    u.ui_room = UiFinished(wanted_room, u.game, u.announced_id, u.site, u.partial, u.wanted,
                           u.wanted ? "" : switched_off ? "switched-off" : "no-room");
  }
  return u;
}

std::string UploadEscape(CURL* curl, const std::string& text)
{
  char* escaped = curl_easy_escape(curl, text.data(), static_cast<int>(text.size()));
  std::string out = escaped ? escaped : "";
  curl_free(escaped);
  return out;
}

size_t UploadOnWrite(char* data, size_t size, size_t count, void* user)
{
  auto* reply = static_cast<std::string*>(user);
  const size_t n = size * count;
  if (reply->size() + n > UPLOAD_MAX_REPLY)
    return 0;
  reply->append(data, n);
  return n;
}

// Non-zero ends the transfer at once (curl answers CURLE_ABORTED_BY_CALLBACK): the shutdown.
int UploadOnProgress(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
  return UploadStopping() ? 1 : 0;
}

struct UploadReply
{
  long status = 0;
  std::string error, body;
};

// One PUT. status 0 with an error text means nothing came back (a network error).
UploadReply UploadPut(const Upload& u, const std::string& ticket, const std::vector<u8>& packed,
                      std::string* shown_url)
{
  UploadReply reply;
  CURL* curl = curl_easy_init();
  if (!curl)
  {
    reply.error = "no HTTP client";
    return reply;
  }
  const std::string base = fmt::format("{}/api/replays/{}/{}", u.site, UploadEscape(curl, u.match),
                                       UploadEscape(curl, u.game));
  *shown_url = base + "?ticket=<not logged>";
  const std::string url = base + "?ticket=" + UploadEscape(curl, ticket);
  curl_slist* list = nullptr;
  list = curl_slist_append(list, "Content-Type: application/x-subspace-replay");
  list = curl_slist_append(list, "Expect:");
  // The room the game was played in (not the room this PC may be in by now): a late upload of a
  // cut-short game is filed under it. Sent only when the code is plain text safe for a header.
  if (!u.room.empty() && u.room.size() <= 64 &&
      std::all_of(u.room.begin(), u.room.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               c == '-' || c == '_';
      }))
  {
    list = curl_slist_append(list, ("X-Replay-Room: " + u.room).c_str());
  }
  Common::ConfigureCurlTLS(curl);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, reinterpret_cast<const char*>(packed.data()));
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(packed.size()));
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &UploadOnWrite);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply.body);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &UploadOnProgress);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, nullptr);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  const CURLcode code = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &reply.status);
  curl_slist_free_all(list);
  curl_easy_cleanup(curl);
  if (code != CURLE_OK)
  {
    reply.error = curl_easy_strerror(code);
    reply.status = 0;
  }
  return reply;
}

// Printable text only, so a reply can't put a line break into the log or the sidecar file.
std::string UploadClean(std::string text, std::size_t most)
{
  text.resize(std::min(text.size(), most));
  for (char& c : text)
  {
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
      c = ' ';
  }
  return text;
}

void UploadRemember(const std::filesystem::path& replay, const Upload& u, const std::string& id,
                    u64 expires, const std::string& link, bool saved, const std::string& uploaded,
                    const std::string& announced_id, bool unfinished = false,
                    bool replaced = false)
{
  const std::string path = PathToString(replay) + ".server";
  // link= is empty when the server sent none (an older server); saved= is 1 or 0; uploaded= is
  // the reply's upload time (empty when not sent), which a later save sends back so that an id
  // given to another game since is noticed; announced= is the id the room named (may be empty).
  // unfinished=1 (the server stored this file as a cut game's part) and replaced=1 (it took the
  // place of an earlier upload of the same game) are written only when the reply said so.
  const std::string text =
      fmt::format("id={}\nsite={}\nexpires={}\nmatch={}\ngame={}\nlink={}\nsaved={}\nuploaded={}\n"
                  "announced={}\n{}{}",
                  id, u.site, expires, u.match, u.game, link, saved ? 1 : 0, uploaded,
                  announced_id, unfinished ? "unfinished=1\n" : "", replaced ? "replaced=1\n" : "");
  File::IOFile out(path, "wb");
  if (!out || !out.WriteBytes(text.data(), text.size()))
  {
    ERROR_LOG_FMT(ROLLBACK, "Replay upload: couldn't write {} (id {}); Save replay can't be "
                            "offered for this file",
                  path, id);
    return;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay upload: wrote {} (id {}, expires {}{}, link {}, saved {}, "
                           "uploaded {}, announced {}{}{})",
                 path, id, expires,
                 expires ? "" : saved ? ": saved, it does not expire" : ": the server gave no expiry",
                 link.empty() ? "none" : link, saved ? "yes" : "no",
                 uploaded.empty() ? "not sent" : uploaded,
                 announced_id.empty() ? "none" : announced_id, unfinished ? ", unfinished=1" : "",
                 replaced ? ", replaced=1" : "");
}

// On the file writer's thread, after the .sse is on disk. `file` is the image that was written.
void UploadFile(const Upload& u, const std::vector<u8>& file, const std::filesystem::path& path)
{
  const std::string name = PathToString(path.filename());
  const char* const kind = u.partial ? "partial" : "decided at game set";
  UiUploadOutcome outcome{u};
  if (file.empty() || file.size() > UPLOAD_MAX_RAW)
  {
    outcome.why = "too-large";
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} not uploaded: {} bytes (the limit is {})", name,
                   file.size(), UPLOAD_MAX_RAW);
    return;
  }
  uLongf packed_size = compressBound(static_cast<uLong>(file.size()));
  std::vector<u8> packed(packed_size);
  const int z = compress2(packed.data(), &packed_size, file.data(), static_cast<uLong>(file.size()),
                          Z_BEST_COMPRESSION);
  if (z != Z_OK)
  {
    outcome.why = "not-packed";
    ERROR_LOG_FMT(ROLLBACK, "Replay upload: {} not uploaded: zlib failed ({}) on {} bytes", name, z,
                  file.size());
    return;
  }
  packed.resize(packed_size);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay upload: {} is {} bytes, {} compressed (zlib; hash of the file {:016x}), "
                 "match '{}', game '{}'",
                 name, file.size(), packed.size(),
                 Rollback::Harness::HashBytes(file.data(), file.size()), u.match, u.game);
  if (packed.size() > UPLOAD_MAX_PACKED)
  {
    outcome.why = "too-large";
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} not uploaded: {} compressed bytes (the limit is {})",
                   name, packed.size(), UPLOAD_MAX_PACKED);
    return;
  }
  const auto began = std::chrono::steady_clock::now();
  const auto abandoned = [&](int attempt, const char* when) {
    outcome.why = "shutdown";
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: abandoned at shutdown on attempt {}: {} ({}), match "
                             "'{}', game '{}', {} ms after the file was written; the file is on "
                             "this PC only",
                   attempt, name, when, u.match, u.game,
                   std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - began).count());
  };
  const auto room_changed = [&](int attempt, const std::string& now, const char* when) {
    outcome.why = "room-changed";
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} room changed, not uploaded: the game was played in "
                             "room '{}', this PC is now in {} ({}, attempt {}); match '{}', game "
                             "'{}'",
                   name, u.room, now.empty() ? std::string("no room") : "room '" + now + "'", when,
                   attempt, u.match, u.game);
  };
  // `tries` grows by one when a 403 makes the ticket be renewed (once).
  int tries = UPLOAD_TRIES;
  bool renewed = false, fresh = false, pause = false, held_said = false;
  for (int attempt = 1; attempt <= tries; ++attempt)
  {
    if (pause && !UploadWait(UPLOAD_RETRY_WAIT))
    {
      abandoned(attempt, "during the wait before it");
      return;
    }
    if (UploadStopping())
    {
      abandoned(attempt, "before it was sent");
      return;
    }
    pause = true;
    // The server takes the room, the mode and the player list from the ticket, so a ticket is
    // only asked for and used while this PC is still in the room the game was played in.
    // A cut game's part and the files of a game decided at game set (u.held) are sent even though
    // the room is gone: with the ticket this player held then, which can't be renewed.
    const std::string room_now = Orca::Online::Code();
    if (room_now != u.room && !u.held)
    {
      room_changed(attempt, room_now, "before the ticket was read");
      return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::string ticket, store, ticket_error, shown_url = u.site + "/api/replays/...";
    UploadReply reply;
    const bool fresh_ticket = std::exchange(fresh, false);
    bool held_used = false;
    if (room_now != u.room)
    {
      ticket = u.held_ticket;
      held_used = true;
      if (!std::exchange(held_said, true))
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} ({}) the room is gone: the game was "
                                 "played in room '{}', this PC is now in {}; sent with the ticket "
                                 "this player last held for that room (no room to renew it from: a "
                                 "403 is final)",
                       name, kind, u.room,
                       room_now.empty() ? std::string("no room") : "room '" + room_now + "'");
      }
    }
    else if (!Orca::Online::FreshTicket(fresh_ticket, &ticket, &store, &ticket_error) ||
             ticket.empty())
    {
      if (u.held && !u.held_ticket.empty())
      {
        ticket = u.held_ticket;
        held_used = true;
        NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} ({}) the room gave no ticket{} ({}): sent "
                                 "with the ticket this player held at the {}",
                       name, kind, fresh_ticket ? " (a new one was asked for)" : "",
                       UploadClean(ticket_error, 200), u.partial ? "cut" : "decision");
      }
      else
      {
        reply.error = fmt::format("no room ticket{}: {}",
                                  fresh_ticket ? " (a new one was asked for)" : "",
                                  UploadClean(ticket_error, 200));
      }
    }
    else if (const std::string now = Orca::Online::Code(); now != u.room && !u.held)
    {
      room_changed(attempt, now, "after the ticket was read");
      return;
    }
    if (reply.error.empty())
    {
      reply = UploadPut(u, ticket, packed, &shown_url);
      // The reply is logged below; something between this PC and the server (a proxy's error page)
      // may print the requested URL, which carries the ticket.
      for (std::string* text : {&reply.body, &reply.error})
      {
        for (std::size_t at = ticket.empty() ? std::string::npos : text->find(ticket);
             at != std::string::npos; at = text->find(ticket, at))
        {
          text->replace(at, ticket.size(), "<not logged>");
        }
      }
    }
    outcome.status = reply.status;
    outcome.why = reply.status == 0 ? "no-answer" : "refused";
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} attempt {} of {}: PUT {} -> HTTP {}{} in {} ms, "
                             "reply {} bytes, {} ticket",
                   name, attempt, tries, shown_url, reply.status,
                   reply.error.empty() ? "" : " (" + reply.error + ")", ms, reply.body.size(),
                   held_used    ? "the last held (kept from the cut or the decision)" :
                   fresh_ticket ? "renewed" :
                                  "the room's current");
    if (UploadStopping() && reply.status != 200 && reply.status != 201)
    {
      abandoned(attempt, "while it was being sent");
      return;
    }
    if (reply.status == 403 && held_used)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} ({}) HTTP 403 on attempt {} (reply '{}') "
                               "with the ticket last held: it can't be renewed (the room is gone "
                               "or gave none), so this is final; the server takes a closed room's "
                               "uploads for 10 minutes only",
                     name, kind, attempt, UploadClean(reply.body, 200));
    }
    if (reply.status == 403 && !renewed && !held_used)
    {
      // The room's stored ticket can be one the server no longer knows (it restarted). Once only.
      renewed = true;
      fresh = true;
      pause = false;
      ++tries;
      NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} HTTP 403 on attempt {} (reply '{}'): the room "
                               "ticket is renewed once and the upload tried once more; a second "
                               "403 is final",
                     name, attempt, UploadClean(reply.body, 200));
      continue;
    }
    // 429 (upload limit), 503 (no library) and 507 (storage full) are final, as is every 4xx.
    const bool again = reply.status == 0 ||
                       (reply.status >= 500 && reply.status != 503 && reply.status != 507);
    if (again && attempt < tries)
      continue;
    const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - began).count();
    picojson::value json;
    picojson::object o;
    if (Orca::Json::ParseJson(reply.body, &json) && json.is<picojson::object>())
      o = json.get<picojson::object>();
    const auto text_of = [&o](const char* key) {
      const auto it = o.find(key);
      return it != o.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                             std::string();
    };
    if (reply.status == 200 || reply.status == 201)
    {
      const std::string id = text_of("id");
      const bool clean = !id.empty() && id.size() <= 128 &&
                         std::ranges::all_of(id, [](unsigned char c) { return c > 0x20 && c < 0x7F; });
      u64 expires = 0;
      if (const auto it = o.find("expires"); it != o.end() && it->second.is<double>() &&
                                             it->second.get<double>() > 0)
        expires = static_cast<u64>(it->second.get<double>());
      if (!clean)
      {
        outcome.why = "no-id";
        ERROR_LOG_FMT(ROLLBACK, "Replay upload: {} FAILED after {} attempt(s), {} ms: HTTP {} but "
                                "the reply has no usable id ('{}')",
                      name, attempt, total_ms, reply.status, UploadClean(reply.body, 200));
        return;
      }
      // The id is 8 characters of "23456789abcdefghjkmnpqrstuvwxyz" (one per game, reusable once
      // freed) or, from an older server, 32 hex digits. Another form is kept but said in the log.
      const bool short_id = id.size() == 8 && std::ranges::all_of(id, [](char c) {
        return std::string_view("23456789abcdefghjkmnpqrstuvwxyz").find(c) != std::string_view::npos;
      });
      const bool long_id = id.size() == 32 && std::ranges::all_of(id, [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
      });
      // The link is where "Save replay" sends the user: an http(s) address without spaces, or none.
      std::string link = text_of("link");
      const bool link_sent = o.find("link") != o.end();
      const bool link_ok =
          !link.empty() && link.size() <= 512 &&
          (link.starts_with("https://") || link.starts_with("http://")) &&
          std::ranges::all_of(link, [](unsigned char c) { return c > 0x20 && c < 0x7F; });
      if (!link_ok)
      {
        if (link_sent)
        {
          WARN_LOG_FMT(ROLLBACK, "Replay upload: {} the reply's link is not usable and is not kept "
                                 "('{}', {} bytes)",
                       name, UploadClean(link, 200), link.size());
        }
        link.clear();
      }
      const auto saved_it = o.find("saved");
      const bool saved_sent = saved_it != o.end() && saved_it->second.is<bool>();
      const bool saved = saved_sent && saved_it->second.get<bool>();
      // The upload time: a number of seconds (kept as a whole number) or a short text.
      std::string uploaded;
      if (const auto it = o.find("uploaded"); it != o.end())
      {
        if (it->second.is<double>() && it->second.get<double>() > 0 &&
            it->second.get<double>() < 1e15)
          uploaded = fmt::format("{}", static_cast<u64>(it->second.get<double>()));
        else if (it->second.is<std::string>())
        {
          uploaded = UploadClean(it->second.get<std::string>(), 64);
          std::erase(uploaded, ' ');
        }
      }
      // Held against the id announced when the game started (see UploadAnnounced).
      const Announced named = UploadAnnounced(u, id);
      const std::string& announced = named.text;
      NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} done after {} attempt(s), {} ms: {} as id {} "
                               "({}; {}), expires {}, link {}, saved {}, uploaded {}",
                     name, attempt, total_ms,
                     reply.status == 201 ? "stored" :
                                           "the server already had this room's game (first "
                                           "upload wins)",
                     id,
                     short_id ? "8-character id" :
                     long_id ? "32-hex id, an older server" : "an id of an unexpected form",
                     announced, expires,
                     link.empty() ? (link_sent ? "none (unusable)" : "none (not sent)") : link,
                     saved ? "yes" : saved_sent ? "no" : "no (not sent)",
                     uploaded.empty() ? "not sent" : uploaded);
      if (!named.link.empty() && !link.empty() && named.link != link)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} the reply's link is not the one the room "
                                 "announced ({}); the reply's is kept",
                       name, named.link);
      }
      // Partial replays: the server says whether it holds this file as a cut game's part
      // ("unfinished") and whether it took the place of an earlier upload ("replaced").
      const auto flag_of = [&o](const char* key) {
        const auto it = o.find(key);
        return it == o.end() ? -1 : it->second.is<bool>() ? (it->second.get<bool>() ? 1 : 0) : -2;
      };
      const int unfinished = flag_of("unfinished"), replaced = flag_of("replaced");
      const auto flag_text = [](int flag) {
        return flag == 1 ? "true" : flag == 0 ? "false" : flag == -1 ? "not sent" : "not a boolean";
      };
      NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} reply: HTTP {}, id {}, unfinished {}, replaced "
                               "{}; this file is {} ({} records)",
                     name, reply.status, id, flag_text(unfinished), flag_text(replaced),
                     u.partial ? "a partial (game cut short)" : "a finished game",
                     u.partial ? fmt::format("{}", u.records) : std::string("all its"));
      if (u.partial != (unfinished == 1) && unfinished != -1)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} WARNING: the server's 'unfinished' ({}) is not "
                                 "what this file is ({}): it kept another upload of this game, or "
                                 "reads the mark differently",
                       name, flag_text(unfinished), u.partial ? "a partial" : "finished");
      }
      if (u.version != 0)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay: {}: {} records, upload: HTTP {}, id {}, {}, {} ms",
                       u.version == 1 ? "first version" :
                                        "full file replaces the first version",
                       u.records, reply.status, id,
                       replaced == 1         ? "replaced" :
                       reply.status == 201   ? "stored" :
                                               "have",
                       total_ms);
      }
      UploadRemember(path, u, id, expires, link, saved, uploaded, named.id, unfinished == 1,
                     replaced == 1);
      outcome.sent = true;
      UiUploaded(u, id, uploaded, saved, unfinished == 1);
      return;
    }
    ERROR_LOG_FMT(ROLLBACK, "Replay upload: {} FAILED after {} attempt(s), {} ms: HTTP {}{}{}; "
                            "reply '{}'; match '{}', game '{}'",
                  name, attempt, total_ms, reply.status,
                  reply.error.empty() ? "" : " (" + reply.error + ")",
                  reply.status == 507 ? " (the server's replay storage is full; not retried)" :
                  reply.status == 503 ? " (the server keeps no replays or its library is off; not "
                                        "retried)" :
                  reply.status == 429 ? " (the server's upload limit was reached, for this minute "
                                        "or for this room; not retried)" :
                  reply.status == 413 ? " (too large for the server)" :
                  reply.status == 403 ?
                  (renewed ? " (refused again with a renewed ticket: the server does not know "
                             "this room, the match id is not this ranked room's set, or an older "
                             "server that takes queue matches only)" :
                             " (bad ticket, or not this ranked room's set)") :
                  reply.status == 400 ? " (the server's own reason is the reply text)" :
                                        "",
                  UploadClean(reply.body, 200), u.match, u.game);
    if (u.version != 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: {}: {} records, upload: HTTP {} '{}', {} ms",
                     u.version == 1 ? "first version" : "full file replaces the first version",
                     u.records, reply.status, UploadClean(reply.body, 200), total_ms);
    }
    return;
  }
}

void UploadWorkerLoop()
{
  UploadWorker& w = TheUploads();
  for (;;)
  {
    UploadJob job;
    {
      std::unique_lock lock(w.mutex);
      w.wake.wait(lock, [&w] { return w.stop.load() || !w.queue.empty(); });
      if (w.stop)
      {
        for (const UploadJob& left : w.queue)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Replay upload: abandoned at shutdown on attempt 1: {} (still "
                                   "queued), match '{}', game '{}'; the file is on this PC only",
                         PathToString(left.path.filename()), left.upload.match, left.upload.game);
        }
        w.pending = std::max(0, w.pending - static_cast<int>(w.queue.size()));
        const std::deque<UploadJob> dropped = std::exchange(w.queue, {});
        lock.unlock();
        for (const UploadJob& left : dropped)
          UiUploadFailed(left.upload, 0, "shutdown");
        w.wake.notify_all();
        return;
      }
      job = std::move(w.queue.front());
      w.queue.pop_front();
    }
    UploadFile(job.upload, job.file, job.path);
    UploadFinished();
  }
}

// On the file writer's thread, after the .sse is on disk: hands the upload to the worker.
void UploadQueue(Upload upload, std::vector<u8> file, std::filesystem::path path)
{
  UploadWorker& w = TheUploads();
  const std::string name = PathToString(path.filename());
  std::size_t waiting = 0;
  bool started = false;
  bool too_late = false;
  {
    std::lock_guard lock(w.mutex);
    if (w.stop)
    {
      too_late = true;
      w.pending = std::max(0, w.pending - 1);
      NOTICE_LOG_FMT(ROLLBACK, "Replay upload: abandoned at shutdown on attempt 1: {} (its file "
                               "was written after the shutdown began), match '{}', game '{}'; the "
                               "file is on this PC only",
                     name, upload.match, upload.game);
    }
    else
    {
      w.queue.push_back(UploadJob{std::move(upload), std::move(file), std::move(path)});
      waiting = w.queue.size();
      if (!w.thread.joinable())
      {
        w.thread = std::thread(UploadWorkerLoop);
        started = true;
      }
    }
  }
  w.wake.notify_all();
  // `upload` was not moved from then.
  if (too_late)
    UiUploadFailed(upload, 0, "shutdown");
  if (waiting)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: {} queued for the upload worker ({} waiting{})", name,
                   waiting, started ? "; worker started" : "");
  }
}

// Detached file writes not yet on disk (WriteAsync), so the shutdown path can wait for them.
struct Writers
{
  std::mutex mutex;
  std::condition_variable done;
  int pending = 0;
};
Writers& TheWriters()
{
  static Writers* const s_writers = new Writers;  // never destroyed: detached threads use it
  return *s_writers;
}

// The shutdown path: a file handed to the detached writer by an earlier cut, at a game set, or by a
// game that ended just now, is on disk before the process can exit. Returns the ms waited.
s64 WaitForWriters(const char* caller, const char* what = "Replay partial: synchronous cut")
{
  constexpr std::chrono::milliseconds LIMIT{2000};
  Writers& w = TheWriters();
  const auto began = std::chrono::steady_clock::now();
  int before = 0, after = 0;
  {
    std::unique_lock lock(w.mutex);
    before = w.pending;
    if (before > 0)
      w.done.wait_for(lock, LIMIT, [&w] { return w.pending == 0; });
    after = w.pending;
  }
  const s64 waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - began).count();
  NOTICE_LOG_FMT(ROLLBACK, "{} (caller {}): {} file(s) were with the detached writer; waited {} ms "
                           "(at most {} ms), {} still not on disk{}",
                 what, caller, before, waited, LIMIT.count(), after,
                 after > 0 ? " (WARNING: may be lost at exit)" : "");
  return waited;
}

// The path of the first version, once its writer is done; "" when there is none to write over.
// On the full file's writer thread.
std::filesystem::path FirstVersionPath(DecidedFile& first)
{
  constexpr std::chrono::milliseconds LIMIT{5000};
  std::unique_lock lock(first.mutex);
  if (!first.done.wait_for(lock, LIMIT, [&first] { return first.finished; }))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: the first version is not written after {} ms; the full "
                             "file gets its own name",
                   LIMIT.count());
    return {};
  }
  if (!first.written)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: the first version was not written; the full file gets its own "
                             "name");
    return {};
  }
  std::error_code ec;
  if (!std::filesystem::exists(first.path, ec))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: the first version is no longer at {} (moved, renamed "
                             "or deleted); the full file gets its own name",
                   PathToString(first.path));
    return {};
  }
  return first.path;
}

// Writes `file` over `path` through a temporary file beside it, so that a reader or an exit in the
// middle finds one whole version or the other. False: the first version is still there.
bool WriteOver(const std::filesystem::path& path, const std::vector<u8>& file)
{
  constexpr int TRIES = 10;
  constexpr std::chrono::milliseconds PAUSE{100};
  const std::filesystem::path target = path;
  const std::string temp = PathToString(path) + ".tmp";
  std::error_code ec;
  {
    File::IOFile out(temp, "wb");
    if (!out || !out.WriteBytes(file.data(), file.size()) || !out.Close())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: couldn't write {}", temp);
      out.Close();
      std::filesystem::remove(StringToPath(temp), ec);
      return false;
    }
  }
  // The launcher may be reading the first version just now.
  for (int i = 1; i <= TRIES; ++i)
  {
    std::filesystem::rename(StringToPath(temp), target, ec);
    if (!ec)
      return true;
    if (i < TRIES)
      std::this_thread::sleep_for(PAUSE);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: couldn't replace {} ({})", PathToString(path), ec.message());
  std::filesystem::remove(StringToPath(temp), ec);
  return false;
}

// `sync` (partial replays, the shutdown path): the file is written on the calling thread and is
// on disk when this returns; the detached writer can lose the race with the process's exit.
// `first` (a game decided at game set): with upload.version 1 this file is the first version and
// says there when it is done; with 2 it is the full file and goes over the first version's path.
void WriteAsync(std::vector<u8> body, std::vector<std::string> names, std::vector<int> ports,
                std::array<std::string, 4> hud_names, int records, std::array<u8, 8> result,
                Orca::Engine::PlayerStats stats, std::vector<std::pair<u32, u64>> sums,
                int seeds_record, std::array<u32, 3> seeds, Upload upload, bool sync = false,
                std::shared_ptr<DecidedFile> first = nullptr)
{
  const char* const label = first ? "Replay" : "Replay partial";
  auto write = [body = std::move(body), names = std::move(names), ports = std::move(ports),
               hud_names = std::move(hud_names), upload = std::move(upload),
               first = std::move(first), records, result, stats, sums = std::move(sums),
               seeds_record, seeds]() mutable {
    const auto began = std::chrono::steady_clock::now();
    const int version = upload.version;
    // Said at every way out, and only after the upload is queued: the uploads go in that order.
    struct FirstDone
    {
      DecidedFile* file;
      std::filesystem::path path;
      int records;
      ~FirstDone()
      {
        if (!file)
          return;
        {
          std::lock_guard lock(file->mutex);
          file->finished = true;
          file->written = !path.empty();
          file->path = path;
          file->records = records;
        }
        file->done.notify_all();
      }
    } first_done{version == 1 ? first.get() : nullptr, {}, records};
    std::vector<u8> file = BuildFile(body, OsTimeNow());
    AppendNames(&file, hud_names);
    AppendResult(&file, result);
    AppendChecks(&file, sums);
    AppendSeeds(&file, seeds_record, seeds);
    if (result[0] < 2)  // a win or a draw
      AppendStats(&file, stats);
    if (const std::filesystem::path over =
            version == 2 && first ? FirstVersionPath(*first) : std::filesystem::path{};
        !over.empty())
    {
      const bool replaced = WriteOver(over, file);
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay: full file replaces the first version: records {} -> {}, result bytes "
                     "{}, {}{}",
                     first->records, records, TraceHex(result.data(), result.size()), PathToString(over),
                     replaced ? "" :
                                ": NOT replaced on this PC, the first version stays there; the "
                                "upload is the full file");
      UiWritten(upload, over);
      if (upload.wanted)
        UploadQueue(std::move(upload), std::move(file), over);
      return;
    }
    const std::optional<std::tm> t = Common::LocalTime(std::time(nullptr));
    std::filesystem::path dir = ReplayDir() / KindFolder();
    if (t)
      dir = dir / fmt::format("{:04}", t->tm_year + 1900) / fmt::format("{:02}", t->tm_mon + 1);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string base = FileName(names, ports, body, t);
    std::filesystem::path path = dir / StringToPath(base + EXTENSION);
    for (int n = 2; std::filesystem::exists(path, ec) && n < 1000; ++n)
      path = dir / StringToPath(fmt::format("{}-{}{}", base, n, EXTENSION));
    File::IOFile out(PathToString(path), "wb");
    if (!out || !out.WriteBytes(file.data(), file.size()))
    {
      ERROR_LOG_FMT(ROLLBACK, "Replay: couldn't write {}", PathToString(path));
      if (upload.wanted)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay upload: the game at frame {} not uploaded: its file was "
                                 "not written",
                       upload.frame);
        UiUploadFailed(upload, 0, "not-written");
        UploadFinished();
      }
      return;
    }
    NOTICE_LOG_FMT(ROLLBACK, "Replay: saved {} ({} frames, {} bytes, {} gameplay checks){}",
                   PathToString(path.filename()), records, file.size(), sums.size(),
                   upload.partial ? " (game cut short)" :
                   version == 1   ? " (first version, up to game set)" :
                                    "");
    out.Close();
    if (version == 1)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: first version written in {} ms: {}",
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - began).count(),
                     PathToString(path));
      first_done.path = path;
    }
    if (upload.held_back && first)
    {
      std::lock_guard lock(first->mutex);
      first->unsent = std::move(file);
      return;
    }
    UiWritten(upload, path);
    if (upload.wanted)
      UploadQueue(std::move(upload), std::move(file), std::move(path));
  };
  if (!sync)
  {
    {
      std::lock_guard lock(TheWriters().mutex);
      ++TheWriters().pending;
    }
    std::thread([write = std::move(write)]() mutable {
      write();
      Writers& w = TheWriters();
      {
        std::lock_guard lock(w.mutex);
        --w.pending;
      }
      w.done.notify_all();
    }).detach();
    return;
  }
  const auto began = std::chrono::steady_clock::now();
  write();
  NOTICE_LOG_FMT(ROLLBACK, "{}: synchronous write took {} ms on thread {} ({} records)", label,
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - began).count(),
                 std::hash<std::thread::id>{}(std::this_thread::get_id()), records);
}
}

void ShutdownUploads()
{
  UploadWorker& w = TheUploads();
  const auto began = std::chrono::steady_clock::now();
  const auto ms_since = [](std::chrono::steady_clock::time_point from) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - from).count();
  };
  std::thread worker;
  int pending_at_start = 0, pending_at_stop = 0;
  {
    std::unique_lock lock(w.mutex);
    if (w.closing)
    {
      // Another thread is already here and joins the worker.
      return;
    }
    if (!w.thread.joinable() && w.pending == 0)
    {
      // Nothing was ever uploaded, or an earlier call already stopped everything.
      w.stop = true;
      return;
    }
    w.closing = true;
    pending_at_start = w.pending;
    // A game that ended just before the stop gets a short time to reach the server while the
    // room (and its ticket) is still there.
    w.wake.wait_for(lock, UPLOAD_SHUTDOWN_GRACE, [&w] { return w.pending == 0; });
    pending_at_stop = w.pending;
    w.stop = true;
    worker = std::move(w.thread);
  }
  w.wake.notify_all();
  const auto grace_ms = ms_since(began);
  const auto join_began = std::chrono::steady_clock::now();
  const bool had_worker = worker.joinable();
  if (had_worker)
    worker.join();
  {
    std::lock_guard lock(w.mutex);
    w.closing = false;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay upload: shutdown: {} game(s) were on their way; waited {} ms "
                           "(at most {} ms) for them, {} left and told to stop; worker {} in {} ms",
                 pending_at_start, grace_ms,
                 std::chrono::duration_cast<std::chrono::milliseconds>(UPLOAD_SHUTDOWN_GRACE)
                     .count(),
                 pending_at_stop, had_worker ? "joined" : "was not running", ms_since(join_began));
}

namespace
{
std::mutex s_trace_mutex;
std::ofstream s_trace_out;
bool s_trace_tried = false;
u64 s_trace_lines = 0;

bool OpenTrace()
{
  if (std::exchange(s_trace_tried, true))
    return s_trace_out.is_open();
  std::string path;
  if (const char* direct = std::getenv("ORCA_REPLAY_TRACE"); direct && *direct)
  {
    path = direct;
  }
  else if (const char* blocks = std::getenv("ORCA_DESYNC_BLOCKS"); blocks && *blocks)
  {
    path = blocks;
    constexpr std::string_view TAIL = "-blocks.txt";
    if (path.size() > TAIL.size() && path.ends_with(TAIL))
      path.resize(path.size() - TAIL.size());
    path += "-replay.txt";
  }
  if (path.empty())
    return false;
  s_trace_out.open(path, std::ios::out | std::ios::app);
  NOTICE_LOG_FMT(ROLLBACK, "Replay trace: {} {}", s_trace_out.is_open() ? "writing" :
                                                                           "COULD NOT OPEN",
                 path);
  return s_trace_out.is_open();
}
}  // namespace

bool Tracing()
{
  std::lock_guard lock(s_trace_mutex);
  return OpenTrace();
}

void Trace(const std::string& line)
{
  std::lock_guard lock(s_trace_mutex);
  if (!OpenTrace())
    return;
  s_trace_out << line << '\n';
  if (++s_trace_lines % 32 == 0)
    s_trace_out.flush();
}

void TraceFlush()
{
  std::lock_guard lock(s_trace_mutex);
  if (s_trace_out.is_open())
    s_trace_out.flush();
}

std::string TraceHex(const u8* data, std::size_t size)
{
  std::string out;
  out.reserve(size * 2);
  for (std::size_t i = 0; i < size; ++i)
    out += fmt::format("{:02x}", data[i]);
  return out;
}

u32 RecordSize(u8 flag)
{
  return 1 + 4 * static_cast<u32>(std::popcount(static_cast<unsigned>(flag & 0xF))) +
         4 * ((flag >> 4) & 7);
}

namespace
{
// The .sse body with the take's first `n` records (all of them held): the header as captured, its
// four count and size fields filled in, then the pad stream.
std::vector<u8> TakeBody(const Take& take, int n)
{
  std::vector<u8> body = take.header;
  body.resize(take.stream_offset, 0);
  for (int i = 0; i < n; ++i)
  {
    const std::vector<u8>& bytes = take.records.at(i);
    body.insert(body.end(), bytes.begin(), bytes.end());
  }
  const u32 stream = static_cast<u32>(body.size() - take.stream_offset);
  Put16(body, HEADER_FRAMES, static_cast<u16>(n));
  Put32(body, HEADER_LENGTH, stream);
  const u32 entry = HEADER_SECTIONS + take.section * SECTION_SIZE;
  Put32(body, entry + 4, stream);
  Put16(body, entry + 8, static_cast<u16>(n));
  return body;
}

u64 StreamHash(const Take& take, const std::vector<u8>& body)
{
  const std::size_t size = body.size() - take.stream_offset;
  return size ? Rollback::Harness::HashBytes(body.data() + take.stream_offset, size) : 0;
}

std::vector<std::pair<u32, u64>> TakeSums(const Take& take, int n)
{
  std::vector<std::pair<u32, u64>> sums;
  for (const auto& [record, sum] : take.sums)
  {
    if (record <= n)
      sums.emplace_back(static_cast<u32>(record), sum);
  }
  return sums;
}

// The first version of a game decided at game set, with the records written at frames below
// `final_end` and up to the decided frame + DECIDED_TAIL_FRAMES. Without `now` it is written only
// when all of those are final, else it waits on. True when it no longer waits.
// `last`: no full file will come.
bool WriteDecided(Take& take, int final_end, bool now, bool sync, const char* why,
                  bool last = false)
{
  const int most = take.decided_result.decided_frame + DECIDED_TAIL_FRAMES + 1;
  const int end = std::min(final_end, most);
  if (!now && end < most)
    return false;
  int n = 0;
  const char* stop = "the take's end";
  for (; n < MAX_RECORDS && take.records.contains(n); ++n)
  {
    const auto written = take.frame_of.find(n);
    if (take.stale.contains(n))
      stop = "stale (a rollback has yet to write it again)";
    else if (written == take.frame_of.end())
      stop = "no frame known for it";
    else if (written->second >= end)
      stop = end < most ? "not final" : "past game set";
    else
      continue;
    break;
  }
  if (!now && take.stale.contains(n))
    return false;
  take.decided_waiting = false;
  if (n == 0 || take.broken)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: no first version at game set: take {} {} (first stop: "
                             "{}; {}); the file is written at the fight's end",
                   take.id, take.broken ? "is broken" : "has no final record", stop, why);
    return true;
  }
  std::vector<u8> body = TakeBody(take, n);
  const std::vector<u8> key = FeedHeaderKey(
      std::vector<u8>(body.begin(), body.begin() + HEADER_SIZE), take.section);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay: first version at game set: take {}, records {} (<= frame {}; the last "
                 "written at frame {}; stopped at: {}), clock {}, result bytes {}, header hash "
                 "{:016x} (without the fields that differ between PCs {:016x}), stream hash {:016x}, "
                 "write on {} ({}; final end {}, take bound {})",
                 take.id, n, most - 1, take.frame_of.at(n - 1), stop, take.decided_clock,
                 TraceHex(take.decided_bytes.data(), take.decided_bytes.size()),
                 Rollback::Harness::HashBytes(body.data(), HEADER_SIZE),
                 Rollback::Harness::HashBytes(key.data(), key.size()), StreamHash(take, body),
                 sync ? "this thread" : "the writer thread", why, final_end, take.bound);
  take.decided_file = std::make_shared<DecidedFile>();
  const Orca::Engine::GameResult& r = take.decided_result;
  take.decided_unsent = !last && take.decided_bytes[0] >= 2;
  Upload upload;
  if (take.decided_unsent)
  {
    upload.held = true;
    upload.held_back = true;
    upload.version = 1;
    upload.frame = r.frame;
    upload.records = n;
    NOTICE_LOG_FMT(ROLLBACK, "Replay upload: the first version of take {} is a no contest: not "
                             "uploaded unless no full file comes",
                   take.id);
  }
  else
  {
    upload = UploadDecisionHeld(1, r.frame, r.start, n, take.room_code, take.announced_id,
                                take.announced_link, &take.decided_room);
  }
  WriteAsync(std::move(body), take.names, take.name_ports, take.hud_names, n, take.decided_bytes,
             r.stats, TakeSums(take, n), take.seeds_record <= n ? take.seeds_record : 0, take.seeds,
             std::move(upload), sync, take.decided_file);
  return true;
}

// The first version that was held back (Take::decided_unsent) is the game's replay after all.
void SendFirstVersion(Take& take, const char* why)
{
  constexpr std::chrono::milliseconds LIMIT{2000};
  take.decided_unsent = false;
  DecidedFile& first = *take.decided_file;
  std::vector<u8> file;
  std::filesystem::path path;
  int records = 0;
  {
    // Written seconds ago, as a rule.
    std::unique_lock lock(first.mutex);
    if (first.done.wait_for(lock, LIMIT, [&first] { return first.finished; }) && first.written)
    {
      file = std::move(first.unsent);
      path = first.path;
      records = first.records;
    }
  }
  NOTICE_LOG_FMT(ROLLBACK, "Replay upload: the first version of take {} (a no contest) {}: {}",
                 take.id, file.empty() ? "can't be uploaded, it was not written" : "is uploaded now",
                 why);
  const Orca::Engine::GameResult& r = take.decided_result;
  if (file.empty())
  {
    UiFinished(take.room_code, UiGameName(r.start), take.announced_id, {}, false, false,
               "not-written");
    return;
  }
  Upload upload = UploadDecisionHeld(1, r.frame, r.start, records, take.room_code,
                                     take.announced_id, take.announced_link, &take.decided_room);
  UiWritten(upload, path);
  if (upload.wanted)
    UploadQueue(std::move(upload), std::move(file), std::move(path));
}

// The end of each live boundary: a first version whose last records are final now is written.
void PumpDecided()
{
  if (Rollback::IsResimulating())
    return;
  for (auto& [id, take] : s_takes)
  {
    if (take.decided_waiting)
      WriteDecided(take, s_final_end, false, false, "its records became final");
  }
}
}  // namespace

void Frame(const Core::CPUThreadGuard& guard, int frame,
           const std::vector<Orca::Events::PortInfo>& ports)
{
  GuardMemory m(guard);
  Snap snap;
  const u32 pad = m.Valid(PAD_SYSTEM) ? m.Read32(PAD_SYSTEM) : 0;
  const u32 rec = pad && m.Valid(pad + PAD_RECORDER) ? m.Read32(pad + PAD_RECORDER) : 0;
  if (!rec || !m.Valid(rec + REC_SECTION + 1))
  {
    if (s_feed.open && !Rollback::IsResimulating() && ++s_feed.idle > 900)
      FeedEnd(FEED_END_ABANDONED, s_feed.sent, {}, 0, {}, frame);
    s_snaps[frame] = snap;
    PumpDecided();
    Prune(frame);
    return;
  }
  const u32 state = m.Read32(rec + REC_STATE);
  const u32 buffer = m.Read32(rec + REC_BUFFER);
  u32 cursor = m.Read32(rec + REC_CURSOR);
  const u32 end = m.Read32(rec + REC_END);
  const int count = m.Read16(rec + REC_COUNT);
  const u32 section = m.Read16(rec + REC_SECTION);
  const auto prev_it = s_snaps.find(frame - 1);
  const Snap prev = prev_it != s_snaps.end() ? prev_it->second : Snap{};
  const bool recording = state == STATE_RECORDING;

  int seen = count;
  if (recording && (!prev.recording || prev.take < 0))
  {
    Take take;
    take.id = s_next_take++;
    take.names = PortNames(ports);
    take.name_ports = NamePorts(ports);
    take.hud_names = HudNames(ports);
    if (!CaptureHeader(m, buffer, section, &take))
      take.broken = true;
    if (!take.broken)
    {
      const u32 from = buffer + take.stream_offset;
      if (count > MAX_RECORDS ||
          !ParseRecords(m, from, cursor, 0, std::min(count, MAX_RECORDS), &take))
      {
        take.broken = true;
      }
    }
    take.first_frame = frame;
    take.records_at_start = count;
    take.announced_id = Orca::Online::RoomReplayId();
    take.announced_link = Orca::Online::RoomReplayLink();
    // Partial replays: the room this game is in, and what an upload needs of it is remembered
    // now in case the room is gone when the game is cut.
    take.room_code = Orca::Online::Code();
    if (!take.room_code.empty())
      Orca::Online::ReplayRoomHeld(take.room_code);
    NOTICE_LOG_FMT(ROLLBACK, "Replay: take {} starts with the room's announced replay id {} ({})",
                   take.id, take.announced_id.empty() ? "none" : "'" + take.announced_id + "'",
                   take.announced_link.empty() ? "no link" : take.announced_link);
    // Trace items 9 and 10: where the take starts and what its header is.
    NOTICE_LOG_FMT(ROLLBACK,
                   "Replay: take {} starts at frame {}{} with {} record(s) already in the buffer "
                   "(written before this session's first frame); header {} bytes, hash {:016x}, "
                   "pad stream at {:#x}, section {}{}",
                   take.id, frame, Rollback::IsResimulating() ? " (re-run)" : "", count,
                   take.header.size(),
                   take.header.empty() ? 0 :
                                         Rollback::Harness::HashBytes(take.header.data(),
                                                                      take.header.size()),
                   take.stream_offset, take.section, take.broken ? "; BROKEN" : "");
    if (Tracing())
    {
      Trace(fmt::format("H take={} frame={} records={} header={}", take.id, frame, count,
                        TraceHex(take.header.data(), take.header.size())));
      for (const auto& [index, bytes] : take.records)
      {
        Trace(fmt::format("R0 take={} rec={} pads={}", take.id, index + 1,
                          TraceHex(bytes.data(), bytes.size())));
      }
    }
    snap.take = take.id;
    s_takes[take.id] = std::move(take);
  }
  else if (prev.take >= 0 && prev.recording)
  {
    snap.take = prev.take;
    auto take_it = s_takes.find(prev.take);
    if (take_it != s_takes.end() && (count < prev.count || take_it->second.capped))
    {
      take_it->second.capped = true;
      seen = prev.count;
    }
    else if (take_it != s_takes.end() && !take_it->second.broken && count > prev.count &&
             cursor >= prev.cursor)
    {
      Take& take = take_it->second;
      const int last = std::min(count, MAX_RECORDS);
      if (prev.count < last &&
          !ParseRecords(m, prev.cursor, cursor, prev.count, last - prev.count, &take))
      {
        if (count <= MAX_RECORDS)
        {
          NOTICE_LOG_FMT(ROLLBACK, "Replay: records {}-{} didn't parse at frame {}", prev.count,
                       count, frame);
          take.broken = true;
        }
      }
    }
  }
  else if (prev.take >= 0)
  {
    snap.take = prev.take;
  }

  if (recording && end > buffer && cursor + RewindRoom() > end && section < MAX_SECTIONS &&
      m.Valid(buffer + HEADER_SIZE) && m.Read32(buffer) == MAGIC)
  {
    const u32 stream = m.Read32(buffer + HEADER_SECTIONS + section * SECTION_SIZE);
    if (stream >= HEADER_SIZE && buffer + stream < cursor)
    {
      cursor = buffer + stream;
      m.Write32(rec + REC_CURSOR, cursor);
    }
  }

  if (recording && snap.take >= 0 && seen > 0 && prev.count == 0)
  {
    const auto seeded = s_takes.find(snap.take);
    if (seeded != s_takes.end())
    {
      seeded->second.seeds_record = static_cast<int>(seen);
      seeded->second.seeds = Rollback::Harness::GameSeeds(guard.GetSystem());
      NOTICE_LOG_FMT(ROLLBACK,
                     "Replay: random numbers read at record {} (frame {}{}): {:08x} {:08x} {:08x}",
                     seen, frame, Rollback::IsResimulating() ? ", re-run" : "",
                     seeded->second.seeds[0], seeded->second.seeds[1], seeded->second.seeds[2]);
    }
  }

  if (recording && snap.take >= 0 && seen > 0 && seen != prev.count &&
      seen % UX::ReplayPlayback::CHECK_EVERY == 0)
  {
    const auto checked = s_takes.find(snap.take);
    if (checked != s_takes.end() && !checked->second.broken && !checked->second.capped)
    {
      checked->second.sums[seen] = Rollback::Harness::ReplayCheckSum(guard.GetSystem());
      // Step 4 (2026-12-21): playback matched 0 of the recorded checks in every mode, the
      // 1.2.0 path included. The sum's text, to set beside playback's at the same record. A
      // re-run frame writes its line again; the last one for a record is the one stored.
      NOTICE_LOG_FMT(ROLLBACK, "Replay check recorded: record {} at frame {}{}: {}", seen, frame,
                     Rollback::IsResimulating() ? " (re-run)" : "",
                     Rollback::Harness::ReplayCheckLine(guard.GetSystem()));
    }
  }

  // The records either side of a check, for the offset question (see ReplayPlayback's CheckFrame).
  if (recording && snap.take >= 0 && seen > 2 && seen != prev.count &&
      seen % UX::ReplayPlayback::CHECK_EVERY != 0 &&
      ((seen + 2) % UX::ReplayPlayback::CHECK_EVERY <= 4))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay check recorded: record {} (beside a check) at frame {}{}: {}",
                   seen, frame, Rollback::IsResimulating() ? " (re-run)" : "",
                   Rollback::Harness::ReplayCheckLine(guard.GetSystem()));
  }
  if (recording && snap.take >= 0)
  {
    if (const auto noted = s_takes.find(snap.take); noted != s_takes.end() && !noted->second.broken)
    {
      NoteRecords(guard, m, noted->second, frame, prev.count, seen,
                  !prev.recording || prev.take < 0);
      NoteState(guard.GetSystem(), noted->second, frame, prev.count, seen);
    }
  }

  if (recording && snap.take >= 0)
  {
    if (const auto fed = s_takes.find(snap.take); fed != s_takes.end())
    {
      fed->second.last_frame = std::max(fed->second.last_frame, frame);
      FeedPump(fed->second, frame, seen);
    }
  }
  else if (s_feed.open && !Rollback::IsResimulating() && ++s_feed.idle > 900)
  {
    // No game end came for the fight being fed (it was left).
    FeedEnd(FEED_END_ABANDONED, s_feed.sent, {}, 0, {}, frame);
  }

  const bool fresh_take = recording && (!prev.recording || prev.take < 0);
  const u32 clock_before = fresh_take ? 0 : prev.clock;
  const u32 clock = recording ? RankedSet::ReadFightClock(m).value_or(0) : 0;
  snap.clock = std::max(clock_before, clock);
  snap.recording = recording;
  snap.count = seen;
  snap.cursor = cursor;
  if (!recording && !prev.recording && snap.take >= 0)
  {
    snap.count = prev.count;
    snap.cursor = prev.cursor;
  }
  s_snaps[frame] = snap;
  PumpDecided();
  Prune(frame);
}

void SetFinalEnd(int final_end)
{
  s_final_end = final_end;
}

void SetHealth(const HealthCounts& counts)
{
  s_health_rollbacks.store(counts.rollbacks, std::memory_order_relaxed);
  s_health_resimulated.store(counts.resimulated_frames, std::memory_order_relaxed);
  s_health_stalls.store(counts.stalls, std::memory_order_relaxed);
  s_health_hitches.store(counts.hitches, std::memory_order_relaxed);
}

HealthCounts Health()
{
  return {s_health_rollbacks.load(std::memory_order_relaxed),
          s_health_resimulated.load(std::memory_order_relaxed),
          s_health_stalls.load(std::memory_order_relaxed),
          s_health_hitches.load(std::memory_order_relaxed)};
}

std::string FeedProcessTag()
{
  static const std::string s_tag = [] {
    std::random_device device;
    return fmt::format("{:08x}", static_cast<u32>(device()) ^
                                     (static_cast<u32>(FeedProcessId()) * 2654435761u));
  }();
  return s_tag;
}

int FeedRoomSwitch()
{
  static const int s_choice = [] {
    const char* v = std::getenv("ORCA_REPLAY_FEED_ROOM");
    const std::string text = v ? v : "";
    return text == "1" ? 1 : text == "0" ? -1 : 0;
  }();
  return s_choice;
}

std::vector<std::vector<u8>> FeedShadowBlocks(const std::string& u, int n, int from,
                                              std::size_t max_bytes, int min_records,
                                              FeedShadowView* view)
{
  std::vector<std::vector<u8>> out;
  *view = FeedShadowView{};
  view->next = from;
  std::lock_guard lock(s_shadow_mutex);
  const FeedShadow* shadow = nullptr;
  if (s_shadow.used && s_shadow.u == u && s_shadow.n == n)
    shadow = &s_shadow;
  else if (s_shadow_last.used && s_shadow_last.u == u && s_shadow_last.n == n)
    shadow = &s_shadow_last;
  if (!shadow)
    return out;
  view->found = true;
  view->last = shadow == &s_shadow_last;
  view->have = static_cast<int>(shadow->ends.size());
  view->ended = shadow->ended;
  view->total = shadow->total;
  view->reason = shadow->reason;
  view->over = shadow->over;
  view->bytes = shadow->records.size();
  if (shadow->ended)
    view->endf = shadow->endf_block;
  view->hk = static_cast<int>(shadow->steps.size());
  if (view->hk > 0)
  {
    const FeedShadow::Step& step = shadow->steps.back();
    view->hi = Hex8(step.input);
    view->hs = Hex8(step.state);
    view->hh = static_cast<int>(step.entries.size()) - step.count;
  }
  // After the end nothing past the ENDF's total is served (the end drops it on the reader).
  const int limit = shadow->ended ?
                        std::min(view->have, static_cast<int>(std::min<u32>(shadow->total, 0x7FFFFFFF))) :
                        view->have;
  if (max_bytes == 0 || from < 0 || from >= limit ||
      (!shadow->ended && limit - from < std::max(min_records, 1)))
  {
    return out;
  }
  std::size_t built = 0;
  int first = from;
  while (first < limit && built < max_bytes)
  {
    const u32 begin = first == 0 ? 0 : shadow->ends[static_cast<std::size_t>(first) - 1];
    int end = first;
    u32 stop = begin;
    // Cut to the caller's room too (12 bytes of tag, length and hash), but at least one record.
    const std::size_t room = max_bytes - built;
    const std::size_t payload_room = room > 12 ? room - 12 : 0;
    bool room_full = false;
    while (end < limit)
    {
      const u32 after = shadow->ends[static_cast<std::size_t>(end)];
      const std::size_t size = 8 + std::size_t{after - begin};
      if (end > first && (size > FEED_RECS_PAYLOAD_LIMIT || size > payload_room))
      {
        room_full = size > payload_room;
        break;
      }
      stop = after;
      ++end;
    }
    std::vector<u8> payload;
    payload.reserve(8 + (stop - begin));
    FeedPut32(payload, static_cast<u32>(first));
    FeedPut32(payload, static_cast<u32>(end - first));
    payload.insert(payload.end(), shadow->records.begin() + begin, shadow->records.begin() + stop);
    if (const int flip = TestFlipRecord(); flip > first && flip <= end)
    {
      const u32 last = shadow->ends[static_cast<std::size_t>(flip) - 1] - 1;
      const u32 start = flip == 1 ? 0 : shadow->ends[static_cast<std::size_t>(flip) - 2];
      // Never the flag byte: the record keeps its size.
      if (last > start)
        payload[8 + (last - begin)] ^= 1;
      NOTICE_LOG_FMT(ROLLBACK, "Replay feed: TEST switch: record {} {} in the copy that is sent "
                               "(ORCA_TEST_FEED_FLIP); the shadow and the .sse are not touched",
                     flip, last > start ? "has one bit changed" : "holds no pad, NOT changed,");
    }
    std::vector<u8> block;
    block.reserve(payload.size() + 12);
    FeedPut32(block, FEED_RECS);
    FeedPut32(block, static_cast<u32>(payload.size()));
    block.insert(block.end(), payload.begin(), payload.end());
    FeedPut32(block, static_cast<u32>(Rollback::Harness::HashBytes(payload.data(), payload.size())));
    built += block.size();
    out.push_back(std::move(block));
    first = end;
    if (room_full)
      break;
  }
  view->next = first;
  return out;
}

std::vector<u8> FeedShadowChecks(const std::string& u, int n, int step, int sent_records,
                                 std::size_t max_bytes, int* next_step)
{
  *next_step = step;
  std::lock_guard lock(s_shadow_mutex);
  const FeedShadow* shadow = nullptr;
  if (s_shadow.used && s_shadow.u == u && s_shadow.n == n)
    shadow = &s_shadow;
  else if (s_shadow_last.used && s_shadow_last.u == u && s_shadow_last.n == n)
    shadow = &s_shadow_last;
  if (!shadow || step < 0)
    return {};
  // Step k goes after the RECS that hold record 60k + 1.
  const int most = std::min({static_cast<int>(shadow->steps.size()), (sent_records - 1) / HASH_STEP,
                             step + CHKS_MAX_STEPS});
  std::vector<u8> entries;
  u32 count = 0;
  int end = step;
  for (; end < most; ++end)
  {
    const FeedShadow::Step& s = shadow->steps[static_cast<std::size_t>(end)];
    // 28: tag, length, version, from, to, count, hash.
    if (end > step && 28 + entries.size() + static_cast<std::size_t>(s.count) * 12 > max_bytes)
      break;
    for (int i = 0; i < s.count; ++i, ++count)
    {
      FeedPut32(entries, s.entries[i].record);
      FeedPut32(entries, s.entries[i].game_frame);
      FeedPut32(entries, s.entries[i].sum);
    }
  }
  if (end <= step)
    return {};
  std::vector<u8> payload;
  FeedPut32(payload, CHKS_VERSION);
  FeedPut32(payload, static_cast<u32>(step * HASH_STEP));
  FeedPut32(payload, static_cast<u32>(end * HASH_STEP));
  FeedPut32(payload, count);
  payload.insert(payload.end(), entries.begin(), entries.end());
  std::vector<u8> block;
  FeedPut32(block, FEED_CHKS);
  FeedPut32(block, static_cast<u32>(payload.size()));
  block.insert(block.end(), payload.begin(), payload.end());
  FeedPut32(block, static_cast<u32>(Rollback::Harness::HashBytes(payload.data(), payload.size())));
  *next_step = end;
  return block;
}

namespace
{
Take s_test_take;
}

void FeedTestOpen(int n, const std::string& key, int records_at_start)
{
  s_test_take = Take{};
  s_test_take.id = n;
  s_test_take.records_at_start = records_at_start;
  s_feed = Feed{};
  s_feed.open = true;
  s_feed.v2 = true;
  s_feed.take = n;
  s_feed.number = n;
  s_feed.key = key;
  std::lock_guard lock(s_shadow_mutex);
  if (s_shadow.used)
    s_shadow_last = std::move(s_shadow);
  s_shadow = FeedShadow{};
  s_shadow.used = true;
  s_shadow.u = FeedProcessTag();
  s_shadow.n = n;
  s_shadow.key = key;
  s_shadow.chain = Common::SHA1::CalculateDigest(std::string_view("SSI1" + key));
}

void FeedTestAppend(const std::vector<std::vector<u8>>& records,
                    const std::vector<FeedTestSample>& samples)
{
  for (const FeedTestSample& sample : samples)
    s_test_take.states[sample.record] = {sample.game_frame, sample.sum, 0};
  const int from = s_feed.sent;
  for (std::size_t i = 0; i < records.size(); ++i)
    s_test_take.records[from + static_cast<int>(i)] = records[i];
  FeedRecords(s_test_take, from, from + static_cast<int>(records.size()));
  s_feed.sent = from + static_cast<int>(records.size());
}

void FeedTestEnd(u32 reason, int total)
{
  FeedEnd(reason, total, {}, 0, {}, 0);
}

void GameBegan(int start)
{
  if (PlaybackNow() || start < 0)
    return;
  const std::string g = UiGameName(start);
  const std::string room = Orca::Online::Code();
  const std::string id = Orca::Online::RoomReplayId();
  {
    std::lock_guard lock(s_ui_mutex);
    UiGame& game = UiMake(room, g);
    // The same number again in the same room is a new game.
    game = {room, g, id, Orca::Online::RoomSite()};
  }
  ResultsSave::GameBegan(room, g);
  NOTICE_LOG_FMT(ROLLBACK, "Replay record: game {} began in room '{}'; announced id {}", g, room,
                 id.empty() ? "none" : id);
  picojson::object o;
  if (!id.empty())
    o["id"] = picojson::value(id);
  UiReplay("began", room, g, std::move(o));
}

void GameEndedWithoutRoom(const Orca::Engine::GameResult& result)
{
  if (!PlaybackNow())
    UiFinished(Orca::Online::Code(), UiGameName(result.start), {}, {}, false, false, "no-room");
}

namespace
{
// The full file of a game decided at game set can't be made from what is held at its end: the first
// version stays the game's replay (written now if it was still waiting).
void KeepFirstVersion(Take& take, const std::string& why)
{
  if (take.decided_waiting)
    WriteDecided(take, std::numeric_limits<int>::max(), true, false, "the full file can't be made", true);
  else if (take.decided_unsent)
    SendFirstVersion(take, "the full file can't be made");
  NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: no full file for take {} (game start {}): {}; {}", take.id,
                 take.decided_result.start, why,
                 take.decided_file ? "the first version stays the game's replay" :
                                     "there is no first version either");
}
}  // namespace

void GameEnded(const Orca::Engine::GameResult& result)
{
  if (result.early)
  {
    const auto decided = std::ranges::find_if(s_takes, [&result](const auto& entry) {
      return entry.second.decided && entry.second.decided_result.start == result.start &&
             entry.second.decided_result.decided_frame == result.decided_frame;
    });
    if (decided == s_takes.end())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: the game decided at game set (start {}, decided frame {}) has "
                               "no take marked then: only its full file is written",
                     result.start, result.decided_frame);
    }
    else
    {
      const int end = result.end_frame >= 0 ? result.end_frame : result.frame;
      const auto after = s_snaps.upper_bound(end);
      const Snap* const last = after == s_snaps.begin() ? nullptr : &std::prev(after)->second;
      std::string why;
      if (!last || last->take != decided->first)
      {
        why = fmt::format("the snapshot at its end frame {} names take {}", end,
                          last ? last->take : -1);
      }
      else if (decided->second.broken)
        why = "the recording broke after game set";
      else
      {
        for (int i = 0; why.empty() && i < std::min(last->count, MAX_RECORDS); ++i)
        {
          if (!decided->second.records.contains(i))
            why = fmt::format("record {} is missing", i);
        }
      }
      if (!why.empty())
      {
        KeepFirstVersion(decided->second, why);
        if (s_feed.open && s_feed.take == decided->first)
          FeedEnd(FEED_END_NOT_SAVED, s_feed.sent, {}, 0, {}, end);
        if (!decided->second.decided_file && !PlaybackNow())
        {
          UiFinished(decided->second.room_code, UiGameName(result.start), {}, {}, false, false,
                     decided->second.broken ? "broken" : "not-written");
        }
        s_takes.erase(decided);
        return;
      }
    }
  }
  // The launcher hears of a game whose file is not written, too.
  const auto no_file = [&result](const char* why) {
    if (!PlaybackNow())
    {
      UiFinished(Orca::Online::Code(), UiGameName(result.start), {}, Orca::Online::RoomSite(), false,
                 false, why);
    }
  };
  // The recording is found by the frame the game ENDED at. A ranked set record's result reports
  // its fight's start as `frame` (the server and the other PC expect that number) and carries the
  // end apart from it; every other result's `frame` is the end.
  const int frame = result.end_frame >= 0 ? result.end_frame : result.frame;
  const std::string asked =
      fmt::format("source {}, reported frame {}, end frame {}{}, game start {}",
                  result.from_set_block ? "set record" :
                  result.early              ? "decided at game set, the fight's end" :
                  result.why == "nocontest" ? "scene left (no contest)" : "results screen",
                  result.frame, frame,
                  result.end_frame >= 0 ? "" : " (the reported frame)", result.start);
  const auto held = [] {
    std::string text = fmt::format(
        "{} snapshot(s) held{}; {} take(s) held:", s_snaps.size(),
        s_snaps.empty() ? std::string() :
                          fmt::format(" (frames {}-{})", s_snaps.begin()->first,
                                      s_snaps.rbegin()->first),
        s_takes.size());
    for (const auto& [id, t] : s_takes)
    {
      text += fmt::format(" [take {}: frames {}-{}, {} records{}]", id, t.first_frame,
                          t.last_frame, t.records.size(), t.broken ? ", broken" : "");
    }
    return text;
  };
  auto it = s_snaps.upper_bound(frame);
  if (it == s_snaps.begin())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay result frames: nothing written: no snapshot at or before the "
                             "end frame ({}); {}",
                   asked, held());
    no_file("not-written");
    return;
  }
  const Snap& snap = std::prev(it)->second;
  if (snap.take < 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay result frames: nothing written: the snapshot at frame {} "
                             "names no take (nothing was being recorded there) ({}); {}",
                   std::prev(it)->first, asked, held());
    no_file("not-written");
    return;
  }
  auto take_it = s_takes.find(snap.take);
  if (take_it == s_takes.end())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay result frames: nothing written: the snapshot at frame {} "
                             "names take {}, which is no longer held (already saved, or dropped as "
                             "too old) ({}); {}",
                   std::prev(it)->first, snap.take, asked, held());
    no_file("not-written");
    return;
  }
  Take& take = take_it->second;
  NOTICE_LOG_FMT(ROLLBACK, "Replay result frames: {}: take {} found by the snapshot at frame {} "
                           "(the take recorded frames {}-{}; snapshot: recording {}, {} records)",
                 asked, take.id, std::prev(it)->first, take.first_frame, take.last_frame,
                 snap.recording ? 1 : 0, snap.count);
  if (take.broken || take.header.size() < HEADER_SIZE)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: game at frame {} not saved: the recording is incomplete",
                   frame);
    FeedEnd(FEED_END_NOT_SAVED, s_feed.sent, {}, 0, {}, frame);
    no_file("broken");
    s_takes.erase(take_it);
    return;
  }
  const int count = std::min(snap.count, MAX_RECORDS);
  const u32 clock_frames = snap.clock;
  NOTICE_LOG_FMT(ROLLBACK, "Replay: game at frame {} ran {} clock frames over {} records", frame,
                 clock_frames, count);
  if (take.partial_written > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: the game did finish on this PC: the finished file "
                             "({} records, result at frame {}, game start {}) follows the partial "
                             "of {} records written for take {}; both are uploaded, the server "
                             "replaces the partial",
                   count, frame, result.start, take.partial_written, take.id);
  }
  for (int i = 0; i < count; ++i)
  {
    if (!take.records.contains(i))
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: game at frame {} not saved: record {} is missing", frame,
                     i);
      FeedEnd(FEED_END_NOT_SAVED, s_feed.sent, {}, 0, {}, frame);
      no_file("broken");
      s_takes.erase(take_it);
      return;
    }
  }
  // Trace items 7-10: the recording's own account of itself, at the save.
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay: recording summary (take {}, from frame {}, {} records there at the "
                 "start): {} records; {} re-run passes; {} records written again by re-runs, {} of "
                 "them with different bytes; {} left as a rolled-back frame wrote them{}; frames "
                 "that added no record {}, more than one {}",
                 take.id, take.first_frame, take.records_at_start, count, take.rerun_passes,
                 take.rewritten, take.rewritten_changed, take.left_stale + take.stale.size(),
                 take.left_stale + take.stale.size() ? " (WARNING)" : "", take.frames_no_record,
                 take.frames_many_records);
  std::vector<u8> body = TakeBody(take, count);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay: saved header: first {:#x} bytes hash {:016x}; pad stream {} bytes, hash "
                 "{:016x}",
                 HEADER_SIZE, Rollback::Harness::HashBytes(body.data(), HEADER_SIZE),
                 body.size() - take.stream_offset, StreamHash(take, body));
  if (Tracing())
  {
    Trace(fmt::format("S take={} frame={} records={} header={}", take.id, frame, count,
                      TraceHex(body.data(), HEADER_SIZE)));
    TraceFlush();
  }
  // Decided at game set: the result and the game time are the first version's.
  std::array<u8, 8> bytes = ResultBytes(result, clock_frames);
  if (result.early && take.decided)
  {
    bytes = take.decided_bytes;
    if (bytes[0] < 2)
      bytes[1] = static_cast<u8>(bytes[1] & ~RESULT_STOPS_AT_GAME_SET);
    if (take.decided_waiting)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay: the first version of take {} was still waiting for its last "
                               "records at the fight's end: only the full file is written",
                     take.id);
    }
  }
  else if (take.decided)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: take {} was decided at game set (start {}) and a result "
                             "not decided there came for it (start {}): saved as a file of its own",
                   take.id, take.decided_result.start, result.start);
  }
  FeedGameEnded(take, count, bytes, frame);
  WriteAsync(std::move(body), take.names, take.name_ports, take.hud_names, count, bytes,
             result.early && take.decided ? take.decided_result.stats : result.stats,
             TakeSums(take, count), take.seeds_record <= count ? take.seeds_record : 0, take.seeds,
             result.early ?
                 UploadDecisionHeld(2, result.frame, result.start, count, take.room_code,
                                    take.announced_id, take.announced_link,
                                    take.decided ? &take.decided_room : nullptr) :
                 UploadDecision(result, take.announced_id, take.announced_link),
             false, result.early ? take.decided_file : nullptr);
  NOTICE_LOG_FMT(ROLLBACK, "Replay: the fight's random numbers at record {}: {:08x} {:08x} {:08x}{}",
                 take.seeds_record, take.seeds[0], take.seeds[1], take.seeds[2],
                 take.seeds_record > 0 ? "" : " (WARNING: none were read; playback will use its own)");
  s_takes.erase(take_it);
}

namespace
{
// The take the match's frame `running` belongs to (the newest snapshot at or before it; the
// newest of all when `running` is not known), and that snapshot.
std::pair<Take*, const Snap*> TakeAt(int running)
{
  if (s_snaps.empty())
    return {nullptr, nullptr};
  auto it = running >= 0 ? s_snaps.upper_bound(running) : s_snaps.end();
  if (it == s_snaps.begin())
    return {nullptr, nullptr};
  const Snap& snap = std::prev(it)->second;
  const auto take_it = snap.take >= 0 ? s_takes.find(snap.take) : s_takes.end();
  return {take_it == s_takes.end() ? nullptr : &take_it->second, &snap};
}

// Whether `take` is the recording of the counted game that began at this PC's frame `game_frame`.
// A take is erased only when its game's result comes, so the take of a fight that gave none (played
// alone, joined mid-way) is still the newest through the menus and the next game's loading screen.
// Empty: it is the game's. Else why not.
std::string NotThisGames(const Take& take, const Snap& snap, int game_frame, bool bound_checked)
{
  if (game_frame >= 0)
  {
    if (take.last_frame >= game_frame)
      return {};
    return fmt::format("take {} last recorded at frame {} (began at {}), before the game's start "
                       "frame {}: an earlier fight's recording",
                       take.id, take.last_frame, take.first_frame, game_frame);
  }
  // The game's start is not known as a frame of this PC (a ranked game under local menus whose
  // session start was not kept): the recorder must be recording now, or the take's bound was
  // stored by a session end that passed this test.
  if (snap.recording || bound_checked)
    return {};
  return fmt::format("take {} is not recording now (it last recorded at frame {}) and the game's "
                     "start frame is not known",
                     take.id, take.last_frame);
}
}  // namespace

bool PlaybackNow()
{
  return Common::OfflineReplay() || UX::ReplayPlayback::Requested();
}

void GameDecided(const Orca::Engine::GameResult& result)
{
  if (PlaybackNow())
    return;
  const int at = result.decided_frame;
  const auto none = [&result, at](const std::string& why) {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: WARNING: no first version at game set: {} (game start {}, decided "
                             "frame {}, reported frame {}; {} snapshot(s), {} take(s) held)",
                   why, result.start, at, result.frame, s_snaps.size(), s_takes.size());
  };
  if (at < 0)
  {
    none("the result has no decided frame");
    return;
  }
  const auto [take, snap] = TakeAt(at);
  if (!take || !snap)
  {
    none(fmt::format("the snapshot at that frame names take {}", snap ? snap->take : -1));
    return;
  }
  if (take->decided)
  {
    none(fmt::format("take {} already has one (game start {})", take->id,
                     take->decided_result.start));
    return;
  }
  if (take->broken || take->header.size() < HEADER_SIZE)
  {
    none(fmt::format("take {} is incomplete", take->id));
    UiFinished(take->room_code.empty() ? Orca::Online::Code() : take->room_code,
               UiGameName(result.start), take->announced_id, {}, false, false, "broken");
    return;
  }
  take->decided = true;
  take->decided_waiting = true;
  take->decided_result = result;
  take->decided_clock = snap->clock;
  take->decided_bytes = ResultBytes(result, snap->clock);
  if (take->decided_bytes[0] < 2)
    take->decided_bytes[1] |= RESULT_STOPS_AT_GAME_SET;
  const std::string room = take->room_code.empty() ? Orca::Online::Code() : take->room_code;
  if (!room.empty())
    take->decided_room = Orca::Online::ReplayRoomHeld(room);
  if (!WriteDecided(*take, s_final_end, false, false, "at the decision"))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay: first version at game set: take {} waits for the records up to "
                             "frame {} to be final (final end {}, {} to be written again)",
                   take->id, at + DECIDED_TAIL_FRAMES, s_final_end, take->stale.size());
  }
}

void FlushDecided(int bound, const char* why, bool sync)
{
  int decided = 0;
  for (auto& [id, take] : s_takes)
  {
    if (!take.decided)
      continue;
    ++decided;
    if (take.decided_waiting)
      WriteDecided(take, bound >= 0 ? bound : s_final_end, true, sync, why, sync);
    else if (sync && take.decided_unsent)
      SendFirstVersion(take, why);
  }
  if (!sync)
    return;
  int writing = 0, uploads = 0;
  {
    std::lock_guard lock(TheWriters().mutex);
    writing = TheWriters().pending;
  }
  if (decided == 0 && writing == 0)
    return;
  const s64 waited = WaitForWriters(why, "Replay: files before the end");
  {
    std::lock_guard lock(TheUploads().mutex);
    uploads = TheUploads().pending;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Result at game set: {}: decided game open {}: writer waited {} ms, uploads "
                           "pending {}",
                 why, decided, waited, uploads);
}

void NoteSessionBound(int bound, int running, const char* why, bool game_open, int game_frame)
{
  const auto [take, snap] = TakeAt(running);
  if (take && snap)
  {
    // Only the open counted game's own recording is stamped: a take an earlier fight left behind
    // would later pass as wholly confirmed under a new game's cut.
    const std::string not_this = !game_open ? std::string("no counted game is open") :
                                              NotThisGames(*take, *snap, game_frame, false);
    if (!not_this.empty())
    {
      static int s_said_other = 0;
      if (++s_said_other <= 40)
      {
        NOTICE_LOG_FMT(ROLLBACK, "Replay partial: a session ended ({}) at frame {} with bound {}: "
                                 "not stored on take {} ({}); recording now {}, game start frame {}",
                       why, running, bound, take->id, not_this, snap->recording ? 1 : 0,
                       game_frame);
      }
      return;
    }
  }
  if (!take || !snap)
  {
    // Said for the first few only: outside fights every session end comes here.
    static int s_said = 0;
    if (++s_said <= 20)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Replay partial: a session ended ({}) at frame {} with bound {}: "
                               "no take is held for that frame, nothing to keep it on",
                     why, running, bound);
    }
    return;
  }
  // A take's bound never grows: the first cut or session end is the one that counts, so frames
  // played after it (alone, or in a session a player was dropped from) never pass as confirmed.
  if (take->bound >= 0 && bound >= take->bound)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: a session ended ({}) at frame {} with bound {}: take "
                             "{} keeps the bound {} it already has ({})",
                   why, running, bound, take->id, take->bound, take->bound_source);
    return;
  }
  take->bound = bound;
  take->bound_source = fmt::format("stored on the take at the session's end ({})", why);
  NOTICE_LOG_FMT(ROLLBACK, "Replay partial: a session ended ({}) at frame {}: bound {} stored on "
                           "take {} ({} records seen, partial written {})",
                 why, running, bound, take->id, snap->count, take->partial_written);
}

void WritePartial(const PartialCut& cut)
{
  const auto thread = std::hash<std::thread::id>{}(std::this_thread::get_id());
  const std::string game_id = cut.start >= 0 ? fmt::format("g{}", cut.start) : std::string("none");
  const std::string asked =
      fmt::format("why '{}', caller {}, thread {}, session existed {}, bound passed {} ({}), game "
                  "start {} (source: {}), game start frame {}, game id {}, match frame {}",
                  cut.why, cut.caller, thread, cut.had_session ? 1 : 0, cut.bound,
                  cut.bound >= 0 ? "live session" : "none: no session", cut.start,
                  cut.start_source.empty() ? "none" : cut.start_source, cut.game_frame, game_id,
                  cut.running);
  const auto skipped = [&](const std::string& reason) {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: partial skipped ({}): {}", reason, asked);
  };
  // The launcher hears of a cut game that leaves no file (not of "already written").
  const auto no_file = [&](const std::string& take_room, const char* why) {
    UiFinished(take_room.empty() ? Orca::Online::Code() : take_room, UiGameName(cut.start), {}, {},
               true, false, why);
  };
  // The shutdown path: whatever an earlier cut (or a game that just ended) handed to the detached
  // writer is on disk before this returns, also when this cut itself writes nothing ("already
  // written": the earlier cut's file may not exist yet).
  struct WritersWait
  {
    const PartialCut& asked_cut;
    ~WritersWait()
    {
      if (asked_cut.sync)
        WaitForWriters(asked_cut.caller.c_str());
    }
  } writers_wait{cut};
  if (Common::OfflineReplay() || UX::ReplayPlayback::Requested())
  {
    skipped("playback");
    return;
  }
  const auto [take_p, snap_p] = TakeAt(cut.running);
  // Its first version stands, and the fight goes on to its full file.
  if (take_p && take_p->decided &&
      (cut.start < 0 || cut.start == take_p->decided_result.start))
  {
    NOTICE_LOG_FMT(ROLLBACK, "Replay partial: not cut: the game was decided at game set ({}, {})",
                   cut.caller, cut.why);
    return;
  }
  if (cut.start < 0)
  {
    skipped("no counted game");
    return;
  }
  if (!take_p || !snap_p)
  {
    skipped(fmt::format("no take ({} snapshots, {} takes held, the frame's snapshot names take {})",
                        s_snaps.size(), s_takes.size(), snap_p ? snap_p->take : -1));
    no_file({}, "not-written");
    return;
  }
  Take& take = *take_p;
  const Snap& snap = *snap_p;
  if (take.broken || take.header.size() < HEADER_SIZE)
  {
    skipped(fmt::format("broken take {} (header {} bytes)", take.id, take.header.size()));
    FeedEndSkippedCut(take, "a broken take", cut.running);
    no_file(take.room_code, "broken");
    return;
  }
  // The take must be the open game's own recording (checked before its bound or feed is touched).
  if (const std::string not_this = NotThisGames(take, snap, cut.game_frame, take.bound >= 0);
      !not_this.empty())
  {
    skipped(fmt::format("no take for this game: {}; recording now {}, {} records seen, take bound "
                        "{}",
                        not_this, snap.recording ? 1 : 0, snap.count, take.bound));
    FeedEndSkippedCut(take, "the take is not this game's recording", cut.running);
    no_file({}, "not-written");
    return;
  }
  // The bound: read from the live session by the caller, else the one stored on the take when its
  // session ended. Never the feed's final end, which is "everything" once the session is gone.
  // A take's bound never grows (see NoteSessionBound).
  int bound = cut.bound;
  std::string bound_source = "live session";
  if (bound >= 0 && (take.bound < 0 || bound < take.bound))
  {
    take.bound = bound;
    take.bound_source = bound_source;
  }
  else if (take.bound >= 0)
  {
    bound_source = fmt::format("stored on the take ({}{})",
                               take.bound_source == "live session" ?
                                   "read from the live session at an earlier cut" :
                                   take.bound_source,
                               bound >= 0 ? fmt::format("; the live session now says {}, not used: "
                                                        "a take's bound never grows", bound) :
                                            std::string());
    bound = take.bound;
  }
  else
  {
    skipped(fmt::format("no bound: no session now and none ended while take {} recorded (it began "
                        "at frame {}), so no record of it is known to be confirmed",
                        take.id, take.first_frame));
    FeedEndSkippedCut(take, "no bound is known for the take", cut.running);
    no_file(take.room_code, "not-written");
    return;
  }
  const int count = std::min(snap.count, MAX_RECORDS);
  int n = 0;
  const char* stop = "the take's end";
  for (; n < count; ++n)
  {
    const auto written = take.frame_of.find(n);
    if (!take.records.contains(n))
      stop = "missing";
    else if (take.stale.contains(n))
      stop = "stale (a rollback has yet to write it again)";
    else if (written == take.frame_of.end())
      stop = "no frame known for it";
    else if (written->second >= bound)
      stop = "unconfirmed (written at or past the bound)";
    else
      continue;
    break;
  }
  if (n == count && snap.count > MAX_RECORDS)
    stop = "the record cap";
  int stale_dropped = 0, unconfirmed_dropped = 0;
  for (int i = n; i < count; ++i)
  {
    const auto written = take.frame_of.find(i);
    if (take.stale.contains(i))
      ++stale_dropped;
    else if (written == take.frame_of.end() || written->second >= bound)
      ++unconfirmed_dropped;
  }
  const int last_frame = n > 0 ? take.frame_of[n - 1] : -1;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay partial: cut: {}; bound used {} (source: {}); take {} (began at frame {}, "
                 "room '{}') holds {} records, N written {} (first stop: {} at record {}), dropped "
                 "{} ({} stale, {} unconfirmed, {} other); the last kept record was written at "
                 "frame {}; a partial was already written with {}",
                 asked, bound, bound_source, take.id, take.first_frame, take.room_code, count, n,
                 stop, n, count - n, stale_dropped, unconfirmed_dropped,
                 count - n - stale_dropped - unconfirmed_dropped, last_frame, take.partial_written);
  // The clock at the cut: the snapshot of the frame the last kept record was written at.
  u32 clock_frames = snap.clock;
  int clock_frame = -1;
  if (const auto at = s_snaps.find(last_frame); n > 0 && at != s_snaps.end() &&
                                                at->second.take == take.id)
  {
    clock_frames = at->second.clock;
    clock_frame = last_frame;
  }
  const std::array<u8, 8> result = PartialResultBytes(clock_frames);
  const int frame = cut.running >= 0 ? cut.running : last_frame;
  // Watchers stop at the cut whether or not a file is kept.
  FeedCut(take, n, result, frame);
  if (n < PARTIAL_MIN_RECORDS)
  {
    skipped(fmt::format("too short: {} confirmed records, under {} (10 seconds of play); take {}",
                        n, PARTIAL_MIN_RECORDS, take.id));
    no_file(take.room_code, "too-short");
    return;
  }
  if (take.partial_written >= n)
  {
    skipped(fmt::format("already written with {} (this cut would keep {}); take {}",
                        take.partial_written, n, take.id));
    return;
  }
  std::vector<u8> body = TakeBody(take, n);
  NOTICE_LOG_FMT(ROLLBACK,
                 "Replay partial: take {}: {} records, {} clock frames (snapshot of frame {}{}); "
                 "header first {:#x} bytes hash {:016x}; pad stream {} bytes, hash {:016x}; result "
                 "bytes {} (kind 2, byte 1 bit {:#x} = cut short); write {}",
                 take.id, n, clock_frames, clock_frame >= 0 ? clock_frame : frame,
                 clock_frame >= 0 ? "" : ", the newest: the cut frame's is gone", HEADER_SIZE,
                 Rollback::Harness::HashBytes(body.data(), HEADER_SIZE),
                 body.size() - take.stream_offset, StreamHash(take, body),
                 TraceHex(result.data(), result.size()), RESULT_UNFINISHED,
                 cut.sync ? "synchronous (the shutdown path)" : "on the writer thread");
  if (Tracing())
  {
    Trace(fmt::format("SP take={} frame={} records={} bound={} header={}", take.id, frame, n, bound,
                      TraceHex(body.data(), HEADER_SIZE)));
    TraceFlush();
  }
  take.partial_written = n;
  WriteAsync(std::move(body), take.names, take.name_ports, take.hud_names, n, result, {},
             TakeSums(take, n), take.seeds_record <= n ? take.seeds_record : 0, take.seeds,
             UploadDecisionHeld(0, frame, cut.start, n, take.room_code, take.announced_id,
                                take.announced_link),
             cut.sync);
}

std::vector<u8> Lz11(const std::vector<u8>& src)
{
  constexpr int WINDOW = 0x1000;
  constexpr int MAX_LEN = 0x10110;
  constexpr int HASH_BITS = 15;
  constexpr int CHAIN = 128;
  const int n = static_cast<int>(src.size());
  std::vector<u8> out{0x11, u8(n), u8(n >> 8), u8(n >> 16)};
  std::vector<int> head(1 << HASH_BITS, -1);
  std::vector<int> prev(n, -1);
  const auto hash = [&](int i) {
    return ((src[i] << 10) ^ (src[i + 1] << 5) ^ src[i + 2]) & ((1 << HASH_BITS) - 1);
  };
  const auto insert = [&](int i) {
    if (i + 2 < n)
    {
      const int h = hash(i);
      prev[i] = head[h];
      head[h] = i;
    }
  };
  int i = 0;
  while (i < n)
  {
    const size_t flag_at = out.size();
    out.push_back(0);
    u8 flags = 0;
    for (int bit = 0; bit < 8 && i < n; ++bit)
    {
      int best = 0, best_dist = 0;
      if (i + 2 < n)
      {
        const int limit = std::min(MAX_LEN, n - i);
        int steps = 0;
        for (int j = head[hash(i)]; j >= 0 && i - j <= WINDOW && steps < CHAIN;
             j = prev[j], ++steps)
        {
          int len = 0;
          while (len < limit && src[j + len] == src[i + len])
            ++len;
          if (len > best)
          {
            best = len;
            best_dist = i - j;
            if (len == limit)
              break;
          }
        }
      }
      if (best >= 3)
      {
        flags |= u8(0x80 >> bit);
        const int d = best_dist - 1;
        if (best <= 0x10)
        {
          out.push_back(u8((best - 1) << 4 | d >> 8));
          out.push_back(u8(d));
        }
        else if (best <= 0x110)
        {
          const int l = best - 0x11;
          out.push_back(u8(l >> 4));
          out.push_back(u8((l & 0xF) << 4 | d >> 8));
          out.push_back(u8(d));
        }
        else
        {
          const int l = best - 0x111;
          out.push_back(u8(0x10 | l >> 12));
          out.push_back(u8(l >> 4));
          out.push_back(u8((l & 0xF) << 4 | d >> 8));
          out.push_back(u8(d));
        }
        for (int k = 0; k < best; ++k)
          insert(i + k);
        i += best;
      }
      else
      {
        out.push_back(src[i]);
        insert(i);
        ++i;
      }
    }
    out[flag_at] = flags;
  }
  return out;
}

std::vector<u8> BuildFile(const std::vector<u8>& body, u64 os_time)
{
  constexpr u32 PAYLOAD_PAD = 0x34;
  std::vector<u8> raw(PAYLOAD_PAD, 0);
  raw.insert(raw.end(), body.begin(), body.end());
  const std::vector<u8> comp = Lz11(raw);
  std::vector<u8> file(0x20, 0);
  Put64(file, 0x08, os_time);
  Put32(file, 0x10, 0xDEADBEEF);
  file[0x14] = 0x21;
  file[0x15] = 0x02;
  file[0x16] = 0x00;
  file[0x17] = 0xDB;
  Put32(file, 0x18, static_cast<u32>(raw.size()));
  Put32(file, 0x1C, static_cast<u32>(comp.size()));
  file.insert(file.end(), comp.begin(), comp.end());
  Put32(file, 0x10, Common::ComputeCRC32(file.data(), file.size()));
  file.resize((file.size() + 0x1F) & ~size_t(0x1F), 0);
  return file;
}

std::string ReplayFolder()
{
  return PathToString(ReplayDir());
}

namespace
{
void MoveTree(const std::filesystem::path& from, const std::filesystem::path& to)
{
  std::error_code ec;
  if (!std::filesystem::exists(to, ec))
  {
    std::filesystem::create_directories(to.parent_path(), ec);
    std::filesystem::rename(from, to, ec);
    if (!ec)
      return;
    ec.clear();
  }
  std::filesystem::create_directories(to, ec);
  std::vector<std::filesystem::directory_entry> children;
  for (const auto& entry : std::filesystem::directory_iterator(from, ec))
    children.push_back(entry);
  for (const auto& child : children)
  {
    const std::filesystem::path target = to / child.path().filename();
    if (child.is_directory(ec))
      MoveTree(child.path(), target);
    else if (!std::filesystem::exists(target, ec))
      std::filesystem::rename(child.path(), target, ec);
  }
  std::filesystem::remove(from, ec);
}
}

void MoveOldReplays()
{
  const std::filesystem::path root = ReplayDir();
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec))
    return;
  std::vector<std::filesystem::path> years;
  for (const auto& entry : std::filesystem::directory_iterator(root, ec))
  {
    const std::string name = PathToString(entry.path().filename());
    if (entry.is_directory(ec) && name.size() == 4 &&
        std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; }))
    {
      years.push_back(entry.path());
    }
  }
  for (const auto& year : years)
    MoveTree(year, root / "Friends" / year.filename());
}
}
