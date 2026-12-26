// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Step5Log.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Crypto/SHA1.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/Session.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"
#include "InputCommon/GCAdapter.h"

namespace Rollback::Step5
{
// =============================================================================================
// Pure parts
// =============================================================================================
namespace
{
constexpr s64 MS = 1000000;

s64 Rise(s64 from, s64 to)
{
  return to > from ? to - from : 0;
}

u64 RiseU(u64 from, u64 to)
{
  return to > from ? to - from : 0;
}

// "under X" classes: the count of edges the value has reached.
template <std::size_t N>
std::size_t ClassOf(const std::array<s64, N>& edges_ns, s64 ns)
{
  std::size_t c = 0;
  while (c < N && ns >= edges_ns[c])
    ++c;
  return c;
}

constexpr std::array<s64, 8> HELD_EDGES_NS = {2 * MS,  4 * MS,  8 * MS,  12 * MS,
                                              17 * MS, 25 * MS, 33 * MS, 50 * MS};
constexpr std::array<s64, 5> LOST_GAP_EDGES_NS = {12 * MS, 20 * MS, 34 * MS, 50 * MS, 100 * MS};
constexpr std::array<s64, 4> REPRESS_EDGES_NS = {2 * MS, 4 * MS, 8 * MS, 17 * MS};
constexpr std::array<s64, 7> WAIT_EDGES_NS = {4 * MS,  8 * MS,  12 * MS, 17 * MS,
                                              25 * MS, 33 * MS, 50 * MS};
constexpr std::array<s64, 4> FLICK_MS_EDGES_NS = {8 * MS, 17 * MS, 33 * MS, 50 * MS};
constexpr double READ_GAP_CAUSE_MS = 34.0;
}  // namespace

std::size_t HistClass(s64 ns)
{
  std::size_t c = 0;
  while (c < HIST_EDGES_NS.size() && ns > HIST_EDGES_NS[c])
    ++c;
  return c;
}

std::size_t DepthClass(u32 passes)
{
  if (passes <= 3)
    return passes;
  return passes <= 5 ? 4 : 5;
}

// ---------------------------------------------------------------------------------------------
// Named totals (S5 round 2)
// ---------------------------------------------------------------------------------------------

const char* NamedPartName(Part id)
{
  switch (id)
  {
  case LoadVideoWait:
    return "load_video_wait";
  case LoadSoundCheck:
    return "load_sound_check";
  case LoadEffects:
    return "load_effects";
  case LoadRestore:
    return "load_restore";
  case LoadHotCopy:
    return "load_hot_copy";
  case LoadCodeCheck:
    return "load_code_check";
  case LoadOther:
    return "load_other";
  case SaveCompare:
    return "save_compare";
  case SaveHash:
    return "save_hash";
  case SaveCopy:
    return "save_copy";
  case SaveProtect:
    return "save_protect";
  case SaveOther:
    return "save_other";
  default:
    return "unknown";
  }
}

std::string NamedPartsText(const std::array<u64, NAMED_PARTS>& ns,
                           const std::array<u64, NAMED_PARTS>& calls)
{
  std::string text;
  for (std::size_t i = 0; i < NAMED_PARTS; ++i)
  {
    const char* const name = NamedPartName(static_cast<Part>(static_cast<std::size_t>(P_COUNT) + i));
    const double total_ms = static_cast<double>(ns[i]) / 1e6;
    const double per_call = calls[i] ? total_ms / static_cast<double>(calls[i]) : 0.0;
    if (!text.empty())
      text += ' ';
    text += fmt::format("{}_ms={:.3f} {}_n={} {}_ms_per_call={:.4f}", name, total_ms, name,
                        calls[i], name, per_call);
  }
  return text;
}

namespace
{
std::atomic<bool> s_parts_open{false};
std::array<std::atomic<u64>, NAMED_PARTS> s_part_ns{};
std::array<std::atomic<u64>, NAMED_PARTS> s_part_calls{};
}  // namespace

bool PartsOpen()
{
  return s_parts_open.load(std::memory_order_relaxed);
}

void AddPart(Part id, u64 ns)
{
  if (!s_parts_open.load(std::memory_order_relaxed))
    return;
  const std::size_t value = static_cast<std::size_t>(id);
  if (value < static_cast<std::size_t>(P_COUNT) || value >= static_cast<std::size_t>(P_NAMED_END))
    return;
  const std::size_t i = value - static_cast<std::size_t>(P_COUNT);
  s_part_ns[i].fetch_add(ns, std::memory_order_relaxed);
  s_part_calls[i].fetch_add(1, std::memory_order_relaxed);
}

u64 NsSince(std::chrono::steady_clock::time_point from)
{
  const s64 ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now() - from)
                     .count();
  return ns > 0 ? static_cast<u64>(ns) : 0;
}

int DeepestFromDepths(const std::array<int, 8>& depths)
{
  int deepest = 0;
  for (std::size_t i = 0; i < depths.size(); ++i)
  {
    if (depths[i] > 0)
      deepest = static_cast<int>(i) + 1;
  }
  return deepest;
}

u64 SpinWork(u32 steps)
{
  u64 x = SPIN_SEED;
  for (u32 i = 0; i < steps; ++i)
  {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  return x;
}

// ---------------------------------------------------------------------------------------------
// FrameAccount
// ---------------------------------------------------------------------------------------------

void FrameAccount::LoopTop(s64 now, const Counters& counters)
{
  if (m_have_l)
  {
    // A loop top after a loop top with no boundary between: the pass before was an IO-wait pass.
    m_l_last.t = now;
    m_l_last.c = counters;
    ++m_io_passes;
    return;
  }
  m_have_l = true;
  m_l_first.t = now;
  m_l_first.c = counters;
  m_l_last = m_l_first;
  m_io_passes = 0;
}

void FrameAccount::BoundaryBegin(s64 t0, bool live, bool in_play, const Counters& counters)
{
  m_t0.t = t0;
  m_t0.c = counters;
  m_t0_live = live;
  m_t0_in_play = in_play;
  m_t0_tags = m_pending_tags;
  m_pending_tags = 0;
  m_have_t0 = true;
}

void FrameAccount::AddTag(u32 tags)
{
  m_pending_tags |= tags;
}

// A span's own time: less the pacing sleep and the wait for the other player inside it.
s64 FrameAccount::Net(const Stamp& from, const Stamp& to)
{
  const s64 net = (to.t - from.t) - Rise(from.c.sleep_ns, to.c.sleep_ns) -
                  Rise(from.c.peerwait_ns, to.c.peerwait_ns);
  if (net < 0)
  {
    ++m_cur.clamped;
    return 0;
  }
  return net;
}

void FrameAccount::AddGuestSpan(const Stamp& from, const Stamp& to, bool live)
{
  const s64 net = Net(from, to);
  const s64 jit = Rise(from.c.jit_ns, to.c.jit_ns);
  const s64 sound = Rise(from.c.sound_ns, to.c.sound_ns);
  const s64 cow = Rise(from.c.cow_ns, to.c.cow_ns);
  const s64 hook = Rise(from.c.hook_ns, to.c.hook_ns);
  const s64 gpuwait = Rise(from.c.gpuwait_ns, to.c.gpuwait_ns);
  // Draw command reading on the CPU thread (RunGpuOnCpu). It stays INSIDE guest and inside
  // rerun_code; a wait for the GPU thread started from inside it (the video buffer full: rare)
  // is in gpuwait too, so guest_less_fifo can be short by that wait.
  const s64 fifo = Rise(from.c.gpu_ns, to.c.gpu_ns);
  const u64 ticks = RiseU(from.c.ticks, to.c.ticks);
  const u64 idle = RiseU(from.c.idle_ticks, to.c.idle_ticks);
  const u64 busy = ticks > idle ? ticks - idle : 0;
  s64 guest = net - hook - jit - sound - cow - gpuwait;
  if (!live)
  {
    m_cur.ns[P_RERUN_GUEST] += net;
    m_cur.ns[P_RERUN_JIT] += jit;
    m_cur.ns[P_RERUN_SOUND] += sound;
    m_cur.ns[P_RERUN_COW] += cow;
    m_cur.ns[P_RERUN_HOOK] += hook;
    m_cur.ns[P_RERUN_GPUWAIT] += gpuwait;
    // The same remainder as the live span's guest (a clamp here is not counted, see Part).
    const s64 code = guest > 0 ? guest : 0;
    // S5 round 2 (C3): rerun_fifo is INSIDE rerun_code, so it is capped at it (see below).
    m_cur.ns[P_RERUN_FIFO] += std::min(fifo, code);
    m_cur.ns[P_RERUN_CODE] += code;
    m_cur.rerun_busy_cycles += busy;
    return;
  }
  if (guest < 0)
  {
    // The timers behind these counters can nest (a fault inside sound mixing or JIT).
    guest = 0;
    ++m_cur.clamped;
  }
  m_cur.ns[P_GAME] += net;
  m_cur.ns[P_HOOK] += hook;
  m_cur.ns[P_JIT] += jit;
  m_cur.ns[P_SOUND] += sound;
  m_cur.ns[P_COW] += cow;
  m_cur.ns[P_GPUWAIT] += gpuwait;
  m_cur.ns[P_GUEST] += guest;
  // S5 round 2 (C3): fifo is INSIDE guest. The Gpu timer can also hold a wait for the video
  // thread that gpuwait holds too (and guest leaves out), so fifo is capped at guest: then
  // fifo + guest_less_fifo = guest always. Not counted in `clamped`.
  const s64 fifo_in = std::min(fifo, guest);
  m_cur.ns[P_FIFO] += fifo_in;
  m_cur.ns[P_GUEST_LESS_FIFO] += guest - fifo_in;
  m_cur.busy_cycles += busy;
}

void FrameAccount::AddBoundarySpan(const Stamp& from, const Stamp& to)
{
  const s64 net = Net(from, to);
  const s64 session = std::min(Rise(from.c.session_ns, to.c.session_ns), net);
  const s64 save = Rise(from.c.save_ns, to.c.save_ns);
  const s64 load = Rise(from.c.load_ns, to.c.load_ns);
  s64 session_other = session - save - load;
  if (session_other < 0)
  {
    session_other = 0;
    ++m_cur.clamped;
  }
  m_cur.ns[P_BOUNDARY] += net;
  m_cur.ns[P_SESSION] += session;
  m_cur.ns[P_SAVE] += save;
  m_cur.ns[P_LOAD] += load;
  m_cur.ns[P_SESSION_OTHER] += session_other;
  m_cur.ns[P_BOUNDARY_OTHER] += net - session;
  if (to.c.loads > from.c.loads)
    m_cur.loads += to.c.loads - from.c.loads;
}

void FrameAccount::Close(const Stamp& at)
{
  FrameParts& f = m_cur;
  f.ns[P_INTERVAL] = at.t - m_cur_t0.t;
  f.ns[P_SLEEP] = Rise(m_cur_t0.c.sleep_ns, at.c.sleep_ns);
  f.ns[P_PEERWAIT] = Rise(m_cur_t0.c.peerwait_ns, at.c.peerwait_ns);
  f.ns[P_WORK] = f.ns[P_LOOPTOP] + f.ns[P_BOUNDARY] + f.ns[P_RERUN_GUEST] + f.ns[P_GAME];
  if (Rise(m_cur_t0.c.jit_ns, at.c.jit_ns) >= MS)
    f.tags |= TAG_JIT;
  if (at.c.set_records > m_cur_t0.c.set_records)
  {
    f.tags |= TAG_SETHASH;
    f.set_records = at.c.set_records - m_cur_t0.c.set_records;
  }
  if (f.ns[P_INTERVAL] >= 1000 * MS)
    f.tags |= TAG_LONG;
  // S5 round 2 (A7): a desync checksum made inside the frame. No tag: the frame stays where it
  // was, the bucket only counts it.
  if (at.c.checksums > m_cur_t0.c.checksums)
    f.checksums = at.c.checksums - m_cur_t0.c.checksums;

  const s64 work = f.ns[P_WORK];
  const bool late = work > LATE_NS;
  const std::size_t depth = DepthClass(f.passes);
  ++m_shown;
  FrameBucket* bucket = &m_notplay;
  if (f.in_play)
  {
    ++m_in_play;
    m_set_records += f.set_records;
    m_in_play_interval_ns += f.ns[P_INTERVAL];
    ++m_play_by_depth[depth];
    if (late)
      ++m_play_late_by_depth[depth];
    if (f.tags != 0)
    {
      bucket = &m_tagged;
      for (std::size_t i = 0; i < TAG_COUNT; ++i)
      {
        if (!(f.tags & (u32{1} << i)))
          continue;
        TagStat& t = m_tag[i];
        ++t.n;
        t.work_ns += work;
        t.work_max_ns = std::max(t.work_max_ns, work);
        if (late)
          ++t.late;
      }
    }
    else
    {
      bucket = &m_clean[depth];
    }
  }
  FrameBucket& b = *bucket;
  ++b.n;
  for (std::size_t p = 0; p < P_COUNT; ++p)
    b.sum_ns[p] += f.ns[p];
  b.work_max_ns = std::max(b.work_max_ns, work);
  b.to_live_max_ns = std::max(b.to_live_max_ns, f.ns[P_TO_LIVE]);
  ++b.work_hist[HistClass(work)];
  ++b.guest_hist[HistClass(f.ns[P_GUEST])];
  if (late)
    ++b.late;
  const s64 off = f.ns[P_INTERVAL] > FRAME_NS ? f.ns[P_INTERVAL] - FRAME_NS :
                                                 FRAME_NS - f.ns[P_INTERVAL];
  if (off > 4 * MS)
    ++b.off4;
  if (f.ns[P_PEERWAIT] >= MS)
    ++b.peer_n;
  b.clamped += f.clamped;
  b.passes += f.passes;
  b.loads += f.loads;
  b.busy_cycles += f.busy_cycles;
  b.rerun_busy_cycles += f.rerun_busy_cycles;
  if (f.checksums != 0)
  {
    ++b.cksum_n;
    b.cksum_work_ns += work;
    if (late)
      ++b.cksum_late;
  }
  m_last = f;
}

bool FrameAccount::BoundaryEnd(s64 now, const Counters& counters)
{
  if (!m_have_t0)
    return false;
  m_have_t0 = false;
  Stamp t2;
  t2.t = now;
  t2.c = counters;
  bool closed = false;
  if (m_open)
  {
    // What came before this boundary's entry belongs to the frame still open.
    const Stamp& l_first = m_have_l ? m_l_first : m_t0;
    const Stamp& l_last = m_have_l ? m_l_last : m_t0;
    if (m_have_prev_t2)
      AddGuestSpan(m_prev_t2, l_first, m_t0_live);
    if (m_have_l && m_io_passes > 0)
    {
      m_cur.ns[P_IO] += Net(l_first, l_last);
      m_cur.tags |= TAG_IO;
    }
    m_cur.ns[P_LOOPTOP] += Net(l_last, m_t0);
    m_cur.tags |= m_t0_tags;
    if (m_t0_live)
    {
      Close(m_t0);
      closed = true;
      m_open = false;
    }
  }
  if (m_t0_live)
  {
    m_cur = FrameParts{};
    m_cur.in_play = m_t0_in_play;
    m_cur_t0 = m_t0;
    m_open = true;
  }
  else if (m_open)
  {
    ++m_cur.passes;
    ++m_passes_total;
  }
  if (m_open)
  {
    AddBoundarySpan(m_t0, t2);
    m_cur.tags |= m_pending_tags;
    // Up to here the frame's live guest code has not started (the next span is it, or a re-run).
    m_cur.ns[P_TO_LIVE] = m_cur.ns[P_LOOPTOP] + m_cur.ns[P_BOUNDARY] + m_cur.ns[P_RERUN_GUEST] +
                          m_cur.ns[P_GAME];
  }
  m_pending_tags = 0;
  m_have_l = false;
  m_io_passes = 0;
  m_prev_t2 = t2;
  m_have_prev_t2 = true;
  return closed;
}

// ---------------------------------------------------------------------------------------------
// InputAccount
// ---------------------------------------------------------------------------------------------

void InputAccount::Read(const ReadSample& cur)
{
  m_prev_kept = false;
  if (m_have_prev)
    Settle(cur.stored);
  // A first read, a change of source or channel, counts that ran backwards, the origin pad: the
  // next kept read only sets the press counts (no press is lost or kept by it).
  const bool start_over =
      !m_have_prev || cur.watched != m_prev.watched || cur.origin ||
      (cur.watched && (cur.chan != m_prev.chan || cur.watch.updates < m_prev.watch.updates));
  if (start_over)
  {
    m_need_reset = true;
    m_drain_live = false;
    m_pending_n = 0;
  }
  // The read gaps since the newest kept read (this read's gap ends at this read).
  if (cur.gap_ms > m_iv_longest_gap_ms)
  {
    m_iv_longest_gap_ms = cur.gap_ms;
    m_iv_cause = cur.gap_cause;
  }
  if (cur.watched)
  {
    Drain(cur);
    Resolve();
  }
  int closed_block = 0;
  if (m_switch_block)
  {
    m_switch_block = false;
    if (m_block < MAX_BLOCKS)
    {
      closed_block = m_block;
      ++m_block;
    }
  }
  const u64 pending = PendingAt(cur);
  // The block a marker just closed ends with what is pending at this read (its own newest value
  // was taken before the read before this one was settled, and that settling was filed in it):
  // the same number the new block starts with, so the blocks' A add up to the whole fight's.
  if (closed_block != 0)
    m_blocks[static_cast<std::size_t>(closed_block)].pending_last = pending;
  const std::size_t path =
      cur.path >= 0 && cur.path < PATH_COUNT ? static_cast<std::size_t>(cur.path) : 0;
  Both([&](InputBlock& b) {
    if (b.reads++ == 0)
    {
      b.first_frame = cur.frame;
      b.first_time_ns = cur.time_ns;
      b.c_first = cur.c_ports;
      b.c_own_first = cur.c_own_play;
      b.pending_first = pending;
    }
    b.last_frame = cur.frame;
    b.last_time_ns = cur.time_ns;
    b.c_last = cur.c_ports;
    b.c_own_last = cur.c_own_play;
    b.pending_last = pending;
    ++b.reads_by_path[path];
    if (cur.watched)
    {
      if (b.watched_reads == 0 || b.chan != cur.chan || cur.watch.updates < b.last_updates)
      {
        b.chan = cur.chan;
        b.first_updates = cur.watch.updates;
        b.first_watch_ns = cur.time_ns;
      }
      ++b.watched_reads;
      b.last_updates = cur.watch.updates;
      b.last_watch_ns = cur.time_ns;
      b.longest_report_gap_ns =
          std::max(b.longest_report_gap_ns, cur.watch.longest_report_gap_ns);
    }
  });
  m_prev = cur;
  m_have_prev = true;
}

void InputAccount::End(s64 stored_now)
{
  m_prev_kept = false;
  if (!m_have_prev)
    return;
  Settle(stored_now);
  Resolve();
  // What is pending once the newest read is settled (a press that read was the first to see is
  // in K now and must not stay in the pending part of A too).
  const u64 pending = PendingAt(m_prev);
  Both([pending](InputBlock& b) { b.pending_last = pending; });
  m_switch_block = false;
  m_have_prev = false;
}

u64 InputAccount::PendingAt(const ReadSample& read) const
{
  u64 pending = 0;
  if (read.watched && !m_need_reset)
  {
    for (int bit = 0; bit < 16; ++bit)
    {
      if (!(BUTTON_MASK & (1u << bit)))
        continue;
      if (read.watch.presses[bit] > m_acct[bit])
        pending += read.watch.presses[bit] - m_acct[bit];
    }
  }
  return pending;
}

void InputAccount::Settle(s64 stored_now)
{
  const ReadSample& p = m_prev;
  const bool kept = p.stored >= 0 && stored_now > p.stored;
  m_prev_kept = kept;
  if (!kept)
  {
    Both([](InputBlock& b) { ++b.dropped; });
    if (p.watched)
    {
      const u16 raw = static_cast<u16>(p.watch.read_buttons & BUTTON_MASK);
      for (int bit = 0; bit < 16; ++bit)
      {
        if (raw & (1u << bit))
          m_dropped_saw[bit] = p.watch.read_presses[bit];
      }
    }
    return;
  }
  // A store with no read of its own (must stay 0).
  const s64 extra = stored_now - p.stored - 1;
  Both([extra](InputBlock& b) {
    ++b.kept;
    if (extra > 0)
      b.extra_stores += static_cast<u64>(extra);
  });
  Kept(p);
}

void InputAccount::Kept(const ReadSample& p)
{
  // In play at both ends of the kept-to-kept interval.
  const bool play = p.in_play && (!m_have_kept || m_kept_in_play);
  m_settle_play = play;
  m_settle_interval_ns = m_have_kept ? p.time_ns - m_kept_time_ns : -1;
  m_settle_cause = m_iv_longest_gap_ms >= READ_GAP_CAUSE_MS && m_iv_cause > LOST_SHORT &&
                           m_iv_cause < LOST_CAUSES ?
                       m_iv_cause :
                       static_cast<int>(LOST_SHORT);
  if (p.watched)
  {
    const u16 raw = static_cast<u16>(p.watch.read_buttons & BUTTON_MASK);
    const bool only_set = m_need_reset || p.origin;
    for (int bit = 0; bit < 16; ++bit)
    {
      const u16 mask = static_cast<u16>(1u << bit);
      if (!(BUTTON_MASK & mask))
        continue;
      const u32 s = p.watch.read_presses[bit];
      const bool down = (raw & mask) != 0;
      const u32 a = m_acct[bit];
      if (only_set || s < a)
      {
        m_acct[bit] = s;
        m_kept_serial[bit] = down ? s : 0;
        m_kept_reads[bit] = down ? 1 : 0;
        m_kept_play[bit] = false;
        continue;
      }
      u32 lost = 0;
      if (down && s > a)
      {
        // Press s is kept; the presses between the accounted one and it were never in a kept read.
        lost = s - a - 1;
        const bool merged = m_have_kept_raw && (m_kept_raw & mask) != 0;
        s64 wait_ns = -1;
        if (p.watch.presses[bit] == s && p.watch.last_press_ns[bit] != 0)
          wait_ns = std::max<s64>(0, p.time_ns - p.watch.last_press_ns[bit]);
        Both([&](InputBlock& b) {
          if (!play)
          {
            ++b.notplay_K;
            return;
          }
          ++b.K;
          if (merged)
            ++b.merged;
          if (wait_ns < 0)
          {
            ++b.wait_unknown;
            return;
          }
          ++b.wait[ClassOf(WAIT_EDGES_NS, wait_ns)];
          ++b.wait_n;
          b.wait_sum_ns += wait_ns;
          b.wait_max_ns = std::max(b.wait_max_ns, wait_ns);
          const s64 frames_late = wait_ns / FRAME_NS;
          if (frames_late == 1)
            ++b.late1;
          else if (frames_late == 2)
            ++b.late2;
          else if (frames_late >= 3)
            ++b.late3;
        });
        m_kept_serial[bit] = s;
        m_kept_reads[bit] = 1;
        m_kept_play[bit] = play;
      }
      else if (down)
      {
        // The same press, seen by one more kept read.
        if (m_kept_serial[bit] == s && m_kept_reads[bit] < 250)
          ++m_kept_reads[bit];
      }
      else
      {
        lost = s - a;
      }
      if (lost != 0)
      {
        Both([&](InputBlock& b) {
          if (!play)
          {
            b.notplay_L += lost;
            return;
          }
          b.L += lost;
          b.lost_by_bit[static_cast<std::size_t>(bit)] += lost;
        });
      }
      m_acct[bit] = s;
    }
    if (only_set)
    {
      m_need_reset = false;
      m_pending_n = 0;
    }
    else if (play && m_have_kept_raw)
    {
      const u64 edges = static_cast<u64>(
          std::popcount(static_cast<unsigned>(raw & static_cast<u16>(~m_kept_raw))));
      Both([edges](InputBlock& b) { b.B_raw += edges; });
    }
    m_kept_raw = raw;
    m_have_kept_raw = true;
  }
  else
  {
    m_have_kept_raw = false;
  }
  // The pad the session was offered (after the shortcut filter), watched or not.
  const u16 pad = static_cast<u16>(p.pad_buttons & BUTTON_MASK);
  bool marker = false;
  if (m_have_kept)
  {
    const u16 fresh = static_cast<u16>(pad & static_cast<u16>(~m_kept_pad));
    if (play && fresh != 0)
    {
      const u64 edges = static_cast<u64>(std::popcount(static_cast<unsigned>(fresh)));
      Both([edges](InputBlock& b) { b.B_pad += edges; });
    }
    marker = (fresh & BUTTON_DPAD_DOWN) != 0;
  }
  m_kept_pad = pad;
  m_have_kept = true;
  m_kept_in_play = p.in_play;
  m_kept_time_ns = p.time_ns;
  m_iv_longest_gap_ms = 0;
  m_iv_cause = -1;
  // A D-pad DOWN press closes the block (the press itself stays in the block it ends); the new
  // block opens once this read's lost presses are filed.
  if (marker && (!m_have_marker || p.time_ns - m_marker_ns >= BLOCK_MIN_NS))
  {
    m_have_marker = true;
    m_marker_ns = p.time_ns;
    m_switch_block = true;
  }
}

void InputAccount::Drain(const ReadSample& cur)
{
  const WatchCopy& w = cur.watch;
  if (!m_drain_live || w.finished_serial < m_drained)
  {
    m_drained = w.finished_serial;
    m_drain_live = true;
    return;
  }
  u32 fresh = w.finished_serial - m_drained;
  if (fresh > FINISHED_RING)
  {
    // The ring overran between two reads: those presses keep their counts (A, K, L come from the
    // press numbers), only their held time and cause are not known.
    const u64 gone = fresh - FINISHED_RING;
    Both([gone](InputBlock& b) { b.detail_unknown += gone; });
    fresh = static_cast<u32>(FINISHED_RING);
  }
  for (u32 i = 0; i < fresh; ++i)
  {
    const u32 k = w.finished_serial - fresh + 1 + i;
    const FinishedPress& e = w.finished[(k - 1) % FINISHED_RING];
    if (e.bit >= 16)
      continue;
    const s64 held = std::max<s64>(0, e.up_ns - e.down_ns);
    if (cur.in_play)
    {
      const s64 last_up = m_last_up_ns[e.bit];
      Both([&](InputBlock& b) {
        ++b.held[ClassOf(HELD_EDGES_NS, held)];
        if (b.shortest_held_ns < 0 || held < b.shortest_held_ns)
          b.shortest_held_ns = held;
        if (last_up != 0)
          ++b.repress[ClassOf(REPRESS_EDGES_NS, std::max<s64>(0, e.down_ns - last_up))];
      });
    }
    m_last_up_ns[e.bit] = e.up_ns;
    if (m_pending_n < m_pending.size())
      m_pending[m_pending_n++] = e;
    else
      Both([](InputBlock& b) { ++b.detail_unknown; });
  }
  m_drained = w.finished_serial;
}

void InputAccount::Resolve()
{
  if (m_need_reset)
    return;
  std::size_t keep = 0;
  for (std::size_t i = 0; i < m_pending_n; ++i)
  {
    const FinishedPress e = m_pending[i];
    if (e.serial > m_acct[e.bit])
    {
      m_pending[keep++] = e;
      continue;
    }
    ResolveOne(e);
  }
  m_pending_n = keep;
}

void InputAccount::ResolveOne(const FinishedPress& e)
{
  const s64 held = std::max<s64>(0, e.up_ns - e.down_ns);
  if (e.serial == m_kept_serial[e.bit])
  {
    if (!m_kept_play[e.bit])
      return;
    const std::size_t frames =
        static_cast<std::size_t>(std::clamp<s64>((held + FRAME_NS - 1) / FRAME_NS, 1, 4)) - 1;
    const std::size_t reads =
        static_cast<std::size_t>(std::clamp<int>(m_kept_reads[e.bit], 1, 4)) - 1;
    Both([frames, reads](InputBlock& b) { ++b.held_by_kept[frames][reads]; });
    return;
  }
  if (!m_settle_play)
    return;
  const bool dropped_saw = m_dropped_saw[e.bit] == e.serial;
  Both([&](InputBlock& b) {
    ++b.lost_held[ClassOf(HELD_EDGES_NS, held)];
    if (m_settle_interval_ns >= 0)
      ++b.lost_gap[ClassOf(LOST_GAP_EDGES_NS, m_settle_interval_ns)];
    ++b.lost_cause[static_cast<std::size_t>(m_settle_cause)];
    if (dropped_saw)
      ++b.lost_dropped_saw;
  });
}

// ---------------------------------------------------------------------------------------------
// FlickAccount
// ---------------------------------------------------------------------------------------------

void FlickAccount::Trace(s64 time_ns, u8 raw_x)
{
  const int off = static_cast<int>(raw_x) - m_origin;
  const bool out = off > FLICK_NEUTRAL || off < -FLICK_NEUTRAL;
  const int dir = off > 0 ? 1 : -1;
  if (!out)
    m_after_loss = false;
  if (m_open >= 0)
  {
    Excursion& e = m_exc[static_cast<std::size_t>(m_open)];
    if (!out || dir != e.dir)
    {
      e.open = false;
      e.ended = true;
      e.end_ns = time_ns;
      m_open = -1;
    }
  }
  if (out && m_open < 0)
  {
    const std::size_t slot = m_next_id % m_exc.size();
    Excursion& e = m_exc[slot];
    e = Excursion{};
    e.id = m_next_id++;
    e.open = true;
    e.finalized = false;
    e.unknown = m_after_loss;
    e.dir = dir;
    e.leave_ns = time_ns;
    m_open = static_cast<int>(slot);
  }
  if (m_open >= 0)
  {
    Excursion& e = m_exc[static_cast<std::size_t>(m_open)];
    const int size = off < 0 ? -off : off;
    e.peak = std::max(e.peak, size);
    for (std::size_t i = 0; i < FLICK_LEVELS.size(); ++i)
    {
      if (!e.reached[i] && size >= FLICK_LEVELS[i])
      {
        e.reached[i] = true;
        e.reach_ns[i] = time_ns;
      }
    }
  }
}

void FlickAccount::TraceLost()
{
  Both([](FlickBlock& b) { ++b.trace_lost; });
  if (m_open >= 0)
    m_exc[static_cast<std::size_t>(m_open)].unknown = true;
  m_after_loss = true;
}

void FlickAccount::Read(const FlickRead& read, bool prev_kept)
{
  if (prev_kept && m_have_prev)
    KeptSample(m_prev);
  // The origin the game sees: the raw X Input() returned less the centred X of the same read
  // (not when the centred value may have been clamped).
  if (read.watched && read.centred_x > -100 && read.centred_x < 100)
  {
    const int origin = static_cast<int>(read.raw_x) - static_cast<int>(read.centred_x);
    if (!m_origin_known)
    {
      m_origin_known = true;
      m_origin = origin;
    }
    else if (origin != m_origin)
    {
      Both([](FlickBlock& b) { ++b.origin_changes; });
      m_origin = origin;
    }
  }
  const int origin_now = m_origin_known ? m_origin : -1;
  Both([origin_now](FlickBlock& b) { b.origin_x = origin_now; });
  m_prev.read = read;
  m_prev.label = m_open >= 0 ? m_exc[static_cast<std::size_t>(m_open)].id : 0;
  m_have_prev = true;
}

void FlickAccount::ReadWatch(const ReadSample& sample, bool prev_kept)
{
  FlickRead read;
  read.time_ns = sample.time_ns;
  read.in_play = sample.in_play;
  read.centred_x = sample.centred_x;
  if (!sample.watched)
  {
    m_trace_live = false;
    Read(read, prev_kept);
    return;
  }
  const WatchCopy& w = sample.watch;
  read.watched = true;
  read.raw_x = w.read_stick_x;
  bool started = false;
  if (!m_trace_live || sample.chan != m_chan || w.read_trace_serial < m_fed)
  {
    started = true;
    // A first read or another controller: the trace starts here, with nothing known before it.
    m_trace_live = true;
    m_chan = sample.chan;
    m_fed = w.read_trace_serial;
    if (m_open >= 0)
      m_exc[static_cast<std::size_t>(m_open)].unknown = true;
    m_after_loss = true;
  }
  else
  {
    const u32 upto = w.read_trace_serial;
    const u32 oldest =
        w.trace_serial > TRACE_RING ? w.trace_serial - static_cast<u32>(TRACE_RING) + 1 : 1;
    u32 from = m_fed + 1;
    if (from < oldest)
    {
      TraceLost();
      from = oldest;
    }
    for (u32 k = from; k <= upto && k != 0; ++k)
      Trace(w.trace_ns[(k - 1) % TRACE_RING], w.trace_x[(k - 1) % TRACE_RING]);
    m_fed = upto;
  }
  Read(read, prev_kept);
  // Where the trace starts, the read itself says where the stick is: the adapter writes a trace
  // entry only when the raw X changes, so a stick at rest would never clear "after a loss" and
  // the first flick after it would not be filed. Neutral against the origin now known: the next
  // excursion is known from its start. (Out of neutral, or no origin yet: it stays unknown.)
  if (started && m_origin_known)
  {
    const int off = static_cast<int>(read.raw_x) - m_origin;
    if (off <= FLICK_NEUTRAL && off >= -FLICK_NEUTRAL)
    {
      m_after_loss = false;
      if (m_open >= 0)
      {
        // An excursion left open by the trace before this start (already marked unknown) is over.
        Excursion& e = m_exc[static_cast<std::size_t>(m_open)];
        e.open = false;
        e.ended = true;
        e.end_ns = read.time_ns;
        m_open = -1;
      }
    }
  }
}

void FlickAccount::End(bool prev_kept)
{
  if (prev_kept && m_have_prev)
    KeptSample(m_prev);
  m_have_prev = false;
}

void FlickAccount::KeptSample(const Remembered& p)
{
  const s64 t = p.read.time_ns;
  Excursion* e = nullptr;
  if (p.label != 0)
  {
    for (Excursion& each : m_exc)
    {
      if (each.id == p.label && !each.finalized)
        e = &each;
    }
  }
  if (e)
  {
    if (!e->unknown)
    {
      // Two kept samples inside one flick, before the kept samples reached level 64: how far
      // apart (an even reader's are one frame apart).
      if (e->have_last_kept && !e->kept_reached[FLICK_LEVEL_64] && p.read.in_play)
      {
        const s64 apart = t - e->last_kept_ns;
        if (apart * 2 < FRAME_NS)
          Both([](FlickBlock& b) { ++b.level[FLICK_LEVEL_64].close; });
        else if (apart * 2 > FRAME_NS * 3)
          Both([](FlickBlock& b) { ++b.level[FLICK_LEVEL_64].far_apart; });
      }
      const int size = p.read.centred_x < 0 ? -static_cast<int>(p.read.centred_x) :
                                              static_cast<int>(p.read.centred_x);
      for (std::size_t i = 0; i < FLICK_LEVELS.size(); ++i)
      {
        if (e->kept_reached[i])
          continue;
        if (size < FLICK_LEVELS[i])
        {
          ++e->tilt[i];
          continue;
        }
        e->kept_reached[i] = true;
        if (e->reached[i] && p.read.in_play)
          File(i, *e);
      }
    }
    e->seen = true;
    e->have_last_kept = true;
    e->last_kept_ns = t;
  }
  // Excursions that ended at or before this kept read: what never reached the session.
  for (Excursion& each : m_exc)
  {
    if (each.id != 0 && each.ended && !each.finalized && each.end_ns <= t)
      Finalize(each, p.read.in_play);
  }
}

void FlickAccount::File(std::size_t level, const Excursion& e)
{
  const s64 ms_ns = std::max<s64>(0, e.reach_ns[level] - e.leave_ns);
  const s64 whole = ms_ns / FRAME_NS;
  const s64 ceiling = (ms_ns + FRAME_NS - 1) / FRAME_NS;
  const u32 got = e.tilt[level];
  const std::size_t made_class = static_cast<std::size_t>(std::min<s64>(whole, 3));
  const std::size_t got_class = static_cast<std::size_t>(std::min<u32>(got, 3));
  const bool left = e.dir < 0;
  Both([&](FlickBlock& b) {
    FlickLevelStats& s = b.level[level];
    ++s.flicks;
    ++(left ? s.left : s.right);
    ++s.table[made_class][got_class];
    if (static_cast<s64>(got) > ceiling)
      ++s.slowed_strict;
    if (static_cast<s64>(got) < whole)
      ++s.quick_strict;
    s.got_sum += got;
    s.made_ns_sum += ms_ns;
    ++s.ms_class[ClassOf(FLICK_MS_EDGES_NS, ms_ns)];
    s.ms_max_ns = std::max(s.ms_max_ns, ms_ns);
  });
}

void FlickAccount::Finalize(Excursion& e, bool in_play)
{
  e.finalized = true;
  if (e.unknown || !in_play)
    return;
  Both([&e](FlickBlock& b) {
    ++b.excursions;
    if (e.peak < FLICK_LEVELS[0])
      ++b.small;
    for (std::size_t i = 0; i < FLICK_LEVELS.size(); ++i)
    {
      if (!e.reached[i] || e.kept_reached[i])
        continue;
      ++(e.seen ? b.level[i].never : b.level[i].unseen);
    }
  });
}

// =============================================================================================
// Glue (game thread)
// =============================================================================================
namespace
{
using Clock = std::chrono::steady_clock;
constexpr u64 WINDOW_FRAMES = 1800;
// The first window line comes early (a short or killed fight still leaves one); the next ones at
// 1800, 3600, ... as before.
constexpr u64 FIRST_WINDOW_FRAMES = 600;
constexpr u64 COST_EVERY = 64;

s64 Ns(Clock::time_point at)
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();
}

s64 NowNs()
{
  return Ns(Clock::now());
}

double Ms(s64 ns)
{
  return static_cast<double>(ns) / 1e6;
}

double AvgMs(s64 sum_ns, u64 n)
{
  return n ? static_cast<double>(sum_ns) / 1e6 / static_cast<double>(n) : 0.0;
}

struct CostMeter
{
  u64 n = 0;
  s64 sum_ns = 0;
  s64 max_ns = 0;
  void Add(s64 ns)
  {
    ++n;
    sum_ns += ns;
    max_ns = std::max(max_ns, ns);
  }
  s64 Avg() const { return n ? sum_ns / static_cast<s64>(n) : 0; }
};

// --- S5 round 2 (A5, C11): the PC's state. Read ONLY where an S5 line is printed (header, window
// lines, the cost line at the fight's end), never per frame. The three functions that call
// Windows are defined at the end of this file, after its own #include <windows.h>, so that no
// Windows macro reaches the code above them. Game thread.
struct PcSample
{
  bool ok = false;        // false: not a Windows build, or a call failed (the keys print "na")
  u64 idle_100ns = 0;     // GetSystemTimes: idle time of all logical processors, summed
  u64 total_100ns = 0;    // GetSystemTimes: kernel (which holds idle) + user, summed
  u64 proc_100ns = 0;     // GetProcessTimes: this process, kernel + user
  u64 thread_100ns = 0;   // GetThreadTimes: the calling (CPU) thread, kernel + user
  u32 page_faults = 0;    // GetProcessMemoryInfo: PageFaultCount (wraps at 32 bits)
  u64 avail_mb = 0;       // GlobalMemoryStatusEx: physical memory free now
};
PcSample ReadPc();
// "affinity=<hex> affinity_of=<hex> priority=<hex with 0x>" of this process, or the three as "na".
std::string PcLayoutText();
// "exe=<first 12 of the exe file's SHA-1> exe_name=<file name>". HEAVY (reads and hashes the whole
// exe): only ever called on its own thread, once per boot (StartExeIdent).
std::string ComputeExeText();

// The exe's identity is worked out once per boot on a thread of its own, so the game thread never
// waits for it: 0 not started, 1 running, 2 ready. The text is written before 2 is stored and
// only read after 2 is seen. Never freed (a detached thread may outlive the statics).
std::atomic<int> s_exe_state{0};
std::string* const s_exe_text = new std::string;

// Nothing may leave the helper thread as an exception (that would end the game through
// std::terminate, and this is logging only): a failure to read, to allocate or to start the
// thread leaves the text empty, and ExeText() then prints exe=unknown.
void StartExeIdent()
{
  int expected = 0;
  if (!s_exe_state.compare_exchange_strong(expected, 1))
    return;
  try
  {
    std::thread([] {
      try
      {
        *s_exe_text = ComputeExeText();
      }
      catch (...)
      {
        s_exe_text->clear();  // does not throw
      }
      s_exe_state.store(2, std::memory_order_release);
    }).detach();
  }
  catch (...)
  {
    // The thread could not be started: nothing else writes the text, it stays empty.
    s_exe_state.store(2, std::memory_order_release);
  }
}

std::string ExeText()
{
  StartExeIdent();
  if (s_exe_state.load(std::memory_order_acquire) != 2)
    return "exe=pending exe_name=pending";
  if (s_exe_text->empty())
    return "exe=unknown exe_name=unknown";
  return *s_exe_text;
}

// The least of three timings of SpinWork(SPIN_STEPS): how fast this core runs plain host code
// right now, with no guest code in it. Six clock reads, about 30 us in all.
s64 SpinNs()
{
  static volatile u64 s_sink = 0;
  volatile u32 steps_now = SPIN_STEPS;  // read through a volatile: the loop cannot be folded away
  s64 least = 0;
  for (int i = 0; i < 3; ++i)
  {
    const u32 steps = steps_now;
    const s64 from = NowNs();
    const u64 value = SpinWork(steps);
    const s64 took = NowNs() - from;
    s_sink = value;
    if (i == 0 || took < least)
      least = took;
  }
  return least;
}

// The PC state keys. Times are totals since the fight's start (0 in the header); avail_mb and
// spin_ns are as they stand now.
std::string PcStateText(const PcSample& base)
{
  const s64 spin_ns = SpinNs();
  const PcSample now = ReadPc();
  if (!now.ok || !base.ok)
  {
    return fmt::format("pc_idle_ms=na pc_total_ms=na proc_cpu_ms=na thread_cpu_ms=na "
                       "page_faults=na avail_mb=na spin_ns={}",
                       spin_ns);
  }
  const auto ms = [](u64 from, u64 to) { return static_cast<double>(RiseU(from, to)) / 1e4; };
  return fmt::format("pc_idle_ms={:.1f} pc_total_ms={:.1f} proc_cpu_ms={:.1f} "
                     "thread_cpu_ms={:.1f} page_faults={} avail_mb={} spin_ns={}",
                     ms(base.idle_100ns, now.idle_100ns), ms(base.total_100ns, now.total_100ns),
                     ms(base.proc_100ns, now.proc_100ns),
                     ms(base.thread_100ns, now.thread_100ns),
                     static_cast<u32>(now.page_faults - base.page_faults), now.avail_mb, spin_ns);
}

struct Glue
{
  Core::System* system = nullptr;
  u32 fight = 0;
  int seat = 0;
  int start_frame = 0;
  int last_frame = 0;
  u64 next_window = FIRST_WINDOW_FRAMES;
  FrameAccount frames;
  InputAccount input;
  FlickAccount flicks;
  ReadSample sample;  // scratch for NoteRead
  s64 session_ns = 0;
  s64 hook_ns = 0;
  u32 hold_events = 0;
  // The session's counts at the fight's start and as last seen (the session can end first).
  Orca::Net::Stats stats_base;
  Orca::Net::Stats stats_last;
  Orca::Net::Step5Counts s5_base;
  Orca::Net::Step5Counts s5_last;
  int delay_last = 0;
  PadEdges edges_base;
  u64 passes = 0;
  u64 reads = 0;
  CostMeter frame_cost;
  CostMeter input_cost;
  u64 input_cost_max_at = 0;  // S5 round 2 (C7): the read (0-based, of this fight) of input_cost.max_ns
  PcSample pc_base;           // S5 round 2 (A5): the PC's counters at the fight's start
  u32 lines = 0;
  double print_ms_max = 0;
};

std::unique_ptr<Glue> s_glue;
bool s_open = false;
u32 s_fight_ordinal = 0;
std::atomic<u64> s_adapter_cost_n{0};
std::atomic<s64> s_adapter_cost_ns{0};

// One steady_clock read's cost, measured once per boot.
int ClockReadNs()
{
  static const int ns = [] {
    constexpr int READS = 1000;
    const auto from = Clock::now();
    auto last = from;
    for (int i = 0; i < READS; ++i)
      last = Clock::now();
    return static_cast<int>(Ns(last) - Ns(from)) / READS;
  }();
  return ns;
}

Counters ReadCounters(const Glue& g)
{
  Counters c = ReadStep5Counters(*g.system);
  c.hook_ns = g.hook_ns;
  c.session_ns = g.session_ns;
  // S5 round 2 (A7): the glue's own copy of the session's count, as of the newest boundary end
  // (NoteSession). A checksum is made inside a boundary's session step, so the stamps at the
  // two boundary entries that bound a shown frame differ exactly when one was made in it.
  c.checksums = static_cast<u32>(std::max(g.stats_last.checksums_made, 0));
  return c;
}

int Diff(int now, int base)
{
  return now >= base ? now - base : now;
}

u64 DiffU(u64 now, u64 base)
{
  return now >= base ? now - base : now;
}

// A value with no spaces in it (the lines are parsed as key=value).
std::string NoSpaces(std::string text)
{
  for (char& c : text)
  {
    if (c == ' ' || c == '\t' || c == '|' || c == '=')
      c = '_';
  }
  return text.empty() ? std::string("none") : text;
}

std::string UtcNow()
{
  const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  char text[32] = {};
  std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return text;
}

template <typename Range>
std::string Join(const Range& values, char separator = ',')
{
  std::string text;
  for (const auto& value : values)
  {
    if (!text.empty())
      text += separator;
    text += fmt::format("{}", value);
  }
  return text;
}

template <std::size_t N>
std::string JoinTable(const std::array<std::array<u64, N>, N>& table)
{
  std::string text;
  for (const auto& row : table)
  {
    if (!text.empty())
      text += '/';
    text += Join(row);
  }
  return text;
}

void Print(Glue& g, const std::string& line)
{
  ++g.lines;
  NOTICE_LOG_FMT(ROLLBACK, "{}", line);
}

std::string Ident(const Glue& g)
{
  return fmt::format("fight={} seat={}", g.fight, g.seat);
}

std::string IdentFrames(const Glue& g, int end_frame)
{
  return fmt::format("fight={} seat={} frames={}-{}", g.fight, g.seat, g.start_frame, end_frame);
}

constexpr std::array<const char*, DEPTH_CLASSES> DEPTH_NAMES = {"0", "1", "2", "3", "4-5", "6+"};
constexpr const char* EDGES_TEXT = "1,2,3,4,5,6,7,8,9,10,12,14,16.7,20,25,33,50,100";

u64 CleanFrames(const FrameAccount& frames)
{
  u64 n = 0;
  for (std::size_t d = 0; d < DEPTH_CLASSES; ++d)
    n += frames.Clean(d).n;
  return n;
}

u64 RollbackFrames(const FrameAccount& frames)
{
  u64 n = 0;
  for (std::size_t d = 1; d < DEPTH_CLASSES; ++d)
    n += frames.PlayByDepth(d);
  return n;
}

u64 RollbackLate(const FrameAccount& frames)
{
  u64 n = 0;
  for (std::size_t d = 1; d < DEPTH_CLASSES; ++d)
    n += frames.PlayLateByDepth(d);
  return n;
}

u64 NotDelivered64(const FlickBlock& b)
{
  return b.level[FLICK_LEVEL_64].never + b.level[FLICK_LEVEL_64].unseen;
}

// The 20 averaged parts of a bucket, "n=... interval=... ... to_live=...".
std::string PartsText(const FrameBucket& b)
{
  static constexpr std::array<std::pair<const char*, Part>, 20> KEYS = {{
      {"interval", P_INTERVAL},
      {"sleep", P_SLEEP},
      {"peerwait", P_PEERWAIT},
      {"work", P_WORK},
      {"looptop", P_LOOPTOP},
      {"boundary", P_BOUNDARY},
      {"session", P_SESSION},
      {"save", P_SAVE},
      {"load", P_LOAD},
      {"session_other", P_SESSION_OTHER},
      {"boundary_other", P_BOUNDARY_OTHER},
      {"rerun_guest", P_RERUN_GUEST},
      {"game", P_GAME},
      {"hook", P_HOOK},
      {"jit", P_JIT},
      {"sound", P_SOUND},
      {"cow", P_COW},
      {"gpuwait", P_GPUWAIT},
      {"guest", P_GUEST},
      {"to_live", P_TO_LIVE},
  }};
  std::string text = fmt::format("n={}", b.n);
  for (const auto& [key, part] : KEYS)
    text += fmt::format(" {}={:.3f}", key, AvgMs(b.sum_ns[part], b.n));
  return text;
}

double NsPerCycle(s64 ns, u64 cycles)
{
  return cycles ? static_cast<double>(ns) / static_cast<double>(cycles) : 0.0;
}

// Keys added 2026-12-24 (s5m-plan L2), per frame like the parts.
std::string FifoText(const FrameBucket& b)
{
  return fmt::format("fifo={:.3f} guest_less_fifo={:.3f}", AvgMs(b.sum_ns[P_FIFO], b.n),
                     AvgMs(b.sum_ns[P_GUEST_LESS_FIFO], b.n));
}

// Keys added 2026-12-24 (s5m-plan L3) to the lines of frames with a rollback inside. busy_mcyc
// and guest_ns_per_cycle are of the LIVE guest span (as in the depth=0 line); the rerun_ keys
// are of the re-run spans: rerun_busy_mcyc a total like busy_mcyc, rerun_code = rerun_guest less
// rerun_hook, rerun_jit, rerun_sound, rerun_cow and rerun_gpuwait (what guest is to game), per
// frame like rerun_jit; rerun_ns_per_cycle = rerun_code / rerun busy cycles; rerun_fifo is
// inside rerun_code.
std::string RerunText(const FrameBucket& b)
{
  return fmt::format(
      "busy_mcyc={:.3f} guest_ns_per_cycle={:.3f} {} rerun_busy_mcyc={:.3f} rerun_code={:.3f} "
      "rerun_code_per_pass={:.3f} rerun_ns_per_cycle={:.3f} rerun_hook={:.3f} "
      "rerun_gpuwait={:.3f} rerun_fifo={:.3f}",
      static_cast<double>(b.busy_cycles) / 1e6, NsPerCycle(b.sum_ns[P_GUEST], b.busy_cycles),
      FifoText(b), static_cast<double>(b.rerun_busy_cycles) / 1e6,
      AvgMs(b.sum_ns[P_RERUN_CODE], b.n), AvgMs(b.sum_ns[P_RERUN_CODE], b.passes),
      NsPerCycle(b.sum_ns[P_RERUN_CODE], b.rerun_busy_cycles),
      AvgMs(b.sum_ns[P_RERUN_HOOK], b.n), AvgMs(b.sum_ns[P_RERUN_GPUWAIT], b.n),
      AvgMs(b.sum_ns[P_RERUN_FIFO], b.n));
}

// Keys added in S5 round 2 (A7) to each clean line: the frames of the class inside which a
// desync checksum was made (about one a second). They are IN n, work, late and every other
// number of the line; cksum_work is their own work, ms per such frame, average. So "late without
// the once-a-second frame" = late - cksum_late.
std::string CksumText(const FrameBucket& b)
{
  return fmt::format("cksum_n={} cksum_work={:.3f} cksum_late={}", b.cksum_n,
                     AvgMs(b.cksum_work_ns, b.cksum_n), b.cksum_late);
}

// `at_end`: the window line printed as the first of the fight's end lines (S5 round 2, C4).
void PrintWindow(Glue& g, int end_frame, bool at_end)
{
  const FrameAccount& f = g.frames;
  const InputBlock& in = g.input.BlockStats(0);
  const FlickBlock& fl = g.flicks.BlockStats(0);
  s64 clean_work_ns = 0;
  u64 clean_late = 0;
  for (std::size_t d = 0; d < DEPTH_CLASSES; ++d)
  {
    clean_work_ns += f.Clean(d).sum_ns[P_WORK];
    clean_late += f.Clean(d).late;
  }
  const std::string presses =
      in.watched_reads > 0 ? fmt::format("A={} K={} L={}", in.A(), in.K, in.L) :
                             std::string("A=not_watched K=0 L=0");
  // Totals of the clean frames (in play, no tag), every passes class together, and work and
  // frames by passes class 0, 1, 2, 3, 4 and more: two window lines subtracted give a stretch
  // of the fight, part by part.
  std::array<s64, P_COUNT> sum_ns{};
  u64 busy_cycles = 0;
  u64 rerun_busy_cycles = 0;
  u64 clean_passes = 0;
  u64 clean_loads = 0;
  std::array<s64, 5> work_by_passes{};
  std::array<u64, 5> n_by_passes{};
  for (std::size_t d = 0; d < DEPTH_CLASSES; ++d)
  {
    const FrameBucket& b = f.Clean(d);
    for (std::size_t p = 0; p < P_COUNT; ++p)
      sum_ns[p] += b.sum_ns[p];
    busy_cycles += b.busy_cycles;
    rerun_busy_cycles += b.rerun_busy_cycles;
    clean_passes += b.passes;
    clean_loads += b.loads;
    const std::size_t c = std::min<std::size_t>(d, work_by_passes.size() - 1);
    work_by_passes[c] += b.sum_ns[P_WORK];
    n_by_passes[c] += b.n;
  }
  std::string work_text;
  for (const s64 ns : work_by_passes)
  {
    if (!work_text.empty())
      work_text += ',';
    work_text += fmt::format("{:.1f}", Ms(ns));
  }
  std::string line = fmt::format(
      "S5 window v1: {} | totals since the fight's start, printed at 600 shown frames, at "
      "every 1800 so a game that dies still leaves numbers, and once more at the fight's end "
      "(the key end is 1 on that one) | shown={} play={} clean={} "
      "clean_work_ms={:.1f} clean_late={} rb_frames={} passes={} rb_late={} tagged={} "
      "io_ms={:.1f} {} flicks64={} slowed_strict64={} not_delivered64={}",
      IdentFrames(g, end_frame), f.Shown(), f.InPlay(), CleanFrames(f), Ms(clean_work_ns),
      clean_late, RollbackFrames(f), f.PassesTotal(), RollbackLate(f), f.Tagged().n,
      Ms(f.TaggedIoNs()), presses, fl.level[FLICK_LEVEL_64].flicks,
      fl.level[FLICK_LEVEL_64].slowed_strict, NotDelivered64(fl));
  line += fmt::format(
      " | clean frames only, totals (ms; mcyc is million busy cycles): guest_ms={:.1f} "
      "busy_mcyc={:.3f} save_ms={:.1f} load_ms={:.1f} rerun_guest_ms={:.1f} fifo_ms={:.1f} "
      "rerun_code_ms={:.1f} rerun_busy_mcyc={:.3f} clean_passes={} clean_loads={} "
      "work_by_passes_0,1,2,3,4plus={} n_by_passes_0,1,2,3,4plus={}",
      Ms(sum_ns[P_GUEST]), static_cast<double>(busy_cycles) / 1e6, Ms(sum_ns[P_SAVE]),
      Ms(sum_ns[P_LOAD]), Ms(sum_ns[P_RERUN_GUEST]), Ms(sum_ns[P_FIFO]),
      Ms(sum_ns[P_RERUN_CODE]), static_cast<double>(rerun_busy_cycles) / 1e6, clean_passes,
      clean_loads, work_text, Join(n_by_passes));
  // S5 round 2 (A4): the pacing of the same clean frames, totals: interval = sleep + peerwait +
  // io + work. A copy with no spare time shows as sleep_ms near 0 in a window.
  line += fmt::format(" interval_ms={:.1f} sleep_ms={:.1f} peerwait_ms={:.1f}",
                      Ms(sum_ns[P_INTERVAL]), Ms(sum_ns[P_SLEEP]), Ms(sum_ns[P_PEERWAIT]));
  // S5 round 2 (A5, C4): the PC's state, read here because a line is printed here.
  line += fmt::format(
      " | this PC, totals since the fight's start (pc_ is all logical processors summed, "
      "thread_cpu_ms is the CPU thread; avail_mb and spin_ns are as they stand now; spin_ns is "
      "a fixed loop of host code, the least of three timings): {} end={}",
      PcStateText(g.pc_base), at_end ? 1 : 0);
  Print(g, line);
}

void PrintHeader(Glue& g)
{
  const Orca::Net::DirectSummary direct = Orca::Online::Direct();
  const char* const link = direct.transport == 1 ? "direct" : direct.transport == 2 ? "turn" :
                                                                                      "relay";
  Print(g, fmt::format(
               "S5 header v1: {} start_frame={} utc={} build={} | one per fight; this PC is in "
               "the \"Identity: PC:\" line of this boot; every ms value in S5 lines is per PC, "
               "counts in \"S5 shared\" must equal the other PC's | other_copies={} backend={} "
               "dual_core={} link={} round_trip_ms={} input_delay={} read_hold={} "
               "hold_frames={} set_hash_every={} cost_profile={} clock_read_ns={} | S5 round 2: "
               "the exe (first 12 of its SHA-1; pending until a helper thread has read the "
               "file: the cost line at the fight's end has it too) and this process as they "
               "are at the fight's start: {} {} | this PC (times count from here, so they are "
               "0 in this line; avail_mb and spin_ns are as they stand now): {}",
               Ident(g), g.start_frame, UtcNow(), NoSpaces(Common::GetScmDescStr()),
               Diag::OtherCopies(), NoSpaces(Config::Get(Config::MAIN_GFX_BACKEND)),
               Config::Get(Config::MAIN_CPU_THREAD) ? 1 : 0, link, Orca::Online::RoundTripMs(),
               OnlineMatch::CurrentDelay(), Orca::ReadHoldOn() ? 1 : 0, Orca::ReadHoldFrames(),
               Step5SetHashEvery(), Diag::CostProfile() ? 1 : 0, ClockReadNs(), ExeText(),
               PcLayoutText(), PcStateText(g.pc_base)));
}

void PrintFrames(Glue& g, int end_frame)
{
  const FrameAccount& f = g.frames;
  for (std::size_t d = 0; d < DEPTH_CLASSES; ++d)
  {
    const FrameBucket& b = f.Clean(d);
    if (b.n == 0)
      continue;
    const std::string hist = fmt::format("edges={} work_hist={}", EDGES_TEXT, Join(b.work_hist));
    if (d == 0)
    {
      Print(g, fmt::format(
                   "S5 frames v1: {} kind=clean depth=0 | shown frames in play with no tag and "
                   "no rollback inside; ms per frame, average; work = interval - sleep - "
                   "peerwait = looptop + boundary + rerun_guest + game; fifo (reading the "
                   "game's draw commands on the CPU thread) is inside guest | {} | "
                   "work_max={:.1f} late={} off4={} peer_n={} clamped={} passes={} loads={} "
                   "busy_mcyc={:.3f} guest_ns_per_cycle={:.3f} {} {} | {} guest_hist={}",
                   IdentFrames(g, end_frame), PartsText(b), Ms(b.work_max_ns), b.late, b.off4,
                   b.peer_n, b.clamped, b.passes, b.loads,
                   static_cast<double>(b.busy_cycles) / 1e6,
                   NsPerCycle(b.sum_ns[P_GUEST], b.busy_cycles), FifoText(b), CksumText(b), hist,
                   Join(b.guest_hist)));
      continue;
    }
    Print(g, fmt::format(
                 "S5 frames v1: {} kind=clean depth={} | shown frames in play with no tag and a "
                 "rollback of {} re-run frames inside; ms per frame, average | {} | "
                 "work_max={:.1f} late={} off4={} peer_n={} clamped={} passes={} loads={} "
                 "rerun_guest_per_pass={:.3f} load_per_load={:.3f} to_live_max={:.1f} "
                 "rerun_jit={:.3f} rerun_sound={:.3f} rerun_cow={:.3f} {} {} | {}",
                 IdentFrames(g, end_frame), DEPTH_NAMES[d], DEPTH_NAMES[d], PartsText(b),
                 Ms(b.work_max_ns), b.late, b.off4, b.peer_n, b.clamped, b.passes, b.loads,
                 AvgMs(b.sum_ns[P_RERUN_GUEST], b.passes), AvgMs(b.sum_ns[P_LOAD], b.loads),
                 Ms(b.to_live_max_ns), AvgMs(b.sum_ns[P_RERUN_JIT], b.n),
                 AvgMs(b.sum_ns[P_RERUN_SOUND], b.n), AvgMs(b.sum_ns[P_RERUN_COW], b.n),
                 RerunText(b), CksumText(b), hist));
  }
  const FrameBucket& np = f.NotPlay();
  Print(g, fmt::format(
               "S5 frames v1: {} kind=notplay | shown fight frames outside play (load, "
               "countdown, end; guard windows are here); not in any play number | n={} "
               "work={:.3f} work_max={:.1f} late={} passes={}",
               IdentFrames(g, end_frame), np.n, AvgMs(np.sum_ns[P_WORK], np.n),
               Ms(np.work_max_ns), np.late, np.passes));
  const FrameBucket& tg = f.Tagged();
  const TagStat& io = f.TagStats(0);
  const TagStat& hold = f.TagStats(1);
  const TagStat& sethash = f.TagStats(2);
  const TagStat& jit = f.TagStats(3);
  const TagStat& print = f.TagStats(4);
  const TagStat& catchup = f.TagStats(5);
  const TagStat& lng = f.TagStats(6);
  std::string line = fmt::format(
      "S5 tagged v1: {} | shown in-play frames kept OUT of the clean numbers, by "
      "reason (a frame can have several): these are not slow frames of the game | "
      "total={} io_n={} io_wait_ms={:.1f} io_work_max={:.1f} hold_n={} "
      "hold_work_ms={:.1f} hold_work_max={:.1f} hold_late={} sethash_n={} jit_n={} "
      "jit_work_max={:.1f} print_n={} print_work_max={:.1f} catchup_n={} long_n={} | "
      "all tagged: work_ms={:.1f} late={}",
      IdentFrames(g, end_frame), tg.n, io.n, Ms(f.TaggedIoNs()), Ms(io.work_max_ns), hold.n,
      Ms(hold.work_ns), Ms(hold.work_max_ns), hold.late, sethash.n, jit.n, Ms(jit.work_max_ns),
      print.n, Ms(print.work_max_ns), catchup.n, lng.n, Ms(tg.sum_ns[P_WORK]), tg.late);
  // Added 2026-12-24 (s5m-plan L4): with the keys above, every reason now has n, work_ms (the
  // work of its frames, summed), work_max and late. sethash_records: set hash records taken in
  // in-play frames (sethash_n is the frames that hold one or more).
  line += fmt::format(
      " | the rest per reason (work_ms is a sum over that reason's frames): io_work_ms={:.1f} "
      "io_late={} sethash_work_ms={:.1f} sethash_work_max={:.1f} sethash_late={} "
      "sethash_records={} jit_work_ms={:.1f} jit_late={} print_work_ms={:.1f} print_late={} "
      "catchup_work_ms={:.1f} catchup_work_max={:.1f} catchup_late={} long_work_ms={:.1f} "
      "long_work_max={:.1f} long_late={}",
      Ms(io.work_ns), io.late, Ms(sethash.work_ns), Ms(sethash.work_max_ns), sethash.late,
      f.SetRecords(), Ms(jit.work_ns), jit.late, Ms(print.work_ns), print.late,
      Ms(catchup.work_ns), Ms(catchup.work_max_ns), catchup.late, Ms(lng.work_ns),
      Ms(lng.work_max_ns), lng.late);
  Print(g, line);
}

void PrintRollbacks(Glue& g, int end_frame)
{
  const FrameAccount& f = g.frames;
  const Orca::Net::Stats& now = g.stats_last;
  const Orca::Net::Stats& base = g.stats_base;
  std::array<int, 8> depths{};
  for (std::size_t i = 0; i < depths.size(); ++i)
    depths[i] = Diff(now.rollback_depths[i], base.rollback_depths[i]);
  std::array<int, 11> guess_age{};
  for (std::size_t i = 0; i < guess_age.size(); ++i)
    guess_age[i] = Diff(g.s5_last.guess_age[i], g.s5_base.guess_age[i]);
  std::array<int, 5> cause{};
  for (std::size_t i = 0; i < cause.size(); ++i)
    cause[i] = Diff(g.s5_last.cause[i], g.s5_base.cause[i]);
  const int rerun_frames = Diff(now.resimulated_frames, base.resimulated_frames);
  const double play_s = static_cast<double>(f.InPlayIntervalNs()) / 1e9;
  const u64 rb_frames = RollbackFrames(f);
  std::array<u64, DEPTH_CLASSES - 1> by_passes{};
  std::array<u64, DEPTH_CLASSES - 1> late_by_passes{};
  for (std::size_t d = 1; d < DEPTH_CLASSES; ++d)
  {
    by_passes[d - 1] = f.PlayByDepth(d);
    late_by_passes[d - 1] = f.PlayLateByDepth(d);
  }
  std::string line = fmt::format(
      "S5 rollbacks v1: {} | each seat rolls back for the OTHER player's input, so the two "
      "seats' numbers are a pair, not equal; costs are per PC | in_play_frames={} "
      "in_play_s={:.1f} session_rollbacks={} session_rerun_frames={} deepest={} "
      "depths_1to7_8plus={}",
      IdentFrames(g, end_frame), f.InPlay(), play_s, Diff(now.rollbacks, base.rollbacks),
      rerun_frames, now.deepest_rollback, Join(depths));
  line += fmt::format(
      " | rb_frames={} per_1000_frames={:.1f} per_s={:.2f} passes_sum={} "
      "frames_by_passes_1,2,3,4-5,6plus={} late_by_passes={} late_without_rollback={}",
      rb_frames, f.InPlay() ? 1000.0 * static_cast<double>(rb_frames) / static_cast<double>(f.InPlay()) :
                              0.0,
      play_s > 0 ? static_cast<double>(rb_frames) / play_s : 0.0, f.PassesTotal(),
      Join(by_passes), Join(late_by_passes), f.PlayLateByDepth(0));
  line += fmt::format(
      " | guess_age_1to10_11plus={} cause_buttons={} cause_main_stick={} cause_c_stick={} "
      "cause_several={} cause_not_input={}",
      Join(guess_age), cause[0], cause[1], cause[2], cause[3], cause[4]);
  line += fmt::format(
      " | stalls={} timesync_waits={} frame_advantage={:.2f} round_trip_ms={} input_delay={} "
      "deepest_fight={} input_delay_play={} | "
      "check passes_sum {} = session_rerun_frames {}",
      Diff(now.stalls, base.stalls), Diff(now.waits, base.waits), now.frame_advantage,
      now.rtt_median, g.delay_last, DeepestFromDepths(depths), now.delay, f.PassesTotal(),
      rerun_frames);
  // S5 round 2 (C1, C2, A1, A3). deepest= above is the session's since it began (menus
  // included) and input_delay= is the delay in use at the fight's end (the match-end guard's);
  // deepest_fight and input_delay_play are the fight's own.
  line += fmt::format(
      " | S5 round 2: deepest_fight is the top depth class of this fight that is not 0 (8 "
      "means 8 or more) and input_delay_play is the match's delay, where deepest and "
      "input_delay above are the session's deepest and the delay at the fight's end; the "
      "session's counts in this fight: checksums={} session_saves={} delay_changes={} "
      "hitches={} peer_hitches={} peer_round_trip_ms={}",
      Diff(now.checksums_made, base.checksums_made), Diff(now.saves, base.saves),
      Diff(now.delay_raises, base.delay_raises) + Diff(now.delay_lowers, base.delay_lowers) +
          Diff(now.delay_reverts, base.delay_reverts),
      Diff(now.hitches, base.hitches), Diff(now.peer_hitches, base.peer_hitches),
      now.peer_rtt_median);
  Print(g, line);
}

const char* PathName(std::size_t path)
{
  static constexpr std::array<const char*, PATH_COUNT> NAMES = {"none", "script", "app",
                                                                "adapter", "mapping"};
  return path < NAMES.size() ? NAMES[path] : "none";
}

std::string BlockIdent(const Glue& g, std::size_t index, const InputBlock& b, int end_frame)
{
  if (index == 0)
  {
    return fmt::format("fight={} seat={} block=all frames={}-{}", g.fight, g.seat, g.start_frame,
                       end_frame);
  }
  return fmt::format("fight={} seat={} block={} frames={}-{}", g.fight, g.seat, index,
                     b.first_frame, b.last_frame);
}

void PrintInput(Glue& g, std::size_t index, int end_frame)
{
  const InputBlock& b = g.input.BlockStats(index);
  std::size_t source = 0;
  for (std::size_t path = 1; path < b.reads_by_path.size(); ++path)
  {
    if (b.reads_by_path[path] > b.reads_by_path[source])
      source = path;
  }
  const bool watched = b.watched_reads > 0;
  const double watch_s = static_cast<double>(b.last_watch_ns - b.first_watch_ns) / 1e9;
  std::string line = fmt::format(
      "S5 input v1: {} | block = between two D-pad DOWN presses (block=all is the whole fight); "
      "this player's presses: A at the adapter's own thread, K down in a controller read the "
      "session kept, L never in a kept read; per player and PC | source={} adapter_port={} "
      "reads_adapter={} reads_app={} reads_mapping={} reads_script={} reports_per_s={:.0f} "
      "longest_report_gap_ms={:.1f}",
      BlockIdent(g, index, b, end_frame), PathName(source), watched ? b.chan + 1 : 0,
      b.reads_by_path[PATH_ADAPTER], b.reads_by_path[PATH_APP], b.reads_by_path[PATH_MAPPING],
      b.reads_by_path[PATH_SCRIPT],
      watched && watch_s > 0 ? static_cast<double>(b.last_updates - b.first_updates) / watch_s :
                               0.0,
      Ms(b.longest_report_gap_ns));
  line += fmt::format(" | reads={} kept={} dropped={} extra_stores={}", b.reads, b.kept,
                      b.dropped, b.extra_stores);
  const u64 a = b.A();
  if (watched)
  {
    line += fmt::format(" | A={} K={} L={} lost_pct={:.2f} pending={} merged={} notplay_A={} "
                        "notplay_L={}",
                        a, b.K, b.L, a ? 100.0 * static_cast<double>(b.L) / static_cast<double>(a) : 0.0,
                        b.pending_last, b.merged, b.NotPlayA(), b.notplay_L);
  }
  else
  {
    line += " | A=not_watched K=0 L=0 lost_pct=0.00 pending=0 merged=0 notplay_A=0 notplay_L=0";
  }
  // A, B, X, Y, Z, L, R, START, then the four D-pad bits together.
  const std::array<u64, 9> by_button = {
      b.lost_by_bit[8], b.lost_by_bit[9], b.lost_by_bit[10],
      b.lost_by_bit[11], b.lost_by_bit[4], b.lost_by_bit[6],
      b.lost_by_bit[5], b.lost_by_bit[12],
      b.lost_by_bit[0] + b.lost_by_bit[1] + b.lost_by_bit[2] + b.lost_by_bit[3]};
  u64 lost_detailed = 0;
  for (const u64 each : b.lost_held)
    lost_detailed += each;
  std::array<u64, 10> lost_held{};
  for (std::size_t i = 0; i < b.lost_held.size(); ++i)
    lost_held[i] = b.lost_held[i];
  lost_held[9] = b.L > lost_detailed ? b.L - lost_detailed : 0;
  line += fmt::format(
      " | lost_by_button_A,B,X,Y,Z,L,R,START,dpad={} "
      "lost_held_ms_under2,4,8,12,17,25,33,50,over,unknown={} "
      "lost_gap_ms_under12,20,34,50,100,over={} "
      "lost_cause_short,rerun,load,save,io,peer,timesync,other={} lost_dropped_saw={}",
      Join(by_button), Join(lost_held), Join(b.lost_gap), Join(b.lost_cause),
      b.lost_dropped_saw);
  line += fmt::format(
      " | held_ms_under2,4,8,12,17,25,33,50,over={} shortest_held_ms={:.1f} "
      "repress_ms_under2,4,8,17,over={}",
      Join(b.held), b.shortest_held_ns < 0 ? 0.0 : Ms(b.shortest_held_ns), Join(b.repress));
  line += fmt::format(
      " | wait_ms_under4,8,12,17,25,33,50,over={} wait_avg={:.1f} wait_max={:.1f} "
      "wait_unknown={} late1={} late2={} late3={}",
      Join(b.wait), AvgMs(b.wait_sum_ns, b.wait_n), Ms(b.wait_max_ns), b.wait_unknown, b.late1,
      b.late2, b.late3);
  line += fmt::format(" | held_frames_1to4plus_by_kept_reads_1to4plus={} detail_unknown={}",
                      JoinTable(b.held_by_kept), b.detail_unknown);
  std::array<u64, 4> c_ports{};
  for (std::size_t port = 0; port < c_ports.size(); ++port)
    c_ports[port] = DiffU(b.c_last[port], b.c_first[port]);
  line += fmt::format(
      " | B_raw={} B_pad={} C_own_play={} C_ports={} (other ports: counted at live steps only, "
      "NOT comparable between PCs)",
      b.B_raw, b.B_pad, DiffU(b.c_own_last, b.c_own_first), Join(c_ports));
  Print(g, line);
}

void PrintFlicks(Glue& g, std::size_t index, int end_frame)
{
  const InputBlock& in = g.input.BlockStats(index);
  const FlickBlock& b = g.flicks.BlockStats(index);
  std::string line = fmt::format(
      "S5 flicks v1: {} | main stick X from leaving neutral (over 22 from the origin) to a "
      "level, timed by the adapter thread, against the samples the session kept; made = whole "
      "frames the stick took, got = kept samples that were only a tilt before the level; an "
      "even 60 Hz reader gets made or made+1; per player and PC | origin_x={} "
      "origin_changes={} excursions={} small={} trace_lost={}",
      BlockIdent(g, index, in, end_frame),
      in.watched_reads == 0 ? std::string("not_watched") :
      b.origin_x < 0        ? std::string("unknown") :
                              fmt::format("{}", b.origin_x),
      b.origin_changes, b.excursions, b.small, b.trace_lost);
  // Level 64 in full first, then the levels around it.
  static constexpr std::array<std::size_t, 5> ORDER = {2, 0, 1, 3, 4};
  for (const std::size_t i : ORDER)
  {
    const FlickLevelStats& s = b.level[i];
    if (i != FLICK_LEVEL_64)
    {
      line += fmt::format(" | level={} flicks={} slowed_strict={} never={} unseen={}",
                          FLICK_LEVELS[i], s.flicks, s.slowed_strict, s.never, s.unseen);
      continue;
    }
    line += fmt::format(
        " | level={} flicks={} left={} right={} table_made0to3plus_by_got0to3plus={} "
        "slowed_strict={} quick_strict={} got_sum={} even_reader_sum={:.1f} never={} unseen={} "
        "ms_under8,17,33,50,over={} ms_avg={:.1f} ms_max={:.1f} close={} far={}",
        FLICK_LEVELS[i], s.flicks, s.left, s.right, JoinTable(s.table), s.slowed_strict,
        s.quick_strict, s.got_sum, static_cast<double>(s.made_ns_sum) / static_cast<double>(FRAME_NS), s.never,
        s.unseen, Join(s.ms_class), AvgMs(s.made_ns_sum, s.flicks), Ms(s.ms_max_ns), s.close,
        s.far_apart);
  }
  Print(g, line);
}

// S5 round 2: the named totals of the load and the save (AddPart), for this fight.
void PrintParts(Glue& g, int end_frame)
{
  std::array<u64, NAMED_PARTS> ns{};
  std::array<u64, NAMED_PARTS> calls{};
  for (std::size_t i = 0; i < NAMED_PARTS; ++i)
  {
    ns[i] = s_part_ns[i].load(std::memory_order_relaxed);
    calls[i] = s_part_calls[i].load(std::memory_order_relaxed);
  }
  Print(g, fmt::format(
               "S5 parts v1: {} | timers inside the rollback load (load_ keys) and the save "
               "(save_ keys), totals of this fight on this PC, every frame of the fight "
               "(clean, tagged and outside play together): _ms is the total, _n the calls "
               "timed, _ms_per_call their average; _n at 0 means not timed (no load or no "
               "fight save in the fight, or the cost profile is off) | {}",
               IdentFrames(g, end_frame), NamedPartsText(ns, calls)));
}

void PrintEnd(Glue& g, int end_frame)
{
  // S5 round 2 (C4): the window line once more, so the fight's last frames are in a window and
  // the window totals can be checked against the end lines.
  PrintWindow(g, end_frame, true);
  PrintFrames(g, end_frame);
  PrintRollbacks(g, end_frame);
  for (std::size_t index = 1; index <= static_cast<std::size_t>(MAX_BLOCKS); ++index)
  {
    if (g.input.BlockStats(index).reads != 0)
      PrintInput(g, index, end_frame);
  }
  PrintInput(g, 0, end_frame);
  for (std::size_t index = 1; index <= static_cast<std::size_t>(MAX_BLOCKS); ++index)
  {
    if (g.input.BlockStats(index).reads != 0)
      PrintFlicks(g, index, end_frame);
  }
  PrintFlicks(g, 0, end_frame);
  const PadEdges edges = Step5PadEdges();
  std::array<u64, 4> c_ports{};
  for (std::size_t port = 0; port < c_ports.size(); ++port)
    c_ports[port] = DiffU(edges.game_presses[port], g.edges_base.game_presses[port]);
  Print(g, fmt::format(
               "S5 shared v1: {} | these must be IDENTICAL in the other PC's log for the same "
               "fight; a difference is a fault, not a speed result | start_frame={} "
               "end_frame={} shown_fight_frames={} in_play_frames={} hold_events={} "
               "input_delay_end={} s5_format={} | NOT comparable between PCs (other ports are "
               "counted at live steps only): C_ports={}",
               Ident(g), g.start_frame, end_frame, g.frames.Shown(), g.frames.InPlay(),
               g.hold_events, g.delay_last, FORMAT, Join(c_ports)));
  PrintParts(g, end_frame);
  const u64 adapter_n = s_adapter_cost_n.load(std::memory_order_relaxed);
  const s64 adapter_ns = s_adapter_cost_ns.load(std::memory_order_relaxed);
  // S5 round 2 (C6): the text now says what frame_account_ns times (one pass, the boundary
  // end's part: LoopTop, BoundaryBegin and the copy of the session's counts are not in it).
  // (C7): input_account_max_at_read places the largest input sample (0 = the fight's first read).
  Print(g, fmt::format(
               "S5 cost v1: {} | what this logging took on this PC | frame_account_ns_avg={} "
               "frame_account_ns_max={} (per pass, the boundary end's part only, timed on "
               "every 64th) "
               "input_account_ns_avg={} input_account_ns_max={} (per controller read, every "
               "64th, the adapter copy included) adapter_ns_avg={} (per report, every 256th) "
               "clock_reads_per_pass=6 clock_read_ns={} lines={} print_ms_max={:.1f} "
               "input_account_max_at_read={} (the fight's read, counted from 0, that took "
               "input_account_ns_max) | {} | this PC, totals since the fight's start: {}",
               Ident(g), g.frame_cost.Avg(), g.frame_cost.max_ns, g.input_cost.Avg(),
               g.input_cost.max_ns,
               adapter_n ? fmt::format("{}", adapter_ns / static_cast<s64>(adapter_n)) :
                           std::string("not_measured"),
               ClockReadNs(), g.lines + 1, g.print_ms_max, g.input_cost_max_at, ExeText(),
               PcStateText(g.pc_base)));
}

// The session's counts as they stand (kept: the session can end before the fight's lines).
void NoteSession(Glue& g)
{
  if (const Orca::Net::Stats* const stats = OnlineMatch::SessionStats())
  {
    g.stats_last = *stats;
    g.delay_last = OnlineMatch::CurrentDelay();
  }
  if (const Orca::Net::Step5Counts* const counts = OnlineMatch::SessionStep5())
    g.s5_last = *counts;
}

int MapGapCause(int gap_cause)
{
  if (gap_cause < 0)
    return -1;
  switch (static_cast<GapCause>(gap_cause))
  {
  case GapCause::RollbackRerun:
    return LOST_RERUN;
  case GapCause::RollbackLoad:
    return LOST_LOAD;
  case GapCause::SnapshotSave:
    return LOST_SAVE;
  case GapCause::IoWait:
    return LOST_IO;
  case GapCause::PeerInput:
    return LOST_PEER;
  case GapCause::TimeSync:
    return LOST_TIMESYNC;
  default:
    return LOST_OTHER;
  }
}

// The adapter thread's watch as plain values. The only place that names the fields GCAdapter.h
// adds for step 5 (read_presses, read_stick_x, read_trace_serial, finished, finished_serial,
// trace_ns, trace_x, trace_serial, longest_report_gap_ns).
void CopyWatch(const GCAdapter::PressWatch& from, WatchCopy* to)
{
  static_assert(std::tuple_size<decltype(GCAdapter::PressWatch::finished)>::value ==
                    FINISHED_RING,
                "the finished ring's size is part of the ring rule");
  static_assert(std::tuple_size<decltype(GCAdapter::PressWatch::trace_ns)>::value == TRACE_RING,
                "the trace ring's size is part of the ring rule");
  to->updates = from.updates;
  to->read_buttons = from.read_buttons;
  to->presses = from.presses;
  to->read_presses = from.read_presses;
  to->last_press_ns = from.last_press_ns;
  for (std::size_t i = 0; i < FINISHED_RING; ++i)
  {
    to->finished[i].down_ns = from.finished[i].down_ns;
    to->finished[i].up_ns = from.finished[i].up_ns;
    to->finished[i].serial = from.finished[i].serial;
    to->finished[i].bit = from.finished[i].bit;
  }
  to->finished_serial = from.finished_serial;
  to->read_stick_x = from.read_stick_x;
  to->read_trace_serial = from.read_trace_serial;
  to->trace_ns = from.trace_ns;
  to->trace_x = from.trace_x;
  to->trace_serial = from.trace_serial;
  to->longest_report_gap_ns = from.longest_report_gap_ns;
}
}  // namespace

bool On()
{
  static const bool on = [] {
    const char* const env = std::getenv("ORCA_S5_LOG");
    return !(env && std::strcmp(env, "0") == 0);
  }();
  return on;
}

bool FightOpen()
{
  return s_open;
}

void FightBegin(const Core::CPUThreadGuard& guard, int session_frame)
{
  if (!On())
    return;
  if (s_open)
    FightEnd("a new fight's start");
  s_glue = std::make_unique<Glue>();
  Glue& g = *s_glue;
  g.system = &guard.GetSystem();
  g.fight = ++s_fight_ordinal;
  g.seat = OnlineMatch::LocalSeat() + 1;
  g.start_frame = session_frame;
  g.last_frame = session_frame;
  NoteSession(g);
  g.stats_base = g.stats_last;
  g.s5_base = g.s5_last;
  g.edges_base = Step5PadEdges();
  s_adapter_cost_n.store(0, std::memory_order_relaxed);
  s_adapter_cost_ns.store(0, std::memory_order_relaxed);
  // S5 round 2: the named totals start at 0 with the fight; the PC's counters are read once
  // here (a line is printed here) so the later lines print totals since the fight's start.
  for (std::size_t i = 0; i < NAMED_PARTS; ++i)
  {
    s_part_ns[i].store(0, std::memory_order_relaxed);
    s_part_calls[i].store(0, std::memory_order_relaxed);
  }
  g.pc_base = ReadPc();
  s_open = true;
  s_parts_open.store(true, std::memory_order_relaxed);
  PrintHeader(g);
  g.frames.AddTag(TAG_PRINT);
}

void FightEnd(const char* why)
{
  static_cast<void>(why);
  if (!s_open)
    return;
  s_open = false;
  s_parts_open.store(false, std::memory_order_relaxed);  // S5 round 2: AddPart stops here
  Glue& g = *s_glue;
  NoteSession(g);
  const Orca::Net::Stats* const stats = OnlineMatch::SessionStats();
  g.input.End(stats ? static_cast<s64>(stats->local_stored) : s64{-1});
  g.flicks.End(g.input.PrevKept());
  const RingPort* const port = RingPort::Active();
  const int end_frame = port ? port->PadsFrame() : g.last_frame;
  PrintEnd(g, end_frame);
  s_glue.reset();
}

void LoopTop()
{
  if (!s_open)
  {
    // S5 round 2 (C11): once per boot, start the helper thread that reads and hashes the exe,
    // so the first fight's header can print exe= without the game thread ever waiting for it.
    static bool s_exe_kicked = false;
    if (!s_exe_kicked)
    {
      s_exe_kicked = true;
      if (On())
        StartExeIdent();
    }
    return;
  }
  Glue& g = *s_glue;
  const s64 now = NowNs();
  g.frames.LoopTop(now, ReadCounters(g));
}

void BoundaryBegin(std::chrono::steady_clock::time_point boundary_start)
{
  if (!s_open)
    return;
  Glue& g = *s_glue;
  g.frames.BoundaryBegin(Ns(boundary_start), !IsResimulating(), FightInPlay(), ReadCounters(g));
  const RingPort* const port = RingPort::Active();
  if (port && port->CatchingUp())
    g.frames.AddTag(TAG_CATCHUP);
}

void BoundaryEnd()
{
  if (!s_open)
    return;
  Glue& g = *s_glue;
  const s64 now = NowNs();
  const bool timed = g.passes++ % COST_EVERY == 0;
  const bool closed = g.frames.BoundaryEnd(now, ReadCounters(g));
  if (timed)
    g.frame_cost.Add(NowNs() - now);
  if (const RingPort* const port = RingPort::Active())
    g.last_frame = port->PadsFrame();
  NoteSession(g);
  if (closed && g.frames.Shown() >= g.next_window)
  {
    g.next_window =
        g.next_window < WINDOW_FRAMES ? WINDOW_FRAMES : g.next_window + WINDOW_FRAMES;
    const s64 from = NowNs();
    PrintWindow(g, g.last_frame, false);
    g.print_ms_max = std::max(g.print_ms_max, Ms(NowNs() - from));
    g.frames.AddTag(TAG_PRINT);
  }
}

void Tag(u32 tags)
{
  if (!s_open)
    return;
  s_glue->frames.AddTag(tags);
}

void SessionStep(s64 ns)
{
  if (!s_open || ns <= 0)
    return;
  s_glue->session_ns += ns;
}

void LogicHook(s64 ns)
{
  if (!s_open || ns <= 0)
    return;
  s_glue->hook_ns += ns;
}

void HoldEvent()
{
  if (!s_open)
    return;
  ++s_glue->hold_events;
}

void NoteRead(std::chrono::steady_clock::time_point read_time, const std::array<u8, 8>& pad,
              const GCAdapter::PressWatch* watch_or_null, int path, double gap_ms,
              int gap_cause_or_minus1, bool in_play)
{
  if (!s_open)
    return;
  Glue& g = *s_glue;
  const bool timed = g.reads++ % COST_EVERY == 0;
  const s64 from = timed ? NowNs() : 0;
  ReadSample& s = g.sample;
  s.time_ns = Ns(read_time);
  const RingPort* const port = RingPort::Active();
  s.frame = port ? port->PadsFrame() : g.last_frame;
  s.in_play = in_play;
  s.pad_buttons = static_cast<u16>(((u16{pad[0]} << 8) | pad[1]) & BUTTON_MASK);
  s.centred_x = static_cast<s8>(pad[2]);
  s.path = path;
  s.gap_ms = gap_ms;
  s.gap_cause = MapGapCause(gap_cause_or_minus1);
  const Orca::Net::Stats* const stats = OnlineMatch::SessionStats();
  s.stored = stats ? static_cast<s64>(stats->local_stored) : s64{-1};
  // PAD_GET_ORIGIN is masked out of the pad this call is given; the adapter's watch says whether
  // the Input() call of this read returned the pad a new connection starts with.
  s.origin = watch_or_null != nullptr && watch_or_null->read_origin;
  const PadEdges edges = Step5PadEdges();
  s.c_ports = edges.game_presses;
  s.c_own_play = edges.own_play_presses;
  s.watched = watch_or_null != nullptr;
  s.chan = -1;
  if (watch_or_null)
  {
    s.chan = Orca::UX::OwnAdapterChannel().value_or(-1);
    CopyWatch(*watch_or_null, &s.watch);
  }
  g.input.Read(s);
  // The kept read before this one is filed in the block it ended; then the flicks follow the
  // input account's block.
  g.flicks.ReadWatch(s, g.input.PrevKept());
  g.flicks.SetBlock(g.input.Block());
  if (timed)
  {
    // S5 round 2 (C7): which read the largest sample was (g.reads was already stepped).
    const s64 took = NowNs() - from;
    if (took > g.input_cost.max_ns)
      g.input_cost_max_at = g.reads - 1;
    g.input_cost.Add(took);
  }
}

void AdapterCostAdd(s64 ns)
{
  s_adapter_cost_n.fetch_add(1, std::memory_order_relaxed);
  s_adapter_cost_ns.fetch_add(ns, std::memory_order_relaxed);
}
}  // namespace Rollback::Step5

// =============================================================================================
// S5 round 2: the three functions that ask the operating system (declared above Glue). They are
// last in the file, below their own #include <windows.h>, so that none of its macros (small,
// near, far, ...) can touch the code above. LOG ONLY: called where an S5 line is printed
// (ReadPc, PcLayoutText) or on the exe helper thread (ComputeExeText); nothing here is read by
// the game, the session or the pacing.
// =============================================================================================
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <system_error>
#endif

namespace Rollback::Step5
{
namespace
{
#ifdef _WIN32
u64 FileTime100ns(const FILETIME& t)
{
  return (static_cast<u64>(t.dwHighDateTime) << 32) | static_cast<u64>(t.dwLowDateTime);
}
#endif

PcSample ReadPc()
{
  PcSample s;
#ifdef _WIN32
  FILETIME idle{}, kernel{}, user{};
  if (!GetSystemTimes(&idle, &kernel, &user))
    return s;
  s.idle_100ns = FileTime100ns(idle);
  // The kernel time GetSystemTimes returns holds the idle time.
  s.total_100ns = FileTime100ns(kernel) + FileTime100ns(user);
  FILETIME created{}, exited{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
    return s;
  s.proc_100ns = FileTime100ns(kernel) + FileTime100ns(user);
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
    return s;
  s.thread_100ns = FileTime100ns(kernel) + FileTime100ns(user);
  PROCESS_MEMORY_COUNTERS memory{};
  memory.cb = sizeof(memory);
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)))
    return s;
  s.page_faults = static_cast<u32>(memory.PageFaultCount);
  MEMORYSTATUSEX ram{};
  ram.dwLength = sizeof(ram);
  if (!GlobalMemoryStatusEx(&ram))
    return s;
  s.avail_mb = static_cast<u64>(ram.ullAvailPhys) / (1024 * 1024);
  s.ok = true;
#endif
  return s;
}

std::string PcLayoutText()
{
#ifdef _WIN32
  const DWORD priority = GetPriorityClass(GetCurrentProcess());
  DWORD_PTR process_mask = 0;
  DWORD_PTR system_mask = 0;
  if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask))
  {
    return fmt::format("affinity={:x} affinity_of={:x} priority={:#x}",
                       static_cast<u64>(process_mask), static_cast<u64>(system_mask),
                       static_cast<u32>(priority));
  }
#endif
  return "affinity=na affinity_of=na priority=na";
}

std::string ComputeExeText()
{
  static constexpr const char* NOT_KNOWN_TEXT = "exe=unknown exe_name=unknown";
#ifdef _WIN32
  wchar_t path[1024] = {};
  if (GetModuleFileNameW(nullptr, path, 1023) == 0)
    return NOT_KNOWN_TEXT;
  const std::filesystem::path exe(path);
#else
  std::error_code link_error;
  const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", link_error);
  if (link_error)
    return NOT_KNOWN_TEXT;
#endif
  std::error_code ec;
  const auto size = std::filesystem::file_size(exe, ec);
  if (ec)
    return NOT_KNOWN_TEXT;
  std::vector<u8> bytes(static_cast<std::size_t>(size));
  // PathToString, not path::string(): string() throws when the path has a character the ANSI
  // code page cannot hold, and IOFile wants UTF-8.
  File::IOFile file(PathToString(exe), "rb");
  if (!file.IsOpen() || !file.ReadBytes(bytes.data(), bytes.size()))
    return NOT_KNOWN_TEXT;
  const std::string digest = Common::SHA1::DigestToString(Common::SHA1::CalculateDigest(bytes));
  return fmt::format("exe={} exe_name={}", NoSpaces(digest.substr(0, 12)),
                     NoSpaces(PathToString(exe.filename())));
}
}  // namespace
}  // namespace Rollback::Step5
