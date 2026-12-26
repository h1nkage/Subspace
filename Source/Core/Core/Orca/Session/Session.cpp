// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Session/Session.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <deque>
#include <string>
#include <utility>

#include <fmt/format.h>

namespace Orca::Net
{
namespace
{
constexpr int MIN_RTT_SAMPLES = 3;
constexpr int LINK_HOLD_WINDOWS = 3;
constexpr int EDGE_WINDOWS = 3;
constexpr int RAISE_SPARED = 8;
constexpr int ROOM_WINDOWS = 5;
constexpr int LONE_WINDOWS = 1;
constexpr int STALL_HOLD_WINDOWS = ROOM_WINDOWS;
constexpr int MAX_STALL_HOLD_WINDOWS = 8 * STALL_HOLD_WINDOWS;
constexpr int PROBATION_WINDOWS = 60;
constexpr int NO_NEED = INT_MIN / 4;
constexpr double SPARED_SLACK_MS = 2.0;
constexpr int SETTLE_SECONDS = 10;
constexpr int LATENCY_SLACK_FRAMES = 2;
constexpr double LINK_DEAD_BAND_MS = 4.0;
constexpr int HITCH_FRAMES = 30;
constexpr int MAX_RTT_MS = 10000;
constexpr int TIME_SYNC_FRAMES = 30;
constexpr double TIME_SYNC_LEAD = 1.0;
constexpr double SPEED_DEAD_ZONE = 0.20;
constexpr double SPEED_PER_FRAME = 0.015;
constexpr double MIN_SPEED = 0.97;
constexpr double MAX_SPEED = 1.03;
constexpr double SPEED_LERP = 0.35;
constexpr int LATE_WINDOW_FRAMES = 60;
constexpr double LATE_SLACK = 2.0;
constexpr int LATE_WINDOWS = 3;
constexpr int LATE_STALL_LIMIT = 3;
constexpr double SAVE_MS_PER_SPACING = 3.0;
constexpr double SPACING_DEAD_BAND_MS = 0.25;
constexpr int CATCH_UP_SLACK = 8;
constexpr int MAX_HISTORY_RUNS = 32;
constexpr int MULTI_PEER_HISTORY_FRAMES = 128;
constexpr int HISTORY_AHEAD = 4096;
constexpr int HISTORY_RESEND_PACKETS = 120;
}

double Game::NowMs() const
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

namespace
{
constexpr std::size_t USED_PADS_KEPT = 300;
std::deque<std::pair<int, Pads>> s_used_pads;
int s_used_confirmed = -1;
int s_used_seats = MAX_SEATS;

void NoteUsedPads(int frame, const Pads& pads, int confirmed, int seats)
{
  while (!s_used_pads.empty() && s_used_pads.back().first >= frame)
    s_used_pads.pop_back();
  s_used_pads.emplace_back(frame, pads);
  while (s_used_pads.size() > USED_PADS_KEPT)
    s_used_pads.pop_front();
  s_used_confirmed = confirmed;
  s_used_seats = seats;
}

TestHooks s_test_hooks;
u64 s_test_forced_guesses = 0;

bool TestSeat(unsigned mask, int seat)
{
  return seat >= 0 && seat < MAX_SEATS && ((mask >> seat) & 1u) != 0;
}

// The pad's buttons (wire bytes 0 and 1; the mask is PadCodec.h's PAD_WIRE_BUTTONS).
u16 PadButtons(const Pad& pad)
{
  return static_cast<u16>(((pad[0] << 8) | pad[1]) & 0x1F7F);
}
}  // namespace

void SetTestHooks(const TestHooks& hooks)
{
  s_test_hooks = hooks;
}

const TestHooks& GetTestHooks()
{
  return s_test_hooks;
}

u64 TestForcedGuesses()
{
  return s_test_forced_guesses;
}

int UsedPadsConfirmed()
{
  return s_used_confirmed;
}

std::optional<Pads> UsedPadsOf(int frame)
{
  for (auto it = s_used_pads.rbegin(); it != s_used_pads.rend(); ++it)
  {
    if (it->first == frame)
      return it->second;
    if (it->first < frame)
      break;
  }
  return std::nullopt;
}

std::string RecentUsedPadsText()
{
  if (s_used_pads.empty())
    return {};
  std::string text = fmt::format("padsconfirmed {}\n", s_used_confirmed);
  for (const auto& [frame, pads] : s_used_pads)
  {
    text += fmt::format("pads {}", frame);
    for (int seat = 0; seat < s_used_seats && seat < MAX_SEATS; ++seat)
    {
      text += ' ';
      for (const u8 byte : pads[seat])
        text += fmt::format("{:02x}", byte);
    }
    text += '\n';
  }
  return text;
}

Session::Session(const Config& config, Game& game, Transport& transport)
    : m_config(config), m_game(game), m_transport(transport), m_dirty(INT_MAX),
      m_delay(config.input_delay), m_hold_windows(STALL_HOLD_WINDOWS)
{
  for (const int seat : m_config.co_seats)
  {
    if (seat < 0 || seat >= m_config.seats || seat >= MAX_SEATS || seat == m_config.local_seat ||
        m_lead[seat] != seat)
    {
      Fail("Invalid local group");
      return;
    }
    m_lead[seat] = m_config.local_seat;
    m_group_known[seat] = true;
  }
  m_need_history.fill(NO_NEED);
  for (auto& ack : m_peer_ack)
    ack.fill(-1);
  m_config.max_delay = std::max(m_config.max_delay, m_config.input_delay);
  m_config.frame_rate = std::max(m_config.frame_rate, 1);
  m_config.snapshot_every = std::clamp(m_config.snapshot_every, 0, MAX_SNAPSHOT_EVERY);
  if (m_config.fixed_delay)
  {
    m_fixed_delay = std::clamp(*m_config.fixed_delay, std::min(1, m_config.max_delay),
                               m_config.max_delay);
    m_delay = *m_fixed_delay;
  }
  m_stats.delay = m_delay;
  m_stats.delay_fixed = m_fixed_delay.has_value();
  ChooseSnapshotEvery();
  m_config.seats = std::clamp(m_config.seats, 1, MAX_SEATS);
  if (m_config.plan)
  {
    m_plan = *m_config.plan;
    for (int seat = 0; seat < m_config.seats; ++seat)
      if (IsLocal(seat))
        m_own_live_from[seat] = m_plan[seat].live_from;
  }
  else
  {
    for (int s = 0; s < m_config.seats; ++s)
      m_plan[s] = {0, NEVER, 0};
  }
  m_frame = std::max(m_config.start_frame, 0);
  m_log_base = m_frame;
  m_window_start = m_frame;
  m_sync_start = m_frame;
  m_last_checksum_frame = m_frame - m_frame % m_config.checksum_every;
  if (Plugged(m_config.local_seat, m_frame))
  {
    for (int f = m_frame; f < m_frame + m_delay; ++f)
      m_local[f] = m_config.start_pad;
  }
  for (const int seat : m_config.co_seats)
    if (Plugged(seat, m_frame))
      for (int frame = m_frame; frame < m_frame + m_delay; ++frame)
        m_co_local[seat][frame] = m_config.start_pads[seat];
  for (int s = 0; s < m_config.seats; ++s)
    AdvanceReceived(s);
}

const Pad* Session::DepartedPad(int seat, int frame) const
{
  const auto old = m_departed.find(seat);
  if (old == m_departed.end() || frame < old->second.from || frame >= old->second.until)
    return nullptr;
  const auto& prefix = old->second;
  if (frame >= prefix.first_frame && frame - prefix.first_frame < static_cast<int>(prefix.pads.size()))
    return &prefix.pads[frame - prefix.first_frame];
  return frame >= prefix.first_frame && !prefix.pads.empty() ? &prefix.pads.back() : &UNPLUGGED_PAD;
}

bool Session::Plugged(int seat, int frame) const
{
  if (seat < 0 || seat >= m_config.seats)
    return false;
  if (frame >= m_log_base && frame < LogEnd())
    return !IsUnplugged(m_log[frame - m_log_base][seat]);
  if (const Pad* pad = DepartedPad(seat, frame))
    return !IsUnplugged(*pad);
  return frame >= m_plan[seat].plug_from && frame < m_plan[seat].unplug_from;
}

bool Session::RerunFrom(int frame)
{
  if (frame >= m_frame)
    return true;
  const auto after = m_saved.upper_bound(frame);
  const int from = after == m_saved.begin() ? -1 : *std::prev(after);
  if (m_frame - frame > m_config.max_rollback || from < 0 ||
      m_frame - from > m_config.max_rollback + MAX_SNAPSHOT_EVERY - 1)
  {
    return false;
  }
  m_dirty = std::min(m_dirty, frame);
  return true;
}

int Session::StallLimit() const
{
  if (CatchingUp() || m_confirmed_only ||
      TestSeat(s_test_hooks.no_prediction_seats, m_config.local_seat))
  {
    return 0;
  }
  const int window = m_config.prediction_window > 0 ?
                         std::min(m_config.prediction_window, m_config.max_rollback) :
                         m_config.max_rollback;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (!IsLocal(s) && m_late[LeadOf(s)] && InPlay(s))
      return std::min(window, LATE_STALL_LIMIT);
  }
  return window;
}

void Session::SetPredictionWindow(int frames)
{
  m_config.prediction_window = std::clamp(frames, 1, m_config.max_rollback);
}

bool Session::LateSeat(int seat) const
{
  return seat >= 0 && seat < m_config.seats && m_late[LeadOf(seat)];
}

void Session::ResetLateness(int seat)
{
  m_late[seat] = false;
  m_late_sum[seat] = 0;
  m_late_samples[seat] = 0;
  m_late_windows[seat] = 0;
  m_clean_windows[seat] = 0;
}

void Session::UpdateLateness()
{
  if (m_frame - m_late_window_start < LATE_WINDOW_FRAMES)
    return;
  m_late_window_start = m_frame;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (IsLocal(s) || LeadOf(s) != s)
      continue;
    if (m_late_samples[s] >= LATE_WINDOW_FRAMES / 4)
    {
      const double average = static_cast<double>(m_late_sum[s]) / m_late_samples[s];
      if (average > LATE_SLACK)
      {
        m_clean_windows[s] = 0;
        if (++m_late_windows[s] >= LATE_WINDOWS && !m_late[s])
        {
          m_late[s] = true;
          ++m_stats.late_seats;
          m_delay_notes.push_back(fmt::format(
              "frame {}: player {}'s inputs come {:.1f} frames after its own frame: it gets {} "
              "frames of guesses",
              m_frame, s + 1, average, std::min(m_config.max_rollback, LATE_STALL_LIMIT)));
        }
      }
      else
      {
        m_late_windows[s] = 0;
        if (m_late[s] && ++m_clean_windows[s] >= LATE_WINDOWS)
        {
          m_late[s] = false;
          m_delay_notes.push_back(
              fmt::format("frame {}: player {}'s inputs are on time again", m_frame, s + 1));
        }
      }
    }
    m_late_sum[s] = 0;
    m_late_samples[s] = 0;
  }
}

int Session::SettleFrom() const
{
  int newest = INT_MIN / 2;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if ((IsLocal(s) || InPlay(s)) && m_plan[s].plug_from != NEVER)
      newest = std::max(newest, m_plan[s].plug_from);
  }
  return newest + SETTLE_SECONDS * m_config.frame_rate;
}

int Session::PlayersInPlay() const
{
  int players = 0;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (s == m_config.local_seat || (IsLocal(s) && m_plan[s].live_from != NEVER) || InPlay(s))
      ++players;
  }
  return players;
}

bool Session::IsLocal(int seat) const
{
  return seat == m_config.local_seat ||
         (seat >= 0 && seat < MAX_SEATS && !m_local_retired[seat] &&
          std::ranges::find(m_config.co_seats, seat) != m_config.co_seats.end());
}

int Session::LeadOf(int seat) const
{
  return seat >= 0 && seat < m_config.seats ? m_lead[seat] : seat;
}

bool Session::SameMachine(int a, int b) const
{
  return LeadOf(a) == LeadOf(b);
}

int Session::PeersInPlay() const
{
  std::array<bool, MAX_SEATS> seen{};
  int peers = 0;
  for (int seat = 0; seat < m_config.seats; ++seat)
    if ((seat == m_config.local_seat ||
         (IsLocal(seat) && m_plan[seat].live_from != NEVER) || InPlay(seat)) &&
        !seen[LeadOf(seat)])
    {
      seen[LeadOf(seat)] = true;
      ++peers;
    }
  return peers;
}

void Session::SetGroup(int lead, const std::vector<int>& co_seats)
{
  PrepareAdmission(lead);
  for (const int seat : co_seats)
    PrepareAdmission(seat);
  if (m_config.authority_seat != m_config.local_seat || lead < 0 || lead >= m_config.seats ||
      IsLocal(lead) || LeadOf(lead) != lead)
  {
    Fail("Invalid fixed group");
    return;
  }
  std::array<bool, MAX_SEATS> seen{};
  seen[lead] = true;
  for (const int seat : co_seats)
  {
    if (seat < 0 || seat >= m_config.seats || seen[seat] || IsLocal(seat) ||
        ((m_group_known[seat] || InPlay(seat)) && LeadOf(seat) != lead))
    {
      Fail("Invalid fixed group");
      return;
    }
    seen[seat] = true;
  }
  m_group_known[lead] = true;
  for (const int seat : co_seats)
  {
    m_lead[seat] = lead;
    m_group_known[seat] = true;
  }
}

bool Session::ApplyGroups(const Packet& packet)
{
  if (!packet.roster)
  {
    FailPeer("Invalid roster groups");
    return false;
  }
  std::array<int, MAX_SEATS> groups{};
  for (int seat = 0; seat < MAX_SEATS; ++seat)
  {
    const SeatPlan& plan = (*packet.roster)[seat];
    const bool present = plan.live_from != NEVER;
    groups[seat] = packet.groups ? (*packet.groups)[seat] : (present ? seat : -1);
  }
  for (const int seat : m_config.co_seats)
  {
    const SeatPlan& next = (*packet.roster)[seat];
    const auto completed = std::ranges::find_if(packet.departed,
        [seat](const auto& entry) { return entry.first == seat; });
    if (IsLocal(seat) && m_own_live_from[seat] != NEVER &&
        next.live_from != NEVER && next.live_from != m_own_live_from[seat] &&
        completed != packet.departed.end() && completed->second.until <= next.live_from)
    {
      m_local_retired[seat] = true;
      m_local_co_until[seat] = completed->second.until;
    }
  }
  const SeatPlan& own = (*packet.roster)[m_config.local_seat];
  if (own.live_from != NEVER && own.live_from >= m_config.start_frame)
    for (const int seat : m_config.co_seats)
    {
      if (m_own_live_from[seat] != NEVER)
        continue;
      const SeatPlan& co = (*packet.roster)[seat];
      if (co.live_from == NEVER && co.plug_from == NEVER && co.unplug_from == own.live_from &&
          groups[seat] == -1)
      {
        m_own_live_from[seat] = own.live_from;
        m_local_retired[seat] = true;
        m_local_co_until[seat] = own.live_from;
        continue;
      }
      if (co.live_from != own.live_from || co.plug_from != own.plug_from ||
          groups[seat] != m_config.local_seat)
      {
        FailPeer("The host admitted this player without its co-seat");
        return false;
      }
    }
  for (int seat = 0; seat < MAX_SEATS; ++seat)
  {
    const SeatPlan& plan = (*packet.roster)[seat];
    const bool present = plan.live_from != NEVER;
    const int lead = groups[seat];
    if ((!present && lead != -1) || (present && (seat >= m_config.seats || lead < 0 || lead >= m_config.seats)))
    {
      FailPeer("Invalid roster groups");
      return false;
    }
    if (!present)
      continue;
    const SeatPlan& leader = (*packet.roster)[lead];
    if (groups[lead] != lead || plan.live_from != leader.live_from ||
        plan.plug_from != leader.plug_from ||
        (IsLocal(seat) && lead != m_config.local_seat) ||
        (!IsLocal(seat) && IsLocal(lead)) ||
        (m_group_known[seat] && m_plan[seat].live_from == plan.live_from &&
         LeadOf(seat) != lead) ||
        (seat == m_config.authority_seat && lead != seat))
    {
      FailPeer("Invalid roster groups");
      return false;
    }
  }
  unsigned ended_leads = 0;
  for (int seat = 0; seat < MAX_SEATS; ++seat)
  {
    if (m_group_known[seat] && LeadOf(seat) == seat &&
        (groups[seat] != seat || m_plan[seat].live_from != (*packet.roster)[seat].live_from))
      ended_leads |= 1u << seat;
    if (m_group_known[seat] && LeadOf(seat) != seat &&
        (groups[seat] != LeadOf(seat) ||
         m_plan[seat].live_from != (*packet.roster)[seat].live_from))
      m_retired_co_leads[seat] |= 1u << LeadOf(seat);
    if (groups[seat] >= 0)
    {
      m_lead[seat] = groups[seat];
      m_group_known[seat] = true;
    }
    else
    {
      m_lead[seat] = seat;
      m_group_known[seat] = false;
    }
  }
  for (auto& retired : m_retired_co_leads)
    retired &= ~ended_leads;
  return true;
}

bool Session::InPlay(int seat) const
{
  return !IsLocal(seat) && seat >= 0 && seat < m_config.seats &&
         m_plan[seat].live_from != NEVER;
}

std::vector<int> Session::MissingInputSeats() const
{
  std::vector<int> seats;
  for (int seat = 0; seat < m_config.seats; ++seat)
  {
    const int through = IsLocal(seat) ? DepartedThrough(seat) : KnownThrough(seat);
    if (through < m_frame - StallLimit())
      seats.push_back(seat);
  }
  return seats;
}

bool Session::CatchingUp() const
{
  if (m_config.authority_seat < 0 || IsLocal(m_config.authority_seat))
    return false;
  for (int seat = 0; seat < m_config.seats; ++seat)
    if (IsLocal(seat) && m_plan[seat].plug_from == NEVER &&
        (seat == m_config.local_seat || m_plan[seat].live_from != NEVER ||
         m_own_live_from[seat] == NEVER))
      return true;
  return false;
}

int Session::AuthorityFrame() const
{
  const int a = m_config.authority_seat;
  return a >= 0 && a != m_config.local_seat ? m_remote_frame[a] : m_frame;
}

void Session::AdvanceReceived(int seat)
{
  int& received = m_received[seat];
  received = std::max(received, LogEnd() - 1);
  if (m_plan[seat].plug_from != NEVER)
    received = std::max(received, m_plan[seat].plug_from - 1);
  while (m_remote[seat].contains(received + 1))
    ++received;
}

int Session::DepartedThrough(int seat) const
{
  const auto old = m_departed.find(seat);
  if (old == m_departed.end())
    return NEVER;
  const auto& stay = old->second;
  const int through = std::max(LogEnd() - 1, stay.first_frame + static_cast<int>(stay.pads.size()) - 1);
  return through >= stay.until - 1 ? NEVER : through;
}

int Session::KnownThrough(int seat) const
{
  const SeatPlan& plan = m_plan[seat];
  int known = m_received[seat];
  if (m_config.per_peer_inputs && m_config.authority_seat >= 0 &&
      m_config.local_seat != m_config.authority_seat && LeadOf(seat) != m_config.authority_seat)
    known = std::min(known, m_authority_ack[seat]);
  const int departed = DepartedThrough(seat);
  if (plan.live_from == NEVER || plan.plug_from == NEVER ||
      (plan.unplug_from != NEVER && known >= plan.unplug_from - 1))
    return departed;
  return std::min(known, departed);
}

std::string Session::Describe() const
{
  const auto n = [](int v) { return v == NEVER ? std::string("-") : std::to_string(v); };
  std::string out = fmt::format("frame {} confirmed {} log [{}, {}) local [{}, {}]", m_frame,
                                ConfirmedFrame(), m_log_base, LogEnd(),
                                m_local.empty() ? -1 : m_local.begin()->first,
                                m_local.empty() ? -1 : m_local.rbegin()->first);
  for (const int seat : m_config.co_seats)
    out += fmt::format(" co {} [{}, {}]", seat + 1,
                       m_co_local[seat].empty() ? -1 : m_co_local[seat].begin()->first,
                       m_co_local[seat].empty() ? -1 : m_co_local[seat].rbegin()->first);
  for (int s = 0; s < m_config.seats; ++s)
  {
    const SeatPlan& p = m_plan[s];
    out +=
        fmt::format("; seat {} lead {} plug {} unplug {} live {} received {} acked {} at {} history {}/{} "
                    "values {}/{}",
                    s + 1, LeadOf(s) + 1, n(p.plug_from), n(p.unplug_from), n(p.live_from), m_received[s],
                    m_acked[s], m_remote_frame[s], m_history_sent[s], m_history_acked[s],
                    m_values_acked[s], m_values_required[s]);
  }
  return out;
}

void Session::SetLog(int base, std::vector<Pads> log)
{
  m_log_base = base;
  m_log = std::move(log);
  for (int s = 0; s < m_config.seats; ++s)
    AdvanceReceived(s);
}

std::vector<Pads> Session::TakeLog(int* base)
{
  while (LogEnd() < m_frame)
  {
    const auto it = m_used.find(LogEnd());
    if (it == m_used.end())
      break;
    m_log.push_back(it->second);
  }
  *base = m_log_base;
  return std::move(m_log);
}

void Session::AddPeer(int seat, int live_from, int history_from)
{
  PrepareAdmission(seat);
  if (seat < 0 || seat >= m_config.seats || IsLocal(seat))
    return;
  for (int sibling = 0; sibling < m_config.seats; ++sibling)
    if (sibling != seat && LeadOf(sibling) == LeadOf(seat))
    {
      Fail("Grouped seats must be admitted with AddPeerBatch");
      return;
    }
  AdmitSeat(seat, live_from, history_from);
}

void Session::PrepareAdmission(int seat)
{
  if (m_config.authority_seat == m_config.local_seat && seat >= 0 && seat < m_config.seats &&
      LeadOf(seat) != seat && m_plan[seat].live_from != NEVER &&
      m_plan[seat].unplug_from != NEVER)
    RetireSeat(seat, true);
}

void Session::AdmitSeat(int seat, int live_from, int history_from)
{
  if (m_config.per_peer_inputs && InPlay(seat))
    DropSeat(seat);
  if (LeadOf(seat) == seat)
    for (auto& retired : m_retired_co_leads)
      retired &= ~(1u << seat);
  SeatPlan& plan = m_plan[seat];
  plan = {NEVER, NEVER, live_from};
  m_peer_ack[seat].fill(-1);
  m_acked[seat] = live_from - 1;
  m_received[seat] = -1;
  m_remote[seat].clear();
  m_remote_frame[seat] = 0;
  m_history_sent[seat] = m_history_acked[seat] = std::max(history_from, m_log_base) - 1;
  m_history_stuck[seat] = 0;
  m_values_acked[seat] = -1;
  m_peer_stalls[seat] = m_peer_stalls_seen[seat] = m_peer_hitches[seat] = 0;
  m_peer_spared[seat].fill(0);
  m_peer_spared_seen[seat].fill(0);
  m_peer_stalls_by_seat[seat].reset();
  m_peer_spared_by_seat[seat].reset();
  m_stalls_by_seat[seat] = 0;
  m_spared_by_seat[seat] = 0;
  m_peer_reports_spared[seat] = false;
  m_peer_stall_delay[seat] = INT_MAX;
  m_edge_frame[seat] = INT_MIN / 2;
  m_advantage[seat].reset();
  m_smoothed_advantage[seat].reset();
  m_remote_advantage[seat].reset();
  m_peer_rtt[seat].reset();
  m_peer_player_ping[seat].reset();
  m_peer_sequence[seat] = 0;
  m_peer_checksum_frame[seat] = -1;
  ResetLateness(seat);
  AdvanceReceived(seat);
}

void Session::RequireValues(int seat, int version)
{
  if (seat >= 0 && seat < MAX_SEATS)
    m_values_required[seat] = std::max(m_values_required[seat], version);
}

void Session::AddPeerBatch(const std::vector<int>& seats, int live_from, int history_from)
{
  for (const int seat : seats)
    PrepareAdmission(seat);
  int gate_from = std::max(m_frame, m_last_sent_newest + 1);
  const auto gate_needed = [&] {
    if (!m_start_gate)
      return false;
    if (m_start_gate->second > LogEnd())
      return true;
    for (int peer = 0; peer < m_config.seats; ++peer)
      if (InPlay(peer) && LeadOf(peer) == peer && m_acked[peer] < m_start_gate->second)
        return true;
    return false;
  };
  if (gate_needed())
  {
    gate_from = std::min(gate_from, m_start_gate->first);
    if (m_start_gate->second != NEVER)
      m_previous_start_gates.push_back(*m_start_gate);
  }
  std::vector<int> batch = seats;
  for (const int seat : seats)
    for (int sibling = 0; sibling < m_config.seats; ++sibling)
      if (LeadOf(sibling) == LeadOf(seat) &&
          std::ranges::find(batch, sibling) == batch.end())
        batch.push_back(sibling);
  const auto leads = m_lead;
  const auto known = m_group_known;
  for (const int seat : batch)
  {
    if (seat < 0 || seat >= m_config.seats || IsLocal(seat))
      continue;
    AdmitSeat(seat, live_from, history_from);
    m_plug_batch.insert(seat);
  }
  for (const int seat : batch)
    if (seat >= 0 && seat < m_config.seats && !IsLocal(seat))
    {
      m_lead[seat] = leads[seat];
      m_group_known[seat] = known[seat];
    }
  m_start_gate = {gate_from, NEVER};
  for (auto used = m_used.lower_bound(LogEnd()); used != m_used.end(); ++used)
    if (used->first < m_frame && used->second != PadsFor(used->first))
      m_dirty = std::min(m_dirty, used->first);
}

void Session::SetValuesHeld(int version)
{
  m_values_held = std::max(m_values_held, version);
}

void Session::DropSeat(int seat)
{
  m_plug_batch.erase(seat);
  CloseEmptyBatch();
  if (seat < 0 || seat >= m_config.seats || IsLocal(seat))
    return;
  const int lead = LeadOf(seat);
  if (lead == seat)
    for (auto& [departed_seat, stay] : m_departed)
      if (m_departed_owner[departed_seat] == lead)
      {
        const int first = stay.first_frame + static_cast<int>(stay.pads.size());
        stay.pads.resize(stay.until - stay.first_frame, UNPLUGGED_PAD);
        for (int frame = first; frame < std::min(stay.until, m_frame); ++frame)
          if (const auto used = m_used.find(frame); used != m_used.end() &&
              used->second[departed_seat] != PadsFor(frame)[departed_seat])
            m_dirty = std::min(m_dirty, frame);
        m_departed_owner[departed_seat] = -1;
      }
  if (lead == seat)
    for (int sibling = 0; sibling < m_config.seats; ++sibling)
      if (sibling != seat && LeadOf(sibling) == seat)
        DropSeat(sibling);
  RetireSeat(seat);
}

void Session::CloseEmptyBatch()
{
  if (m_start_gate && m_start_gate->second == NEVER && m_plug_batch.empty())
  {
    m_start_gate->second = std::max({m_frame, m_last_sent_newest + 1, m_start_gate->first});
    for (const auto& gate : m_previous_start_gates)
      m_start_gate->second = std::max(m_start_gate->second, gate.second);
  }
}

void Session::RetireSeat(int seat, bool preserve_unplug)
{
  const int lead = LeadOf(seat);
  if (lead != seat)
    m_retired_co_leads[seat] |= 1u << lead;
  else
    for (auto& retired : m_retired_co_leads)
      retired &= ~(1u << lead);
  const bool local_co = IsLocal(seat) && seat != m_config.local_seat;
  m_plug_batch.erase(seat);
  CloseEmptyBatch();
  if (!InPlay(seat) && !(IsLocal(seat) && m_plan[seat].live_from != NEVER))
  {
    m_lead[seat] = seat;
    m_group_known[seat] = false;
    return;
  }
  SeatPlan& plan = m_plan[seat];
  if (plan.plug_from != NEVER)
  {
    const int last = preserve_unplug ? plan.unplug_from :
        (IsLocal(seat) ? plan.unplug_from : std::max(plan.plug_from, m_received[seat] + 1));
    if (last < plan.unplug_from)
    {
      plan.unplug_from = last;
      for (int f = last; f < m_frame; ++f)
      {
        if (const auto used = m_used.find(f); used != m_used.end() && !IsUnplugged(used->second[seat]))
          m_dirty = std::min(m_dirty, f);
      }
    }
    if (m_config.per_peer_inputs)
    {
      DepartedInputs prefix;
      prefix.from = prefix.first_frame = std::min(m_log_base, plan.unplug_from);
      prefix.until = plan.unplug_from;
      for (int frame = prefix.first_frame; frame < prefix.until; ++frame)
      {
        Pad pad = UNPLUGGED_PAD;
        if (frame < LogEnd())
          pad = m_log[frame - m_log_base][seat];
        else if (const Pad* previous = DepartedPad(seat, frame))
          pad = *previous;
        else if (frame >= plan.plug_from && frame < plan.unplug_from)
        {
          const auto& inputs = IsLocal(seat) ? m_co_local[seat] : m_remote[seat];
          const auto input = inputs.find(frame);
          if (input == inputs.end())
          {
            if (preserve_unplug && local_co && frame >= m_frame)
              pad = Pad{};
            else if (preserve_unplug)
            {
              m_departed_owner[seat] = lead;
              break;
            }
            else
            {
              Fail("Missing completed seat input");
              return;
            }
          }
          else
            pad = input->second;
        }
        prefix.pads.push_back(pad);
      }
      m_departed[seat] = std::move(prefix);
    }
  }
  if (plan.plug_from == NEVER && lead != seat)
    plan.unplug_from = plan.live_from;
  plan.live_from = NEVER;
  if (local_co)
  {
    m_local_retired[seat] = true;
    m_local_co_until[seat] = plan.unplug_from;
  }
  m_lead[seat] = seat;
  m_group_known[seat] = false;
}

void Session::UnplugSeat(int seat)
{
  if (m_config.authority_seat != m_config.local_seat || seat < 0 || seat >= m_config.seats ||
      seat == m_config.local_seat ||
      (!InPlay(seat) && !(IsLocal(seat) && m_plan[seat].live_from != NEVER)))
    return;
  if (m_plan[seat].plug_from == NEVER)
  {
    if (LeadOf(seat) == seat)
      DropSeat(seat);
    else
      RetireSeat(seat);
    return;
  }
  const int unplug = std::max(m_frame, m_plan[seat].plug_from) + m_config.max_rollback +
                     2 * PlanDelay() + 4;
  for (int member = 0; member < m_config.seats; ++member)
  {
    if (member != seat && !(LeadOf(seat) == seat && LeadOf(member) == seat))
      continue;
    SeatPlan& plan = m_plan[member];
    if (plan.live_from == NEVER)
      continue;
    if (plan.plug_from == NEVER)
      RetireSeat(member);
    else if (plan.unplug_from == NEVER)
      plan.unplug_from = unplug;
  }
}

void Session::DropAllPeers()
{
  for (int s = 0; s < m_config.seats; ++s)
    DropSeat(s);
}

void Session::RequestLeave()
{
  m_leaving = true;
}

bool Session::LeftDone() const
{
  const int unplug = m_plan[m_config.local_seat].unplug_from;
  const int a = m_config.authority_seat;
  return unplug != NEVER && m_frame > unplug && a >= 0 && a != m_config.local_seat &&
         m_acked[a] >= unplug - 1;
}

bool Session::Idle() const
{
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (InPlay(s))
      return false;
  }
  return m_resim_until < 0 && m_dirty == INT_MAX;
}

bool Session::Settled() const
{
  return m_resim_until < 0 && m_dirty == INT_MAX && ConfirmedFrame() >= m_frame - 1;
}

std::vector<Pad> Session::PendingLocal() const
{
  return PendingLocal(m_config.local_seat);
}

std::vector<Pad> Session::PendingLocal(int seat) const
{
  std::vector<Pad> pending;
  if (!IsLocal(seat))
    return pending;
  const auto& local = seat == m_config.local_seat ? m_local : m_co_local[seat];
  for (auto it = local.lower_bound(m_frame); it != local.end(); ++it)
    pending.push_back(it->second);
  return pending;
}

void Session::ApplyRoster(const std::array<SeatPlan, MAX_SEATS>& roster)
{
  for (int s = 0; s < m_config.seats; ++s)
  {
    const SeatPlan& now = roster[s];
    SeatPlan& mine = m_plan[s];
    if (now == mine)
      continue;
    if (IsLocal(s) && m_own_live_from[s] == NEVER &&
        (now.live_from == NEVER || now.live_from < m_config.start_frame))
    {
      continue;
    }
    if (IsLocal(s))
    {
      if (now.live_from != NEVER)
      {
        if (m_own_live_from[s] == NEVER)
        {
          m_own_live_from[s] = now.live_from;
        }
        else if (now.live_from != m_own_live_from[s])
        {
          FailPeer(fmt::format("The host moved this player's live frame from {} to {}",
                               m_own_live_from[s], now.live_from));
          return;
        }
      }
      if (now.plug_from != mine.plug_from &&
          (mine.plug_from != NEVER || now.plug_from < std::max(m_frame, LogEnd()) ||
           m_own_live_from[s] == NEVER || LogEnd() < m_own_live_from[s]))
      {
        FailPeer(fmt::format("The host moved this controller's plug-in from frame {} to {}",
                             mine.plug_from, now.plug_from));
        return;
      }
      if (now.unplug_from > mine.unplug_from)
      {
        FailPeer(fmt::format("The host moved this controller's unplug from frame {} to {}",
                             mine.unplug_from, now.unplug_from));
        return;
      }
    }
    int changed = INT_MAX;
    if (now.plug_from != mine.plug_from)
      changed = std::min(now.plug_from, mine.plug_from);
    if (now.unplug_from != mine.unplug_from)
      changed = std::min({changed, now.unplug_from, mine.unplug_from});
    if (m_config.per_peer_inputs)
      changed = std::max(changed, LogEnd());
    if (changed < m_frame && changed >= LogEnd())
      m_dirty = std::min(m_dirty, changed);
    if (!IsLocal(s) && mine.live_from == NEVER && now.live_from != NEVER)
      m_acked[s] = now.live_from - 1;
    if (!IsLocal(s) && now.live_from != mine.live_from && now.live_from != NEVER)
    {
      if (m_config.per_peer_inputs)
      {
        m_acked[s] = now.live_from - 1;
        m_received[s] = -1;
        m_remote[s].clear();
        m_remote_frame[s] = 0;
      }
      m_peer_sequence[s] = 0;
      m_peer_checksum_frame[s] = -1;
      ResetLateness(s);
    }
    mine = now;
    if (IsLocal(s) && s != m_config.local_seat && now.live_from == NEVER &&
        m_own_live_from[s] != NEVER)
    {
      m_local_retired[s] = true;
      m_local_co_until[s] = now.unplug_from;
    }
    AdvanceReceived(s);
  }
}

void Session::ReceiveHistory(const Packet& packet)
{
  if (packet.history_first > LogEnd() || packet.history.size() > MAX_HISTORY_IN_PACKET)
    return;
  for (size_t i = 0; i < packet.history.size(); ++i)
  {
    const int f = packet.history_first + static_cast<int>(i);
    const Pads& pads = packet.history[i];
    if (f < m_log_base)
      continue;
    if (f < LogEnd())
    {
      if (m_log[f - m_log_base] != pads)
      {
        Fail(fmt::format("The host's history changed at frame {}", f));
        return;
      }
      continue;
    }
    if (f > m_frame + HISTORY_AHEAD)
      break;
    bool awaiting_roster = false;
    for (int seat = 0; seat < m_config.seats; ++seat)
    {
      if (!IsLocal(seat))
        continue;
      if (m_own_live_from[seat] == NEVER)
      {
        awaiting_roster = true;
        break;
      }
      if (f >= m_own_live_from[seat] || f >= m_plan[seat].plug_from)
      {
        FailPeer(fmt::format("The host sent history for frame {}, past this player's live frame {}",
                             f, m_own_live_from[seat]));
        return;
      }
    }
    if (awaiting_roster)
      break;
    if (const auto used = m_used.find(f); used != m_used.end() && used->second != pads)
      m_dirty = std::min(m_dirty, f);
    m_log.push_back(pads);
  }
  for (int s = 0; s < m_config.seats; ++s)
    AdvanceReceived(s);
}

void Session::AppendConfirmedToLog()
{
  const int final_through = std::min(ConfirmedFrame(), m_frame - 1);
  while (LogEnd() <= final_through && LogEnd() < m_dirty)
  {
    const auto it = m_used.find(LogEnd());
    if (it == m_used.end())
      break;
    m_log.push_back(it->second);
  }
  std::erase_if(m_previous_start_gates,
                [&](const auto& gate) { return gate.second <= LogEnd(); });
  std::erase_if(m_departed, [&](const auto& entry) {
    const auto& [seat, stay] = entry;
    if (LogEnd() < stay.until)
      return false;
    if (m_config.local_seat == m_config.authority_seat)
      for (int peer = 0; peer < m_config.seats; ++peer)
        if (InPlay(peer) && LeadOf(peer) == peer && m_peer_ack[peer][seat] < stay.until - 1 &&
            !(SameMachine(peer, seat) && m_plan[seat].live_from >= stay.until))
          return false;
    return true;
  });
}

void Session::PlugCaughtUpPeers()
{
  if (!m_plug_batch.empty())
  {
    int worst_rtt = 0;
    for (int peer = 0; peer < m_config.seats; ++peer)
      if (InPlay(peer))
        worst_rtt = std::max(worst_rtt, RoundTripFrames(peer));
    bool ready = true;
    for (const int seat : m_plug_batch)
    {
      const int lead = LeadOf(seat);
      const int rtt = RoundTripFrames(lead);
      worst_rtt = std::max(worst_rtt, rtt);
      ready &= m_history_acked[lead] >= m_plan[seat].live_from - 1 &&
               m_remote_frame[lead] >= m_frame - CATCH_UP_SLACK - rtt;
      for (int peer = 0; peer < m_config.seats; ++peer)
      {
        if (InPlay(peer) && m_values_acked[LeadOf(peer)] < m_values_required[seat])
          ready = false;
      }
    }
    if (ready)
    {
      int plug = m_frame + m_config.max_rollback + 2 * PlanDelay() + worst_rtt + 4;
      for (const auto& gate : m_previous_start_gates)
        plug = std::max(plug, gate.second);
      m_start_gate->second = plug;
      for (const int seat : m_plug_batch)
      {
        m_plan[seat].plug_from = plug;
        AdvanceReceived(seat);
      }
      m_plug_batch.clear();
    }
  }
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (!InPlay(s) || LeadOf(s) != s || m_plug_batch.contains(s))
      continue;
    SeatPlan& plan = m_plan[s];
    if (plan.plug_from != NEVER || m_history_acked[s] < plan.live_from - 1)
      continue;
    bool values_held = true;
    for (int p = 0; p < m_config.seats; ++p)
    {
      if (InPlay(p) && m_values_acked[LeadOf(p)] < m_values_required[s])
        values_held = false;
    }
    if (!values_held)
      continue;
    const int rtt_frames = RoundTripFrames(s);
    if (m_remote_frame[s] < m_frame - CATCH_UP_SLACK - rtt_frames)
      continue;
    plan.plug_from = m_frame + m_config.max_rollback + 2 * PlanDelay() + rtt_frames + 4;
    AdvanceReceived(s);
  }
}

Step Session::FailPeer(std::string error)
{
  if (m_error.empty())
    m_error_from_peer = true;
  return Fail(std::move(error));
}

Step Session::Fail(std::string error)
{
  if (m_error.empty())
    m_error = std::move(error);
  m_idle_rollback = false;
  if (m_resim_until >= 0)
  {
    m_resim_until = -1;
    m_game.SetResimulating(false);
    m_game.SetFinalResimFrame(false);
  }
  return {StepKind::Ended, m_frame};
}

Step Session::OnBoundary(int completed_frame, const Pad& local_pad)
{
  return OnBoundary(completed_frame, local_pad, nullptr);
}

int Session::IdleDepth(int completed_frame)
{
  if (!m_error.empty() || !m_transport.Connected() || m_resim_until >= 0 || m_wait_pending ||
      m_waiting || m_stalling || CatchingUp() || completed_frame != m_frame - 1)
  {
    return 0;
  }
  ReceivePackets();
  if (!m_error.empty() || m_dirty >= m_frame)
    return 0;
  const auto after = m_saved.upper_bound(m_dirty);
  const int from = after == m_saved.begin() ? m_dirty : *std::prev(after);
  return std::max(m_frame - from, 1);
}

std::optional<Step> Session::IdleCheck(int completed_frame)
{
  if (!m_error.empty() || !m_transport.Connected() || m_resim_until >= 0 || m_wait_pending ||
      m_waiting || m_stalling || CatchingUp() || completed_frame != m_frame - 1)
  {
    return std::nullopt;
  }
  ReceivePackets();
  if (!m_error.empty())
    return Step{StepKind::Ended, m_frame};
  if (m_dirty >= m_frame)
    return std::nullopt;
  const Step step = StartRollback();
  if (step.kind == StepKind::Rollback)
  {
    m_idle_rollback = true;
    ++m_stats.idle_rollbacks;
  }
  return step;
}

Step Session::StartRollback()
{
  const int dirty = m_dirty;
  m_dirty = INT_MAX;
  if (m_frame - dirty > m_config.max_rollback)
    return Fail(fmt::format("Rollback of {} frames exceeds the limit", m_frame - dirty));
  const auto after = m_saved.upper_bound(dirty);
  const int from = after == m_saved.begin() ? -1 : *std::prev(after);
  const int depth = m_frame - from;
  if (from < 0 || depth > m_config.max_rollback + MAX_SNAPSHOT_EVERY - 1)
    return Fail(fmt::format("No snapshot to roll back to frame {} from", dirty));
  // Step 5 measurement logging (Step5Counts in Session.h): counts only, read by nothing in the
  // session. How old the wrong guess was, and what differed at the oldest wrong frame between
  // the pad that was used and the input that has arrived, on the seats that are not local. Read
  // straight from m_used and m_remote (not through PadsFor, which counts for the test hooks).
  {
    ++m_step5.guess_age[static_cast<std::size_t>(std::clamp(m_frame - dirty, 1, 11) - 1)];
    unsigned differed = 0;  // bit 0 buttons, 1 main stick, 2 C-stick, 3 triggers
    if (const auto used = m_used.find(dirty); used != m_used.end())
    {
      for (int seat = 0; seat < m_config.seats && seat < MAX_SEATS; ++seat)
      {
        if (IsLocal(seat) || !Plugged(seat, dirty))
          continue;
        const auto& inputs = m_remote[static_cast<std::size_t>(seat)];
        const auto arrived = inputs.find(dirty);
        const Pad& guess = used->second[static_cast<std::size_t>(seat)];
        if (arrived == inputs.end() || IsUnplugged(guess))
          continue;
        for (std::size_t group = 0; group < 4; ++group)
        {
          if (guess[2 * group] != arrived->second[2 * group] ||
              guess[2 * group + 1] != arrived->second[2 * group + 1])
          {
            differed |= 1u << group;
          }
        }
      }
    }
    const std::size_t cause =
        differed == 0 ? 4u : differed == 1 ? 0u : differed == 2 ? 1u : differed == 4 ? 2u : 3u;
    ++m_step5.cause[cause];
  }
  m_last_saved = -1;
  if (!m_game.Load(from))
    return Fail(fmt::format("Loading frame {} failed", from));
  m_saved.erase(m_saved.upper_bound(from), m_saved.end());
  ++m_stats.rollbacks;
  m_stats.resimulated_frames += depth;
  m_stats.deepest_rollback = std::max(m_stats.deepest_rollback, depth);
  ++m_stats.rollback_depths[static_cast<std::size_t>(std::clamp(depth, 1, 8) - 1)];
  m_guessed_frames += m_frame - dirty;
  m_resim_until = m_frame - 1;
  m_game.SetResimulating(true);
  m_game.SetFinalResimFrame(from == m_resim_until);
  const Pads pads = PadsFor(from);
  m_used[from] = pads;
  NoteUsedPads(from, pads, ConfirmedFrame(), m_config.seats);
  m_game.SetPads(from, pads);
  return {StepKind::Rollback, from};
}

Step Session::OnBoundary(int completed_frame, const Pad& local_pad, const Pads* co_pads)
{
  if (!m_error.empty())
    return {StepKind::Ended, m_frame};
  if (!m_transport.Connected() && m_resim_until < 0)
    return Fail("Connection lost");

  if (m_resim_until >= 0)
  {
    const int next = completed_frame + 1;
    if (NeedsSnapshot(next) && !SaveOnce(next))
      return Fail(fmt::format("Saving frame {} failed", next));
    if (completed_frame < m_resim_until)
    {
      const Pads pads = PadsFor(next);
      m_used[next] = pads;
      NoteUsedPads(next, pads, ConfirmedFrame(), m_config.seats);
      m_game.SetPads(next, pads);
      m_game.SetFinalResimFrame(next == m_resim_until);
      return {StepKind::Run, next};
    }
    m_resim_until = -1;
    m_game.SetResimulating(false);
    m_game.SetFinalResimFrame(false);
    if (m_idle_rollback)
    {
      m_idle_rollback = false;
      return {StepKind::IdleDone, m_frame};
    }
  }
  else
  {
    if (completed_frame != m_frame - 1)
    {
      return Fail(fmt::format("Frame alignment lost: frame {} ended, expected {}", completed_frame,
                              m_frame - 1));
    }
    if (NeedsSnapshot(m_frame) && !SaveOnce(m_frame))
      return Fail(fmt::format("Saving frame {} failed", m_frame));

    if (m_wait_pending)
    {
      m_wait_pending = false;
      m_waiting = true;
      ++m_stats.waits;
      return {StepKind::Wait, m_frame};
    }
    StepGuardDelay();
    if (!m_config.late_local_sample)
    {
      if (SampleLocal(local_pad, co_pads, m_frame + m_delay) && m_early_read)
        ++m_stats.boundary_samples;
    }
    else if (SampleLocal(local_pad, co_pads, LateTarget()))
      ++m_stats.boundary_samples;
  }

  ReceivePackets();
  if (!m_error.empty())
    return {StepKind::Ended, m_frame};
  if (m_stalling && m_stall_ended_ms < 0 && m_frame - ConfirmedFrame() <= StallLimit())
    m_stall_ended_ms = m_game.NowMs();
  CheckChecksums();
  if (!m_error.empty())
    return {StepKind::Ended, m_frame};
  if (m_config.authority_seat == m_config.local_seat)
    PlugCaughtUpPeers();
  SendPacket();

  if (m_dirty < m_frame)
    return StartRollback();

  if (m_frame - ConfirmedFrame() > StallLimit())
  {
    if (!m_stalling)
    {
      ++m_stats.stalls;
      m_stall_frame = m_frame;
      m_stall_began_ms = m_game.NowMs();
      m_stall_after_input = ConfirmedFrame() >= 0 && Plugged(m_config.local_seat, m_frame) &&
                            m_frame >= SettleFrom();
      m_stall_seats.clear();
      for (const int seat : MissingInputSeats())
      {
        const int lead = LeadOf(seat);
        if (!IsLocal(seat) && lead >= 0 && lead < MAX_SEATS &&
            std::find(m_stall_seats.begin(), m_stall_seats.end(), lead) == m_stall_seats.end())
        {
          m_stall_seats.push_back(lead);
        }
      }
    }
    m_stalling = true;
    m_stall_ended_ms = -1;
    return {StepKind::Stall, m_frame};
  }
  if (m_stalling && m_stall_after_input && m_last_hitch_frame < m_stall_frame - HITCH_FRAMES &&
      m_last_peer_stall_frame < m_stall_frame - HITCH_FRAMES)
  {
    m_stats.counted_stalls = ++m_link_stalls;
    const double held_ms =
        (m_stall_ended_ms >= 0 ? m_stall_ended_ms : m_game.NowMs()) - m_stall_began_ms;
    const double frame_ms = 1000.0 / m_config.frame_rate;
    for (int k = 0; k < SPARED_FRAMES; ++k)
    {
      if (!(held_ms > (k + 1) * frame_ms + SPARED_SLACK_MS))
        ++m_spared[k];
    }
    m_stats.spared_stalls = m_spared[0];
    const bool spared_by_one = !(held_ms > frame_ms + SPARED_SLACK_MS);
    for (const int lead : m_stall_seats)
    {
      ++m_stalls_by_seat[lead];
      if (spared_by_one)
        ++m_spared_by_seat[lead];
    }
  }
  if (m_stalling || m_waiting)
    m_game.ResetPacing();
  m_stalling = false;
  m_waiting = false;

  // The packets just read can lower the confirmed frame, so this frame may be a guess after all.
  if (NeedsSnapshot(m_frame) && !SaveOnce(m_frame))
    return Fail(fmt::format("Saving frame {} failed", m_frame));

  const int run = m_frame;
  for (int seat = 0; seat < m_config.seats; ++seat)
  {
    if (!IsLocal(seat))
      continue;
    const auto& local_plan = m_plan[seat];
    const auto& inputs = seat == m_config.local_seat ? m_local : m_co_local[seat];
    if (run >= local_plan.plug_from && run < local_plan.unplug_from && run >= LogEnd() &&
        !inputs.contains(run))
      return Fail(fmt::format("No local input for frame {}", run));
  }
  const Pads pads = PadsFor(run);
  m_used[run] = pads;
  NoteUsedPads(run, pads, ConfirmedFrame(), m_config.seats);
  m_game.SetPads(run, pads);
  m_applied_sample.reset();
  if (const auto sampled = m_sample_times.find(run); sampled != m_sample_times.end())
    m_applied_sample = sampled->second;
  m_sample_times.erase(m_sample_times.begin(), m_sample_times.upper_bound(run));
  ++m_frame;
  if (m_frame - m_window_start >= m_config.frame_rate)
  {
    AdaptDelay();
    ChooseSnapshotEvery();
  }
  TrackAdvantage();
  UpdateLateness();

  AppendConfirmedToLog();
  if (m_config.authority_seat == m_config.local_seat)
  {
    for (int s = 0; s < m_config.seats; ++s)
    {
      const SeatPlan& plan = m_plan[s];
      const bool local_co = IsLocal(s) && s != m_config.local_seat && plan.live_from != NEVER;
      if ((InPlay(s) || local_co) && plan.unplug_from != NEVER && m_frame > plan.unplug_from &&
          (local_co || m_received[s] >= plan.unplug_from - 1))
      {
        if (local_co)
          RetireSeat(s);
        else
          DropSeat(s);
      }
    }
  }

  const int oldest = m_frame - m_config.max_rollback - MAX_SNAPSHOT_EVERY - 1;
  int oldest_unacked = INT_MAX;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (InPlay(s) && LeadOf(s) == s)
      oldest_unacked = std::min(oldest_unacked, m_acked[s] + 1);
  }
  const int keep_local = std::min({oldest, oldest_unacked,
      m_config.per_peer_inputs ? m_frame - HISTORY_AHEAD : oldest});
  std::erase_if(m_local, [keep_local](const auto& e) { return e.first < keep_local; });
  for (const int seat : m_config.co_seats)
    std::erase_if(m_co_local[seat], [keep_local](const auto& e) { return e.first < keep_local; });
  std::erase_if(m_used, [oldest](const auto& e) { return e.first < oldest; });
  m_saved.erase(m_saved.begin(), m_saved.lower_bound(oldest));
  for (int s = 0; s < m_config.seats; ++s)
  {
    auto& inputs = m_remote[s];
    while (inputs.size() > 1 && std::next(inputs.begin())->first < oldest)
      inputs.erase(inputs.begin());
  }
  std::erase_if(m_local_checksums, [this](const auto& e) { return e.first < m_frame - 600; });
  std::erase_if(m_peer_checksums, [this](const auto& e) { return e.first.first < m_frame - 600; });

  m_stats.confirmed_frame = ConfirmedFrame();
  return {StepKind::Run, run};
}

std::optional<std::chrono::steady_clock::time_point> Session::TakeAppliedSample()
{
  return std::exchange(m_applied_sample, std::nullopt);
}

bool Session::SaveOnce(int frame)
{
  if (m_last_saved == frame)
    return true;
  if (!m_game.Save(frame))
    return false;
  m_last_saved = frame;
  m_saved.insert(frame);
  ++m_stats.saves;
  return true;
}

void Session::ChooseSnapshotEvery()
{
  if (m_config.snapshot_every > 0)
  {
    m_snapshot_every = m_config.snapshot_every;
  }
  else
  {
    const double save_ms = std::isfinite(m_game.SaveMs()) ? m_game.SaveMs() : 0;
    int& k = m_snapshot_every;
    while (k < MAX_SNAPSHOT_EVERY && save_ms > SAVE_MS_PER_SPACING * k + SPACING_DEAD_BAND_MS)
      ++k;
    while (k > 1 && save_ms < SAVE_MS_PER_SPACING * (k - 1) - SPACING_DEAD_BAND_MS)
      --k;
  }
  m_stats.snapshot_every = m_snapshot_every;
}

bool Session::LocalSampled(int target) const
{
  for (int seat = 0; seat < m_config.seats; ++seat)
  {
    if (!IsLocal(seat))
      continue;
    const SeatPlan& plan = m_plan[seat];
    if (plan.plug_from == NEVER || target < plan.plug_from || target >= plan.unplug_from)
      continue;
    const auto& inputs = seat == m_config.local_seat ? m_local : m_co_local[seat];
    if (inputs.empty() || inputs.rbegin()->first < target)
      return false;
  }
  return true;
}

bool Session::LocalPlanned(int target) const
{
  for (int seat = 0; seat < m_config.seats; ++seat)
  {
    const SeatPlan& plan = m_plan[seat];
    if (IsLocal(seat) && plan.plug_from != NEVER && target >= plan.plug_from &&
        target < plan.unplug_from)
      return true;
  }
  return false;
}

bool Session::NeedsBoundarySample() const
{
  if (!m_config.late_local_sample)
    return true;
  if (m_resim_until >= 0)
    return false;
  return !LocalPlanned(LateTarget()) || !LocalSampled(LateTarget());
}

bool Session::LateSampleDue() const
{
  return m_config.late_local_sample && m_error.empty() && m_resim_until < 0 && !CatchingUp() &&
         !LocalSampled(LateTarget());
}

bool Session::EarlySampleDue() const
{
  return m_early_read && !m_config.late_local_sample && m_error.empty() && m_resim_until < 0 &&
         !CatchingUp() && !LocalSampled(m_frame + m_delay);
}

bool Session::SampleEarly(const Pads& pads, double ms_after_boundary)
{
  if (!EarlySampleDue())
    return false;
  if (!SampleLocal(pads[m_config.local_seat], &pads, m_frame + m_delay))
    return false;
  ++m_stats.early_samples;
  m_stats.early_sample_ms += ms_after_boundary;
  SendPacket();
  return true;
}

bool Session::SampleLate(const Pads& pads, double ms_after_boundary)
{
  if (!LateSampleDue())
    return false;
  if (!SampleLocal(pads[m_config.local_seat], &pads, LateTarget()))
    return false;
  ++m_stats.late_samples;
  m_stats.late_sample_ms += ms_after_boundary;
  SendPacket();
  return true;
}

bool Session::SampleLocal(const Pad& local_pad, const Pads* co_pads, int target)
{
  bool sampled = false;
  for (int seat = 0; seat < m_config.seats; ++seat)
  {
    if (!IsLocal(seat))
      continue;
    const SeatPlan& plan = m_plan[seat];
    if (plan.plug_from == NEVER || target < plan.plug_from || target >= plan.unplug_from)
      continue;
    auto& inputs = seat == m_config.local_seat ? m_local : m_co_local[seat];
    const int newest = inputs.empty() ? plan.plug_from - 1 : inputs.rbegin()->first;
    const bool own = seat == m_config.local_seat;
    if (target <= newest)
    {
      // Dropped-input count (Stats::local_refused): this pad goes nowhere.
      if (own && !inputs.empty())
      {
        ++(target == newest ? m_stats.local_repolls : m_stats.local_refused);
        const Pad& kept = inputs.rbegin()->second;
        if (local_pad != kept)
        {
          ++m_stats.local_refused_changed;
          m_refused_bits =
              static_cast<u16>(m_refused_bits | (PadButtons(local_pad) & ~PadButtons(kept)));
        }
      }
      continue;
    }
    const Pad held = inputs.empty() ? Pad{} : inputs.rbegin()->second;
    for (int frame = newest + 1; frame < target; ++frame)
      inputs[frame] = held;
    inputs[target] = seat == m_config.local_seat ? local_pad :
                        (co_pads ? (*co_pads)[seat] : Pad{});
    if (own)
    {
      ++m_stats.local_stored;
      m_stats.local_held_frames += std::max(target - newest - 1, 0);
      if (const u16 lost = static_cast<u16>(m_refused_bits & ~PadButtons(local_pad)); lost != 0)
      {
        for (u16 bits = lost; bits != 0; bits = static_cast<u16>(bits & (bits - 1)))
          ++m_stats.local_lost_presses;
        m_stats.local_lost_last_frame = target;
      }
      m_refused_bits = 0;
      const auto now = std::chrono::steady_clock::now();
      if (m_last_stored_time)
      {
        const double periods = std::chrono::duration<double>(now - *m_last_stored_time).count() *
                               m_config.frame_rate;
        ++m_stats.local_sample_gaps[periods < 0.5 ? 0 : periods < 1.5 ? 1 : periods < 2.5 ? 2 : 3];
      }
      m_last_stored_time = now;
    }
    sampled = true;
    if (seat == m_config.local_seat)
      m_sample_times[target] = std::chrono::steady_clock::now();
    if (seat == m_config.local_seat &&
        (m_delay_marks.empty() || m_delay_marks.back().second != m_delay))
    {
      m_delay_marks.emplace_back(target, m_delay);
      if (m_delay_marks.size() > 16)
        m_delay_marks.pop_front();
    }
  }
  return sampled;
}

int Session::DelayOfInput(int frame) const
{
  for (auto it = m_delay_marks.rbegin(); it != m_delay_marks.rend(); ++it)
  {
    if (it->first <= frame)
      return it->second;
  }
  return m_delay_marks.empty() ? m_delay : m_delay_marks.front().second;
}

void Session::OnRoundTrip(int rtt_ms)
{
  if (rtt_ms < 0 || rtt_ms > MAX_RTT_MS)
    return;
  m_rtts.push_back(rtt_ms);
  if (static_cast<int>(m_rtts.size()) > RTT_SAMPLES)
    m_rtts.pop_front();
  const int count = static_cast<int>(m_rtts.size());
  if (count < MIN_RTT_SAMPLES)
    return;
  std::array<int, RTT_SAMPLES> sorted{};
  const auto end = std::copy(m_rtts.begin(), m_rtts.end(), sorted.begin());
  const auto middle = sorted.begin() + (count - 1) / 2;
  std::nth_element(sorted.begin(), middle, end);
  m_typical_rtt = *middle;
  m_stats.rtt_median = *m_typical_rtt;
  RaiseToLink();
}

void Session::SetGuardDelay(std::optional<int> frames)
{
  if (frames)
    frames = std::clamp(*frames, 1, MAX_GUARD_DELAY);
  if (frames == m_guard_delay)
    return;
  if (frames && !m_guard_delay)
    m_guard_saved_delay = m_delay;
  m_guard_delay = frames;
  if (frames)
  {
    m_stats.guard_delay = m_delay;
    return;  // StepGuardDelay raises it, a step per frame
  }
  const int from = m_delay;
  m_delay = m_guard_saved_delay;
  m_stats.delay = m_delay;
  m_stats.guard_delay = 0;
  // The window the guard ends in measured the guard delay's needs, not the match's.
  m_guard_skip_window = true;
  if (from != m_delay)
  {
    NoteDelay(from, fmt::format("guard window over: back to the match's delay; the local presses "
                                "for the next {} frames are dropped (those frames were sent at "
                                "the guard delay)",
                                from - m_delay));
  }
}

void Session::StepGuardDelay()
{
  if (!m_guard_delay || m_delay >= *m_guard_delay)
    return;
  m_delay = std::min(m_delay + GUARD_DELAY_STEP, *m_guard_delay);
  m_stats.guard_delay = m_delay;
  if (m_delay == *m_guard_delay)
  {
    NoteDelay(m_guard_saved_delay,
              fmt::format("guard window: every frame waits for confirmed input, so the input goes "
                          "out ahead (raised {} frames per frame, the frames between get the held "
                          "pad)",
                          GUARD_DELAY_STEP));
  }
}

int Session::PlanDelay() const
{
  return m_guard_delay ? std::max({m_config.max_delay, *m_guard_delay, m_delay}) :
                         std::max(m_config.max_delay, m_delay);
}

void Session::RaiseToLink()
{
  if (m_fixed_delay || m_guard_delay || m_config.max_delay <= m_config.input_delay)
    return;
  const std::optional<int> link = LatencyDelay(-LINK_DEAD_BAND_MS);
  if (!link || *link <= m_delay)
    return;
  const int from = m_delay;
  m_delay = *link;
  m_delay_from_link = true;
  ++m_stats.delay_raises;
  m_stats.delay = m_delay;
  NoteDelay(from, fmt::format("the link (round trips to the relay: median {} ms here, {} ms "
                              "there) needs {}",
                              m_stats.rtt_median, m_stats.peer_rtt_median, *link));
}

void Session::NoteDelay(int from, std::string why)
{
  if (m_delay_notes.size() >= MAX_DELAY_NOTES)
    m_delay_notes.erase(m_delay_notes.begin());
  m_delay_notes.push_back(
      fmt::format("input delay {} -> {} at frame {}: {}", from, m_delay, m_frame, why));
}

void Session::OnLocalHitch()
{
  ++m_hitches;
  m_stats.hitches = m_hitches;
  m_last_hitch_frame = m_frame;
}

void Session::OnLoadHitch()
{
  ++m_stats.load_hitches;
  m_last_hitch_frame = m_frame;
}

void Session::SetFixedDelay(std::optional<int> frames, bool automatic)
{
  if (frames)
    frames = std::clamp(*frames, std::min(1, m_config.max_delay), m_config.max_delay);
  m_fixed_delay_automatic = frames && automatic;
  m_stats.delay_automatic = m_fixed_delay_automatic;
  if (frames == m_fixed_delay)
    return;
  // In a guard window the change is to the delay the window ends with.
  const int guard_now = m_delay;
  if (m_guard_delay)
    m_delay = m_guard_saved_delay;
  const int from = m_delay;
  m_fixed_delay = frames;
  if (m_fixed_delay)
  {
    m_delay = *m_fixed_delay;
  }
  else if (m_config.max_delay > m_config.input_delay)
  {
    m_delay = LatencyDelay(-LINK_DEAD_BAND_MS).value_or(m_config.input_delay);
    m_delay_from_link = true;
    m_link_below_windows = 0;
    m_need_history.fill(NO_NEED);
    m_evidence_windows = 0;
    m_quiet_windows = 0;
    m_hold_windows = STALL_HOLD_WINDOWS;
    m_windows_since_lower = INT_MAX / 2;
  }
  else
  {
    m_delay = m_config.input_delay;
  }
  m_stats.delay = m_delay;
  m_stats.delay_fixed = m_fixed_delay.has_value();
  if (m_delay != from)
  {
    const char* why = "adaptive again, from the link's";
    if (m_fixed_delay)
      why = m_fixed_delay_automatic ? "automatic, from the player ping" : "chosen by the player";
    NoteDelay(from, fmt::format("{}{}", why, m_guard_delay ? " (from the guard window's end)" : ""));
  }
  if (m_guard_delay)
  {
    m_guard_saved_delay = m_delay;
    m_delay = guard_now;
  }
}

double Session::FramesFromMs(double ms) const
{
  return ms * m_config.frame_rate / 1000.0;
}

int Session::RoundTripFrames(int seat) const
{
  const std::optional<int> theirs = m_peer_rtt[LeadOf(seat)];
  if (!m_typical_rtt && !theirs)
    return 6;
  const int mine = m_typical_rtt ? *m_typical_rtt : *theirs;
  const int other = theirs ? *theirs : mine;
  return static_cast<int>(std::ceil(FramesFromMs(mine + other)));
}

std::optional<int> Session::LatencyDelay(double margin_ms) const
{
  if (!m_typical_rtt)
    return std::nullopt;
  std::optional<int> peer;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (!InPlay(s) || LeadOf(s) != s)
      continue;
    if (!m_peer_rtt[s])
      return std::nullopt;
    peer = std::max(peer.value_or(0), *m_peer_rtt[s]);
  }
  if (!peer)
    return std::nullopt;
  const double one_way = (*m_typical_rtt + *peer) / 2.0 + margin_ms;
  const int frames = static_cast<int>(std::ceil(FramesFromMs(one_way) - 1e-6));
  const int wanted = frames + LATENCY_SLACK_FRAMES - m_config.max_rollback;
  return std::clamp(wanted, m_config.input_delay, m_config.max_delay);
}

void Session::AdaptDelay()
{
  m_window_start = m_frame;
  m_last_resimulated = m_guessed_frames - m_window_resimulated;
  m_window_resimulated = m_guessed_frames;
  int need = NO_NEED;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (IsLocal(s) || LeadOf(s) != s)
      continue;
    if (m_peer_stalls[s] > m_peer_stalls_seen[s] &&
        m_frame - m_edge_frame[s] <= EDGE_WINDOWS * m_config.frame_rate)
    {
      const int stalls = std::min(m_peer_stalls[s] - m_peer_stalls_seen[s], m_config.frame_rate);
      int frames = 1;
      if (m_peer_reports_spared[s])
      {
        frames = SPARED_FRAMES + 1;
        int spared = 0;
        for (int k = 0; k < SPARED_FRAMES; ++k)
        {
          spared = std::max(spared, m_peer_spared[s][k] - m_peer_spared_seen[s][k]);
          if (spared >= stalls)
          {
            frames = k + 1;
            break;
          }
        }
      }
      const int carried = m_peer_stall_delay[s] != INT_MAX ? m_peer_stall_delay[s] : m_delay;
      need = std::max(need, carried + frames);
    }
    m_peer_stalls_seen[s] = m_peer_stalls[s];
    m_peer_spared_seen[s] = m_peer_spared[s];
    m_peer_stall_delay[s] = INT_MAX;
  }
  // A guard window's seconds (and the one it ends in) say what the guard delay needed, not what
  // the match's delay needs: they are left out of the evidence.
  if (m_guard_delay || std::exchange(m_guard_skip_window, false))
  {
    m_window_peer_reach = 0;
    return;
  }
  need = std::max(need, std::min(std::exchange(m_window_peer_reach, 0) - m_config.max_rollback,
                                 m_delay));
  std::shift_left(m_need_history.begin(), m_need_history.end(), 1);
  m_need_history.back() = need;
  m_evidence_windows = std::min(m_evidence_windows + 1, NEED_WINDOWS);
  static_assert(ROOM_WINDOWS <= NEED_WINDOWS && MAX_STALL_HOLD_WINDOWS < INT_MAX / 4);
  int tight = 0;
  int over = 0;
  for (int w = NEED_WINDOWS - ROOM_WINDOWS; w < NEED_WINDOWS; ++w)
  {
    tight += m_need_history[w] >= m_delay - 2 && m_need_history[w] <= m_delay ? 1 : 0;
    over += m_need_history[w] > m_delay ? 1 : 0;
  }
  const bool room = tight == 0 && over <= LONE_WINDOWS;
  const bool quiet = need < m_delay - 2 || need > m_delay;
  m_quiet_windows = quiet ? std::min(m_quiet_windows + 1, INT_MAX / 2) : 0;
  m_windows_since_lower = std::min(m_windows_since_lower + 1, INT_MAX / 2);
  if (m_windows_since_lower == PROBATION_WINDOWS)
    m_hold_windows = std::max(m_hold_windows / 2, STALL_HOLD_WINDOWS);
  if (m_fixed_delay || m_config.max_delay <= m_config.input_delay)
    return;

  const int link = LatencyDelay(-LINK_DEAD_BAND_MS).value_or(m_typical_rtt ? m_delay :
                                                                             m_config.input_delay);
  const int link_holds =
      LatencyDelay(LINK_DEAD_BAND_MS).value_or(m_typical_rtt ? m_delay : m_config.input_delay);
  m_link_below_windows = link_holds < m_delay ? m_link_below_windows + 1 : 0;
  int raise_for = 0;
  int spared_windows = 0;
  for (int k = 1; m_delay + k <= m_config.max_delay && raise_for == 0; ++k)
  {
    int spared = 0;
    for (int w = NEED_WINDOWS - m_evidence_windows; w < NEED_WINDOWS; ++w)
      spared += m_need_history[w] > m_delay && m_need_history[w] <= m_delay + k ? 1 : 0;
    if (spared >= k * RAISE_SPARED)
    {
      raise_for = k;
      spared_windows = spared;
    }
  }
  const bool link_down = m_delay_from_link && m_link_below_windows >= LINK_HOLD_WINDOWS;
  const int from = m_delay;
  if (raise_for > 0)
  {
    std::string needs;
    for (int w = NEED_WINDOWS - m_evidence_windows; w < NEED_WINDOWS; ++w)
    {
      if (m_need_history[w] > m_delay)
        needs += fmt::format("{}{}", needs.empty() ? "" : " ", m_need_history[w]);
    }
    m_quiet_windows = 0;
    m_delay_from_link = false;
    const int raised = std::clamp(m_delay + 1, link, m_config.max_delay);
    const bool revert = m_windows_since_lower < PROBATION_WINDOWS;
    if (revert)
    {
      ++m_stats.delay_reverts;
      m_hold_windows = std::min(m_hold_windows * 2, MAX_STALL_HOLD_WINDOWS);
      m_windows_since_lower = INT_MAX / 2;
    }
    else
    {
      ++m_stats.delay_raises;
    }
    m_delay = raised;
    NoteDelay(from, fmt::format("{} frame{} more would have spared the others' stalls on this "
                                "player's inputs in {} of the last {} s (the delays those "
                                "seconds needed: {}){}",
                                raise_for, raise_for == 1 ? "" : "s", spared_windows,
                                m_evidence_windows, needs,
                                revert ? fmt::format("; undoes a step down, the next one waits "
                                                     "for {} quiet s",
                                                     m_hold_windows) :
                                         ""));
  }
  else if (link > m_delay)
  {
    RaiseToLink();
  }
  else if (m_delay > link_holds && room && (link_down || m_quiet_windows >= m_hold_windows))
  {
    std::string needs;
    for (int w = NEED_WINDOWS - ROOM_WINDOWS; w < NEED_WINDOWS; ++w)
    {
      needs += fmt::format("{}{}", needs.empty() ? "" : " ",
                           m_need_history[w] == NO_NEED ? std::string("-") :
                                                          std::to_string(m_need_history[w]));
    }
    --m_delay;
    ++m_stats.delay_lowers;
    m_windows_since_lower = 0;
    m_evidence_windows = 0;
    NoteDelay(from, link_down ? fmt::format("the link has needed {} for {} s", link_holds,
                                            m_link_below_windows) :
                                fmt::format("{} quiet s, and room for a frame less (in the "
                                            "last {} s, no second a frame less would have "
                                            "stalled the others or run them within a frame of "
                                            "their window's edge, nor more than one this delay "
                                            "did not spare either: the delays those seconds "
                                            "needed: {})",
                                            m_quiet_windows, ROOM_WINDOWS, needs));
  }
  m_stats.delay = m_delay;
}

void Session::SteerSpeed(std::optional<double> ahead)
{
  double target = 1.0;
  if (ahead && std::abs(*ahead) >= SPEED_DEAD_ZONE)
    target = std::clamp(1.0 - *ahead * SPEED_PER_FRAME, MIN_SPEED, MAX_SPEED);
  m_speed_scale += (target - m_speed_scale) * SPEED_LERP;
  ++m_stats.speed_steps;
  m_stats.speed_least = std::min(m_stats.speed_least, m_speed_scale);
  m_stats.speed_most = std::max(m_stats.speed_most, m_speed_scale);
  if (std::abs(m_speed_scale - 1.0) > 0.001)
    ++m_stats.speed_steered;
}

void Session::TrackAdvantage()
{
  if (!m_config.time_sync || CatchingUp())
  {
    m_speed_scale = 1.0;
    return;
  }
  std::optional<double> balance;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (IsLocal(s) || LeadOf(s) != s || !m_advantage[s] || !InPlay(s) || !Plugged(s, m_frame))
      continue;
    auto& smoothed = m_smoothed_advantage[s];
    smoothed = smoothed ? *smoothed + (*m_advantage[s] - *smoothed) / 8 : *m_advantage[s];
    if (m_remote_advantage[s])
    {
      const double b = (*smoothed - *m_remote_advantage[s]) / 2;
      balance = std::max(balance.value_or(b), b);
    }
  }
  if (m_config.smooth_time_sync)
    SteerSpeed(balance);
  if (balance)
  {
    m_balance_sum += *balance;
    ++m_balance_samples;
  }
  if (m_frame - m_sync_start < TIME_SYNC_FRAMES)
    return;
  m_sync_start = m_frame;
  if (m_balance_samples > 0)
  {
    const double average = m_balance_sum / m_balance_samples;
    m_stats.frame_advantage = average;
    m_wait_pending = !m_config.smooth_time_sync && average > TIME_SYNC_LEAD;
  }
  m_balance_sum = 0;
  m_balance_samples = 0;
}

Pads Session::PadsFor(int frame, bool hold_local) const
{
  if (frame >= m_log_base && frame < LogEnd())
    return m_log[frame - m_log_base];
  Pads pads{};
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (!Plugged(s, frame))
      pads[s] = UNPLUGGED_PAD;
  }
  const auto local_input = [frame, hold_local](const std::map<int, Pad>& inputs) -> const Pad* {
    if (const auto it = inputs.find(frame); it != inputs.end())
      return &it->second;
    if (!hold_local)
      return nullptr;
    const auto after = inputs.upper_bound(frame);
    return after == inputs.begin() ? nullptr : &std::prev(after)->second;
  };
  if (const Pad* pad = local_input(m_local); pad && Plugged(m_config.local_seat, frame))
    pads[m_config.local_seat] = *pad;
  for (const int seat : m_config.co_seats)
    if (const Pad* pad = local_input(m_co_local[seat]); pad && IsLocal(seat) && Plugged(seat, frame))
      pads[seat] = *pad;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (IsLocal(s) || !Plugged(s, frame))
      continue;
    const auto& inputs = m_remote[s];
    if (const auto exact = inputs.find(frame); exact != inputs.end())
    {
      pads[s] = exact->second;
      continue;
    }
    const auto after = inputs.upper_bound(frame);
    if (after != inputs.begin())
    {
      auto guess = std::prev(after);
      // The misprediction test: guess from an older input (TestHooks).
      if (s_test_hooks.mispredict_frames > 0 &&
          TestSeat(s_test_hooks.mispredict_seats, m_config.local_seat))
      {
        for (int back = 0; back < s_test_hooks.mispredict_frames && guess != inputs.begin(); ++back)
          --guess;
        ++s_test_forced_guesses;
      }
      pads[s] = guess->second;
    }
  }
  for (const auto& [seat, prefix] : m_departed)
    if (const Pad* pad = DepartedPad(seat, frame))
      pads[seat] = *pad;
  const auto gates_frame = [frame](const auto& gate) {
    return frame >= gate.first && frame < gate.second;
  };
  if ((m_start_gate && gates_frame(*m_start_gate)) ||
      std::ranges::any_of(m_previous_start_gates, gates_frame))
  {
    for (Pad& pad : pads)
      pad[0] &= static_cast<u8>(~PAD_WIRE_START_HIGH);
  }
  return pads;
}

bool Session::NeedsSnapshot(int frame) const
{
  if (frame % m_config.checksum_every == 0)
    return true;
  if (frame <= ConfirmedFrame())
    return false;
  const auto newer = m_saved.lower_bound(frame);
  return newer == m_saved.begin() || frame - *std::prev(newer) >= m_snapshot_every;
}

int Session::ConfirmedFrame() const
{
  int confirmed = DepartedThrough(m_config.local_seat);
  for (int s = 0; s < m_config.seats; ++s)
  {
    confirmed = std::min(confirmed, IsLocal(s) ? DepartedThrough(s) : KnownThrough(s));
  }
  return confirmed >= NEVER ? m_frame : confirmed;
}

void Session::ReceivePackets()
{
  for (const Packet& packet : m_transport.Receive())
  {
    const int lead = packet.seat;
    if (packet.groups && (lead != m_config.authority_seat || !packet.roster))
    {
      FailPeer("Invalid roster groups");
      return;
    }
    if (lead < 0 || lead >= m_config.seats || IsLocal(lead) || !InPlay(lead))
      continue;
    if (LeadOf(lead) != lead)
      continue;
    ReceiveOne(packet);
    if (!m_error.empty())
      return;
    if (!InPlay(lead))
      continue;
    std::array<bool, MAX_SEATS> seen{};
    seen[lead] = true;
    for (const auto& [seat, inputs] : packet.co)
    {
      if (seat < 0 || seat >= m_config.seats || seen[seat] ||
          inputs.size() != packet.pads.size())
      {
        FailPeer("Invalid input group");
        return;
      }
      seen[seat] = true;
      if ((!InPlay(seat) || LeadOf(seat) != lead) &&
          (m_retired_co_leads[seat] & (1u << lead)))
        continue;
      if (IsLocal(seat) || !InPlay(seat) || LeadOf(seat) != lead)
      {
        FailPeer("Invalid input group");
        return;
      }
      Packet input;
      input.seat = seat;
      input.sequence = packet.sequence;
      input.first_frame = packet.first_frame;
      input.current_frame = packet.current_frame;
      input.ack = packet.ack;
      input.history_ack = packet.history_ack;
      input.values_ack = packet.values_ack;
      input.rtt = packet.rtt;
      input.pads = inputs;
      ReceiveOne(input, true);
      if (!m_error.empty())
        return;
    }
  }
}

void Session::ReceiveOne(const Packet& packet, bool input_only)
{
  const int s = packet.seat;
  if (s < 0 || s >= m_config.seats || IsLocal(s) || !InPlay(s))
    return;
  // A peer in a guard window sends its input up to MAX_GUARD_DELAY frames ahead, whatever this
  // machine's own state.
  const int window = MAX_FRAMES_AHEAD + std::max(m_config.max_delay, MAX_GUARD_DELAY);
  const int far_limit = CatchingUp() ? (1 << 30) : m_frame + window;
  if (packet.pads.size() > static_cast<size_t>(MAX_PADS_IN_PACKET) || packet.first_frame < 0 ||
      packet.first_frame > m_frame + window ||
      packet.first_frame + static_cast<int>(packet.pads.size()) > m_frame + window + 1 ||
      packet.current_frame < 0 || packet.current_frame > far_limit ||
      (packet.checksum_frame && (*packet.checksum_frame < 0 || *packet.checksum_frame > far_limit)) ||
      packet.history.size() > static_cast<size_t>(MAX_HISTORY_IN_PACKET) ||
      packet.history_first < 0 || packet.history_ack > far_limit)
  {
    FailPeer(fmt::format("Player {} sent an invalid packet", s + 1));
    return;
  }
  const bool stale = packet.sequence > 0 && packet.sequence <= m_peer_sequence[s];
  m_peer_sequence[s] = std::max(m_peer_sequence[s], packet.sequence);
  const bool from_authority = !input_only && s == m_config.authority_seat;
  if (from_authority && !stale && packet.groups && !ApplyGroups(packet))
    return;
  if (from_authority && m_config.per_peer_inputs)
  {
    if (!stale)
      for (int peer = 0; peer < m_config.seats; ++peer)
        m_authority_ack[peer] = std::max(m_authority_ack[peer], packet.ack[peer]);
    for (const auto& [seat, stay] : packet.departed)
    {
      if (seat < 0 || seat >= m_config.seats || seat == m_config.authority_seat || stay.from < 0 ||
          stay.until < stay.from || stay.until > NEVER || stay.first_frame < stay.from ||
          stay.pads.size() > MAX_PADS_IN_PACKET ||
          stay.first_frame + static_cast<int>(stay.pads.size()) > stay.until)
      {
        FailPeer("Invalid completed seat inputs");
        return;
      }
      if (stay.until <= LogEnd())
        continue;
      auto& held = m_departed[seat];
      if (held.from != NEVER && stay.until < held.until)
        continue;
      if (held.from == NEVER)
        held = {stay.from, stay.until, std::max(LogEnd(), stay.from), {}};
      held.from = std::min(held.from, stay.from);
      held.until = std::max(held.until, stay.until);
      const int discard = std::min(std::max(0, LogEnd() - held.first_frame),
                                   static_cast<int>(held.pads.size()));
      held.pads.erase(held.pads.begin(), held.pads.begin() + discard);
      held.first_frame = std::max(held.first_frame + discard, LogEnd());
      int seeded = 0;
      for (int frame = held.first_frame + static_cast<int>(held.pads.size());
           frame < std::min({stay.first_frame, stay.until, m_frame + HISTORY_AHEAD}) &&
           seeded < MAX_PADS_IN_PACKET; ++frame, ++seeded)
      {
        const auto& local = seat == m_config.local_seat ? m_local : m_co_local[seat];
        if (m_local_retired[seat] && frame < m_local_co_until[seat] && local.contains(frame))
          held.pads.push_back(local.at(frame));
        else if (frame < m_plan[seat].plug_from || frame >= m_plan[seat].unplug_from)
          held.pads.push_back(UNPLUGGED_PAD);
        else if ((IsLocal(seat) || m_local_retired[seat]) && local.contains(frame))
          held.pads.push_back(local.at(frame));
        else if (m_remote[seat].contains(frame))
          held.pads.push_back(m_remote[seat].at(frame));
        else
          break;
      }
      for (size_t i = 0; i < stay.pads.size(); ++i)
      {
        const int frame = stay.first_frame + static_cast<int>(i);
        const int end = held.first_frame + static_cast<int>(held.pads.size());
        if (frame > m_frame + HISTORY_AHEAD)
          break;
        if (frame < held.first_frame || frame > end)
          continue;
        if (frame == end)
          held.pads.push_back(stay.pads[i]);
        if (const auto used = m_used.find(frame); used != m_used.end() &&
            used->second[seat] != PadsFor(frame)[seat])
          m_dirty = std::min(m_dirty, frame);
      }
      if (!held.pads.empty())
        m_received[seat] = std::max(m_received[seat],
                                    held.first_frame + static_cast<int>(held.pads.size()) - 1);
    }
  }
  if (from_authority && packet.roster && !stale)
  {
    if (m_config.per_peer_inputs && packet.start_gate && packet.start_gate != m_start_gate)
    {
      const auto [from, until] = *packet.start_gate;
      if (from < 0 || until < from || until > NEVER)
      {
        FailPeer("Invalid batch start gate");
        return;
      }
      const int changed = m_start_gate && from == m_start_gate->first ?
          std::min(until, m_start_gate->second) : from;
      if (changed < m_frame && changed >= LogEnd())
        m_dirty = std::min(m_dirty, changed);
      if (m_start_gate && from != m_start_gate->first && m_start_gate->second != NEVER &&
          m_start_gate->second > LogEnd())
        m_previous_start_gates.push_back(*m_start_gate);
      m_start_gate = packet.start_gate;
    }
    if (!packet.groups && !ApplyGroups(packet))
      return;
    ApplyRoster(*packet.roster);
    if (!m_error.empty())
      return;
  }
  if (from_authority && !stale)
    PrepareCoPrefixReplies(packet);
  if (from_authority && packet.history_seat == m_config.local_seat && !packet.history.empty())
  {
    ReceiveHistory(packet);
    if (!m_error.empty())
      return;
  }
  if (!input_only && m_config.authority_seat == m_config.local_seat)
  {
    ReceiveCoPrefixReplies(packet);
    if (!m_error.empty())
      return;
    if (packet.history_ack > m_history_acked[s])
    {
      m_history_acked[s] = std::min(packet.history_ack, LogEnd() - 1);
      m_history_stuck[s] = 0;
    }
    m_values_acked[s] = std::max(m_values_acked[s], packet.values_ack);
    if (packet.leaving)
    {
      if (m_plan[s].plug_from == NEVER)
      {
        bool grouped = false;
        for (int seat = 0; seat < m_config.seats; ++seat)
          grouped = grouped || (seat != s && LeadOf(seat) == s);
        if (grouped)
          DropSeat(s);
        else
        {
          m_plan[s].live_from = NEVER;
          m_lead[s] = s;
          m_group_known[s] = false;
        }
        return;
      }
      UnplugSeat(s);
    }
  }
  for (size_t i = 0; i < packet.pads.size(); ++i)
  {
    const int f = packet.first_frame + static_cast<int>(i);
    const Pad& pad = packet.pads[i];
    if (!Plugged(s, f) || f < LogEnd())
      continue;
    if (f > m_received[s] && f < m_frame && !m_used.contains(f) && !m_remote[s].contains(f))
    {
      Fail(fmt::format("Player {}'s input for frame {} arrived after that frame could be re-run",
                       s + 1, f));
      return;
    }
    auto [it, inserted] = m_remote[s].emplace(f, pad);
    if (!inserted)
    {
      if (it->second != pad)
      {
        Fail(fmt::format("Player {} changed its input for frame {}", s + 1, f));
        return;
      }
      continue;
    }
    if (const auto used = m_used.find(f); used != m_used.end() && used->second[s] != PadsFor(f)[s])
      m_dirty = std::min(m_dirty, f);
  }
  AdvanceReceived(s);
  if (input_only)
  {
    if (!stale)
      m_remote_frame[s] = packet.current_frame;
    return;
  }
  for (int peer = 0; peer < m_config.seats; ++peer)
    m_peer_ack[s][peer] = std::max(m_peer_ack[s][peer], packet.ack[peer]);
  int ack = packet.ack[m_config.local_seat];
  for (const int seat : m_config.co_seats)
    if (Plugged(seat, packet.current_frame))
      ack = std::min(ack, packet.ack[seat]);
  const int acked_before = m_acked[s];
  if (ack >= -1 && ack <= m_frame + window)
    m_acked[s] = std::max(m_acked[s], ack);
  if (stale)
  {
    AddPeerChecksum(s, packet);
    return;
  }
  if (ack >= 0 && Plugged(m_config.local_seat, packet.current_frame) &&
      Plugged(s, packet.current_frame) && m_last_hitch_frame < m_frame - HITCH_FRAMES)
  {
    const int lag = std::clamp(packet.current_frame - ack, 0, MAX_FRAMES_AHEAD);
    m_window_peer_reach = std::max(m_window_peer_reach, lag + DelayOfInput(ack));
    if (lag >= m_config.max_rollback)
      m_edge_frame[s] = m_frame;
  }
  m_remote_frame[s] = packet.current_frame;
  int peer_frame = packet.current_frame;
  if (!CatchingUp() && PeersInPlay() == 2 && Plugged(s, packet.current_frame) &&
      m_received[s] >= m_plan[s].plug_from)
  {
    m_late_sum[s] += packet.current_frame - m_received[s];
    ++m_late_samples[s];
    peer_frame = std::min(peer_frame, m_received[s] + 1);
  }
  m_advantage[s] = m_frame - peer_frame;
  if (packet.advantage)
  {
    constexpr int bound = MAX_FRAMES_AHEAD * 10;
    m_remote_advantage[s] = std::clamp(*packet.advantage, -bound, bound) / 10.0;
  }
  if (packet.rtt && m_peer_rtt[s] != std::clamp(*packet.rtt, 0, MAX_RTT_MS))
  {
    m_peer_rtt[s] = std::clamp(*packet.rtt, 0, MAX_RTT_MS);
    m_stats.peer_rtt_median = -1;
    for (int other = 0; other < m_config.seats; ++other)
    {
      if (m_peer_rtt[other] && InPlay(other))
        m_stats.peer_rtt_median = std::max(m_stats.peer_rtt_median, *m_peer_rtt[other]);
    }
    RaiseToLink();
  }
  if (packet.player_ping)
    m_peer_player_ping[s] = std::clamp(*packet.player_ping, 0, MAX_RTT_MS);
  if (packet.stalls > m_peer_stalls[s])
  {
    m_peer_stalls[s] = packet.stalls;
    m_last_peer_stall_frame = m_frame;
    m_peer_stall_delay[s] = std::min(m_peer_stall_delay[s], DelayOfInput(acked_before + 1));
  }
  if (packet.stalls_by_seat && packet.spared_by_seat)
  {
    auto& stalls = m_peer_stalls_by_seat[s];
    auto& spared = m_peer_spared_by_seat[s];
    if (!stalls)
      stalls = std::array<int, MAX_SEATS>{};
    if (!spared)
      spared = std::array<int, MAX_SEATS>{};
    for (int seat = 0; seat < MAX_SEATS; ++seat)
    {
      (*stalls)[seat] = std::max((*stalls)[seat], std::max((*packet.stalls_by_seat)[seat], 0));
      (*spared)[seat] = std::max((*spared)[seat],
                                 std::clamp((*packet.spared_by_seat)[seat], 0, (*stalls)[seat]));
    }
  }
  if (packet.spared)
  {
    m_peer_reports_spared[s] = true;
    for (int k = 0; k < SPARED_FRAMES; ++k)
    {
      m_peer_spared[s][k] =
          std::max(m_peer_spared[s][k], std::clamp((*packet.spared)[k], 0, m_peer_stalls[s]));
    }
  }
  if (packet.hitches > m_peer_hitches[s])
  {
    m_peer_hitches[s] = packet.hitches;
    m_stats.peer_hitches = std::max(m_stats.peer_hitches, packet.hitches);
    m_last_hitch_frame = m_frame;
  }
  AddPeerChecksum(s, packet);
}

void Session::AddPeerChecksum(int seat, const Packet& packet)
{
  if (!packet.checksum_frame || *packet.checksum_frame <= m_peer_checksum_frame[seat])
    return;
  m_peer_checksum_frame[seat] = *packet.checksum_frame;
  m_peer_checksums[{*packet.checksum_frame, seat}] = packet.checksum;
}

void Session::CheckChecksums()
{
  const int final_up_to = std::min({m_frame, ConfirmedFrame() + 1, m_dirty});
  int f = m_last_checksum_frame + m_config.checksum_every;
  while (f <= final_up_to)
  {
    const auto hash_start = std::chrono::steady_clock::now();
    const std::optional<u64> hash = m_game.SnapshotChecksum(f);
    if (!hash)
      break;
    const double hash_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - hash_start)
                               .count();
    ++m_stats.checksums_made;
    m_stats.checksum_ms += hash_ms;
    m_stats.checksum_max_ms = std::max(m_stats.checksum_max_ms, hash_ms);
    m_local_checksums[f] = *hash;
    m_stats.checksum_chain = (m_stats.checksum_chain ^ *hash ^ (static_cast<u64>(f) << 32)) *
                                 0x100000001b3ull +
                             0x9e3779b97f4a7c15ull;
    if (m_stats.checksums_made % Stats::CHAIN_EVERY == 0)
    {
      m_stats.chain_count = m_stats.checksums_made;
      m_stats.chain_frame = f;
      m_stats.chain_mark = m_stats.checksum_chain;
    }
    m_pending_checksum = f;
    m_last_checksum_frame = f;
    f += m_config.checksum_every;
  }
  for (auto it = m_peer_checksums.begin(); it != m_peer_checksums.end();)
  {
    const auto mine = m_local_checksums.find(it->first.first);
    if (mine == m_local_checksums.end())
    {
      ++it;
      continue;
    }
    if (mine->second != it->second)
    {
      m_stats.desync_frame = it->first.first;
      m_stats.desync_here = mine->second;
      m_stats.desync_there = it->second;
      m_stats.peer_checksums_waiting = static_cast<int>(m_peer_checksums.size());
      Fail(fmt::format("Desync at frame {}: {:016x} here, {:016x} there", it->first.first, mine->second,
                       it->second));
      return;
    }
    ++m_stats.checksums_matched;
    if (m_stats.first_compared_frame < 0)
      m_stats.first_compared_frame = it->first.first;
    m_stats.last_compared_frame = std::max(m_stats.last_compared_frame, it->first.first);
    it = m_peer_checksums.erase(it);
  }
  m_stats.peer_checksums_waiting = static_cast<int>(m_peer_checksums.size());
}

void Session::PrepareCoPrefixReplies(const Packet& packet)
{
  m_co_prefix_replies.clear();
  for (const int seat : m_config.co_seats)
  {
    const auto request = packet.departed.find(seat);
    if (!m_local_retired[seat] || request == packet.departed.end())
      continue;
    const DepartedInputs& stay = request->second;
    if (!stay.pads.empty() || stay.until != m_local_co_until[seat] ||
        stay.first_frame >= stay.until)
      continue;
    DepartedInputs reply{stay.from, stay.until, stay.first_frame, {}};
    const int end = std::min({stay.until, stay.first_frame + MAX_PADS_IN_PACKET,
                              m_frame + HISTORY_AHEAD});
    for (int frame = stay.first_frame; frame < end; ++frame)
    {
      if (frame >= m_log_base && frame < LogEnd())
        reply.pads.push_back(m_log[frame - m_log_base][seat]);
      else if (const auto input = m_co_local[seat].find(frame); input != m_co_local[seat].end())
        reply.pads.push_back(input->second);
      else if (frame >= m_frame)
        reply.pads.push_back(Pad{});
      else
        break;
    }
    if (!reply.pads.empty())
      m_co_prefix_replies.emplace(seat, std::move(reply));
  }
}

void Session::ReceiveCoPrefixReplies(const Packet& packet)
{
  for (const auto& [seat, reply] : packet.departed)
  {
    if (seat < 0 || seat >= m_config.seats || m_departed_owner[seat] != packet.seat)
      continue;
    const auto held = m_departed.find(seat);
    if (held == m_departed.end())
      continue;
    DepartedInputs& stay = held->second;
    const int end = stay.first_frame + static_cast<int>(stay.pads.size());
    if (reply.from != stay.from || reply.until != stay.until || reply.first_frame > end ||
        reply.first_frame < stay.first_frame || reply.pads.size() > MAX_PADS_IN_PACKET ||
        reply.first_frame + static_cast<int>(reply.pads.size()) > stay.until)
      continue;
    for (size_t index = 0; index < reply.pads.size(); ++index)
    {
      const int frame = reply.first_frame + static_cast<int>(index);
      if (frame == stay.first_frame + static_cast<int>(stay.pads.size()))
        stay.pads.push_back(reply.pads[index]);
      if (const auto used = m_used.find(frame); used != m_used.end() &&
          used->second[seat] != PadsFor(frame)[seat])
        m_dirty = std::min(m_dirty, frame);
    }
    if (stay.first_frame + static_cast<int>(stay.pads.size()) == stay.until)
      m_departed_owner[seat] = -1;
  }
}

void Session::AddDeparted(Packet* packet, int recipient) const
{
  if (!m_config.per_peer_inputs)
    return;
  if (m_config.authority_seat != m_config.local_seat)
  {
    packet->departed = m_co_prefix_replies;
    return;
  }
  for (const auto& [seat, stay] : m_departed)
  {
    int first = stay.first_frame;
    if (recipient >= 0 && SameMachine(recipient, seat))
      first = std::max({first, std::min(m_plan[seat].live_from, stay.until),
                        m_peer_ack[recipient][seat] + 1});
    else if (recipient >= 0)
      first = std::max(first, m_peer_ack[recipient][seat] + 1);
    else
    {
      int needed = stay.until;
      for (int peer = 0; peer < m_config.seats; ++peer)
      {
        if (!InPlay(peer) || LeadOf(peer) != peer)
          continue;
        const int ack = m_peer_ack[peer][seat] + 1;
        needed = std::min(needed, SameMachine(peer, seat) ?
                                     std::max(ack, m_plan[seat].live_from) : ack);
      }
      first = std::max(first, needed);
    }
    first = std::min(first, stay.until);
    const int known_end = stay.first_frame + static_cast<int>(stay.pads.size());
    if (m_departed_owner[seat] >= 0 && known_end < stay.until &&
        (recipient < 0 || recipient == m_departed_owner[seat]))
      first = known_end;
    const int offset = first - stay.first_frame;
    const int count = std::min(MAX_PADS_IN_PACKET, static_cast<int>(stay.pads.size()) - offset);
    DepartedInputs copy{stay.from, stay.until, first, {}};
    if (count > 0)
      copy.pads.assign(stay.pads.begin() + offset, stay.pads.begin() + offset + count);
    packet->departed.emplace(seat, std::move(copy));
  }
}

void Session::AddHistory(Packet* packet)
{
  const bool rotate = m_config.per_peer_inputs && PeersInPlay() > 2;
  for (int offset = 0; offset < m_config.seats; ++offset)
  {
    const int s = (offset + (rotate ? m_history_next : 0)) % m_config.seats;
    if (!InPlay(s) || LeadOf(s) != s)
      continue;
    const int until = std::min(m_plan[s].live_from - 1, LogEnd() - 1);
    if (m_history_acked[s] >= until)
      continue;
    if (m_history_sent[s] > m_history_acked[s] && ++m_history_stuck[s] > HISTORY_RESEND_PACKETS)
    {
      m_history_sent[s] = m_history_acked[s];
      m_history_stuck[s] = 0;
    }
    const int first = std::max(m_history_sent[s], m_history_acked[s]) + 1;
    const int last = std::min({until, first + (rotate ? MULTI_PEER_HISTORY_FRAMES : MAX_HISTORY_IN_PACKET / 2) - 1,
                               std::max(m_remote_frame[s], m_log_base) + HISTORY_AHEAD});
    if (last < first)
      continue;
    packet->history_seat = s;
    packet->history_first = first;
    int runs = 0;
    for (int f = first; f <= last; ++f)
    {
      const Pads& pads = m_log[f - m_log_base];
      if (packet->history.empty() || packet->history.back() != pads)
      {
        if (++runs > MAX_HISTORY_RUNS)
          break;
      }
      packet->history.push_back(pads);
    }
    m_history_sent[s] = first + static_cast<int>(packet->history.size()) - 1;
    if (rotate)
      m_history_next = (s + 1) % m_config.seats;
    return;
  }
}

void Session::AddCoPads(Packet* packet) const
{
  for (const int seat : m_config.co_seats)
  {
    if (!IsLocal(seat) ||
        (m_plan[seat].live_from == NEVER && m_own_live_from[seat] != NEVER))
      continue;
    std::vector<Pad> inputs;
    for (size_t i = 0; i < packet->pads.size(); ++i)
    {
      const int frame = packet->first_frame + static_cast<int>(i);
      const auto input = m_co_local[seat].find(frame);
      inputs.push_back(Plugged(seat, frame) && input != m_co_local[seat].end() ?
                           input->second : Pad{});
    }
    packet->co.emplace_back(seat, std::move(inputs));
  }
}

void Session::SendPacket()
{
  const bool drop_in = m_config.authority_seat >= 0;
  if (m_local.empty() && !drop_in)
    return;
  int oldest_unacked = INT_MAX;
  int take_up_to = INT_MAX;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (!InPlay(s) || LeadOf(s) != s)
      continue;
    oldest_unacked = std::min(oldest_unacked, m_acked[s] + 1);
    if (drop_in)
      take_up_to = std::min(take_up_to, m_remote_frame[s] + MAX_FRAMES_AHEAD - 16);
  }
  const int newest = m_local.empty() ? -1 : m_local.rbegin()->first;
  int first = m_local.empty() ? 0 :
                                std::max({oldest_unacked, newest - m_config.max_pads_per_packet + 1,
                                          m_local.begin()->first});
  int last = newest;
  if (drop_in && !m_local.empty() && oldest_unacked != INT_MAX &&
      oldest_unacked >= m_local.begin()->first &&
      newest - oldest_unacked + 1 > m_config.max_pads_per_packet)
  {
    first = oldest_unacked;
    last = std::min(newest, first + MAX_PADS_IN_PACKET - 1);
  }
  last = std::min(last, take_up_to);
  if (!drop_in && newest == m_last_sent_newest && !m_pending_checksum && first > newest)
    return;

  Packet packet;
  packet.seat = m_config.local_seat;
  m_send_sequence = std::min(m_send_sequence + 1, (1 << 30) - 1);
  packet.sequence = m_send_sequence;
  packet.first_frame = first <= last ? first : 0;
  for (int f = first; f <= last; ++f)
  {
    const auto it = m_local.find(f);
    packet.pads.push_back(it != m_local.end() ? it->second : Pad{});
  }
  if (drop_in)
  {
    packet.history_ack = LogEnd() - 1;
    packet.leaving = m_leaving;
    packet.values_ack = m_values_held;
    if (m_config.authority_seat == m_config.local_seat)
    {
      packet.roster = m_plan;
      std::array<int, MAX_SEATS> groups{};
      bool grouped = false;
      for (int seat = 0; seat < MAX_SEATS; ++seat)
      {
        groups[seat] = m_plan[seat].live_from == NEVER ?
                           -1 : LeadOf(seat);
        grouped = grouped || (groups[seat] >= 0 && groups[seat] != seat);
      }
      if (grouped)
        packet.groups = groups;
      packet.start_gate = m_start_gate;
      AddHistory(&packet);
    }
  }
  for (int s = 0; s < m_config.seats; ++s)
    packet.ack[s] = IsLocal(s) ? -1 : std::min(m_received[s], DepartedThrough(s));
  const auto completed = m_departed.find(m_config.local_seat);
  if (m_config.per_peer_inputs && completed != m_departed.end())
    packet.ack[m_config.local_seat] =
        std::min(DepartedThrough(m_config.local_seat), completed->second.until - 1);
  if (m_config.per_peer_inputs)
    for (const int seat : m_config.co_seats)
    {
      if (!IsLocal(seat) && m_plan[seat].live_from != NEVER)
        continue;
      const auto prefix = m_departed.find(seat);
      if (prefix != m_departed.end())
        packet.ack[seat] = std::min(DepartedThrough(seat), prefix->second.until - 1);
      else if (m_plan[seat].live_from == NEVER && m_plan[seat].unplug_from != NEVER &&
               LogEnd() >= m_plan[seat].unplug_from)
        packet.ack[seat] = m_plan[seat].unplug_from - 1;
    }
  packet.current_frame = m_frame;
  packet.resimulated = m_last_resimulated;
  packet.stalls = m_link_stalls;
  packet.spared = m_spared;
  if (std::any_of(m_stalls_by_seat.begin(), m_stalls_by_seat.end(), [](int n) { return n > 0; }))
  {
    packet.stalls_by_seat = m_stalls_by_seat;
    packet.spared_by_seat = m_spared_by_seat;
  }
  packet.hitches = m_hitches;
  std::optional<double> lead;
  for (int s = 0; s < m_config.seats; ++s)
  {
    if (!IsLocal(s) && LeadOf(s) == s && m_smoothed_advantage[s])
      lead = std::max(lead.value_or(*m_smoothed_advantage[s]), *m_smoothed_advantage[s]);
  }
  if (lead)
  {
    constexpr double bound = MAX_FRAMES_AHEAD;
    packet.advantage = static_cast<int>(std::lround(std::clamp(*lead, -bound, bound) * 10));
  }
  packet.rtt = m_typical_rtt;
  packet.player_ping = m_player_ping;
  if (m_pending_checksum)
  {
    packet.checksum_frame = m_pending_checksum;
    packet.checksum = m_local_checksums[*m_pending_checksum];
    m_pending_checksum.reset();
  }
  m_last_sent_newest = newest;
  if (drop_in && m_config.per_peer_inputs && PeersInPlay() > 2)
  {
    std::map<int, Packet> recipients;
    for (int seat = 0; seat < m_config.seats; ++seat)
    {
      if (!InPlay(seat) || LeadOf(seat) != seat)
        continue;
      Packet copy = packet;
      copy.pads.clear();
      const int available = std::min(newest, m_remote_frame[seat] + MAX_FRAMES_AHEAD - 16);
      int from = m_local.empty() ? 0 :
          std::max({m_acked[seat] + 1, newest - m_config.max_pads_per_packet + 1,
                    m_local.begin()->first});
      if (!m_local.empty() && m_acked[seat] + 1 >= m_local.begin()->first &&
          newest - m_acked[seat] > m_config.max_pads_per_packet)
        from = m_acked[seat] + 1;
      const int through = std::min(available, from + MAX_PADS_IN_PACKET - 1);
      copy.first_frame = from <= through ? from : 0;
      for (int frame = from; frame <= through; ++frame)
      {
        const auto input = m_local.find(frame);
        copy.pads.push_back(input != m_local.end() ? input->second : Pad{});
      }
      if (copy.history_seat != seat)
      {
        copy.history_seat = -1;
        copy.history_first = 0;
        copy.history.clear();
      }
      AddCoPads(&copy);
      AddDeparted(&copy, seat);
      recipients.emplace(seat, std::move(copy));
    }
    m_transport.SendToSeats(recipients);
    return;
  }
  AddCoPads(&packet);
  AddDeparted(&packet, -1);
  m_transport.Send(packet);
}
}
