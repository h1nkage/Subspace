// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/JitWarm.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

#include <fmt/ranges.h>
#include <xxh3.h>

#include "Common/CommonPaths.h"
#include "Common/FPURoundMode.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/UX.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Diag.h"
#include "Core/System.h"

namespace Orca::JitWarm
{
namespace
{
constexpr u32 FILE_MAGIC = 0x4D574A4F;
constexpr u32 FILE_VERSION = 1;
constexpr u32 MEM2_PHYSICAL = 0x10000000;
constexpr std::size_t MAX_RANGES = 32;
constexpr u32 MAX_RANGE_BYTES = 0x10000;
constexpr u32 MEM1_END = 0x01800000;
constexpr u32 MEM2_END = MEM2_PHYSICAL + 0x04000000;
constexpr u32 MAX_BLOCK_BYTES = 32000 * 4;
constexpr std::size_t MIN_BLOCK_BYTES = 4 + 4 + 4 + 8 + 2 + 1 + 1 + 8;

bool InRam(u32 start, u32 end)
{
  return start < end && (end <= MEM1_END || (start >= MEM2_PHYSICAL && end <= MEM2_END));
}

constexpr u32 SCENE_MANAGER = 0x805A0060;
constexpr std::string_view MATCH_SCENE = "scMelee";

constexpr int WARM_FRAMES = 600;
constexpr int SWEEP_EVERY = 30;
constexpr int BUDGET_US = 8000;
constexpr int LATE_BUDGET_US = 1000;
constexpr int LEAD = 3;
constexpr int MAX_SWEEP_US = 100'000;
constexpr std::size_t FIRST_MATCH_BLOCKS = 32'000;
constexpr std::size_t LATER_MATCH_BLOCKS = 8'000;
constexpr auto BURST_LIMIT = std::chrono::seconds(3);
constexpr std::string_view CHARACTER_SELECT_SCENE = "scSelctCharacter";
constexpr std::string_view STAGE_SELECT_SCENE = "scSelStage";
constexpr double SPARE_FRAME_MS = 1000.0 / 60.0;
constexpr double SPARE_MARGIN_MS = 4.0;
constexpr double SPARE_MAX_MS = 8.0;
constexpr int SPARE_IDLE_FRAMES = 30;
// After the stage is picked (humboldt123 decomp: scSelStage::m_task at 0x3AC, muSelectStageTask's
// step at 0x224, 2 once a stage is taken, as BrawlStages reads it) the screen holds still while the
// crowd cheers, so a frame may spend all of its spare time compiling, up to the margin (the frame
// still ends on time, so the cheer does not stutter).
constexpr u32 SSS_TASK = 0x3AC;
constexpr u32 SSS_TASK_STEP = 0x224;
constexpr u32 SSS_STEP_TAKEN = 2;
constexpr double CHEER_MAX_MS = SPARE_FRAME_MS - SPARE_MARGIN_MS;
// The fight scene is black until the countdown starts: stOperatorReadyGo (scMelee +0x48) stays in
// state 1 until stOperatorBgm::isReady, then shows the countdown, calls g_Stage->setVision(1) and
// moves to state 3 ("3" plays at that frame; st_operator_ready_go.cpp). stOperator::m_state is the
// byte at +0x40. Until then every boundary compiles every listed block whose words are in RAM: the
// stage's and fighters' modules arrive during these frames.
constexpr u32 MELEE_READY_GO = 0x48;
constexpr u32 READY_GO_STATE = 0x40;
constexpr u8 READY_GO_COUNTING = 3;
constexpr u32 GAME_FRAME_COUNTER = 0x901812A4;  // g_GameFrame.frameCounter (GameplayRegion.h)
constexpr int RECORD_FRAMES = 600;
static_assert(WARM_FRAMES <= RECORD_FRAMES);
constexpr int STABLE_AFTER = 60;

template <typename T>
void Put(std::vector<u8>* out, T value)
{
  const std::size_t at = out->size();
  out->resize(at + sizeof(T));
  std::memcpy(out->data() + at, &value, sizeof(T));
}

class Reader
{
public:
  explicit Reader(std::span<const u8> bytes) : m_bytes(bytes) {}
  template <typename T>
  bool Get(T* value)
  {
    if (m_bytes.size() - m_at < sizeof(T))
      return false;
    std::memcpy(value, m_bytes.data() + m_at, sizeof(T));
    m_at += sizeof(T);
    return true;
  }
  bool AtEnd() const { return m_at == m_bytes.size(); }

private:
  std::span<const u8> m_bytes;
  std::size_t m_at = 0;
};

struct Key
{
  u32 effective, physical, flags;
  u64 hash;
  bool operator==(const Key&) const = default;
};
struct KeyHash
{
  std::size_t operator()(const Key& k) const
  {
    return static_cast<std::size_t>(
        XXH3_64bits_withSeed(&k.hash, sizeof(k.hash),
                             (u64{k.effective} << 32) ^ (u64{k.physical} << 3) ^ k.flags));
  }
};
Key KeyOf(const Block& b)
{
  return {b.effective, b.physical, b.flags, b.hash};
}

std::string FilePath()
{
  const Profile* profile = ActiveProfile();
  return File::GetUserPath(D_CACHE_IDX) + (profile ? profile->game_id : "unknown") + ".jitwarm";
}

std::string SeedPath()
{
  const Profile* profile = ActiveProfile();
  if (!profile || GetEnv("ORCA_JITWARM_SEED") == "0")
    return {};
  if (profile->mod)
    return profile->mod->JitWarmPath();
  return File::GetSysDirectory() + "Subspace/" + profile->game_id + ".jitwarm";
}

static_assert(Mod::MAX_JITWARM_BYTES == JitWarm::MAX_FILE_BYTES);

std::vector<u8> ReadWhole(const std::string& path)
{
  std::vector<u8> bytes;
  if (File::IOFile in(path, "rb"); in && in.GetSize() <= Mod::MAX_JITWARM_BYTES)
  {
    bytes.resize(in.GetSize());
    if (!in.ReadBytes(bytes.data(), bytes.size()))
      bytes.clear();
  }
  return bytes;
}

std::optional<bool> InMatch(const Core::CPUThreadGuard& guard)
{
  const auto mapped = [&guard](u32 address) {
    return PowerPC::MMU::HostIsRAMAddress(guard, address);
  };
  if (!mapped(SCENE_MANAGER))
    return std::nullopt;
  const u32 manager = PowerPC::MMU::HostRead<u32>(guard, SCENE_MANAGER);
  if (!mapped(manager + 0x4))
    return std::nullopt;
  const u32 scene = PowerPC::MMU::HostRead<u32>(guard, manager + 0x4);
  if (!mapped(scene))
    return std::nullopt;
  const u32 name = PowerPC::MMU::HostRead<u32>(guard, scene);
  for (u32 i = 0; i <= MATCH_SCENE.size(); ++i)
  {
    if (!mapped(name + i))
      return std::nullopt;
    const char c = static_cast<char>(PowerPC::MMU::HostRead<u8>(guard, name + i));
    if (i == MATCH_SCENE.size())
      return c == '\0';
    if (c != MATCH_SCENE[i])
      return false;
  }
  return false;
}

enum class Status : u8
{
  Waiting,
  Present,
  Compiled,
  GivenUp,
};

struct Fresh
{
  Block block;
  int compiled_at = 0;
};

class State
{
public:
  ~State()
  {
    if (m_io.joinable())
      m_io.join();
  }

  void OnBlockFinalized(const JitBlock& jit_block);
  void OnBoundary(const Core::CPUThreadGuard& guard);

private:
  bool Enabled();
  void StartMatch();
  void EndMatch();
  void StopWarm();
  void Warm(const Core::CPUThreadGuard& guard);
  enum class Outcome
  {
    Compiled,
    Present,
    NotLoaded,
    Discarded,
    NoRoom,
  };
  bool TakeKnown();
  void ReserveOnce(JitBase& jit);
  Outcome CompileKnown(const Core::CPUThreadGuard& guard, JitBase& jit, const Block& b);
  void WatchScene(const Core::CPUThreadGuard& guard);
  void WarmInSpareTime(const Core::CPUThreadGuard& guard);
  bool StagePicked(const Core::CPUThreadGuard& guard) const;
  bool StillBlack(const Core::CPUThreadGuard& guard) const;
  void BlackPass(const Core::CPUThreadGuard& guard);
  void LogBlackEnd(const Core::CPUThreadGuard& guard, std::string_view why);
  void CheckStable(int up_to_frame);
  void FinishRecording();
  void LogWarm();
  void LogGame(int frame);
  void LogPresence(const Core::CPUThreadGuard& guard);
  std::span<const u8> Mem1() const;
  std::span<const u8> Mem2() const;

  bool m_checked = false;
  bool m_enabled = false;
  int m_budget_us = BUDGET_US;
  int m_test_slow_us = 0;
  bool m_log_frames = false;
  bool m_log_presence = false;
  std::string m_path;
  std::string m_seed_path;
  std::optional<std::vector<u8>> m_seed_bytes;

  bool m_seen_other_scene = false;
  std::optional<Scene> m_last_scene;
  bool m_spare_scene = false;
  std::vector<u32> m_spare_order;
  std::size_t m_spare_cursor = 0;
  bool m_spare_pass_compiled = false;
  int m_spare_idle_until = 0;
  std::optional<std::chrono::steady_clock::time_point> m_spare_last_end;
  double m_spare_last_slept = 0;
  int m_spare_compiled = 0;
  double m_spare_ms = 0;
  u32 m_spare_object = 0;
  bool m_on_stage_select = false;
  bool m_cheer = false;
  int m_cheer_compiled = 0;
  double m_cheer_ms = 0;
  bool m_black = false;
  std::vector<u32> m_black_pending;
  bool m_black_started = false;
  int m_black_compiled = 0, m_black_frames = 0, m_black_passes = 0;
  double m_black_ms = 0, m_black_max_ms = 0;
  bool m_reserved = false;
  bool m_in_match = false;
  int m_match_frame = 0;
  int m_matches = 0;

  std::vector<Block> m_known;
  std::vector<Status> m_status;
  std::vector<u32> m_queue, m_waiting;
  std::size_t m_cursor = 0;
  std::vector<std::pair<int, std::size_t>> m_due;
  int m_next_sweep = 0;
  bool m_warming = false;
  bool m_compiling = false;

  bool m_recording = false;
  std::deque<Fresh> m_fresh;
  std::vector<Block> m_stable;
  int m_unstable = 0;

  std::unordered_map<u64, u32> m_index;
  int m_game_total = 0, m_game_warmed = 0, m_game_unreached = 0, m_game_present = 0,
      m_game_unlisted = 0;
  std::vector<u32> m_game_gone;
  int m_boundaries = 0;
  bool m_logged_frame = false;

  int m_compiled = 0, m_present = 0, m_discarded = 0, m_no_room = 0, m_sweeps = 0;
  int m_first_frame = -1, m_last_frame = -1;
  double m_ms = 0, m_max_frame_ms = 0;

  std::thread m_io;
  std::mutex m_mutex;
  std::optional<std::vector<Block>> m_ready;
  bool m_load_started = false;
};

State& GetState()
{
  static State s_state;
  return s_state;
}

bool State::Enabled()
{
  if (m_checked)
    return m_enabled;
  m_checked = true;
  m_enabled = SessionActive() && ScenesReadable() && GetEnv("ORCA_JITWARM") != "0";
  if (const std::string budget = GetEnv("ORCA_JITWARM_BUDGET_US"); !budget.empty())
    m_budget_us = std::clamp(std::atoi(budget.c_str()), 0, 100'000);
  if (const std::string slow = GetEnv("ORCA_TEST_JITWARM_SLOW_US"); !slow.empty())
    m_test_slow_us = std::clamp(std::atoi(slow.c_str()), 0, 10'000);
  const std::string log = GetEnv("ORCA_JITWARM_LOG");
  m_log_frames = log == "1" || log == "2";
  m_log_presence = log == "2";
  m_path = FilePath();
  m_seed_path = SeedPath();
  if (const Profile* profile = ActiveProfile();
      profile && profile->mod && profile->mod->flat && !m_seed_path.empty())
  {
    const std::string& seed = profile->mod->flat_jitwarm;
    m_seed_bytes.emplace(seed.begin(), seed.end());
  }
  if (m_enabled)
    NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: on ({}, {} us per frame)", m_path, m_budget_us);
  return m_enabled;
}

std::span<const u8> State::Mem1() const
{
  auto& memory = Core::System::GetInstance().GetMemory();
  return {memory.GetRAM(), memory.GetRAM() ? memory.GetRamSizeReal() : 0};
}

std::span<const u8> State::Mem2() const
{
  auto& memory = Core::System::GetInstance().GetMemory();
  return {memory.GetEXRAM(), memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0};
}

void State::OnBlockFinalized(const JitBlock& jit_block)
{
  if (m_log_frames && m_in_match && !m_compiling)
  {
    ++m_game_total;
    const auto it = m_index.find((u64{jit_block.effectiveAddress} << 32) | jit_block.feature_flags);
    if (it == m_index.end() || it->second >= m_status.size())
      ++m_game_unlisted;
    else if (m_status[it->second] == Status::Compiled)
    {
      ++m_game_warmed;
      if (m_game_gone.size() < 6)
        m_game_gone.push_back(jit_block.effectiveAddress);
    }
    else if (m_status[it->second] == Status::Present)
      ++m_game_present;
    else
      ++m_game_unreached;
  }
  if (!m_recording || m_compiling)
    return;
  Block b;
  b.effective = jit_block.effectiveAddress;
  b.physical = jit_block.physicalAddress;
  b.flags = jit_block.feature_flags;
  b.when = static_cast<u16>(std::clamp(m_match_frame, 0, 0xFFFF));
  for (const auto& [start, end] : jit_block.physical_addresses)
  {
    if (b.ranges.size() == MAX_RANGES)
      return;
    b.ranges.emplace_back(start, end);
  }
  auto& mmu = Core::System::GetInstance().GetMMU();
  if (mmu.InstructionBATTranslate(b.effective) != b.physical)
    return;
  const std::optional<u64> hash = HashRanges(Mem1(), Mem2(), b.ranges);
  if (!hash)
    return;
  b.hash = *hash;
  m_fresh.push_back({std::move(b), m_match_frame});
}

void State::StartMatch()
{
  if (m_io.joinable())
    m_io.join();
  {
    std::lock_guard lock(m_mutex);
    if (m_ready)
    {
      m_known = std::move(*m_ready);
      m_ready.reset();
    }
  }
  m_in_match = true;
  m_match_frame = 0;
  ++m_matches;
  m_queue.resize(m_known.size());
  std::iota(m_queue.begin(), m_queue.end(), 0u);
  std::stable_sort(m_queue.begin(), m_queue.end(),
                   [this](u32 a, u32 b) { return m_known[a].when < m_known[b].when; });
  m_due.clear();
  for (std::size_t i = 0; i < m_queue.size(); ++i)
  {
    const int when = m_known[m_queue[i]].when;
    if (m_due.empty() || m_due.back().first != when)
      m_due.emplace_back(when, i + 1);
    else
      m_due.back().second = i + 1;
  }
  m_waiting.clear();
  m_status.assign(m_known.size(), Status::Waiting);
  m_cursor = 0;
  m_next_sweep = 0;
  m_warming = !m_known.empty() && m_budget_us > 0;
  m_black = m_warming;
  m_black_pending.clear();
  m_black_started = false;
  m_black_compiled = m_black_frames = m_black_passes = 0;
  m_black_ms = m_black_max_ms = 0;
  m_compiled = m_present = m_discarded = m_no_room = m_sweeps = 0;
  m_first_frame = m_last_frame = -1;
  m_ms = m_max_frame_ms = 0;
  m_recording = true;
  m_fresh.clear();
  m_stable.clear();
  m_unstable = 0;
  m_index.clear();
  if (m_log_frames)
  {
    for (u32 i = 0; i < m_known.size(); ++i)
      m_index.emplace((u64{m_known[i].effective} << 32) | m_known[i].flags, i);
  }
  m_game_total = m_game_warmed = m_game_unreached = m_game_present = m_game_unlisted = 0;
  NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: match {} starts, {} blocks known", m_matches,
                 m_known.size());
}

void State::EndMatch()
{
  m_in_match = false;
  StopWarm();
  if (m_recording)
    FinishRecording();
}

void State::StopWarm()
{
  if (!m_warming)
    return;
  m_warming = false;
  LogWarm();
}

void State::LogWarm()
{
  int waiting = 0, given_up = 0;
  for (const Status status : m_status)
  {
    waiting += status == Status::Waiting;
    given_up += status == Status::GivenUp;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "JIT warm-up: match {}: {} of {} blocks compiled ahead ({:.1f} ms, frames {} to "
                 "{}, at most {:.1f} ms in one), {} already compiled, {} not in RAM, {} given up "
                 "({} discarded), {} sweeps, {} boundaries without room",
                 m_matches, m_compiled, m_known.size(), m_ms, m_first_frame, m_last_frame,
                 m_max_frame_ms, m_present, waiting, given_up, m_discarded, m_sweeps, m_no_room);
}

void State::LogGame(int frame)
{
  if (m_game_total > 0)
  {
    NOTICE_LOG_FMT(
        ROLLBACK,
        "JIT warm-up: frame {}: the game compiled {} ({} warmed earlier and gone since, "
        "{} not reached yet, {} found compiled earlier and gone since, {} not listed){}{:08x}",
        frame, m_game_total, m_game_warmed, m_game_unreached, m_game_present, m_game_unlisted,
        m_game_gone.empty() ? "" : ": ", fmt::join(m_game_gone, " "));
  }
  m_game_gone.clear();
  m_game_total = m_game_warmed = m_game_unreached = m_game_present = m_game_unlisted = 0;
}

void State::LogPresence(const Core::CPUThreadGuard& guard)
{
  std::lock_guard lock(m_mutex);
  const std::vector<Block>* known = m_ready ? &*m_ready : nullptr;
  if (!known || known->empty())
    return;
  auto& system = guard.GetSystem();
  auto* jit = static_cast<JitBase*>(system.GetJitInterface().GetCore());
  if (!jit)
    return;
  JitBaseBlockCache& cache = *jit->GetBlockCache();
  auto& mmu = system.GetMMU();
  const u32 flags = system.GetPPCState().feature_flags;
  const auto mem1 = Mem1(), mem2 = Mem2();
  int in_ram = 0, compiled = 0;
  for (const Block& b : *known)
  {
    if (b.flags != flags || mmu.InstructionBATTranslate(b.effective) != b.physical)
      continue;
    if (cache.GetBlockFromStartAddress(b.effective, static_cast<CPUEmuFeatureFlags>(flags)))
      ++compiled;
    else if (HashRanges(mem1, mem2, b.ranges) == b.hash)
      ++in_ram;
  }
  NOTICE_LOG_FMT(ROLLBACK,
                 "JIT warm-up: boundary {} (no match): of {} listed, {} compiled, {} more in RAM",
                 m_boundaries, known->size(), compiled, in_ram);
}

void State::CheckStable(int up_to_frame)
{
  const auto mem1 = Mem1(), mem2 = Mem2();
  while (!m_fresh.empty() && m_fresh.front().compiled_at <= up_to_frame)
  {
    Fresh& f = m_fresh.front();
    if (HashRanges(mem1, mem2, f.block.ranges) == f.block.hash)
      m_stable.push_back(std::move(f.block));
    else
      ++m_unstable;
    m_fresh.pop_front();
  }
}

void State::FinishRecording()
{
  StopWarm();
  m_recording = false;
  CheckStable(m_match_frame);
  NOTICE_LOG_FMT(ROLLBACK,
                 "JIT warm-up: match {} compiled {} blocks itself in its first {} frames ({} "
                 "rewritten since, not kept)",
                 m_matches, m_stable.size(), m_match_frame, m_unstable);
  if (m_io.joinable())
    m_io.join();
  std::vector<bool> seen(m_status.size());
  for (std::size_t i = 0; i < m_status.size(); ++i)
    seen[i] = m_status[i] == Status::Present || m_status[i] == Status::Compiled;
  m_io = std::thread([this, known = std::move(m_known), seen = std::move(seen),
                      learned = std::move(m_stable)]() mutable {
    std::vector<Block> merged = Merge(std::move(known), seen, std::move(learned));
    const std::vector<u8> bytes = Encode(merged);
    const std::string temp = m_path + ".tmp";
    bool written = false;
    if (File::CreateFullPath(m_path))
    {
      File::IOFile out(temp, "wb");
      written = out.WriteBytes(bytes.data(), bytes.size()) && out.Close();
    }
    if (!written || !File::Rename(temp, m_path))
      NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: could not write {}", m_path);
    const std::size_t count = merged.size();
    {
      std::lock_guard lock(m_mutex);
      m_ready = std::move(merged);
    }
    NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: {} blocks kept ({} bytes)", count, bytes.size());
  });
  m_known.clear();
  m_reserved = false;
  m_spare_order.clear();
  m_spare_cursor = 0;
  m_stable.clear();
  m_status.clear();
  m_queue.clear();
  m_waiting.clear();
  m_due.clear();
  m_index.clear();
}

void State::Warm(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto* jit = static_cast<JitBase*>(system.GetJitInterface().GetCore());
  if (!jit)
    return;
  if (m_cursor == 0 && m_match_frame < m_next_sweep)
    return;
  auto& ppc_state = system.GetPPCState();
  auto& mmu = system.GetMMU();
  JitBaseBlockCache& cache = *jit->GetBlockCache();
  const CPUEmuFeatureFlags flags = ppc_state.feature_flags;
  const auto mem1 = Mem1(), mem2 = Mem2();
  const auto start = std::chrono::steady_clock::now();
  const auto deadline =
      start + std::chrono::microseconds(m_sweeps == 0 ? m_budget_us : LATE_BUDGET_US);
  const std::size_t must_reach =
      m_sweeps == 0 ? PacedTarget(m_due, m_cursor, m_match_frame, LEAD) : m_cursor;
  const auto hard_deadline = start + std::chrono::microseconds(std::max(m_budget_us, MAX_SWEEP_US));
  bool compiled_here = false;
  const int compiled_before = m_compiled, discarded_before = m_discarded;
  const std::size_t cursor_before = m_cursor;
  int not_in_ram = 0;
  while (true)
  {
    if (m_cursor == m_queue.size())
    {
      m_queue.swap(m_waiting);
      m_waiting.clear();
      m_cursor = 0;
      m_next_sweep = m_match_frame + SWEEP_EVERY;
      ++m_sweeps;
      break;
    }
    if (const auto now = std::chrono::steady_clock::now();
        now >= hard_deadline || (m_cursor >= must_reach && now >= deadline))
    {
      break;
    }
    const u32 index = m_queue[m_cursor];
    const Block& b = m_known[index];
    Status& status = m_status[index];
    if (b.flags != flags || mmu.InstructionBATTranslate(b.effective) != b.physical)
    {
      m_waiting.push_back(index);
      ++m_cursor;
      continue;
    }
    if (cache.GetBlockFromStartAddress(b.effective, flags))
    {
      status = Status::Present;
      ++m_present;
      ++m_cursor;
      continue;
    }
    if (HashRanges(mem1, mem2, b.ranges) != b.hash)
    {
      ++not_in_ram;
      m_waiting.push_back(index);
      ++m_cursor;
      continue;
    }
    if (!jit->CanCompileFromHook())
    {
      ++m_no_room;
      break;
    }
    ++m_cursor;
    m_compiling = true;
    Rollback::Diag::SetWarmCompiling(true);
    const auto compile_start = std::chrono::steady_clock::now();
    PowerPC::RoundingModeUpdated(ppc_state);
    const bool fit = jit->CompileFromHook(b.effective);
    Common::FPU::LoadDefaultSIMDState();
    m_compiling = false;
    Rollback::Diag::SetWarmCompiling(false);
    if (!fit)
    {
      NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: {:08x} did not fit in the free code space; stopping",
                   b.effective);
      status = Status::GivenUp;
      ++m_discarded;
      m_queue.clear();
      m_waiting.clear();
      m_cursor = 0;
      break;
    }
    if (m_log_frames)
    {
      const double compile_ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - compile_start)
                                    .count();
      if (compile_ms >= 4)
      {
        const JitBlock* slow = cache.GetBlockFromStartAddress(b.effective, flags);
        NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: frame {}: {:08x} took {:.2f} ms ({} instructions)",
                       m_match_frame, b.effective, compile_ms, slow ? slow->originalSize : 0);
      }
    }
    if (m_test_slow_us > 0)
    {
      const auto until =
          std::chrono::steady_clock::now() + std::chrono::microseconds(m_test_slow_us);
      while (std::chrono::steady_clock::now() < until)
      {
      }
    }
    compiled_here = true;
    JitBlock* block = cache.GetBlockFromStartAddress(b.effective, flags);
    bool same = block != nullptr;
    if (same)
    {
      auto it = b.ranges.begin();
      for (const auto& [range_start, range_end] : block->physical_addresses)
      {
        if (it == b.ranges.end() || it->first != range_start || it->second != range_end)
        {
          same = false;
          break;
        }
        ++it;
      }
      same = same && it == b.ranges.end();
    }
    if (!same)
    {
      if (block)
        cache.EraseSingleBlock(*block);
      ++m_discarded;
      status = Status::GivenUp;
      continue;
    }
    ++m_compiled;
    status = Status::Compiled;
  }
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  m_ms += ms;
  m_max_frame_ms = std::max(m_max_frame_ms, ms);
  if (compiled_here)
  {
    if (m_first_frame < 0)
      m_first_frame = m_match_frame;
    m_last_frame = m_match_frame;
  }
  if (m_log_frames)
  {
    m_logged_frame = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "JIT warm-up: frame {}: {} compiled, {} discarded, {} not in RAM, {:.2f} ms ({} "
                   "due)",
                   m_match_frame, m_compiled - compiled_before, m_discarded - discarded_before,
                   not_in_ram, ms, must_reach - cursor_before);
  }
  if (m_queue.empty())
    StopWarm();
}

bool State::TakeKnown()
{
  {
    std::lock_guard lock(m_mutex);
    if (m_ready)
    {
      m_known = std::move(*m_ready);
      m_ready.reset();
      m_spare_order.clear();
      m_reserved = false;
    }
  }
  if (m_known.empty())
    return false;
  if (m_io.joinable())
    m_io.join();
  if (m_spare_order.size() != m_known.size())
  {
    m_spare_order.resize(m_known.size());
    std::iota(m_spare_order.begin(), m_spare_order.end(), 0u);
    std::stable_sort(m_spare_order.begin(), m_spare_order.end(),
                     [this](u32 a, u32 b) { return m_known[a].when < m_known[b].when; });
    m_spare_cursor = 0;
    m_spare_pass_compiled = false;
    m_spare_idle_until = 0;
  }
  return true;
}

void State::ReserveOnce(JitBase& jit)
{
  if (m_reserved)
    return;
  m_reserved = true;
  jit.ReserveForBlocks(m_known.size() + LATER_MATCH_BLOCKS);
}

State::Outcome State::CompileKnown(const Core::CPUThreadGuard& guard, JitBase& jit,
                                   const Block& b)
{
  auto& system = guard.GetSystem();
  auto& ppc_state = system.GetPPCState();
  JitBaseBlockCache& cache = *jit.GetBlockCache();
  const CPUEmuFeatureFlags flags = ppc_state.feature_flags;
  if (b.flags != flags || system.GetMMU().InstructionBATTranslate(b.effective) != b.physical)
    return Outcome::NotLoaded;
  if (cache.GetBlockFromStartAddress(b.effective, flags))
    return Outcome::Present;
  if (HashRanges(Mem1(), Mem2(), b.ranges) != b.hash)
    return Outcome::NotLoaded;
  if (!jit.CanCompileFromHook())
    return Outcome::NoRoom;
  m_compiling = true;
  Rollback::Diag::SetWarmCompiling(true);
  PowerPC::RoundingModeUpdated(ppc_state);
  const bool fit = jit.CompileFromHook(b.effective);
  Common::FPU::LoadDefaultSIMDState();
  m_compiling = false;
  Rollback::Diag::SetWarmCompiling(false);
  if (!fit)
    return Outcome::NoRoom;
  JitBlock* block = cache.GetBlockFromStartAddress(b.effective, flags);
  bool same = block != nullptr;
  if (same)
  {
    auto it = b.ranges.begin();
    for (const auto& [range_start, range_end] : block->physical_addresses)
    {
      if (it == b.ranges.end() || it->first != range_start || it->second != range_end)
      {
        same = false;
        break;
      }
      ++it;
    }
    same = same && it == b.ranges.end();
  }
  if (!same)
  {
    if (block)
      cache.EraseSingleBlock(*block);
    return Outcome::Discarded;
  }
  return Outcome::Compiled;
}

void State::WatchScene(const Core::CPUThreadGuard& guard)
{
  const std::optional<Scene> scene = CurrentScene(guard);
  if (!scene || scene == m_last_scene)
    return;
  m_last_scene = scene;
  const std::string name = SceneName(guard, scene->name);
  const bool spare = name == CHARACTER_SELECT_SCENE || name == STAGE_SELECT_SCENE;
  if (m_spare_scene && !spare && m_spare_compiled > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "JIT warm-up: {} blocks compiled in spare frame time so far ({:.1f} ms; {} of "
                   "them, {:.1f} ms, after the stage was picked)",
                   m_spare_compiled, m_spare_ms, m_cheer_compiled, m_cheer_ms);
  }
  if (spare && !m_spare_scene)
  {
    m_spare_compiled = 0;
    m_spare_ms = 0;
    m_cheer_compiled = 0;
    m_cheer_ms = 0;
  }
  m_spare_scene = spare;
  m_spare_object = scene->object;
  m_on_stage_select = name == STAGE_SELECT_SCENE;
  m_cheer = false;
  m_spare_last_end.reset();
}

void State::WarmInSpareTime(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  const auto now = std::chrono::steady_clock::now();
  const double slept = system.GetCoreTiming().ThrottleSleptMs();
  const std::optional<std::chrono::steady_clock::time_point> last_end = m_spare_last_end;
  const double last_slept = m_spare_last_slept;
  m_spare_last_end = now;
  m_spare_last_slept = slept;
  if (!last_end || m_budget_us <= 0 || m_boundaries < m_spare_idle_until)
    return;
  auto* jit = static_cast<JitBase*>(system.GetJitInterface().GetCore());
  if (!jit || !TakeKnown())
    return;
  const double busy_ms =
      std::chrono::duration<double, std::milli>(now - *last_end).count() - (slept - last_slept);
  if (m_on_stage_select && !m_cheer && StagePicked(guard))
  {
    m_cheer = true;
    NOTICE_LOG_FMT(ROLLBACK,
                   "JIT warm-up: stage picked; compiling in all of each frame's spare time (up to "
                   "{:.1f} ms) through the cheer",
                   CHEER_MAX_MS);
  }
  const double budget_ms = std::clamp(SPARE_FRAME_MS - SPARE_MARGIN_MS - busy_ms, 0.0,
                                      m_cheer ? CHEER_MAX_MS : SPARE_MAX_MS);
  if (budget_ms <= 0)
    return;
  const int compiled_before = m_spare_compiled;
  ReserveOnce(*jit);
  const auto deadline = now + std::chrono::microseconds(static_cast<s64>(budget_ms * 1000));
  while (std::chrono::steady_clock::now() < deadline)
  {
    if (m_spare_cursor >= m_spare_order.size())
    {
      m_spare_cursor = 0;
      if (!m_spare_pass_compiled)
      {
        m_spare_idle_until = m_boundaries + SPARE_IDLE_FRAMES;
        break;
      }
      m_spare_pass_compiled = false;
    }
    const Outcome outcome = CompileKnown(guard, *jit, m_known[m_spare_order[m_spare_cursor]]);
    if (outcome == Outcome::NoRoom)
    {
      m_spare_idle_until = m_boundaries + SPARE_IDLE_FRAMES;
      break;
    }
    ++m_spare_cursor;
    if (outcome == Outcome::Compiled)
    {
      ++m_spare_compiled;
      m_spare_pass_compiled = true;
    }
  }
  const auto end = std::chrono::steady_clock::now();
  const double ms = std::chrono::duration<double, std::milli>(end - now).count();
  m_spare_ms += ms;
  if (m_cheer)
  {
    m_cheer_compiled += m_spare_compiled - compiled_before;
    m_cheer_ms += ms;
  }
  m_spare_last_end = end;
}

bool State::StagePicked(const Core::CPUThreadGuard& guard) const
{
  const auto mapped = [&guard](u32 address) {
    return PowerPC::MMU::HostIsRAMAddress(guard, address);
  };
  if (!mapped(m_spare_object + SSS_TASK))
    return false;
  const u32 task = PowerPC::MMU::HostRead<u32>(guard, m_spare_object + SSS_TASK);
  if (task == 0 || !mapped(task + SSS_TASK_STEP))
    return false;
  return PowerPC::MMU::HostRead<u32>(guard, task + SSS_TASK_STEP) == SSS_STEP_TAKEN;
}

bool State::StillBlack(const Core::CPUThreadGuard& guard) const
{
  const auto mapped = [&guard](u32 address) {
    return PowerPC::MMU::HostIsRAMAddress(guard, address);
  };
  const std::optional<Scene> scene = CurrentScene(guard);
  if (!scene || !mapped(scene->object + MELEE_READY_GO))
    return false;
  const u32 ready_go = PowerPC::MMU::HostRead<u32>(guard, scene->object + MELEE_READY_GO);
  if (ready_go == 0)
    return true;  // the scene has not made its operators yet
  if (!mapped(ready_go + READY_GO_STATE))
    return false;
  return PowerPC::MMU::HostRead<u8>(guard, ready_go + READY_GO_STATE) < READY_GO_COUNTING;
}

void State::BlackPass(const Core::CPUThreadGuard& guard)
{
  auto* jit = static_cast<JitBase*>(guard.GetSystem().GetJitInterface().GetCore());
  if (!jit || !TakeKnown())
    return;
  if (!m_black_started)
  {
    m_black_started = true;
    m_black_pending = m_spare_order;
  }
  ++m_black_frames;
  if (m_black_pending.empty())
    return;
  const auto start = std::chrono::steady_clock::now();
  ReserveOnce(*jit);
  const auto deadline = start + BURST_LIMIT;
  int compiled = 0;
  const char* stopped = nullptr;
  std::size_t kept = 0;
  std::size_t i = 0;
  for (; i < m_black_pending.size(); ++i)
  {
    const u32 index = m_black_pending[i];
    if (std::chrono::steady_clock::now() >= deadline)
    {
      stopped = "out of time";
      break;
    }
    const Outcome outcome = CompileKnown(guard, *jit, m_known[index]);
    if (outcome == Outcome::NoRoom)
    {
      stopped = "the JIT is out of room";
      break;
    }
    if (outcome == Outcome::NotLoaded)
    {
      m_black_pending[kept++] = index;  // try again next frame: its module may still be loading
      continue;
    }
    if (index < m_status.size())
    {
      m_status[index] = outcome == Outcome::Compiled ? Status::Compiled :
                        outcome == Outcome::Present  ? Status::Present :
                                                       Status::GivenUp;
    }
    compiled += outcome == Outcome::Compiled;
  }
  for (; i < m_black_pending.size(); ++i)
    m_black_pending[kept++] = m_black_pending[i];
  m_black_pending.resize(kept);
  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  ++m_black_passes;
  m_black_compiled += compiled;
  m_black_ms += ms;
  m_black_max_ms = std::max(m_black_max_ms, ms);
  if (compiled > 0 || stopped)
  {
    const u32 game_frame = PowerPC::MMU::HostIsRAMAddress(guard, GAME_FRAME_COUNTER) ?
                               PowerPC::MMU::HostRead<u32>(guard, GAME_FRAME_COUNTER) :
                               0;
    NOTICE_LOG_FMT(ROLLBACK,
                   "JIT warm-up: black screen, match frame {} (game frame {}): {} compiled in "
                   "{:.1f} ms, {} listed not in RAM yet{}{}",
                   m_match_frame, game_frame, compiled, ms, m_black_pending.size(),
                   stopped ? "; stopped: " : "", stopped ? stopped : "");
  }
}

void State::LogBlackEnd(const Core::CPUThreadGuard& guard, std::string_view why)
{
  const u32 game_frame = PowerPC::MMU::HostIsRAMAddress(guard, GAME_FRAME_COUNTER) ?
                             PowerPC::MMU::HostRead<u32>(guard, GAME_FRAME_COUNTER) :
                             0;
  NOTICE_LOG_FMT(ROLLBACK,
                 "JIT warm-up: {} at match frame {} (game frame {}): {} blocks compiled on the "
                 "black screen in {:.1f} ms over {} frames ({} passes, longest {:.1f} ms); {} "
                 "listed blocks not in RAM yet, left to the paced warm-up",
                 why, m_match_frame, game_frame, m_black_compiled, m_black_ms, m_black_frames,
                 m_black_passes, m_black_max_ms, m_black_pending.size());
  m_black_pending.clear();
  m_black_pending.shrink_to_fit();
}


void State::OnBoundary(const Core::CPUThreadGuard& guard)
{
  if (!ScenesReadable() || !Enabled())
    return;
  if (!m_load_started)
  {
    m_load_started = true;
    m_io = std::thread([this] {
      const std::vector<u8> bytes = ReadWhole(m_path);
      std::optional<std::vector<Block>> blocks = bytes.empty() ? std::nullopt : Decode(bytes);
      if (!bytes.empty() && !blocks)
        NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: {} is not readable, starting over", m_path);
      if (!blocks && !m_seed_path.empty())
      {
        blocks = Decode(m_seed_bytes ? *m_seed_bytes : ReadWhole(m_seed_path));
        if (blocks)
        {
          NOTICE_LOG_FMT(ROLLBACK,
                         "JIT warm-up: no list of this player's yet; Orca's {} ({} blocks)",
                         m_seed_path, blocks->size());
        }
      }
      std::lock_guard lock(m_mutex);
      if (!m_ready)
        m_ready = blocks ? std::move(*blocks) : std::vector<Block>{};
    });
  }

  ++m_boundaries;
  if (m_log_frames && m_in_match && m_match_frame < RECORD_FRAMES)
    LogGame(m_match_frame);
  if (!m_in_match)
  {
    WatchScene(guard);
    if (m_spare_scene)
      WarmInSpareTime(guard);
  }
  const std::optional<bool> in_match = InMatch(guard);
  if (!in_match)
    return;
  if (!m_in_match)
  {
    if (!*in_match)
    {
      m_seen_other_scene = true;
      if (m_log_presence && m_boundaries % 30 == 0)
        LogPresence(guard);
      return;
    }
    if (!m_seen_other_scene)
      return;
    StartMatch();
    if (auto* jit = static_cast<JitBase*>(guard.GetSystem().GetJitInterface().GetCore());
        jit && !m_reserved)
    {
      m_reserved = true;
      const auto start = std::chrono::steady_clock::now();
      jit->ReserveForBlocks(m_matches == 1 ? std::max(m_known.size(), FIRST_MATCH_BLOCKS) :
                                             LATER_MATCH_BLOCKS);
      if (m_log_frames)
      {
        NOTICE_LOG_FMT(
            ROLLBACK, "JIT warm-up: frame 0: the JIT's tables made room in {:.2f} ms",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count());
      }
    }
  }
  else if (!*in_match)
  {
    EndMatch();
    m_seen_other_scene = true;
    return;
  }
  else
  {
    ++m_match_frame;
  }

  if (m_recording)
  {
    CheckStable(m_match_frame - STABLE_AFTER);
    if (m_match_frame >= RECORD_FRAMES)
      FinishRecording();
  }
  m_logged_frame = false;
  if (m_warming && m_black)
  {
    if (!StillBlack(guard))
    {
      m_black = false;
      LogBlackEnd(guard, "countdown on screen");
    }
    else if (m_match_frame >= WARM_FRAMES)
    {
      m_black = false;
      LogBlackEnd(guard, "still black after the warm-up's frames; giving up the black-screen passes");
    }
    else
    {
      BlackPass(guard);
      m_logged_frame = true;
    }
  }
  if (m_warming && !m_black)
  {
    if (m_match_frame >= WARM_FRAMES)
      StopWarm();
    else
      Warm(guard);
  }
  if (m_log_frames && m_in_match && m_match_frame < RECORD_FRAMES && !m_logged_frame)
    NOTICE_LOG_FMT(ROLLBACK, "JIT warm-up: frame {}: nothing to warm", m_match_frame);
}
}

std::optional<u64> HashRanges(std::span<const u8> mem1, std::span<const u8> mem2,
                              const std::vector<std::pair<u32, u32>>& ranges)
{
  if (ranges.empty())
    return std::nullopt;
  u64 hash = 0x4F7263614A495457ull;
  for (const auto& [start, end] : ranges)
  {
    if (end <= start || end - start > MAX_RANGE_BYTES)
      return std::nullopt;
    const u8* p = nullptr;
    if (end <= mem1.size())
      p = mem1.data() + start;
    else if (start >= MEM2_PHYSICAL && end - MEM2_PHYSICAL <= mem2.size())
      p = mem2.data() + (start - MEM2_PHYSICAL);
    if (!p)
      return std::nullopt;
    hash = XXH3_64bits_withSeed(p, end - start, hash ^ ((u64{start} << 32) | end));
  }
  return hash;
}

std::size_t PacedTarget(std::span<const std::pair<int, std::size_t>> due, std::size_t cursor,
                        int frame, int lead)
{
  std::size_t target = cursor;
  for (const auto& [when, end] : due)
  {
    if (end <= cursor)
      continue;
    const auto boundaries = static_cast<std::size_t>(std::max(1, when - lead - frame + 1));
    target = std::max(target, cursor + (end - cursor + boundaries - 1) / boundaries);
  }
  return target;
}

std::vector<u8> Encode(const std::vector<Block>& blocks)
{
  std::vector<u8> out;
  out.reserve(16 + blocks.size() * 32);
  Put<u32>(&out, FILE_MAGIC);
  Put<u32>(&out, FILE_VERSION);
  Put<u32>(&out, static_cast<u32>(blocks.size()));
  for (const Block& b : blocks)
  {
    Put<u32>(&out, b.effective);
    Put<u32>(&out, b.physical);
    Put<u32>(&out, b.flags);
    Put<u64>(&out, b.hash);
    Put<u16>(&out, b.when);
    Put<u8>(&out, b.age);
    Put<u8>(&out, static_cast<u8>(b.ranges.size()));
    for (const auto& [start, end] : b.ranges)
    {
      Put<u32>(&out, start);
      Put<u32>(&out, end);
    }
  }
  Put<u64>(&out, XXH3_64bits(out.data(), out.size()));
  return out;
}

std::optional<std::vector<Block>> Decode(std::span<const u8> bytes)
{
  if (bytes.size() < 3 * sizeof(u32) + sizeof(u64) || bytes.size() > MAX_FILE_BYTES)
    return std::nullopt;
  const std::span<const u8> body = bytes.first(bytes.size() - sizeof(u64));
  u64 checksum;
  std::memcpy(&checksum, bytes.data() + body.size(), sizeof(checksum));
  if (XXH3_64bits(body.data(), body.size()) != checksum)
    return std::nullopt;
  Reader in(body);
  u32 magic, version, count;
  if (!in.Get(&magic) || !in.Get(&version) || !in.Get(&count) || magic != FILE_MAGIC ||
      version != FILE_VERSION || count > 2 * MAX_BLOCKS ||
      count > (bytes.size() - 3 * sizeof(u32) - sizeof(u64)) / MIN_BLOCK_BYTES)
  {
    return std::nullopt;
  }
  std::vector<Block> blocks(count);
  for (Block& b : blocks)
  {
    u8 ranges;
    if (!in.Get(&b.effective) || !in.Get(&b.physical) || !in.Get(&b.flags) || !in.Get(&b.hash) ||
        !in.Get(&b.when) || !in.Get(&b.age) || !in.Get(&ranges) || ranges == 0 ||
        ranges > MAX_RANGES || (b.effective & 3) != 0 || (b.physical & 3) != 0 ||
        !InRam(b.physical, b.physical + 4))
    {
      return std::nullopt;
    }
    b.ranges.resize(ranges);
    u32 block_bytes = 0;
    for (auto& [start, end] : b.ranges)
    {
      if (!in.Get(&start) || !in.Get(&end) || end <= start || end - start > MAX_RANGE_BYTES ||
          ((start | end) & 3) != 0 || !InRam(start, end))
      {
        return std::nullopt;
      }
      block_bytes += end - start;
    }
    if (block_bytes > MAX_BLOCK_BYTES)
      return std::nullopt;
  }
  if (!in.AtEnd())
    return std::nullopt;
  return blocks;
}

std::vector<Block> Merge(std::vector<Block> known, const std::vector<bool>& seen,
                         std::vector<Block> learned)
{
  for (std::size_t i = 0; i < known.size(); ++i)
  {
    if (i < seen.size() && seen[i])
      known[i].age = 0;
    else if (known[i].age < 255)
      ++known[i].age;
  }
  std::unordered_map<Key, std::size_t, KeyHash> index;
  index.reserve(known.size() + learned.size());
  for (std::size_t i = 0; i < known.size(); ++i)
    index.emplace(KeyOf(known[i]), i);
  for (Block& b : learned)
  {
    b.age = 0;
    const auto [it, inserted] = index.emplace(KeyOf(b), known.size());
    if (inserted)
    {
      known.push_back(std::move(b));
      continue;
    }
    Block& old = known[it->second];
    old.age = 0;
    old.when = std::min(old.when, b.when);
  }
  std::erase_if(known, [](const Block& b) { return b.age > MAX_AGE; });
  if (known.size() > MAX_BLOCKS)
  {
    std::stable_sort(known.begin(), known.end(), [](const Block& a, const Block& b) {
      return a.age != b.age ? a.age < b.age : a.when < b.when;
    });
    known.resize(MAX_BLOCKS);
  }
  return known;
}

void OnBlockFinalized(const JitBlock& block)
{
  if (ScenesReadable())
    GetState().OnBlockFinalized(block);
}

void OnBoundary(const Core::CPUThreadGuard& guard)
{
  GetState().OnBoundary(guard);
}

bool ScenesReadable()
{
  const auto& running = SConfig::GetInstance();
  return Orca::UX::Game().ScenesReadable(running.GetGameID(), running.GetRevision());
}

std::optional<bool> SceneIsMatch(const Core::CPUThreadGuard& guard)
{
  if (!ScenesReadable())
    return std::nullopt;
  return InMatch(guard);
}

std::optional<Scene> CurrentScene(const Core::CPUThreadGuard& guard)
{
  if (!ScenesReadable())
    return std::nullopt;
  const auto mapped = [&guard](u32 address) {
    return PowerPC::MMU::HostIsRAMAddress(guard, address);
  };
  if (!mapped(SCENE_MANAGER))
    return std::nullopt;
  const u32 manager = PowerPC::MMU::HostRead<u32>(guard, SCENE_MANAGER);
  if (!mapped(manager + 0x4))
    return std::nullopt;
  const u32 scene = PowerPC::MMU::HostRead<u32>(guard, manager + 0x4);
  if (!mapped(scene))
    return std::nullopt;
  return Scene{scene, PowerPC::MMU::HostRead<u32>(guard, scene)};
}

std::string SceneName(const Core::CPUThreadGuard& guard, u32 name)
{
  if (!ScenesReadable())
    return {};
  std::string out;
  for (u32 i = 0; i < 31 && PowerPC::MMU::HostIsRAMAddress(guard, name + i); ++i)
  {
    const char c = static_cast<char>(PowerPC::MMU::HostRead<u8>(guard, name + i));
    if (c == '\0')
      break;
    out.push_back(c >= 0x20 && c < 0x7F ? c : '?');
  }
  return out;
}
}
