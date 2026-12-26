// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Harness.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <xxh3.h>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/IOS/IOS.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/HitboxLog.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/Session/Keyframe.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Loopback.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"

namespace Rollback::Harness
{
namespace
{
int EnvInt(const char* name, int fallback)
{
  const std::string v = Orca::GetEnv(name);
  return v.empty() ? fallback : std::atoi(v.c_str());
}

const int s_scenes = EnvInt("ORCA_SCENES", 0);
int ReseatLocalPort(int frame)
{
  static const int s_at = EnvInt("ORCA_UX_TEST_RESEAT_AT", -1);
  if (s_at < 0 || Orca::Online::Enabled())
    return -1;
  return frame < s_at ? 1 : 0;
}
const int s_synctest_k = EnvInt("ORCA_SYNCTEST", 0);
const int s_synctest_from = EnvInt("ORCA_SYNCTEST_FROM", 300);
const int s_exit_after = EnvInt("ORCA_EXIT_AFTER", 0);
const int s_shot_every = EnvInt("ORCA_SHOT_EVERY", 0);
const int s_shot_from = EnvInt("ORCA_SHOT_FROM", 0);
const int s_test_jitter = EnvInt("ORCA_TEST_JITTER", 0);
const bool s_test_snap = Orca::GetEnv("ORCA_TEST_SNAP") == "1";
const std::vector<int> s_shot_at = [] {
  std::vector<int> frames;
  std::istringstream list(Orca::GetEnv("ORCA_SHOT_AT"));
  for (std::string word; std::getline(list, word, ',');)
  {
    if (!word.empty())
      frames.push_back(std::atoi(word.c_str()));
  }
  return frames;
}();
const int s_diag = EnvInt("ORCA_SYNCTEST_DIAG", 0);
const int s_sections = EnvInt("ORCA_SYNCTEST_SECTIONS", 0);
const int s_bench_k = EnvInt("ORCA_BENCH", 0);
const int s_bench_every = std::max(EnvInt("ORCA_BENCH_EVERY", 60), 1);
const int s_render_reruns = EnvInt("ORCA_SYNCTEST_RENDER", 0);
const int s_clear_jit = EnvInt("ORCA_SYNCTEST_CLEARJIT", 0);
const std::string s_loopback_path = Orca::GetEnv("ORCA_LOOPBACK");
const char* const s_loopback = s_loopback_path.empty() ? nullptr : s_loopback_path.c_str();
const int s_lb_lag = std::max(0, EnvInt("ORCA_LOOPBACK_LAG", 6));
const int s_lb_jitter = std::max(0, EnvInt("ORCA_LOOPBACK_JITTER", 3));
const int s_lb_delay = std::max(0, EnvInt("ORCA_LOOPBACK_DELAY", 2));
const int s_lb_max_rollback = std::max(1, EnvInt("ORCA_LOOPBACK_MAX_ROLLBACK", 7));
const int s_lb_checksum_every = std::max(1, EnvInt("ORCA_LOOPBACK_CHECKSUM_EVERY", 10));
const int s_lb_seats = EnvInt("ORCA_LOOPBACK_SEATS", 2) == 4 ? 4 : 2;
const int s_lb_silent_from = EnvInt("ORCA_LOOPBACK_SILENT_FROM", -1);
const int s_lb_give_up_ms = std::max(0, EnvInt("ORCA_LOOPBACK_GIVE_UP_MS", 10'000));
struct LoopbackSpikes
{
  int period_ms = 0;
  int length_ms = 0;
  int from = 0;
};
const LoopbackSpikes s_lb_spikes = [] {
  LoopbackSpikes spikes;
  const std::string value = Orca::GetEnv("ORCA_LOOPBACK_SPIKE");
  if (value.empty() ||
      std::sscanf(value.c_str(), "%d,%d,%d", &spikes.period_ms, &spikes.length_ms, &spikes.from) <
          2 ||
      spikes.period_ms <= 0 || spikes.length_ms <= 0 || spikes.length_ms >= spikes.period_ms)
  {
    return LoopbackSpikes{};
  }
  return spikes;
}();
const int s_save_only_from = EnvInt("ORCA_SAVE_ONLY_FROM", -1);
const int s_dump_ram_at = EnvInt("ORCA_DUMP_RAM_AT", -1);
std::vector<u32> EnvList(const char* name, int base)
{
  std::vector<u32> values;
  std::istringstream list(Orca::GetEnv(name));
  for (std::string word; std::getline(list, word, ',');)
  {
    if (!word.empty())
      values.push_back(static_cast<u32>(std::strtoul(word.c_str(), nullptr, base)));
  }
  return values;
}
const std::vector<u32> s_clear_jit_at = EnvList("ORCA_CLEARJIT_AT", 10);
const int s_clear_jit_every = EnvInt("ORCA_CLEARJIT_EVERY", 0);
const int s_clear_jit_from = EnvInt("ORCA_CLEARJIT_FROM", 0);
const std::vector<std::pair<int, u32>> s_jit_invalidate = [] {
  std::vector<std::pair<int, u32>> items;
  std::istringstream list(Orca::GetEnv("ORCA_JIT_INVALIDATE"));
  for (std::string word; std::getline(list, word, ',');)
  {
    const std::size_t colon = word.find(':');
    if (colon != std::string::npos)
    {
      items.emplace_back(std::atoi(word.c_str()),
                         static_cast<u32>(std::strtoul(word.c_str() + colon + 1, nullptr, 16)));
    }
  }
  return items;
}();
const std::vector<u32> s_jit_census_at = EnvList("ORCA_JITCODE_CENSUS", 10);
const std::vector<u32> s_watch = EnvList("ORCA_WATCH", 16);
const std::vector<int> s_nand_hashes_at = [] {
  std::vector<int> frames;
  std::istringstream list(Orca::GetEnv("ORCA_NAND_HASHES_AT"));
  for (std::string word; std::getline(list, word, ',');)
  {
    if (!word.empty())
      frames.push_back(std::atoi(word.c_str()));
  }
  return frames;
}();
const int s_keyframe_test = EnvInt("ORCA_KEYFRAME_TEST", -1);
constexpr int KEYFRAME_TEST_FRAMES = 30;
const int s_dump_frames_from = EnvInt("ORCA_DUMP_FRAMES_FROM", -1);
const int s_dump_frames_to = EnvInt("ORCA_DUMP_FRAMES_TO", -1);

using SceneReader = std::string (*)(const Core::CPUThreadGuard&);

SceneReader SceneReaderForRunningGame()
{
  const SConfig& config = SConfig::GetInstance();
  if (!Orca::UX::Game().ScenesReadable(config.GetGameID(), config.GetRevision()))
    return nullptr;
  return [](const Core::CPUThreadGuard& guard) { return Orca::UX::Game().SceneName(guard); };
}

File::IOFile OpenEnvFile(const char* name)
{
  const std::string path = Orca::GetEnv(name);
  return path.empty() ? File::IOFile() : File::IOFile(path, "w");
}
File::IOFile s_hashlog_file = OpenEnvFile("ORCA_HASHLOG");
FILE* const s_hashlog = s_hashlog_file.GetHandle();
File::IOFile s_heaphash_file = OpenEnvFile("ORCA_HEAPHASH");
FILE* const s_heaphash = s_heaphash_file.GetHandle();

bool SnapshotModesAllowed();

File::IOFile s_padrec_file = OpenEnvFile("ORCA_PADREC");
FILE* const s_padrec = s_padrec_file.GetHandle();

struct InputRule
{
  int from = 0, to = 0, port = 0, period = 0;
  u32 fuzz_seed = 0;
  std::string scene;
  int visit = 0;
  u16 buttons = 0;
  int stick_x = -1, stick_y = -1, c_stick_x = -1, c_stick_y = -1;
};

std::mutex s_stdin_rules_mutex;
std::shared_ptr<const std::vector<InputRule>> s_stdin_rules;
std::atomic<bool> s_stdin_active{false};

std::vector<InputRule> LoadInputScript(const std::string& path, bool* loaded = nullptr)
{
  std::vector<InputRule> rules;
  if (path.empty())
    return rules;
  std::ifstream in;
  File::OpenFStream(in, path, std::ios_base::in);
  if (loaded)
    *loaded = in.is_open();
  std::string line;
  while (std::getline(in, line))
  {
    if (const auto hash = line.find('#'); hash != std::string::npos)
      line.resize(hash);
    std::istringstream words(line);
    std::string first;
    if (!(words >> first))
      continue;
    InputRule rule;
    if (first.size() > 1 && first[0] == '@')
    {
      rule.scene = first.substr(1);
      if (const auto colon = rule.scene.find(':'); colon != std::string::npos)
      {
        rule.visit = std::atoi(rule.scene.c_str() + colon + 1);
        rule.scene.resize(colon);
      }
      if (!(words >> first))
        continue;
    }
    if (first == "mash")
      words >> rule.from >> rule.to >> rule.port >> rule.period;
    else if (first == "fuzz")
      words >> rule.from >> rule.to >> rule.port >> rule.fuzz_seed;
    else
    {
      rule.from = std::atoi(first.c_str());
      words >> rule.to >> rule.port;
    }
    rule.port -= 1;
    std::string word;
    while (words >> word)
    {
      static const std::map<std::string, u16> names = {
          {"A", 0x0100},    {"B", 0x0200},     {"X", 0x0400},    {"Y", 0x0800},
          {"Z", 0x0010},    {"R", 0x0020},     {"L", 0x0040},    {"START", 0x1000},
          {"LEFT", 0x0001}, {"RIGHT", 0x0002}, {"DOWN", 0x0004}, {"UP", 0x0008}};
      if (auto it = names.find(word); it != names.end())
        rule.buttons |= it->second;
      else if (word.rfind("SX=", 0) == 0)
        rule.stick_x = std::atoi(word.c_str() + 3);
      else if (word.rfind("SY=", 0) == 0)
        rule.stick_y = std::atoi(word.c_str() + 3);
      else if (word.rfind("CX=", 0) == 0)
        rule.c_stick_x = std::atoi(word.c_str() + 3);
      else if (word.rfind("CY=", 0) == 0)
        rule.c_stick_y = std::atoi(word.c_str() + 3);
    }
    if (rule.port >= 0 && rule.port < 4)
      rules.push_back(rule);
  }
  NOTICE_LOG_FMT(ROLLBACK, "Harness input: {} rules from {}{}", rules.size(), path,
                 in.is_open() ? "" : " (could not open the file)");
  return rules;
}

const std::vector<InputRule>& Input()
{
  static const std::vector<InputRule> s_rules = LoadInputScript(Orca::GetEnv("ORCA_INPUT"));
  return s_rules;
}

int s_frame = 0;
std::atomic<int> s_shown_frame{-1};
int s_rewind_to = -1;
bool s_restart = false;
int s_online_stop_at = -1;
int s_max_frame = -1;
bool s_stop_queued = false;
std::string s_scene;
std::string s_logged_scene;
int s_scene_start = 0;
int s_scene_visit = 0;
std::map<int, std::string> s_scene_entries;
struct SceneAt
{
  std::string scene;
  int start = 0;
  int visit = 0;
};
std::map<int, SceneAt> s_scene_history;

void RestoreScene(int frame)
{
  if (auto history = s_scene_history.find(frame); history != s_scene_history.end())
  {
    s_scene = history->second.scene;
    s_scene_start = history->second.start;
    s_scene_visit = history->second.visit;
  }
  s_scene_entries.erase(s_scene_entries.upper_bound(frame), s_scene_entries.end());
}

constexpr u32 REGION_SIZE = 64 * 1024;
constexpr u32 MEM2_PHYSICAL = 0x10000000u;

std::vector<u64> HashRegions(Core::System& system)
{
  auto& memory = system.GetMemory();
  std::vector<u64> hashes;
  auto hash_area = [&](const u8* base, std::size_t size) {
    for (std::size_t offset = 0; offset < size; offset += REGION_SIZE)
    {
      const std::size_t length = std::min<std::size_t>(REGION_SIZE, size - offset);
      hashes.push_back(XXH3_64bits(base + offset, length));
    }
  };
  hash_area(memory.GetRAM(), memory.GetRamSize());
  if (memory.GetEXRAM())
    hash_area(memory.GetEXRAM(), memory.GetExRamSize());
  return hashes;
}

u32 RegionPhysical(std::size_t index, std::size_t mem1_regions)
{
  return index < mem1_regions ?
             static_cast<u32>(index) * REGION_SIZE :
             MEM2_PHYSICAL + static_cast<u32>(index - mem1_regions) * REGION_SIZE;
}

struct FrameRecord
{
  s64 ticks = 0;
  u64 ram = 0;
  u64 dev = 0;
  std::vector<u64> regions;
  std::vector<u8> mem1, mem2, dev_buf;
  std::vector<std::pair<std::string, std::size_t>> markers;
  std::vector<std::string> events;
};

std::map<int, FrameRecord> s_records;
std::vector<std::string> s_frame_events;
u64 s_checked = 0, s_mismatches = 0, s_ram_mismatches = 0, s_loads = 0;
std::array<u64, 2> s_compared_frames{};
std::array<u64, 2> s_differing_frames{};
std::array<u64, 2> s_differing_regions{};
std::map<std::size_t, std::array<u64, 2>> s_region_diffs;
std::map<std::string, u64> s_section_frames;

void LogSectionDiff(int frame, const std::string& name, const FrameRecord& want,
                    const FrameRecord& got, std::size_t want_start, std::size_t want_end,
                    std::size_t got_start, std::size_t got_end)
{
  const std::size_t want_size = want_end - want_start;
  const std::size_t got_size = got_end - got_start;
  const std::size_t common_size = std::min(want_size, got_size);
  std::size_t first_diff = common_size;
  std::size_t differing_bytes = 0;
  for (std::size_t offset = 0; offset < common_size; ++offset)
  {
    if (want.dev_buf[want_start + offset] == got.dev_buf[got_start + offset])
      continue;
    if (first_diff == common_size)
      first_diff = offset;
    ++differing_bytes;
  }
  const std::size_t dump_start = first_diff >= 32 ? first_diff - 32 : 0;
  const std::size_t dump_end = std::min(common_size, dump_start + 96);
  std::string first_pass_bytes, rerun_bytes;
  for (std::size_t offset = dump_start; offset < dump_end; ++offset)
  {
    first_pass_bytes += fmt::format("{:02x}", want.dev_buf[want_start + offset]);
    rerun_bytes += fmt::format("{:02x}", got.dev_buf[got_start + offset]);
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "Synctest section {} differs at frame {} (scene {}): size {} first pass, {} "
                 "re-run; first difference at +{}, {} bytes differ; ticks {:+}",
                 name, frame, s_scene, want_size, got_size, first_diff, differing_bytes,
                 got.ticks - want.ticks);
  NOTICE_LOG_FMT(ROLLBACK, "  first pass from +{}: {}", dump_start, first_pass_bytes);
  NOTICE_LOG_FMT(ROLLBACK, "  re-run     from +{}: {}", dump_start, rerun_bytes);
}

void CountSectionDiffs(int frame, const FrameRecord& want, const FrameRecord& got)
{
  using Ranges = std::map<std::string, std::vector<std::pair<std::size_t, std::size_t>>>;
  const auto sections = [](const FrameRecord& r) {
    Ranges out;
    std::size_t start = 0;
    for (const auto& [name, end] : r.markers)
    {
      out[name].emplace_back(start, end);
      start = end;
    }
    if (start < r.dev_buf.size())
      out["(after last marker)"].emplace_back(start, r.dev_buf.size());
    return out;
  };
  const Ranges a = sections(want), b = sections(got);
  std::set<std::string> differ;
  for (const auto& [name, ranges] : a)
  {
    const auto it = b.find(name);
    if (it == b.end() || it->second.size() != ranges.size())
    {
      differ.insert(name);
      continue;
    }
    for (std::size_t k = 0; k < ranges.size(); ++k)
    {
      const auto [a0, a1] = ranges[k];
      const auto [b0, b1] = it->second[k];
      if (a1 - a0 != b1 - b0 ||
          std::memcmp(want.dev_buf.data() + a0, got.dev_buf.data() + b0, a1 - a0) != 0)
      {
        differ.insert(name);
        break;
      }
    }
  }
  for (const auto& [name, ranges] : b)
  {
    if (!a.contains(name))
      differ.insert(name);
  }
  for (const std::string& name : differ)
  {
    if (++s_section_frames[name] > 3)
      continue;
    const auto want_it = a.find(name);
    const auto got_it = b.find(name);
    if (want_it == a.end() || got_it == b.end() || want_it->second.size() != got_it->second.size())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Synctest section {} differs at frame {}: not in both snapshots",
                     name, frame);
      continue;
    }
    for (std::size_t k = 0; k < want_it->second.size(); ++k)
    {
      const auto [want_start, want_end] = want_it->second[k];
      const auto [got_start, got_end] = got_it->second[k];
      if (want_end - want_start != got_end - got_start ||
          std::memcmp(want.dev_buf.data() + want_start, got.dev_buf.data() + got_start,
                      want_end - want_start) != 0)
      {
        LogSectionDiff(frame, name, want, got, want_start, want_end, got_start, got_end);
        break;
      }
    }
  }
}

std::string DescribeSectionDiffs()
{
  if (s_section_frames.empty())
    return "none";
  std::string out;
  for (const auto& [name, frames] : s_section_frames)
    out += fmt::format("{}{}: {}", out.empty() ? "" : ", ", name, frames);
  return out;
}

int SyncTestLoadEvery()
{
  return std::max(Orca::TestSnapshotEvery(), 1);
}

SnapshotRing& Ring()
{
  static SnapshotRing ring(static_cast<std::size_t>(std::max(s_synctest_k, s_bench_k)) +
                           static_cast<std::size_t>(SyncTestLoadEvery()) + 1);
  return ring;
}

struct KeyframeTestState
{
  std::optional<MachineImage> image;
  u64 ram = 0;
  std::map<int, u64> hashes;
  bool loaded = false;
  int checked = 0;
  int mismatches = 0;
};
KeyframeTestState s_keyframe;

u64 LiveRamChecksum(Core::System& system)
{
  auto& memory = system.GetMemory();
  return RamChecksum({memory.GetRAM(), memory.GetRamSize()},
                     {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSize() : 0});
}

void KeyframeTest(Core::System& system, int f, bool first_pass)
{
  const int from = s_keyframe_test, to = s_keyframe_test + KEYFRAME_TEST_FRAMES;
  if (!first_pass)
  {
    if (const auto it = s_keyframe.hashes.find(f); it != s_keyframe.hashes.end())
    {
      ++s_keyframe.checked;
      if (it->second != LiveRamChecksum(system))
        ++s_keyframe.mismatches;
    }
    if (f == to)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Keyframe test re-run: {} frames checked, {} mismatches ({})",
                     s_keyframe.checked, s_keyframe.mismatches,
                     s_keyframe.checked == KEYFRAME_TEST_FRAMES && s_keyframe.mismatches == 0 ?
                         "PASS" :
                         "FAIL");
    }
    return;
  }
  if (f < from || f > to)
    return;
  if (f == from)
  {
    MachineImage image;
    if (SnapshotRing::Capture(system, &image, false))
    {
      s_keyframe.image = std::move(image);
      s_keyframe.ram = LiveRamChecksum(system);
    }
  }
  if (f > from)
    s_keyframe.hashes[f] = LiveRamChecksum(system);
  Ring().Save(system, f);
  if (f == to && s_keyframe.image && !s_keyframe.loaded)
  {
    s_keyframe.loaded = true;
    const bool ok = Ring().LoadMachineImage(system, std::move(*s_keyframe.image), from);
    const u64 ram = LiveRamChecksum(system);
    NOTICE_LOG_FMT(ROLLBACK, "Keyframe test: loaded frame {} at frame {}: {}, RAM {:016x} (captured {:016x}) {}",
                   from, f, ok ? "ok" : "failed", ram, s_keyframe.ram,
                   ok && ram == s_keyframe.ram ? "PASS" : "FAIL");
    if (ok)
    {
      s_frame = from;
      RestoreScene(from);
    }
  }
}

void LogByteDiffs(const FrameRecord& want, const FrameRecord& got)
{
  auto ram_diffs = [](const std::vector<u8>& a, const std::vector<u8>& b, u32 virtual_base,
                      const char* name) {
    const std::size_t n = std::min(a.size(), b.size());
    int ranges = 0;
    std::size_t i = 0;
    while (i < n)
    {
      if (a[i] == b[i])
      {
        ++i;
        continue;
      }
      std::size_t start = i, last = i, count = 0;
      while (i < n && i - last < 16)
      {
        if (a[i] != b[i])
        {
          last = i;
          ++count;
        }
        ++i;
      }
      if (ranges++ < 40)
      {
        std::string bytes;
        for (std::size_t k = start; k <= std::min(last, start + 7); ++k)
          bytes += fmt::format(" {:02x}>{:02x}", a[k], b[k]);
        NOTICE_LOG_FMT(ROLLBACK, "  {} diff {:08x}..{:08x} ({} bytes differ):{}", name,
                       virtual_base + start, virtual_base + last + 1, count, bytes);
      }
    }
    NOTICE_LOG_FMT(ROLLBACK, "  {}: {} differing ranges", name, ranges);
  };
  ram_diffs(want.mem1, got.mem1, 0x80000000u, "MEM1");
  ram_diffs(want.mem2, got.mem2, 0x90000000u, "MEM2");

  std::map<std::string, std::size_t> per_section;
  std::map<std::string, std::string> detail;
  const std::size_t n = std::min(want.dev_buf.size(), got.dev_buf.size());
  for (std::size_t i = 0; i < n; ++i)
  {
    if (want.dev_buf[i] == got.dev_buf[i])
      continue;
    std::string section = "(after last marker)";
    std::size_t section_start = 0;
    for (const auto& [name, end] : want.markers)
    {
      if (i < end)
      {
        section = name;
        break;
      }
      section_start = end;
    }
    if (per_section[section]++ < 8)
    {
      detail[section] += fmt::format(" +{}:{:02x}>{:02x}", i - section_start, want.dev_buf[i],
                                     got.dev_buf[i]);
    }
  }
  if (want.dev_buf.size() != got.dev_buf.size())
    NOTICE_LOG_FMT(ROLLBACK, "  DoState size {} vs {}", want.dev_buf.size(), got.dev_buf.size());
  for (const auto& [name, count] : per_section)
  {
    NOTICE_LOG_FMT(ROLLBACK, "  DoState section {}: {} bytes differ:{}", name, count,
                   detail[name]);
  }

  std::size_t first = 0;
  while (first < want.events.size() && first < got.events.size() &&
         want.events[first] == got.events[first])
  {
    ++first;
  }
  NOTICE_LOG_FMT(ROLLBACK, "  events: {} first pass, {} re-run, first difference at #{}",
                 want.events.size(), got.events.size(), first);
  for (std::size_t k = (first > 3 ? first - 3 : 0); k < first + 6; ++k)
  {
    NOTICE_LOG_FMT(ROLLBACK, "    #{} first: {}  | re-run: {}", k,
                   k < want.events.size() ? want.events[k] : "-",
                   k < got.events.size() ? got.events[k] : "-");
  }
}

constexpr u32 HEAP_TABLE = 0x80494958;
constexpr u32 HEAP_TABLE_ENTRIES = 0x47;
constexpr u32 HEAP_ENTRY_BYTES = 16;
constexpr u32 HEAP_ENTRY_POOL = 4;
constexpr u32 POOL_START = 4;
constexpr u32 POOL_END = 8;
constexpr u32 GAME_RANDOM_STATE = 0x805A00BC;
constexpr u32 MEM1_VIRTUAL_BASE = 0x80000000u;
constexpr u32 MEM2_VIRTUAL_BASE = 0x90000000u;

struct GuestHeap
{
  u32 start = 0;
  u32 end = 0;
  std::string name;
};

struct GuestView
{
  const u8* mem1 = nullptr;
  std::size_t mem1_size = 0;
  const u8* mem2 = nullptr;
  std::size_t mem2_size = 0;
};

GuestView ViewOf(Core::System& system)
{
  auto& memory = system.GetMemory();
  return GuestView{memory.GetRAM(), memory.GetRamSize(), memory.GetEXRAM(),
                   memory.GetEXRAM() ? memory.GetExRamSize() : 0};
}

const u8* GuestBytes(const GuestView& view, u32 address, u32 size)
{
  if (address >= MEM1_VIRTUAL_BASE && address - MEM1_VIRTUAL_BASE + u64{size} <= view.mem1_size)
    return view.mem1 + (address - MEM1_VIRTUAL_BASE);
  if (address >= MEM2_VIRTUAL_BASE && address - MEM2_VIRTUAL_BASE + u64{size} <= view.mem2_size)
    return view.mem2 + (address - MEM2_VIRTUAL_BASE);
  return nullptr;
}

std::optional<u32> GuestWord(const GuestView& view, u32 address)
{
  const u8* bytes = GuestBytes(view, address, 4);
  if (!bytes)
    return std::nullopt;
  return (u32{bytes[0]} << 24) | (u32{bytes[1]} << 16) | (u32{bytes[2]} << 8) | u32{bytes[3]};
}

std::string GuestText(const GuestView& view, u32 address)
{
  std::string text;
  for (u32 i = 0; i < 32; ++i)
  {
    const u8* byte = GuestBytes(view, address + i, 1);
    if (!byte || *byte < 0x20 || *byte > 0x7E)
      break;
    text += static_cast<char>(*byte);
  }
  return text;
}

std::vector<GuestHeap> ReadGuestHeaps(const GuestView& view)
{
  std::vector<GuestHeap> heaps;
  for (u32 i = 0; i < HEAP_TABLE_ENTRIES; ++i)
  {
    const u32 entry = HEAP_TABLE + i * HEAP_ENTRY_BYTES;
    const auto name_address = GuestWord(view, entry);
    const auto pool = GuestWord(view, entry + HEAP_ENTRY_POOL);
    if (!name_address || !pool || !GuestBytes(view, *pool, 12))
      continue;
    const auto start = GuestWord(view, *pool + POOL_START);
    const auto end = GuestWord(view, *pool + POOL_END);
    if (!start || !end || *start >= *end || !GuestBytes(view, *start, 1) ||
        !GuestBytes(view, *end - 1, 1))
    {
      continue;
    }
    std::string name = GuestText(view, *name_address);
    if (name.empty())
      name = fmt::format("heap {}", i);
    heaps.push_back(GuestHeap{*start, *end, std::move(name)});
  }
  return heaps;
}

constexpr u32 GAME_GLOBAL_POINTER = 0x805A00E0;
constexpr u32 GAME_GLOBAL_MELEE = 0x08;
constexpr u32 MELEE_PLAYERS = 0x98;
constexpr u32 MELEE_PLAYER_BYTES = 0x5C;
constexpr int MELEE_PORTS = 4;

std::optional<u32> MeleePlayers(const Core::CPUThreadGuard& guard)
{
  const auto pointer = [&guard](u32 address) -> std::optional<u32> {
    if (!PowerPC::MMU::HostIsRAMAddress(guard, address))
      return std::nullopt;
    const u32 value = PowerPC::MMU::HostRead<u32>(guard, address);
    if (!PowerPC::MMU::HostIsRAMAddress(guard, value))
      return std::nullopt;
    return value;
  };
  const auto global = pointer(GAME_GLOBAL_POINTER);
  if (!global)
    return std::nullopt;
  const auto melee = pointer(*global + GAME_GLOBAL_MELEE);
  if (!melee)
    return std::nullopt;
  const u32 players = *melee + MELEE_PLAYERS;
  if (!PowerPC::MMU::HostIsRAMAddress(guard, players + MELEE_PORTS * MELEE_PLAYER_BYTES - 1))
    return std::nullopt;
  return players;
}

void LogMatchFighters(const Core::CPUThreadGuard& guard, int frame)
{
  static std::string s_seen_scene;
  const bool scene_changed = s_scene != s_seen_scene;
  s_seen_scene = s_scene;
  if (!scene_changed || s_scene != "scMelee")
    return;
  const auto players = MeleePlayers(guard);
  if (!players)
    return;
  std::string kinds;
  for (int port = 0; port < MELEE_PORTS; ++port)
  {
    const u32 address = *players + static_cast<u32>(port) * MELEE_PLAYER_BYTES;
    kinds += fmt::format(" P{} {:#04x}", port + 1, PowerPC::MMU::HostRead<u8>(guard, address));
  }
  NOTICE_LOG_FMT(ROLLBACK, "Harness: fighters at match start, frame {}:{}", frame, kinds);
}

constexpr std::array<u32, 3> GAME_RANDOM_SEEDS{0x805A00BC, 0x805A0424, 0x8059FF58};
constexpr u32 FIGHTER_ENTRIES_POINTER = 0x80624780;
constexpr u32 FIGHTER_ENTRY_COUNT = 0x80624784;
constexpr u32 FIGHTER_ENTRY_BYTES = 0x244;
constexpr u32 FIGHTER_ENTRIES_MAX = 9;
constexpr u32 ENTRY_ID = 0x04;
constexpr u32 ENTRY_INSTANCE = 0x0A;
constexpr u32 ENTRY_OWNER = 0x28;
constexpr u32 ENTRY_FIGHTERS = 0x34;
constexpr u32 ENTRY_FIGHTER_BYTES = 8;
constexpr u32 ENTRY_PLAYER = 0x58;
constexpr u32 NO_ENTRY = 0xFFFFFFFFu;
constexpr u32 OWNER_DAMAGE = 0x24;
constexpr u32 OWNER_STOCKS = 0x34;
constexpr u32 FIGHTER_ACCESSER = 0x60;
constexpr u32 ACCESSER_MODULES = 0xD8;
constexpr u32 MODULES_POSTURE = 0x0C;
constexpr u32 POSTURE_X = 0x0C;
constexpr u32 POSTURE_Y = 0x10;
constexpr u32 MODULES_STATUS = 0x70;
constexpr u32 STATUS_KIND = 0x34;
constexpr u32 PLAYER_STATE = 0x01;
constexpr u8 PLAYER_HUMAN = 0;
constexpr u8 PLAYER_CPU = 1;

std::string GameplayFields(const GuestView& view)
{
  std::string fields = " seeds=";
  for (std::size_t seed = 0; seed < GAME_RANDOM_SEEDS.size(); ++seed)
  {
    fields += fmt::format("{}{:08x}", seed == 0 ? "" : ",",
                          GuestWord(view, GAME_RANDOM_SEEDS[seed]).value_or(0));
  }
  u32 ports = 0;
  u32 player_count = 0;
  if (const auto global = GuestWord(view, GAME_GLOBAL_POINTER))
  {
    if (const auto melee = GuestWord(view, *global + GAME_GLOBAL_MELEE))
    {
      for (int port = 0; port < MELEE_PORTS; ++port)
      {
        const u8* state = GuestBytes(
            view, *melee + MELEE_PLAYERS + static_cast<u32>(port) * MELEE_PLAYER_BYTES + PLAYER_STATE,
            1);
        if (state && (*state == PLAYER_HUMAN || *state == PLAYER_CPU))
        {
          ports |= 1u << port;
          ++player_count;
        }
      }
    }
  }
  std::array<std::string, MELEE_PORTS> per_port;
  per_port.fill("-");
  const auto entries = GuestWord(view, FIGHTER_ENTRIES_POINTER);
  const u32 count = std::min({GuestWord(view, FIGHTER_ENTRY_COUNT).value_or(0),
                              FIGHTER_ENTRIES_MAX, player_count});
  u32 seen = 0;
  for (u32 index = 0; entries && index < count; ++index)
  {
    const u32 entry = *entries + index * FIGHTER_ENTRY_BYTES;
    const auto entry_id = GuestWord(view, entry + ENTRY_ID);
    const auto player = GuestWord(view, entry + ENTRY_PLAYER);
    if (!entry_id || *entry_id == NO_ENTRY || !player || *player >= static_cast<u32>(MELEE_PORTS) ||
        (ports & (1u << *player)) == 0 || (seen & (1u << *player)) != 0)
    {
      continue;
    }
    seen |= 1u << *player;
    const u8* instance_byte = GuestBytes(view, entry + ENTRY_INSTANCE, 1);
    const u32 instance = instance_byte ? *instance_byte : 0xFF;
    u32 damage = 0, stocks = 0, x = 0, y = 0, status = 0;
    if (const auto owner = GuestWord(view, entry + ENTRY_OWNER))
    {
      if (const auto owner_data = GuestWord(view, *owner))
      {
        damage = GuestWord(view, *owner_data + OWNER_DAMAGE).value_or(0);
        stocks = GuestWord(view, *owner_data + OWNER_STOCKS).value_or(0);
      }
    }
    if (instance < static_cast<u32>(MELEE_PORTS))
    {
      if (const auto fighter = GuestWord(view, entry + ENTRY_FIGHTERS + ENTRY_FIGHTER_BYTES * instance))
      {
        if (const auto accesser = GuestWord(view, *fighter + FIGHTER_ACCESSER))
        {
          if (const auto modules = GuestWord(view, *accesser + ACCESSER_MODULES))
          {
            if (const auto posture = GuestWord(view, *modules + MODULES_POSTURE))
            {
              x = GuestWord(view, *posture + POSTURE_X).value_or(0);
              y = GuestWord(view, *posture + POSTURE_Y).value_or(0);
            }
            if (const auto status_module = GuestWord(view, *modules + MODULES_STATUS))
              status = GuestWord(view, *status_module + STATUS_KIND).value_or(0);
          }
        }
      }
    }
    per_port[*player] = fmt::format("{},{:08x},{},{:08x},{:08x},{}", instance, damage, stocks, x, y,
                                    status);
  }
  fields += " fighters=";
  for (std::size_t port = 0; port < per_port.size(); ++port)
    fields += fmt::format("{}{}", port == 0 ? "" : ";", per_port[port]);
  return fields;
}

void LogHeapHashes(Core::System& system, int frame)
{
  const GuestView view = ViewOf(system);
  std::string line = fmt::format("{} {}", frame, s_scene);
  if (const auto random_state = GuestWord(view, GAME_RANDOM_STATE))
    line += fmt::format(" rng={:08x}", *random_state);
  line += GameplayFields(view);
  line += fmt::format(" ram={:016x}", RamChecksum(std::span<const u8>(view.mem1, view.mem1_size),
                                                 std::span<const u8>(view.mem2, view.mem2_size)));
  for (const GuestHeap& heap : ReadGuestHeaps(view))
  {
    const u8* bytes = GuestBytes(view, heap.start, heap.end - heap.start);
    if (!bytes)
      continue;
    line += fmt::format(" {}@{:08x}={:016x}", heap.name, heap.start,
                        XXH3_64bits(bytes, heap.end - heap.start));
  }
  line += '\n';
  std::fputs(line.c_str(), s_heaphash);
  if (frame % 60 == 0)
    std::fflush(s_heaphash);
}

void LogRegionDiffs(Core::System& system)
{
  if (s_synctest_k <= 0)
    return;
  static constexpr std::array<const char*, 2> RERUN_KINDS{"re-run frames before the last",
                                                          "last re-run frames"};
  for (std::size_t rerun_kind = 0; rerun_kind < RERUN_KINDS.size(); ++rerun_kind)
  {
    const u64 differing = s_differing_frames[rerun_kind];
    NOTICE_LOG_FMT(ROLLBACK,
                   "Synctest {}: {} of {} differ from their first run, {:.1f} regions of 64 KB "
                   "each when they do",
                   RERUN_KINDS[rerun_kind], differing, s_compared_frames[rerun_kind],
                   differing == 0 ? 0.0 :
                                    static_cast<double>(s_differing_regions[rerun_kind]) /
                                        static_cast<double>(differing));
  }
  if (s_region_diffs.empty())
    return;
  const std::vector<GuestHeap> heaps = ReadGuestHeaps(ViewOf(system));
  const std::size_t mem1_regions =
      (system.GetMemory().GetRamSize() + REGION_SIZE - 1) / REGION_SIZE;
  std::vector<std::pair<u64, std::size_t>> order;
  for (const auto& [index, counts] : s_region_diffs)
    order.emplace_back(counts[0] + counts[1], index);
  std::ranges::sort(order, [](const auto& a, const auto& b) { return a.first > b.first; });
  NOTICE_LOG_FMT(ROLLBACK, "Synctest regions that differed: {} in all, most often first",
                 s_region_diffs.size());
  for (std::size_t shown = 0; shown < order.size() && shown < 40; ++shown)
  {
    const std::size_t index = order[shown].second;
    const u32 address = RegionPhysical(index, mem1_regions) | 0x80000000u;
    std::string where = "outside the heaps";
    for (const GuestHeap& heap : heaps)
    {
      if (address < heap.end && address + REGION_SIZE > heap.start)
      {
        where = heap.name;
        break;
      }
    }
    const std::array<u64, 2>& counts = s_region_diffs[index];
    NOTICE_LOG_FMT(ROLLBACK, "Synctest region {:08x} ({}): {} earlier, {} last re-run frames",
                   address, where, counts[0], counts[1]);
  }
}

void SyncTest(Core::System& system)
{
  const int f = s_frame;
  const bool first_pass = f > s_max_frame;
  SnapshotRing& ring = Ring();

  std::vector<std::pair<std::string, const u8*>> marker_ptrs;
  if (s_diag || s_sections)
    PointerWrap::s_marker_log = &marker_ptrs;
  ring.Save(system, f);
  PointerWrap::s_marker_log = nullptr;

  FrameRecord rec;
  rec.ticks = static_cast<s64>(system.GetCoreTiming().GetTicks());
  const auto state = ring.LastState();
  rec.dev = XXH3_64bits(state.data(), state.size());
  rec.regions = HashRegions(system);
  rec.ram = XXH3_64bits(rec.regions.data(), rec.regions.size() * sizeof(u64));
  if (s_diag || s_sections)
  {
    rec.dev_buf.assign(state.begin(), state.end());
    for (const auto& [name, ptr] : marker_ptrs)
    {
      if (ptr >= state.data() && ptr <= state.data() + state.size())
        rec.markers.emplace_back(name, static_cast<std::size_t>(ptr - state.data()));
    }
  }
  if (s_diag)
  {
    auto& memory = system.GetMemory();
    rec.mem1.assign(memory.GetRAM(), memory.GetRAM() + memory.GetRamSize());
    if (memory.GetEXRAM())
      rec.mem2.assign(memory.GetEXRAM(), memory.GetEXRAM() + memory.GetExRamSize());
    rec.events = std::move(s_frame_events);
    s_frame_events.clear();

    static bool s_sizes_logged = false;
    if (!s_sizes_logged)
    {
      s_sizes_logged = true;
      std::size_t previous = 0;
      for (const auto& [name, end] : rec.markers)
      {
        if (end - previous >= 16 * 1024)
          NOTICE_LOG_FMT(ROLLBACK, "  snapshot section {}: {} KB", name, (end - previous) / 1024);
        previous = end;
      }
      NOTICE_LOG_FMT(ROLLBACK, "  snapshot non-RAM total: {} KB", state.size() / 1024);
    }
  }

  if (first_pass)
  {
    s_records[f] = std::move(rec);
    s_records.erase(s_records.begin(),
                    s_records.lower_bound(
                        f - (s_diag ? std::max(8, s_synctest_k + SyncTestLoadEvery()) : 64)));
  }
  else if (auto it = s_records.find(f); it != s_records.end())
  {
    ++s_checked;
    const FrameRecord& want = it->second;
    const std::size_t rerun_kind = f == s_max_frame ? 1 : 0;
    ++s_compared_frames[rerun_kind];
    if (want.ram != rec.ram)
    {
      ++s_differing_frames[rerun_kind];
      for (std::size_t region = 0; region < rec.regions.size() && region < want.regions.size();
           ++region)
      {
        if (rec.regions[region] == want.regions[region])
          continue;
        ++s_region_diffs[region][rerun_kind];
        ++s_differing_regions[rerun_kind];
      }
    }
    if (s_sections && want.dev != rec.dev)
      CountSectionDiffs(f, want, rec);
    if (want.ram != rec.ram || want.dev != rec.dev)
    {
      ++s_mismatches;
      const bool ram_bad = want.ram != rec.ram;
      if (ram_bad)
        ++s_ram_mismatches;
      if ((ram_bad && s_ram_mismatches <= 20) || (!ram_bad && s_ram_mismatches == 0 && s_mismatches <= 5))
      {
        const std::size_t mem1_regions =
            (system.GetMemory().GetRamSize() + REGION_SIZE - 1) / REGION_SIZE;
        std::string diff;
        int shown = 0, total = 0;
        for (std::size_t i = 0; i < rec.regions.size() && i < want.regions.size(); ++i)
        {
          if (rec.regions[i] == want.regions[i])
            continue;
          ++total;
          if (shown++ < 12)
            diff += fmt::format(" {:08x}", RegionPhysical(i, mem1_regions));
        }
        NOTICE_LOG_FMT(ROLLBACK,
                       "Synctest MISMATCH frame {} (scene {}): ram {} dev {}; ticks {:+}; {} "
                       "regions differ:{}",
                       f, s_scene, ram_bad ? "DIFF" : "same", want.dev == rec.dev ? "same" : "DIFF",
                       rec.ticks - want.ticks, total, diff);
        if (s_diag && !want.mem1.empty() &&
            ((ram_bad && s_ram_mismatches <= 3) || (!ram_bad && s_mismatches <= 3)))
        {
          LogByteDiffs(want, rec);
        }
      }
    }
  }

  const int every = SyncTestLoadEvery();
  const int target = f - s_synctest_k - ((f - s_synctest_k) % every + every) % every;
  if (first_pass && target >= 0 && ring.Has(target))
  {
    if (ring.Load(system, target))
    {
      ++s_loads;
      if (s_clear_jit)
      {
        if (Diag::g_jit_code_log)
          Diag::JitCodeNote("ORCA_SYNCTEST_CLEARJIT");
        system.GetJitInterface().ClearSafe();
      }
      s_frame = target;
      s_frame_events.clear();
      RestoreScene(s_frame);
    }
  }

  if (first_pass && f % 600 == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Synctest frame {} (scene {}): {} re-run frames checked, {} RAM mismatches, {} "
                   "device-state-only mismatches, {} loads (rewind {}, to multiples of {})",
                   f, s_scene, s_checked, s_ram_mismatches, s_mismatches - s_ram_mismatches,
                   s_loads, s_synctest_k, every);
    if (s_sections)
      NOTICE_LOG_FMT(ROLLBACK, "Synctest device-state sections differing (re-run frames): {}",
                     DescribeSectionDiffs());
  }
}

void Bench(Core::System& system, bool first_pass)
{
  using clock = std::chrono::steady_clock;
  static clock::time_point s_last = clock::now();
  static double s_first_ms = 0, s_rerun_ms = 0, s_save_ms = 0, s_load_ms = 0, s_first_max = 0,
                s_rerun_max = 0;
  static u64 s_first = 0, s_reruns = 0, s_saves = 0, s_bench_loads = 0;
  static clock::time_point s_window_start = clock::now();
  auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };

  const double frame = ms(clock::now() - s_last);
  if (s_frame >= 300)
  {
    double& total = first_pass ? s_first_ms : s_rerun_ms;
    double& max = first_pass ? s_first_max : s_rerun_max;
    total += frame;
    max = std::max(max, frame);
    ++(first_pass ? s_first : s_reruns);

    SnapshotRing& ring = Ring();
    auto t0 = clock::now();
    ring.Save(system, s_frame);
    s_save_ms += ms(clock::now() - t0);
    ++s_saves;
    if (first_pass && s_frame % s_bench_every == 0 && ring.Has(s_frame - s_bench_k))
    {
      t0 = clock::now();
      if (ring.Load(system, s_frame - s_bench_k))
      {
        s_load_ms += ms(clock::now() - t0);
        ++s_bench_loads;
        s_frame -= s_bench_k;
      }
    }
    if (first_pass && s_first > 0 && s_first % 600 == 0)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Bench at frame {}: frame {:.2f} ms avg ({:.2f} max); re-run frame {:.2f} ms "
                     "avg ({:.2f} max) over {}; save {:.2f} ms avg; load({}) {:.2f} ms avg over {}; "
                     "{:.2f} ms per new frame overall",
                     s_frame, s_first_ms / s_first, s_first_max,
                     s_rerun_ms / std::max<u64>(s_reruns, 1), s_rerun_max, s_reruns,
                     s_save_ms / std::max<u64>(s_saves, 1), s_bench_k,
                     s_load_ms / std::max<u64>(s_bench_loads, 1), s_bench_loads,
                     ms(clock::now() - s_window_start) / s_first);
      s_window_start = clock::now();
      s_first_ms = s_rerun_ms = s_save_ms = s_load_ms = s_first_max = s_rerun_max = 0;
      s_first = s_reruns = s_saves = s_bench_loads = 0;
    }
  }
  s_last = clock::now();
}

bool SnapshotModesAllowed()
{
  static const bool allowed = [] {
    if (!Orca::Online::Enabled())
      return true;
    if (s_synctest_k > 0 || s_bench_k > 0 || s_loopback || s_save_only_from >= 0)
    {
      ERROR_LOG_FMT(ROLLBACK, "Harness: ORCA_SYNCTEST, ORCA_BENCH, ORCA_LOOPBACK and ORCA_SAVE_ONLY_FROM are "
                              "off in an online match (they save and load snapshots or play their "
                              "own session)");
    }
    return false;
  }();
  return allowed;
}

struct LoopbackRun
{
  std::vector<Loopback::RecordedFrame> recording;
  std::unique_ptr<Loopback::VirtualRemote> remote;
  std::unique_ptr<RingPort> port;
  std::unique_ptr<Orca::Net::Session> session;
  Orca::Net::Stats stats;
  double save_ms = 0;
  std::string error;
  bool started = false;
  int gave_up_at = -1;
  int remote_spikes = 0;
  bool spikes_started = false;
};

LoopbackRun& Lb()
{
  static LoopbackRun run;
  return run;
}

void EndLoopback()
{
  LoopbackRun& run = Lb();
  if (run.session)
    run.stats = run.session->GetStats();
  if (run.remote)
    run.remote_spikes = run.remote->Spikes();
  if (run.port)
    run.save_ms = run.port->SaveMs();
  run.session.reset();
  run.port.reset();
  run.remote.reset();
}

void LogLoopbackResult(int frame)
{
  const LoopbackRun& run = Lb();
  const int expected = run.stats.confirmed_frame / s_lb_checksum_every - 2;
  const bool pass = s_lb_silent_from >= 0 ? run.gave_up_at >= s_lb_silent_from &&
                                                run.stats.checksums_matched >= expected :
                                            run.error.empty() && run.stats.checksums_matched > 0 &&
                                                run.stats.checksums_matched >= expected;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Loopback done at frame {} ({}): {} rollbacks, {} re-run frames, deepest {}, {} "
                 "stalls, {} checksums matched, confirmed frame {}, {} snapshots ({:.2f} per "
                 "frame, every {}, {:.2f} ms each){}{}{}",
                 frame, pass ? "PASS" : "FAIL", run.stats.rollbacks, run.stats.resimulated_frames,
                 run.stats.deepest_rollback, run.stats.stalls, run.stats.checksums_matched,
                 run.stats.confirmed_frame, run.stats.saves,
                 frame > 0 ? static_cast<double>(run.stats.saves) / frame : 0.0,
                 run.stats.snapshot_every, run.save_ms,
                 run.remote_spikes > 0 ? fmt::format("; {} link spikes", run.remote_spikes) : "",
                 run.error.empty() ? "" : "; error: ", run.error);
}

void LoopbackBoundary(Core::System& system, int frame_here, bool first_pass)
{
  LoopbackRun& run = Lb();
  if (!run.started)
  {
    run.started = true;
    run.recording = Loopback::LoadRecording(s_loopback);
    if (run.recording.empty())
    {
      run.error = fmt::format("no usable recording in {}", s_loopback);
      ERROR_LOG_FMT(ROLLBACK, "Loopback: {}", run.error);
      return;
    }
    if (s_lb_seats == 4 && Orca::TestPads() != 4)
    {
      run.error = "ORCA_LOOPBACK_SEATS=4 needs ORCA_TEST_PADS=4";
      ERROR_LOG_FMT(ROLLBACK, "Loopback: {}", run.error);
      run.recording.clear();
      return;
    }
    for (const Loopback::RecordedFrame& recorded : run.recording)
    {
      if (s_lb_seats == 2 &&
          (recorded.pads[2] != Orca::Net::Pad{} || recorded.pads[3] != Orca::Net::Pad{}))
      {
        run.error = "the recording has input on ports 3-4: set ORCA_LOOPBACK_SEATS=4";
        ERROR_LOG_FMT(ROLLBACK, "Loopback: {}", run.error);
        run.recording.clear();
        return;
      }
    }
    Orca::Net::Config config;
    config.seats = s_lb_seats;
    config.local_seat = 0;
    config.input_delay = s_lb_delay;
    config.max_delay = s_lb_delay;
    config.max_rollback = s_lb_max_rollback;
    config.checksum_every = s_lb_checksum_every;
    config.snapshot_every = Orca::TestSnapshotEvery();
    std::vector<int> remote_seats;
    for (int seat = 1; seat < s_lb_seats; ++seat)
      remote_seats.push_back(seat);
    run.remote = std::make_unique<Loopback::VirtualRemote>(run.recording, std::move(remote_seats),
                                                           0, s_lb_lag, s_lb_jitter, s_lb_delay,
                                                           s_lb_checksum_every);
    run.remote->SilenceFrom(s_lb_silent_from);
    run.port = std::make_unique<RingPort>(system, config.max_rollback, !Diag::KeepThrottle());
    run.session = std::make_unique<Orca::Net::Session>(config, *run.port, *run.remote);
    NOTICE_LOG_FMT(ROLLBACK,
                   "Loopback{}: {} recorded frames, {} seats, remote lag {}+0..{}, input delay {}, "
                   "max rollback {}, checksum every {}, snapshot every {}",
                   Diag::KeepThrottle() ? " (real time)" : "",
                   run.recording.size(), s_lb_seats, s_lb_lag, s_lb_jitter, s_lb_delay,
                   s_lb_max_rollback, s_lb_checksum_every,
                   config.snapshot_every > 0 ? fmt::to_string(config.snapshot_every) : "auto");
  }
  if (!run.session)
    return;

  if (first_pass)
  {
    if (s_lb_spikes.period_ms > 0 && !run.spikes_started && frame_here >= s_lb_spikes.from)
    {
      run.spikes_started = true;
      run.remote->StartSpikes(std::chrono::milliseconds{s_lb_spikes.period_ms},
                              std::chrono::milliseconds{s_lb_spikes.length_ms}, s_lb_max_rollback);
      NOTICE_LOG_FMT(ROLLBACK, "Loopback: link spikes from frame {}: {} ms every {} ms",
                     frame_here, s_lb_spikes.length_ms, s_lb_spikes.period_ms);
    }
    run.remote->Tick();
  }
  const std::size_t target = static_cast<std::size_t>(frame_here + s_lb_delay);
  const Orca::Net::Pad local =
      target < run.recording.size() ? run.recording[target].pads[0] : Orca::Net::Pad{};
  bool ran_past_recording = false;
  bool gave_up = false;
  const Orca::Net::Step step = StepSession(
      *run.session, *run.port, frame_here - 1, [&local] { return local; },
      [&] {
        ran_past_recording = run.remote->Exhausted();
        run.remote->TickWhileWaiting();
        return ran_past_recording;
      },
      std::chrono::microseconds{s_lb_spikes.period_ms > 0 ? 1000 : 0},
      std::chrono::milliseconds{s_lb_give_up_ms}, &gave_up);

  if (step.kind == Orca::Net::StepKind::Ended)
  {
    if (gave_up)
      run.gave_up_at = frame_here;
    run.error = gave_up ? fmt::format("the remote stopped answering ({} ms)", s_lb_give_up_ms) :
                ran_past_recording           ? "ran past the end of the recording" :
                run.session->Error().empty() ? "stopped while stalled" :
                                               run.session->Error();
    ERROR_LOG_FMT(ROLLBACK, "Loopback session ended at frame {}: {}", frame_here, run.error);
    EndLoopback();
    LogLoopbackResult(frame_here);
    if (!s_stop_queued)
    {
      s_stop_queued = true;
      Core::QueueHostJob([](Core::System& host_system) { Core::Stop(host_system); });
    }
    return;
  }
  if (step.kind == Orca::Net::StepKind::Rollback)
    RewindTo(step.frame);
}
}

void RewindTo(int frame)
{
  s_rewind_to = frame;
}

void Restart()
{
  s_restart = true;
}

void ShiftFrames(int delta)
{
  if (delta == 0)
    return;
  s_frame += delta;
  s_scene_start += delta;
  if (s_max_frame >= 0)
    s_max_frame += delta;
  if (s_rewind_to >= 0)
    s_rewind_to += delta;
  std::map<int, std::string> entries;
  for (auto& [frame, scene] : s_scene_entries)
    entries.emplace(frame + delta, std::move(scene));
  s_scene_entries = std::move(entries);
  std::map<int, SceneAt> history;
  for (auto& [frame, at] : s_scene_history)
  {
    at.start += delta;
    history.emplace(frame + delta, std::move(at));
  }
  s_scene_history = std::move(history);
  NOTICE_LOG_FMT(ROLLBACK, "Harness: frames renumbered by {} (now frame {}, scene {} from frame {})",
                 delta, s_frame, s_scene, s_scene_start);
}

bool Active()
{
  return s_scenes || s_synctest_k > 0 || s_exit_after > 0 || !Input().empty() ||
         s_shot_every > 0 || !s_shot_at.empty() || s_hashlog != nullptr || s_bench_k > 0 ||
         s_heaphash != nullptr ||
         s_padrec != nullptr || s_loopback != nullptr || s_save_only_from >= 0 ||
         s_dump_ram_at >= 0 || s_dump_frames_from >= 0 || !s_nand_hashes_at.empty() ||
         !s_clear_jit_at.empty() ||
         s_clear_jit_every > 0 || !s_watch.empty() || !s_jit_invalidate.empty() ||
         !s_jit_census_at.empty();
}

int ShownFrame()
{
  return s_shown_frame.load(std::memory_order_relaxed);
}

std::string GameplayLine(Core::System& system)
{
  const GuestView view = ViewOf(system);
  return fmt::format("rng={:08x}{}", GuestWord(view, GAME_RANDOM_STATE).value_or(0),
                     GameplayFields(view));
}

std::array<u32, 3> GameSeedAddresses()
{
  return GAME_RANDOM_SEEDS;
}

std::array<u32, 3> GameSeeds(Core::System& system)
{
  const GuestView view = ViewOf(system);
  std::array<u32, 3> seeds{};
  for (std::size_t i = 0; i < seeds.size(); ++i)
    seeds[i] = GuestWord(view, GAME_RANDOM_SEEDS[i]).value_or(0);
  return seeds;
}

u64 GameplaySum(Core::System& system)
{
  const std::string line = GameplayLine(system);
  return XXH3_64bits(line.data(), line.size());
}

std::string ReplayCheckLine(Core::System& system)
{
  const GuestView view = ViewOf(system);
  const std::string fields = GameplayFields(view);
  const std::size_t fighters = fields.find(" fighters=");
  return fmt::format("seed3={:08x}{}", GuestWord(view, GAME_RANDOM_SEEDS[2]).value_or(0),
                     fighters == std::string::npos ? fields : fields.substr(fighters));
}

u64 HashBytes(const u8* data, std::size_t size)
{
  return XXH3_64bits(data, size);
}

u64 ReplayCheckSum(Core::System& system)
{
  const std::string line = ReplayCheckLine(system);
  return XXH3_64bits(line.data(), line.size());
}

std::string HeapMap(Core::System& system)
{
  std::string text;
  for (const GuestHeap& heap : ReadGuestHeaps(ViewOf(system)))
    text += fmt::format("{}{} {:08x}-{:08x}", text.empty() ? "" : "; ", heap.name, heap.start, heap.end);
  return text;
}

namespace
{
struct ComboFrame
{
  int frame = -1;
  u16 buttons = 0;
};
std::array<ComboFrame, 256> s_combo_frames;
int s_combo_last = -1;
Orca::UX::OrbCombo s_combo;

u16 ComboButtons(int frame, u16 buttons)
{
  ComboFrame& slot = s_combo_frames[static_cast<std::size_t>(frame) % s_combo_frames.size()];
  if (frame <= s_combo_last)
    return slot.frame == frame ? slot.buttons : buttons;
  const Orca::UX::OrbCombo::Step step = s_combo.Next(buttons);
  slot = ComboFrame{frame, step.buttons};
  s_combo_last = frame;
  if (step.fired)
    NOTICE_LOG_FMT(ROLLBACK, "Harness: the app shortcut (Up + Start) at frame {}", frame);
  return step.buttons;
}

struct TestUnplug
{
  int from = -1;
  int port = -1;
};

const TestUnplug& TestUnplugSpec()
{
  static const TestUnplug s_unplug = [] {
    TestUnplug out;
    const std::string spec = Orca::GetEnv("ORCA_UX_TEST_UNPLUG_AT");
    if (spec.empty())
      return out;
    int from = -1, port = -1;
    if (std::sscanf(spec.c_str(), "%d:%d", &from, &port) == 2 && from >= 0 && port >= 2 &&
        port <= 4)
    {
      out.from = from;
      out.port = port - 1;
      NOTICE_LOG_FMT(ROLLBACK, "ORCA_UX_TEST_UNPLUG_AT: port {} leaves at frame {}", port, from);
    }
    else
    {
      ERROR_LOG_FMT(ROLLBACK, "ORCA_UX_TEST_UNPLUG_AT={}: not <frame>:<port 2-4>", spec);
    }
    return out;
  }();
  return s_unplug;
}

bool TestUnplugged(int port, int frame)
{
  const TestUnplug& u = TestUnplugSpec();
  return u.from >= 0 && port == u.port && frame >= u.from && SnapshotModesAllowed();
}

bool TestPortUnplugged(int port, int frame)
{
  if (TestUnplugged(port, frame))
    return true;
  static const bool s_follow = Orca::GetEnv("ORCA_UX_TEST_PADS_FOLLOW_PLUGS") == "1";
  if (!s_follow || port <= 0 || !SnapshotModesAllowed())
    return false;
  static const int s_names = [] {
    const std::string names = Orca::GetEnv("ORCA_UX_TEST_NAMES");
    if (names.empty())
      return 1;
    return std::min<int>(4, 1 + static_cast<int>(std::count(names.begin(), names.end(), ',')));
  }();
  static const int s_plug_at = EnvInt("ORCA_UX_TEST_PLUG_AT", -1);
  if (port >= s_names)
    return true;
  return s_plug_at >= 0 && frame < s_plug_at;
}

// Hitch test (2026-12-22, test only): button presses on a wall-clock schedule and forced stalls
// of the emulation thread, to count the presses that begin and end between two controller reads.
// ORCA_TEST_WALL_PRESSES="<period ms>:<held ms>[:<button mask, hex, default 0100 = A>]"
// ORCA_TEST_HITCH="<every ms>:<length ms>[:<jitter ms>]"
// Both only in the fight scene, on live frames and live reads, and off in release builds.
const bool s_hitch_test_env =
    !Orca::GetEnv("ORCA_TEST_WALL_PRESSES").empty() || !Orca::GetEnv("ORCA_TEST_HITCH").empty();

struct HitchTestConfig
{
  bool presses = false;
  bool hitches = false;
  int period_ms = 0, held_ms = 0;
  u16 button = 0x0100;
  int every_ms = 0, length_ms = 0, jitter_ms = 0;
};

const HitchTestConfig& HitchTest()
{
  static const HitchTestConfig s_config = [] {
    HitchTestConfig out;
    if (Orca::UX::ReleaseBuild())
    {
      ERROR_LOG_FMT(ROLLBACK,
                    "Hitch test: ORCA_TEST_WALL_PRESSES and ORCA_TEST_HITCH are off in a release "
                    "build");
      return out;
    }
    if (const std::string spec = Orca::GetEnv("ORCA_TEST_WALL_PRESSES"); !spec.empty())
    {
      int period = 0, held = 0;
      unsigned mask = 0x0100;
      const int got = std::sscanf(spec.c_str(), "%d:%d:%x", &period, &held, &mask);
      mask &= 0x1F7F;
      if (got >= 2 && held >= 1 && period > held && period <= 60000 && mask != 0)
      {
        out.presses = true;
        out.period_ms = period;
        out.held_ms = held;
        out.button = static_cast<u16>(mask);
      }
      else
      {
        ERROR_LOG_FMT(ROLLBACK,
                      "ORCA_TEST_WALL_PRESSES={}: not <period ms>:<held ms>[:<button hex>] with "
                      "0 < held < period",
                      spec);
      }
    }
    if (const std::string spec = Orca::GetEnv("ORCA_TEST_HITCH"); !spec.empty())
    {
      int every = 0, length = 0, jitter = 0;
      const int got = std::sscanf(spec.c_str(), "%d:%d:%d", &every, &length, &jitter);
      if (got >= 2 && every >= 1 && length >= 1 && length <= 10000 && jitter >= 0)
      {
        out.hitches = true;
        out.every_ms = every;
        out.length_ms = length;
        out.jitter_ms = std::min(jitter, every - 1);
      }
      else
      {
        ERROR_LOG_FMT(ROLLBACK,
                      "ORCA_TEST_HITCH={}: not <every ms>:<length ms>[:<jitter ms>]", spec);
      }
    }
    if (out.presses || out.hitches)
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Hitch test on: wall-clock presses {} (button {:04x} every {} ms, held {} ms, "
                     "this player's own port), forced hitches {} (every {} ms, {} ms long, jitter "
                     "{} ms); fight scene only, live frames only",
                     out.presses ? "on" : "off", out.button, out.period_ms, out.held_ms,
                     out.hitches ? "on" : "off", out.every_ms, out.length_ms, out.jitter_ms);
    }
    return out;
  }();
  return s_config;
}

constexpr std::array<int, 6> HITCH_GAP_EDGES_MS = {12, 20, 34, 50, 100, 250};
constexpr u32 HITCH_LOG_LIMIT = 80;

struct HitchTestState
{
  bool running = false;
  bool have_read = false;
  std::chrono::steady_clock::time_point t0;
  s64 last_read_ns = 0;
  int port = -1;
  u64 reads = 0;
  u64 seen = 0;
  u64 lost = 0;
  u64 seen_once = 0;
  s64 seen_press = -1;
  u32 seen_press_reads = 0;
  double longest_gap_ms = 0.0;
  std::array<u64, HITCH_GAP_EDGES_MS.size() + 1> gaps{};
  bool hitch_armed = false;
  std::chrono::steady_clock::time_point next_hitch;
  u64 hitches = 0;
  double hitch_slept_ms = 0.0;
  // Online, from Rollback's read-gap accounting (Rollback.h, GapCause): the presses apart for the
  // fight in play ([0]: after GO, before GAME) and not in play ([1]: load, countdown, end), and
  // the lost presses by what the gap they fell into went mostly on (the last slot: not known).
  std::array<u64, 2> seen_by_play{};
  std::array<u64, 2> lost_by_play{};
  std::array<u64, Rollback::GAP_CAUSES + 1> lost_by_cause{};
  std::array<u64, Rollback::GAP_CAUSES + 1> lost_in_play_by_cause{};
};
std::mutex s_hitch_test_mutex;
HitchTestState s_hitch_test;
// Over the whole run, not one fight: the log limits and the jitter sequence.
u32 s_hitch_lost_logged = 0;
u32 s_hitch_logged = 0;
u32 s_hitch_serial = 0;
// Set with the summary at the run's end: nothing is pressed, stalled or counted after it.
std::atomic<bool> s_hitch_test_done{false};

int HitchTestLocalPort(int frame)
{
  if (Orca::Online::Enabled())
    return OnlineMatch::LocalSeat();
  const int local = ReseatLocalPort(frame);
  return local >= 0 ? local : 0;
}

// The caller holds s_hitch_test_mutex.
void LogHitchTestSummary(const char* when, int frame)
{
  HitchTestState& st = s_hitch_test;
  if (!st.running)
    return;
  const HitchTestConfig& config = HitchTest();
  if (st.seen_press >= 0 && st.seen_press_reads == 1)
    ++st.seen_once;
  const u64 sent = st.seen + st.lost;
  NOTICE_LOG_FMT(ROLLBACK,
                 "Hitch test: presses sent {}, seen {}, LOST {} ({:.2f}%), seen for 1 read only "
                 "{}, held {} ms, period {} ms, button {:04x}, port {}, reads {}, longest read "
                 "gap {:.1f} ms, read gaps <12 ms: {}, 12-20: {}, 20-34: {}, 34-50: {}, 50-100: "
                 "{}, 100-250: {}, >250: {}, hitches forced {} of {} ms (slept {:.1f} ms in "
                 "all), {} at frame {}",
                 sent, st.seen, st.lost, sent ? 100.0 * static_cast<double>(st.lost) / static_cast<double>(sent) : 0.0,
                 st.seen_once, config.presses ? config.held_ms : 0,
                 config.presses ? config.period_ms : 0, config.presses ? config.button : u16{0},
                 st.port + 1, st.reads, st.longest_gap_ms, st.gaps[0], st.gaps[1], st.gaps[2],
                 st.gaps[3], st.gaps[4], st.gaps[5], st.gaps[6], st.hitches,
                 config.hitches ? config.length_ms : 0, st.hitch_slept_ms, when, frame);
  if (config.presses)
  {
    const auto side = [&st](std::size_t which) {
      const u64 side_sent = st.seen_by_play[which] + st.lost_by_play[which];
      return fmt::format("sent {}, seen {}, LOST {} ({:.2f}%)", side_sent, st.seen_by_play[which],
                         st.lost_by_play[which],
                         side_sent ? 100.0 * static_cast<double>(st.lost_by_play[which]) /
                                         static_cast<double>(side_sent) :
                                     0.0);
    };
    std::string causes;
    for (std::size_t cause = 0; cause <= Rollback::GAP_CAUSES; ++cause)
    {
      if (st.lost_by_cause[cause] == 0)
        continue;
      causes += fmt::format("{}{}: {} ({} of them in play)", causes.empty() ? "" : "; ",
                            cause < Rollback::GAP_CAUSES ?
                                Rollback::GapCauseName(static_cast<Rollback::GapCause>(cause)) :
                                "not known (not online, or no earlier read)",
                            st.lost_by_cause[cause], st.lost_in_play_by_cause[cause]);
    }
    NOTICE_LOG_FMT(ROLLBACK,
                   "Hitch test: presses with the fight IN PLAY (after GO, before GAME): {}; with "
                   "the fight not in play (load, countdown, end; all of them when not online): "
                   "{}; LOST presses by what the read gap they fell into went mostly on: {}; {} "
                   "at frame {}",
                   side(0), side(1), causes.empty() ? "none lost" : causes, when, frame);
  }
  st = HitchTestState{};
}

// One controller read of `port`: the button to add, and the count of presses no read saw.
u16 HitchTestRead(int port, int frame)
{
  const HitchTestConfig& config = HitchTest();
  if ((!config.presses && !config.hitches) || s_scene != "scMelee" || Rollback::IsResimulating() ||
      s_hitch_test_done.load(std::memory_order_relaxed) || port != HitchTestLocalPort(frame))
  {
    return 0;
  }
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(s_hitch_test_mutex);
  HitchTestState& st = s_hitch_test;
  st.running = true;
  const bool first = !st.have_read;
  if (first)
  {
    st.have_read = true;
    st.t0 = now;
    st.port = port;
  }
  const s64 at_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - st.t0).count();
  const s64 before_ns = st.last_read_ns;
  const double gap_ms = static_cast<double>(at_ns - before_ns) / 1e6;
  ++st.reads;
  if (!first)
  {
    st.longest_gap_ms = std::max(st.longest_gap_ms, gap_ms);
    std::size_t slot = 0;
    while (slot < HITCH_GAP_EDGES_MS.size() && gap_ms >= HITCH_GAP_EDGES_MS[slot])
      ++slot;
    ++st.gaps[slot];
  }
  st.last_read_ns = at_ns;
  if (!config.presses)
    return 0;
  // Press k is held over [k * period, k * period + held) after the fight's first read.
  const s64 period_ns = s64{config.period_ms} * 1000000;
  const s64 held_ns = s64{config.held_ms} * 1000000;
  const s64 press_now = at_ns / period_ns;
  const bool held = at_ns % period_ns < held_ns;
  const s64 press_before = first ? -1 : before_ns / period_ns;
  // What the gap this read ends went on, by Rollback's count (asked for only at a lost press).
  // This runs before Rollback's own note of the same read (NoteControllerButtons), so its sums
  // still hold this gap.
  std::optional<Rollback::ReadGapInfo> cause;
  // Presses that began after the read before this one and ended by this one: no read saw them.
  for (s64 press = press_before + 1; press <= press_now; ++press)
  {
    if (press == press_now && held)
      break;
    ++st.lost;
    if (!cause)
      cause = Rollback::ReadGapAt(now);
    const bool in_play = cause->known ? cause->in_play : Rollback::ReadGapInPlay();
    const std::size_t slot =
        cause->known ? static_cast<std::size_t>(cause->dominant) : Rollback::GAP_CAUSES;
    ++st.lost_by_play[in_play ? 0 : 1];
    ++st.lost_by_cause[slot];
    if (in_play)
      ++st.lost_in_play_by_cause[slot];
    if (s_hitch_lost_logged < HITCH_LOG_LIMIT)
    {
      ++s_hitch_lost_logged;
      NOTICE_LOG_FMT(ROLLBACK,
                     "Hitch test: press {} LOST: held {} ms from {} ms into the fight, between two "
                     "reads {:.1f} ms apart, frame {}; the fight was {}; the gap went mostly on: "
                     "{}; the input check's count of the gap ({:.1f} ms): {}",
                     press, config.held_ms, press * config.period_ms, gap_ms, frame,
                     in_play ? "IN PLAY" : "not in play (load, countdown or end)",
                     cause->known ? Rollback::GapCauseName(cause->dominant) :
                                    "not known (not online, or no earlier read)",
                     cause->gap_ms, Rollback::DescribeReadGap(*cause));
    }
  }
  if (!held)
    return 0;
  if (press_now == st.seen_press)
  {
    ++st.seen_press_reads;
  }
  else
  {
    if (st.seen_press >= 0 && st.seen_press_reads == 1)
      ++st.seen_once;
    st.seen_press = press_now;
    st.seen_press_reads = 1;
    ++st.seen;
    // The same rule as a lost press (ReadGapAt's in_play): in play at both ends of the gap this
    // read ends.
    ++st.seen_by_play[Rollback::ReadGapInPlay() ? 0 : 1];
  }
  return config.button;
}

// Once a frame on the CPU thread: the summary when the fight is left, and the forced hitches.
void HitchTestFrame(int frame, bool live)
{
  const HitchTestConfig& config = HitchTest();
  if ((!config.presses && !config.hitches) || !live ||
      s_hitch_test_done.load(std::memory_order_relaxed))
  {
    return;
  }
  int sleep_ms = 0;
  u32 number = 0;
  {
    std::lock_guard lock(s_hitch_test_mutex);
    HitchTestState& st = s_hitch_test;
    if (s_scene != "scMelee")
    {
      LogHitchTestSummary("the fight left", frame);
      return;
    }
    if (!config.hitches)
      return;
    st.running = true;
    const auto now = std::chrono::steady_clock::now();
    const auto next_after = [&config](std::chrono::steady_clock::time_point from) {
      // A fixed sequence: the same offsets in every run.
      int offset = 0;
      if (config.jitter_ms > 0)
      {
        const u32 serial = s_hitch_serial;
        offset = static_cast<int>(XXH3_64bits(&serial, sizeof(serial)) %
                                  static_cast<u64>(2 * config.jitter_ms + 1)) -
                 config.jitter_ms;
      }
      return from + std::chrono::milliseconds(config.every_ms + offset);
    };
    if (!st.hitch_armed)
    {
      st.hitch_armed = true;
      st.next_hitch = next_after(now);
      return;
    }
    if (now < st.next_hitch)
      return;
    sleep_ms = config.length_ms;
    number = ++s_hitch_serial;
  }
  const auto before = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
  const auto after = std::chrono::steady_clock::now();
  const double slept_ms = std::chrono::duration<double, std::milli>(after - before).count();
  Rollback::GapAddMs(Rollback::GapCause::TestHitch, slept_ms);
  std::lock_guard lock(s_hitch_test_mutex);
  HitchTestState& st = s_hitch_test;
  ++st.hitches;
  st.hitch_slept_ms += slept_ms;
  int offset = 0;
  if (config.jitter_ms > 0)
  {
    const u32 serial = s_hitch_serial;
    offset = static_cast<int>(XXH3_64bits(&serial, sizeof(serial)) %
                              static_cast<u64>(2 * config.jitter_ms + 1)) -
             config.jitter_ms;
  }
  st.next_hitch = after + std::chrono::milliseconds(config.every_ms + offset);
  if (s_hitch_logged < HITCH_LOG_LIMIT)
  {
    ++s_hitch_logged;
    NOTICE_LOG_FMT(ROLLBACK, "Hitch test: hitch {} forced at frame {}: asked {} ms, slept {:.1f} ms",
                   number, frame, sleep_ms, slept_ms);
  }
}

void HitchTestAtExit(int frame)
{
  if (!s_hitch_test_env)
    return;
  std::lock_guard lock(s_hitch_test_mutex);
  LogHitchTestSummary("the run ending", frame);
  s_hitch_test_done.store(true, std::memory_order_relaxed);
}
}

bool SetInputScriptForTest(const std::string& path)
{
  if (Orca::GetEnv("ORCA_TEST_COMMANDS") != "1" || !Orca::UX::TestKnobsAllowed())
    return false;
  if (path.empty())
  {
    s_stdin_active.store(false);
    std::lock_guard lock(s_stdin_rules_mutex);
    s_stdin_rules.reset();
    return true;
  }
  bool loaded = false;
  auto rules = LoadInputScript(path, &loaded);
  if (!loaded)
    return false;
  {
    std::lock_guard lock(s_stdin_rules_mutex);
    s_stdin_rules = std::make_shared<const std::vector<InputRule>>(std::move(rules));
  }
  s_stdin_active.store(true);
  return true;
}

std::optional<GCPadStatus> InputOverride(int port)
{
  if (port < 0 || port >= Orca::Net::MAX_SEATS)
    return std::nullopt;
  if (TestPortUnplugged(port, s_frame))
    return Orca::Net::DecodePad(Orca::Net::UNPLUGGED_PAD);
  std::shared_ptr<const std::vector<InputRule>> stdin_rules;
  if (s_stdin_active.load(std::memory_order_relaxed))
  {
    std::lock_guard lock(s_stdin_rules_mutex);
    stdin_rules = s_stdin_rules;
  }
  const auto& rules = stdin_rules ? *stdin_rules : Input();
  if (rules.empty())
    return std::nullopt;
  const int frame = s_frame;
  int rules_port = port;
  if (const int local = ReseatLocalPort(frame); local >= 0 && port < 2)
  {
    if (port != local)
      return Orca::Net::DecodePad(Orca::Net::UNPLUGGED_PAD);
    rules_port = 0;
  }
  u16 buttons = 0;
  int stick_x = 128, stick_y = 128, c_stick_x = 128, c_stick_y = 128;
  for (const InputRule& rule : rules)
  {
    if (rule.port != rules_port)
      continue;
    int rule_frame = frame;
    if (!rule.scene.empty())
    {
      if (rule.scene != s_scene || (rule.visit && rule.visit != s_scene_visit))
        continue;
      rule_frame = frame - s_scene_start;
    }
    if (rule_frame < rule.from || rule_frame > rule.to)
      continue;
    if (rule.period > 0 && (rule_frame - rule.from) % rule.period >= 3)
      continue;
    {
      // Each rule's first use (run 135535: a joiner whose script never pressed anything).
      static std::mutex s_fired_mutex;
      static std::set<const InputRule*> s_fired;
      std::lock_guard fired_lock(s_fired_mutex);
      if (s_fired.insert(&rule).second)
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Harness input: rule first used at frame {}: port {}, scene \"{}\" visit {} "
                       "(0 = any), frames {}-{}, buttons {:04x}{}; the harness is in scene \"{}\", "
                       "visit {}, scene frame {}",
                       frame, rule.port + 1, rule.scene, rule.visit, rule.from, rule.to,
                       rule.buttons, rule.fuzz_seed ? ", random input" : "", s_scene,
                       s_scene_visit, frame - s_scene_start);
      }
    }
    if (rule.fuzz_seed)
    {
      const u64 fuzz = XXH3_64bits_withSeed(
          &frame, 0, (u64{rule.fuzz_seed} << 32) ^ (static_cast<u64>(port) << 24) ^ (frame / 8));
      static constexpr u16 BUTTONS[] = {0,      0x0100, 0x0200, 0x0400, 0x0800,
                                        0x0010, 0x0020, 0x0100, 0x0200, 0};
      buttons |= BUTTONS[(fuzz >> 8) % 10];
      const int direction = static_cast<int>((fuzz >> 16) % 9);
      static constexpr int DIR_X[] = {0, 1, 1, 0, -1, -1, -1, 0, 1};
      static constexpr int DIR_Y[] = {0, 0, 1, 1, 1, 0, -1, -1, -1};
      const int magnitude = 60 + static_cast<int>((fuzz >> 24) % 68);
      stick_x = 128 + DIR_X[direction] * magnitude;
      stick_y = 128 + DIR_Y[direction] * magnitude;
      if (((fuzz >> 32) & 7) == 0)
      {
        c_stick_x = 128 + DIR_X[(fuzz >> 36) % 9] * 127;
        c_stick_y = 128 + DIR_Y[(fuzz >> 36) % 9] * 127;
      }
      continue;
    }
    buttons |= rule.buttons;
    if (rule.stick_x >= 0)
      stick_x = rule.stick_x;
    if (rule.stick_y >= 0)
      stick_y = rule.stick_y;
    if (rule.c_stick_x >= 0)
      c_stick_x = rule.c_stick_x;
    if (rule.c_stick_y >= 0)
      c_stick_y = rule.c_stick_y;
  }
  if (s_hitch_test_env)
    buttons |= HitchTestRead(port, frame);
  GCPadStatus pad;
  pad.button = buttons;
  pad.stickX = static_cast<u8>(stick_x);
  pad.stickY = static_cast<u8>(stick_y);
  pad.substickX = static_cast<u8>(c_stick_x);
  pad.substickY = static_cast<u8>(c_stick_y);
  pad.triggerLeft = (buttons & 0x0040) ? 255 : 0;
  pad.triggerRight = (buttons & 0x0020) ? 255 : 0;
  pad.analogA = 0;
  pad.analogB = 0;
  pad.isConnected = true;
  if (s_test_jitter && s_scene == "scMelee")
  {
    const u64 noise = XXH3_64bits_withSeed(&frame, sizeof(frame),
                                           (u64(s_test_jitter) << 32) ^ (u64(port) << 24));
    const auto jitter_axis = [](u8 value, u64 noise_bits) {
      const int offset = value - 128;
      if (offset >= -22 && offset <= 22)
        return static_cast<u8>(128 - 22 + static_cast<int>(noise_bits % 45));
      if (offset >= 80)
        return static_cast<u8>(128 + 80 + static_cast<int>(noise_bits % 48));
      if (offset <= -80)
        return static_cast<u8>(128 - 128 + static_cast<int>(noise_bits % 49));
      return value;
    };
    pad.stickX = jitter_axis(pad.stickX, noise);
    pad.stickY = jitter_axis(pad.stickY, noise >> 8);
    const int c_stick_offset_x = pad.substickX - 128, c_stick_offset_y = pad.substickY - 128;
    if (c_stick_offset_x * c_stick_offset_x + c_stick_offset_y * c_stick_offset_y < 20)
    {
      static constexpr int REST_X[] = {0, 1, -1, 2, -2, 3, -3, 0, 4, -4, 2, -2};
      static constexpr int REST_Y[] = {0, 2, -1, 3, -3, 0, 1, -4, 0, 1, -2, 2};
      const int rest_index = static_cast<int>((noise >> 16) % 12);
      pad.substickX = static_cast<u8>(128 + REST_X[rest_index]);
      pad.substickY = static_cast<u8>(128 + REST_Y[rest_index]);
    }
    if (!(pad.button & 0x0040))
      pad.triggerLeft = static_cast<u8>((noise >> 24) % 201);
    if (!(pad.button & 0x0020))
      pad.triggerRight = static_cast<u8>((noise >> 32) % 201);
    pad.analogA = static_cast<u8>(noise >> 40);
    pad.analogB = static_cast<u8>(noise >> 48);
  }
  Orca::Net::Pad wire = Orca::Net::EncodePad(pad);
  if (s_test_snap && s_scene == "scMelee")
    wire = Orca::Net::SnapFightPad(wire);
  GCPadStatus out = Orca::Net::DecodePad(wire);
  if (port == 0 && !Orca::Online::Enabled())
    out.button = ComboButtons(frame, out.button);
  return out;
}

void OnFrameBoundary(const Core::CPUThreadGuard& guard)
{
  if (!Active())
    return;
  auto& system = guard.GetSystem();
  if (!Orca::Online::Enabled() && !RingPort::Active() && !Diag::KeepThrottle())
    Core::SetIsThrottlerTempDisabled(true);
  if (s_diag && s_synctest_k > 0 && s_frame >= s_synctest_from - 1)
    CoreTiming::g_rollback_event_trace = &s_frame_events;

  static const SceneReader s_scene_reader = SceneReaderForRunningGame();
  if (s_scene_reader && (s_scenes || s_synctest_k > 0 || !Input().empty()))
  {
    std::string scene = s_scene_reader(guard);
    if (scene != s_scene)
    {
      s_scene = std::move(scene);
      s_scene_start = s_frame;
      s_scene_entries[s_frame] = s_scene;
      s_scene_visit = static_cast<int>(
          std::count_if(s_scene_entries.begin(), s_scene_entries.end(),
                        [](const auto& entry) { return entry.second == s_scene; }));
      if (!Input().empty())
      {
        NOTICE_LOG_FMT(ROLLBACK,
                       "Harness input: scene \"{}\" entered at frame {}, visit {}{} ({} scene "
                       "entries kept)",
                       s_scene, s_frame, s_scene_visit,
                       s_frame > s_max_frame ? "" : " (re-run)", s_scene_entries.size());
      }
    }
    s_scene_history[s_frame] = {s_scene, s_scene_start, s_scene_visit};
    if (s_scene_history.size() > 128)
      s_scene_history.erase(s_scene_history.begin());
    if (s_scenes && s_frame > s_max_frame && s_rewind_to < 0 && s_scene != s_logged_scene)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Scene frame {}: {} -> {}", s_scene_start, s_logged_scene, s_scene);
      s_logged_scene = s_scene;
    }
  }

  const int frame_here = s_frame;
  const bool first_pass_here = frame_here > s_max_frame;
  if (first_pass_here)
    s_shown_frame.store(frame_here, std::memory_order_relaxed);
  if (s_hitch_test_env)
    HitchTestFrame(frame_here, first_pass_here && !Rollback::IsResimulating());
  if (SnapshotModesAllowed())
  {
    static const std::vector<Orca::Events::PortInfo> s_test_ports = [] {
      const auto split = [](const std::string& list) {
        std::vector<std::string> items;
        for (size_t start = 0; !list.empty() && start <= list.size() && items.size() < 4;)
        {
          const size_t comma = std::min(list.find(',', start), list.size());
          items.push_back(list.substr(start, comma - start));
          start = comma + 1;
        }
        return items;
      };
      const std::vector<std::string> names = split(Orca::GetEnv("ORCA_UX_TEST_NAMES"));
      const std::vector<std::string> controls = split(Orca::GetEnv("ORCA_UX_TEST_CONTROLS"));
      std::vector<Orca::Events::PortInfo> ports;
      for (int port = 0; port < static_cast<int>(names.size()); ++port)
      {
        std::vector<u8> profile;
        if (static_cast<size_t>(port) < controls.size() && controls[port] != "-")
        {
          const std::string& hex = controls[port];
          if (hex.size() % 2 == 0 && std::all_of(hex.begin(), hex.end(), [](char c) {
                return std::isxdigit(static_cast<unsigned char>(c)) != 0;
              }))
          {
            for (size_t i = 0; i < hex.size(); i += 2)
              profile.push_back(
                  static_cast<u8>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
          }
          else
          {
            ERROR_LOG_FMT(ROLLBACK, "ORCA_UX_TEST_CONTROLS: port {}'s profile isn't hex: none",
                          port + 1);
          }
        }
        ports.push_back({port, names[port], port > 0, std::move(profile)});
      }
      if (ports.empty())
        ports.push_back({0, "", false, {}});
      return ports;
    }();
    static const int s_plug_at = EnvInt("ORCA_UX_TEST_PLUG_AT", -1);
    const bool early = s_plug_at >= 0 && frame_here + 1 < s_plug_at && s_test_ports.size() > 1;
    std::vector<Orca::Events::PortInfo> base_ports =
        early ? std::vector<Orca::Events::PortInfo>(s_test_ports.begin(), s_test_ports.begin() + 1) :
                s_test_ports;
    if (const int local = ReseatLocalPort(frame_here + 1); local >= 0)
    {
      Orca::Events::PortInfo own = s_test_ports.front();
      own.port = local;
      own.remote = false;
      base_ports = {own};
    }
    std::erase_if(base_ports, [&](const Orca::Events::PortInfo& p) {
      return TestUnplugged(p.port, frame_here + 1);
    });
    struct TestPick
    {
      int from = -1;
      std::vector<u8> queue;
    };
    static const TestPick s_test_pick = [] {
      TestPick out;
      const std::string spec = Orca::TestQueuePickSpec();
      if (spec.empty())
        return out;
      std::vector<std::string> f;
      for (size_t start = 0;;)
      {
        const size_t colon = spec.find(':', start);
        f.push_back(spec.substr(start, colon == std::string::npos ? colon : colon - start));
        if (colon == std::string::npos)
          break;
        start = colon + 1;
      }
      if (f.size() < 5 || f.size() > 6)
      {
        ERROR_LOG_FMT(ROLLBACK, "ORCA_TEST_QUEUE_PICK={}: not <frame>:<char>:<costume>:<x>:<y>"
                      "[:<rating>]",
                      spec);
        return out;
      }
      Orca::UX::QueueApp::Identity id;
      id.character = std::atoi(f[1].c_str());
      id.costume = std::atoi(f[2].c_str());
      id.x = std::strtof(f[3].c_str(), nullptr);
      id.y = std::strtof(f[4].c_str(), nullptr);
      id.rating = f.size() == 6 ? std::atoi(f[5].c_str()) : -1;
      out.from = std::atoi(f[0].c_str());
      out.queue = Orca::UX::QueueApp::EncodeIdentity(id);
      NOTICE_LOG_FMT(ROLLBACK, "ORCA_TEST_QUEUE_PICK: port 2 from frame {}: character {} costume "
                     "{} at ({}, {})",
                     out.from, id.character, id.costume, id.x, id.y);
      return out;
    }();
    if (s_test_pick.from >= 0)
    {
      std::vector<Orca::Events::PortInfo> ports;
      for (const Orca::Events::PortInfo& p : base_ports)
      {
        if (p.port != 1)
          ports.push_back(p);
        else if (frame_here + 1 >= s_test_pick.from)
          ports.emplace_back(p).queue = s_test_pick.queue;
      }
      if (std::none_of(ports.begin(), ports.end(), [](const auto& p) { return p.port == 1; }) &&
          frame_here + 1 >= s_test_pick.from)
      {
        ports.push_back({1, "bo", true, {}, s_test_pick.queue});
      }
      Orca::Events::NotifyFrame(guard, frame_here + 1, !first_pass_here, ports, first_pass_here);
    }
    else
    {
      Orca::Events::NotifyFrame(guard, frame_here + 1, !first_pass_here, base_ports,
                                first_pass_here);
    }
    if (first_pass_here && !Orca::TestQueueSpec().empty())
      Orca::UX::QueueApp::ConfirmTimeout(frame_here + 1, 0);
    static const bool s_results = Orca::GetEnv("ORCA_RESULTS") == "1";
    if (s_results && first_pass_here)
    {
      for (const Orca::Engine::GameResult& r :
           Orca::UX::Game().Results().Confirm(frame_here + 1, -1))
      {
        NOTICE_LOG_FMT(ROLLBACK, "Results: frame {}: {}{}{}", r.frame,
                       r.kind == Orca::Engine::GameResult::Kind::Win ?
                           fmt::format("port {} won", r.winner_port + 1) :
                       r.kind == Orca::Engine::GameResult::Kind::Draw ? std::string("a draw") :
                                                                        "void " + r.why,
                       r.kind == Orca::Engine::GameResult::Kind::Void ? "" : " ",
                       r.kind == Orca::Engine::GameResult::Kind::Void ? "" : r.DetailJson());
      }
    }
  }
  if (first_pass_here)
    Diag::OnFirstPassBoundary(system, frame_here);
  if (s_heaphash && first_pass_here)
    LogHeapHashes(system, frame_here);
  if (first_pass_here)
    LogMatchFighters(guard, frame_here);
  if (first_pass_here && Orca::Brawl::HitboxLog::Enabled())
    Orca::Brawl::HitboxLog::Frame(Orca::UX::GuardMemory(guard), frame_here);
  if (s_hashlog && first_pass_here && s_synctest_k <= 0)
  {
    const auto regions = HashRegions(system);
    static int local_seats = 1;
    const int count = OnlineMatch::LocalSeatCount();
    if (count != local_seats)
    {
      std::fprintf(s_hashlog, "# localSeats %d\n", count);
      local_seats = count;
    }
    std::fprintf(s_hashlog, "%d %s %016llx\n", frame_here, s_scene.c_str(),
                 static_cast<unsigned long long>(
                     XXH3_64bits(regions.data(), regions.size() * sizeof(u64))));
    if (frame_here % 60 == 0)
      std::fflush(s_hashlog);
  }
  if (first_pass_here &&
      ((s_shot_every > 0 && frame_here >= s_shot_from && frame_here % s_shot_every == 0) ||
       std::find(s_shot_at.begin(), s_shot_at.end(), frame_here) != s_shot_at.end()))
  {
    Core::SaveScreenShot(fmt::format("f{:06d}", frame_here));
  }
  u64 recorded_checksum = 0;
  bool record_here = s_padrec && first_pass_here && s_rewind_to < 0;
  if (record_here)
  {
    auto& memory = system.GetMemory();
    recorded_checksum = RamChecksum({memory.GetRAM(), memory.GetRamSize()},
                                    {memory.GetEXRAM(), memory.GetExRamSize()});
  }

  if (first_pass_here && s_dump_frames_from >= 0 && frame_here == s_dump_frames_from)
    Config::SetCurrent(Config::MAIN_MOVIE_DUMP_FRAMES, true);
  if (first_pass_here && s_dump_frames_to >= 0 && frame_here == s_dump_frames_to)
    Config::SetCurrent(Config::MAIN_MOVIE_DUMP_FRAMES, false);
  if (first_pass_here && frame_here == s_dump_ram_at)
  {
    auto& memory = system.GetMemory();
    const std::string base = File::GetUserPath(D_USER_IDX) + fmt::format("ram-{}", frame_here);
    File::IOFile(base + "-mem1.bin", "wb").WriteBytes(memory.GetRAM(), memory.GetRamSize());
    File::IOFile(base + "-mem2.bin", "wb").WriteBytes(memory.GetEXRAM(), memory.GetExRamSize());
    NOTICE_LOG_FMT(ROLLBACK, "RAM at frame {} written to {}-mem*.bin", frame_here, base);
  }
  const auto listed = [frame_here](const std::vector<u32>& frames) {
    return std::find(frames.begin(), frames.end(), static_cast<u32>(frame_here)) != frames.end();
  };
  if (first_pass_here && listed(s_jit_census_at))
    Diag::JitCodeCensus(guard, fmt::format("frame {}", frame_here).c_str());
  for (const auto& [at, address] : s_jit_invalidate)
  {
    if (first_pass_here && frame_here == at)
    {
      system.GetJitInterface().InvalidateICache(address, 4, true);
      NOTICE_LOG_FMT(ROLLBACK, "JIT blocks at {:08x} dropped at the end of frame {}", address, at);
    }
  }
  if (first_pass_here &&
      (listed(s_clear_jit_at) || (s_clear_jit_every > 0 && frame_here >= s_clear_jit_from &&
                                  frame_here % s_clear_jit_every == 0)))
  {
    if (Diag::g_jit_code_log)
      Diag::JitCodeNote("ORCA_CLEARJIT");
    system.GetJitInterface().ClearSafe();
    NOTICE_LOG_FMT(ROLLBACK, "JIT cleared at the end of frame {}", frame_here);
  }
  if (first_pass_here && !s_watch.empty())
  {
    static std::vector<u32> s_watched(s_watch.size(), 0);
    static bool s_watch_started = false;
    for (std::size_t i = 0; i < s_watch.size(); ++i)
    {
      const u32 value = PowerPC::MMU::HostRead<u32>(guard, s_watch[i]);
      if (!s_watch_started || value != s_watched[i])
      {
        NOTICE_LOG_FMT(ROLLBACK, "Watch frame {} ({}): {:08x} = {:08x}", frame_here, s_scene,
                       s_watch[i], value);
      }
      s_watched[i] = value;
    }
    s_watch_started = true;
  }
  if (Diag::g_jit_code_log && first_pass_here && frame_here % 600 == 0)
  {
    std::string stats;
    for (const auto& [name, free] : system.GetJitInterface().GetMemoryStats())
      stats += fmt::format(" {} {:.1f} MB free ({:.2f} fragmented)", name, free.first / 1048576.0,
                           free.second);
    Diag::JitCodeNote("JIT" + stats);
  }
  if (first_pass_here && std::find(s_nand_hashes_at.begin(), s_nand_hashes_at.end(), frame_here) !=
                             s_nand_hashes_at.end())
  {
    IOS::HLE::EmulationKernel* ios = system.GetIOS();
    const auto* nand = ios ? static_cast<IOS::HLE::FS::HostFileSystem*>(ios->GetFS().get()) : nullptr;
    std::vector<Orca::Net::NandEntry> entries;
    if (nand && Orca::Net::ReadNandTree(nand->HostRoot(), &entries))
    {
      u64 total = 0;
      for (const Orca::Net::NandEntry& entry : entries)
      {
        if (entry.directory)
          continue;
        total += entry.data.size();
        NOTICE_LOG_FMT(ROLLBACK, "NAND at frame {}: {} {} {:016x}", frame_here, entry.path,
                       entry.data.size(), Orca::Net::NandHash(entry.data));
      }
      NOTICE_LOG_FMT(ROLLBACK, "NAND at frame {}: {} bytes in files", frame_here, total);
    }
  }
  if (s_save_only_from >= 0 && frame_here >= s_save_only_from && !s_loopback &&
      !RingPort::Active() && SnapshotModesAllowed())
  {
    Ring().Save(system, frame_here);
  }
  if (!SnapshotModesAllowed())
  {
  }
  else if (s_loopback)
  {
    LoopbackBoundary(system, frame_here, first_pass_here);
  }
  else if (s_synctest_k > 0 && frame_here >= s_synctest_from)
  {
    SyncTest(system);
  }
  else if (s_keyframe_test >= 0)
  {
    KeyframeTest(system, frame_here, first_pass_here);
  }
  else if (s_bench_k > 0)
  {
    Bench(system, first_pass_here);
  }

  const bool rewound = s_rewind_to >= 0;
  if (rewound)
  {
    s_frame = s_rewind_to;
    RestoreScene(s_rewind_to);
    s_rewind_to = -1;
  }
  ++s_frame;
  if (Diag::g_jit_code_log)
    Diag::JitCodeSetFrame(s_frame);
  s_max_frame = std::max(s_max_frame, frame_here);
  if (std::exchange(s_restart, false) && rewound)
  {
    s_max_frame = s_frame - 1;
    s_scene_history.clear();
  }
  if (!s_loopback && !RingPort::Active())
  {
    SetResimulating(s_frame <= s_max_frame && !s_render_reruns);
    SetFinalResimFrame(s_frame == s_max_frame && !s_render_reruns);
  }

  record_here = record_here && s_frame == frame_here + 1;
  if (record_here)
  {
    Orca::Net::Pads pads{};
    for (int port = 0; port < Orca::Net::MAX_SEATS; ++port)
    {
      if (const auto pad = Rollback::RawInputOverride(port))
        pads[port] = Orca::Net::EncodePad(*pad);
    }
    std::fputs(Loopback::FormatRecordedFrame(frame_here, pads, recorded_checksum).c_str(),
               s_padrec);
    if (frame_here % 60 == 0)
      std::fflush(s_padrec);
  }

  if (s_online_stop_at >= 0 && first_pass_here && frame_here >= s_online_stop_at &&
      !s_stop_queued)
  {
    s_stop_queued = true;
    HitchTestAtExit(frame_here);
    Core::QueueHostJob([](Core::System& host_system) { Core::Stop(host_system); });
  }

  if (s_exit_after > 0 && first_pass_here && frame_here >= s_exit_after && !s_stop_queued &&
      s_online_stop_at < 0)
  {
    s_stop_queued = true;
    HitchTestAtExit(frame_here);
    Diag::LogSummary();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Harness done at frame {}: {} re-run frames checked, {} RAM mismatches ({}), {} "
                   "device-state-only mismatches, {} loads",
                   frame_here, s_checked, s_ram_mismatches,
                   s_synctest_k > 0 ? (s_ram_mismatches == 0 ? "PASS" : "FAIL") : "no sync test",
                   s_mismatches - s_ram_mismatches, s_loads);
    if (s_sections && s_synctest_k > 0)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Synctest device-state sections differing (re-run frames): {}",
                     DescribeSectionDiffs());
    }
    LogRegionDiffs(system);
    Diag::LogResimHide();
    if (Orca::SessionActive())
    {
      NOTICE_LOG_FMT(ROLLBACK, "Session save hash at exit: {:016x}",
                     Orca::HashSessionSave(SConfig::GetInstance().GetTitleID()));
    }
    if (s_loopback && SnapshotModesAllowed())
    {
      EndLoopback();
      LogLoopbackResult(frame_here);
    }
    if (s_padrec)
      std::fflush(s_padrec);
    if (OnlineMatch::Active())
    {
      OnlineMatch::LogStats(fmt::format("at exit frame {}", frame_here).c_str());
      s_stop_queued = false;
      s_online_stop_at = frame_here + 180;
      return;
    }
    Core::QueueHostJob([](Core::System& host_system) { Core::Stop(host_system); });
  }
}
}
