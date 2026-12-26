// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/Profile.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/HookableEvent.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Core/Config/SYSCONFSettings.h"
#include "Core/Core.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/LoadCover.h"
#include "Core/Orca/Games/Brawl/HitboxView.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/UX/OrbCombo.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/RankedSteps.h"
#include "Core/Orca/UX/Search.h"
#include "Core/Orca/UX/SetEnd.h"
#include "Core/Orca/UX/UX.h"
#include "Core/Orca/UX/AppCard.h"
#include "Core/Orca/UX/AppOrbDraw.h"
#include "Core/Rollback/ReplayStream.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/FrameDumper.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/Present.h"

namespace Orca::UX
{
namespace
{
constexpr double STALL_WINDOW_MS = 3000;

constexpr u32 NOTICE_MS = 4000;
void Notice(std::string text)
{
  for (char& c : text)
  {
    if (!Common::IsPrintableCharacter(c))
      c = '?';
  }
  OSD::AddMessage(std::move(text), NOTICE_MS);
}

double NowMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

template <typename T>
int StalledMs(const T& stats)
{
  if constexpr (requires { stats.stalled_ms; })
    return stats.stalled_ms;
  else
    return -1;
}
template <typename T>
int WaitingSeat(const T& stats)
{
  if constexpr (requires { stats.waiting_seat; })
    return stats.waiting_seat;
  else
    return -1;
}

const Rollback::ReplayStream::NameMap& WatchNames()
{
  static const Rollback::ReplayStream::NameMap names = [] {
    const std::string fields = ::Orca::GetEnv("ORCA_WATCH_NAMES");
    Rollback::ReplayStream::NameMap parsed =
        Rollback::ReplayStream::ParseNames(fields).value_or(Rollback::ReplayStream::NameMap{});
    std::string shown;
    for (const auto& [port, name] : parsed)
      shown += fmt::format("{}P{} \"{}\"", shown.empty() ? "" : ", ", port + 1, name);
    NOTICE_LOG_FMT(ROLLBACK, "Watch names from the lobby: {}",
                   shown.empty() ? (fields.empty() ? std::string("none sent") :
                                                     fmt::format("none usable in \"{}\"", fields)) :
                                   shown);
    return parsed;
  }();
  return names;
}

std::string NameOf(const Events::PortInfo& p)
{
  return p.name.empty() ? fmt::format("Player {}", p.port + 1) : p.name;
}

constexpr std::size_t HUD_NAME_CHARS = 14;
std::size_t CharsEnd(std::string_view text, std::size_t n)
{
  std::size_t count = 0;
  for (std::size_t i = 0; i < text.size(); ++i)
  {
    if ((static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
      continue;
    if (count == n)
      return i;
    ++count;
  }
  return text.size();
}
std::string HudName(std::string_view name)
{
  const std::size_t cut = CharsEnd(name, HUD_NAME_CHARS);
  if (cut >= name.size())
    return std::string(name);
  std::string_view first = name.substr(0, cut);
  std::string_view rest = name.substr(cut);
  const std::size_t space = name.substr(0, CharsEnd(name, HUD_NAME_CHARS + 1)).rfind(' ');
  const bool at_space = space != std::string_view::npos && space > 0;
  if (at_space)
  {
    first = name.substr(0, space);
    rest = name.substr(space + 1);
  }
  while (!first.empty() && first.back() == ' ')
    first.remove_suffix(1);
  while (!rest.empty() && rest.front() == ' ')
    rest.remove_prefix(1);
  if (rest.empty())
    return std::string(first);
  const std::string_view second = rest.substr(0, CharsEnd(rest, HUD_NAME_CHARS));
  return std::string(first) + (at_space ? "" : "-") + "\n" + std::string(second);
}

Signal LevelOf(int fps, int hitches)
{
  if (fps < OverlayModel::PERF_BAD_FPS || hitches >= OverlayModel::PERF_BAD_HITCHES)
    return Signal::Bad;
  if (fps < OverlayModel::PERF_OK_FPS)
    return Signal::Ok;
  return Signal::Good;
}

Signal Worse(Signal a, Signal b)
{
  return static_cast<int>(a) >= static_cast<int>(b) ? a : b;
}
}

LinkView ViewOf(const Events::LinkStats& stats)
{
  LinkView v;
  v.online = stats.online;
  v.delay = stats.delay;
  v.rollbacks_per_second = stats.rollbacks_per_second;
  v.deepest_rollback = stats.deepest_rollback;
  v.stalls = stats.stalls;
  v.transport = stats.link_rtt_ms >= 0 ? stats.transport : 0;
  v.round_trip_ms = v.transport > 0 ? stats.link_rtt_ms : stats.round_trip_ms;
  v.lamp_ms = stats.lamp_ms;
  v.seat_lamp_ms = stats.seat_lamp_ms;
  v.stalled_ms = StalledMs(stats);
  v.waiting_seat = WaitingSeat(stats);
  return v;
}

void OverlayModel::OnPorts(int frame, const std::vector<Events::PortInfo>& ports, double now_ms)
{
  std::vector<std::string> notices;
  // SetEnd's messages after a leave say it already.
  const bool leave_said = SetEnd::Current().CoversLeave(now_ms);
  std::unique_lock lk(m_lock);
  (void)frame;
  const auto find = [](const std::vector<Events::PortInfo>& list, int port) {
    return std::find_if(list.begin(), list.end(),
                        [port](const Events::PortInfo& p) { return p.port == port; });
  };
  const bool first = !m_seen_ports;
  m_seen_ports = true;
  for (const Events::PortInfo& p : ports)
  {
    if (!p.remote)
      continue;
    const auto was = find(m_ports, p.port);
    if (was != m_ports.end() && was->name == p.name && was->remote)
      continue;
    notices.push_back(first ? fmt::format("{} is in Port {}", NameOf(p), p.port + 1) :
                              fmt::format("{} joined in Port {}", NameOf(p), p.port + 1));
  }
  for (const Events::PortInfo& p : m_ports)
  {
    if (!p.remote)
      continue;
    const auto now = find(ports, p.port);
    if ((now == ports.end() && !leave_said) || (now != ports.end() && now->name != p.name))
      notices.push_back(fmt::format("{} left", NameOf(p)));
  }
  m_ports = ports;
  lk.unlock();
  for (std::string& text : notices)
    Notice(std::move(text));
}

void OverlayModel::AddToast(std::string text, double now_ms)
{
  (void)now_ms;
  Notice(std::move(text));
}

void OverlayModel::AddChat(std::string name, std::string text, double now_ms)
{
  std::lock_guard lk(m_lock);
  m_chats.push_back({now_ms, std::move(name), std::move(text)});
  while (m_chats.size() > CHAT_KEEP)
    m_chats.pop_front();
}

void OverlayModel::Update(const LinkView& link, double now_ms)
{
  std::lock_guard lk(m_lock);
  m_link = link;
  m_stall_history.emplace_back(now_ms, link.stalls);
  while (m_stall_history.size() > 1 && m_stall_history.front().first < now_ms - STALL_WINDOW_MS)
    m_stall_history.pop_front();
  const bool added = m_last_stalls >= 0 && link.stalls > m_last_stalls;
  if (added)
  {
    const int seat = link.waiting_seat >= 0 ? link.waiting_seat : m_stall_seat;
    for (int s = 0; s < 4; ++s)
    {
      if (seat < 0 || seat >= 4 || s == seat)
        m_seat_stalls[s] += link.stalls - m_last_stalls;
    }
  }
  if (link.waiting_seat >= 0)
    m_stall_seat = link.waiting_seat;
  else if (link.stalled_ms <= 0 && !added)
    m_stall_seat = -1;
  m_last_stalls = link.stalls;
  m_seat_stall_history.emplace_back(now_ms, m_seat_stalls);
  while (m_seat_stall_history.size() > 1 &&
         m_seat_stall_history.front().first < now_ms - STALL_WINDOW_MS)
  {
    m_seat_stall_history.pop_front();
  }
  while (!m_toasts.empty() && m_toasts.front().first < now_ms - TOAST_MS)
    m_toasts.pop_front();
  while (!m_chats.empty() && m_chats.front().at < now_ms - CHAT_MS)
    m_chats.pop_front();
}

Signal OverlayModel::Quality(double) const
{
  const int recent_stalls = m_stall_history.empty() ?
                                0 :
                                m_stall_history.back().second - m_stall_history.front().second;
  const int rtt = m_link.round_trip_ms;
  if (m_link.stalled_ms > WAITING_AFTER_MS || rtt >= 150 || recent_stalls >= 10)
    return Signal::Bad;
  if (rtt >= 80 || recent_stalls > 0)
    return Signal::Ok;
  return Signal::Good;
}

namespace
{
int LampLevel(int ms, bool stalled_now, int recent_stalls)
{
  if (stalled_now || ms >= 150 || recent_stalls >= 10)
    return 1;
  if (ms >= 121 || recent_stalls > 0)
    return 2;
  if (ms >= 81)
    return 3;
  if (ms >= 40)
    return 4;
  return 5;
}
}

int OverlayModel::Lamp(double) const
{
  const int recent_stalls = m_stall_history.empty() ?
                                0 :
                                m_stall_history.back().second - m_stall_history.front().second;
  return LampLevel(m_link.lamp_ms, m_link.stalled_ms > WAITING_AFTER_MS, recent_stalls);
}

double OverlayModel::RunningMs(double now_ms) const
{
  return (m_paused ? m_paused_at : now_ms) - m_paused_ms;
}

void OverlayModel::OnFrame(double now_ms, bool shown, double game_held_ms, int game_held_frames)
{
  std::lock_guard lk(m_lock);
  if (!shown)
  {
    ++m_unshown;
    return;
  }
  const double now = RunningMs(now_ms);
  if (std::exchange(m_unshown, 0) > PERF_MAX_UNSHOWN)
  {
    m_frames.clear();
    m_first_frame = -1;
    m_last_frame = -1;
  }
  if (m_first_frame < 0)
  {
    if (m_last_frame >= 0)
      m_first_frame = now;
  }
  else
  {
    constexpr double frame_ms = 1000 / 59.94;
    const double ms = now - m_last_frame;
    const int held = std::max(0, game_held_frames);
    for (int k = 1; k <= held; ++k)
      m_frames.emplace_back(m_last_frame + ms * k / (held + 1), std::min(ms, frame_ms));
    m_frames.emplace_back(now, std::max(ms - game_held_ms, std::min(ms, frame_ms)));
  }
  m_last_frame = now;
  while (!m_frames.empty() && m_frames.front().first <= now - PERF_WINDOW_MS - PERF_HOLD_MS)
    m_frames.pop_front();
}

void OverlayModel::Pause(double now_ms)
{
  std::lock_guard lk(m_lock);
  if (m_paused)
    return;
  m_paused = true;
  m_paused_at = now_ms;
}

void OverlayModel::Resume(double now_ms)
{
  std::lock_guard lk(m_lock);
  if (!m_paused)
    return;
  m_paused = false;
  m_paused_ms += std::max(0.0, now_ms - m_paused_at);
}

void OverlayModel::Meter(double now_ms, Stats stats, Perf perf, Frame* f) const
{
  const double now = RunningMs(now_ms);
  if (perf == Perf::Off || m_first_frame < 0 || now < m_first_frame + PERF_WINDOW_MS)
    return;
  std::size_t first = 0;
  int hitches = 0;
  const auto level_at = [&](std::size_t end, double t) {
    while (first < end && m_frames[first].first <= t - PERF_WINDOW_MS)
    {
      if (m_frames[first].second > PERF_BAD_FRAME_MS)
        --hitches;
      ++first;
    }
    return LevelOf(static_cast<int>(end - first), hitches);
  };
  Signal level = Signal::Good;
  std::size_t end = 0;
  for (; end < m_frames.size() && m_frames[end].first <= now; ++end)
  {
    const auto [at, ms] = m_frames[end];
    if (ms > PERF_BAD_FRAME_MS)
      ++hitches;
    if (at > now - PERF_HOLD_MS && at >= m_first_frame + PERF_WINDOW_MS)
      level = Worse(level, level_at(end + 1, at));
  }
  level_at(end, now);
  const int fps = static_cast<int>(end - first);
  double longest_ms = std::max(0.0, now - m_last_frame);
  for (std::size_t i = first; i < end; ++i)
    longest_ms = std::max(longest_ms, m_frames[i].second);
  f->perf_level = Worse(level, LevelOf(fps, hitches + (now - m_last_frame > PERF_BAD_FRAME_MS ? 1 : 0)));
  f->perf = fmt::format("{} fps · {:.0f} ms", fps, longest_ms);
  f->perf_fps = fmt::format("{} fps", fps);
  f->perf_ms = fmt::format("{:.0f} ms", longest_ms);
  if (perf != Perf::Detailed)
    return;
  if (m_link.online && stats != Stats::Full)
    f->perf += fmt::format(" · delay {} · {:.1f} rb/s", m_link.delay, m_link.rollbacks_per_second);
  for (std::size_t i = 0; i < end; ++i)
  {
    if (m_frames[i].first > now - PERF_GRAPH_MS)
      f->graph.push_back(static_cast<float>(m_frames[i].second));
  }
}

OverlayModel::Frame OverlayModel::View(double now_ms, Stats stats, Perf perf) const
{
  std::lock_guard lk(m_lock);
  Frame f;
  f.show_signal = m_link.online;
  f.signal = Quality(now_ms);
  f.lamp = Lamp(now_ms);
  for (int seat = 0; seat < 4 && m_link.online; ++seat)
  {
    if (m_link.seat_lamp_ms[seat] < 0)
      continue;
    const int port = ::Orca::Online::SeatPort(seat);
    if (port < 0 || port >= 4)
      continue;
    const int recent = m_seat_stall_history.empty() ?
                           0 :
                           m_seat_stall_history.back().second[seat] -
                               m_seat_stall_history.front().second[seat];
    const bool stalled_now = m_link.stalled_ms > WAITING_AFTER_MS &&
                             (m_link.waiting_seat < 0 || m_link.waiting_seat == seat);
    f.port_lamps[port] = LampLevel(m_link.seat_lamp_ms[seat], stalled_now, recent);
    f.port_ms[port] = m_link.seat_lamp_ms[seat];
  }
  f.show_ping = ::Orca::Online::ShowPing();
  f.hide_ping = ::Orca::Online::HidePing();
  f.hud_names = ::Orca::Online::HudNames();
  f.corner_sprite = ::Orca::Online::ShowCornerSprite();
  static const bool s_replay_session = !::Orca::GetEnv("ORCA_REPLAY_PLAY").empty();
  f.corner_fps = ::Orca::Online::ShowCornerFps() && !s_replay_session;
  if (s_replay_session && !m_link.online)
  {
    const std::array<std::string, 4> names = ReplayPlayback::PortNames();
    for (int port = 0; port < 4; ++port)
    {
      if (names[port].empty())
        continue;
      f.port_names[port] = HudName(names[port]);
      f.replay_names = true;
    }
  }
  f.frame_ms = ::Orca::Online::ShowFrameMs();
  f.corner_ping = ::Orca::Online::ShowCornerPing();
  if (::Orca::Online::Watching() && ::Orca::Online::TournamentBestOf() != 0)
  {
    if (const std::optional<std::array<int, 2>> wins = RankedSet::CurrentWins())
    {
      const Rollback::ReplayStream::NameMap& s_watch_names = WatchNames();
      std::array<std::string, 4> by_port;
      for (const Events::PortInfo& p : m_ports)
      {
        if (p.port >= 0 && p.port < 4)
          by_port[static_cast<std::size_t>(p.port)] = NameOf(p);
      }
      if (s_watch_names.size() >= 2)
      {
        by_port = {};
        for (const auto& [port, name] : s_watch_names)
        {
          if (port >= 0 && port < 4)
            by_port[static_cast<std::size_t>(port)] = name;
        }
      }
      std::array<std::string, 2> names{"Player", "Player"};
      std::size_t side = 0;
      for (const std::string& name : by_port)
      {
        if (!name.empty() && side < names.size())
          names[side++] = name;
      }
      f.corner_set = fmt::format("{} {}-{} {}", names[0], (*wins)[0], (*wins)[1], names[1]);
      f.corner_best_of = fmt::format("Bo{}", ::Orca::Online::TournamentBestOf());
    }
  }
  const bool watching = ::Orca::Online::Watching();
  for (const Events::PortInfo& p : m_ports)
  {
    if ((!m_link.online && !watching) || p.port < 0 || p.port >= 4)
      continue;
    if (p.remote && !watching)
    {
      const int seat = ::Orca::Online::PortSeat(p.port);
      if (seat < 0 || seat >= 4 || m_link.seat_lamp_ms[seat] < 0)
        continue;
    }
    std::string shown_name = NameOf(p);
    if (watching)
    {
      for (const auto& [watch_port, watch_name] : WatchNames())
      {
        if (watch_port == p.port && !watch_name.empty())
          shown_name = watch_name;
      }
      f.replay_names = true;
    }
    f.port_names[p.port] = HudName(shown_name);
    if (!p.remote)
    {
      f.port_lamps[p.port] = f.lamp;
      f.port_ms[p.port] = m_link.lamp_ms;
    }
  }
  if (watching)
  {
    for (const auto& [watch_port, watch_name] : WatchNames())
    {
      if (watch_port < 0 || watch_port >= 4 || watch_name.empty())
        continue;
      f.port_names[watch_port] = HudName(watch_name);
      f.replay_names = true;
    }
  }
  if (m_link.online && m_link.stalled_ms > WAITING_AFTER_MS)
  {
    std::string who = "your friend";
    for (const Events::PortInfo& p : m_ports)
    {
      if (m_link.waiting_seat >= 0 && p.port == ::Orca::Online::SeatPort(m_link.waiting_seat) && p.remote)
        who = NameOf(p);
    }
    f.waiting = fmt::format("Waiting for {}...", who);
  }
  for (const auto& [at, text] : m_toasts)
  {
    const double left = at + TOAST_MS - now_ms;
    if (left <= 0)
      continue;
    f.toasts.push_back(
        {text, static_cast<float>(std::clamp(left / TOAST_FADE_MS, 0.0, 1.0)), at});
  }
  for (const ChatEntry& c : m_chats)
  {
    const double left = c.at + CHAT_MS - now_ms;
    if (left <= 0)
      continue;
    f.chats.push_back(
        {c.name, c.text, static_cast<float>(std::clamp(left / TOAST_FADE_MS, 0.0, 1.0)), c.at});
  }
  if (stats != Stats::Off && m_link.online)
  {
    const int ms = m_link.lamp_ms >= 0 ? m_link.lamp_ms : m_link.round_trip_ms;
    const std::string ping = ms >= 0 ? fmt::format("{} ms", ms) : std::string("– ms");
    const char* path = m_link.transport == 1 ? " direct" : m_link.transport == 2 ? " TURN" : "";
    f.stats = stats == Stats::Full ? fmt::format("{}{} · delay {} · {:.1f} rb/s", ping, path,
                                                 m_link.delay, m_link.rollbacks_per_second) :
                                     ping;
  }
  Meter(now_ms, stats, perf, &f);
  return f;
}

namespace
{
std::mutex s_rules_lock;
std::string s_rules_line;
std::string s_rules_note;
OverlayModel s_overlay;
std::atomic<Stats> s_stats{Stats::Ping};
std::atomic<Perf> s_perf{Perf::Fps};
Common::EventHook s_state_hook;
std::atomic<bool> s_visible{true};
std::atomic<int> s_dim{0};
float s_dim_shown = 0;
double s_dim_at = -1;
std::optional<PictureArea> s_test_picture;
std::mutex s_rule_line_lock;
std::string s_rule_line;
std::mutex s_queue_lock;
std::string s_queue_line, s_queue_note;
std::array<std::string, 4> s_queue_labels;
std::array<bool, 4> s_queue_locked{};
bool s_demo = false;
double s_demo_start = -1;
std::mutex s_join_lock;
std::string s_join_title, s_join_note;
bool s_join_cover = false;

LinkView DemoLink(double now)
{
  if (s_demo_start < 0)
  {
    s_demo_start = now;
    s_overlay.OnPorts(0, {{0, "bo", false}}, now);
    s_overlay.OnPorts(1, {{0, "bo", false}, {1, "ada", true}}, now);
  }
  const double t = std::fmod(now - s_demo_start, 12000);
  static int s_chat_round = -1;
  const int round = static_cast<int>((now - s_demo_start) / 12000);
  if (round != s_chat_round && t >= 1500)
  {
    s_chat_round = round;
    s_overlay.AddToast("ada joined on port 2", now);
    s_overlay.AddChat("ada", "gl hf!", now);
    s_overlay.AddChat("ada", "one more after this? I want a rematch on Battlefield", now);
  }
  LinkView v;
  v.online = true;
  v.delay = 2;
  v.rollbacks_per_second = t < 4000 ? 0.8 : 6.5;
  v.round_trip_ms = t < 4000 ? 35 : t < 8000 ? 95 : 180;
  v.stalled_ms = t >= 8000 ? static_cast<int>(t - 8000) : 0;
  v.waiting_seat = 1;
  return v;
}

ImU32 Rgba(int r, int g, int b, float a)
{
  return IM_COL32(r, g, b, static_cast<int>(std::lround(std::clamp(a, 0.0f, 1.0f) * 255)));
}

ImU32 LevelColour(Signal level, float alpha)
{
  return level == Signal::Bad ? Rgba(255, 72, 64, alpha) :
         level == Signal::Ok  ? Rgba(255, 208, 64, alpha) :
                                Rgba(255, 255, 255, alpha);
}

void FrameGraph(ImDrawList* dl, ImVec2 pos, ImVec2 size, float unit,
                const std::vector<float>& frames)
{
  constexpr float TOP_MS = 50;
  constexpr float SLOTS = OverlayModel::PERF_GRAPH_MS * 60 / 1000;
  Kit::Plate(dl, pos, ImVec2(pos.x + size.x, pos.y + size.y), unit, Kit::Tone::Panel, 0.9f);
  const float pad = 0.9f * unit;
  pos = ImVec2(pos.x + pad, pos.y + pad);
  size = ImVec2(size.x - 2 * pad, size.y - 2 * pad);
  dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), Rgba(0, 0, 0, 0.45f),
                    0.4f * unit);
  const float slot = size.x / SLOTS;
  const float gap = slot >= 3 ? slot * 0.2f : 0;
  const float bottom = pos.y + size.y;
  float x = pos.x + size.x;
  for (auto it = frames.rbegin(); it != frames.rend() && x - slot >= pos.x - 0.5f; ++it)
  {
    const float ms = *it;
    const Signal level = ms > OverlayModel::PERF_BAD_FRAME_MS ? Signal::Bad :
                         ms > OverlayModel::PERF_OK_FRAME_MS  ? Signal::Ok :
                                                                Signal::Good;
    const float h = std::max(1.0f, std::min(ms, TOP_MS) / TOP_MS * size.y);
    dl->AddRectFilled(ImVec2(x - slot, bottom - h), ImVec2(x - gap, bottom),
                      level == Signal::Good ? Rgba(170, 220, 255, 0.85f) : LevelColour(level, 1));
    x -= slot;
  }
  const float period_y = bottom - 1000.0f / 60 / TOP_MS * size.y;
  dl->AddLine(ImVec2(pos.x, period_y), ImVec2(pos.x + size.x, period_y),
              Rgba(255, 255, 255, 0.4f), std::max(1.0f, size.y / 40));
}

float PanelCentre(int port)
{
  return 0.236f + 0.177f * static_cast<float>(port);
}

constexpr float NAME_TAB_Y = 0.575f;

Kit::Box PortraitRect(int port, ImVec2 pic, ImVec2 pic_size)
{
  const float cx = pic.x + pic_size.x * PanelCentre(port);
  const float half = pic_size.x * 0.078f;
  return {ImVec2(cx - half, pic.y + pic_size.y * 0.647f),
          ImVec2(cx + half, pic.y + pic_size.y * 0.864f)};
}

constexpr float TOP_FIRST = 1.6f;

struct GameTimerPlace
{
  float x, y, size;
};
constexpr GameTimerPlace BAND_TIMER_BRAWL{0.927f, 0.6125f, 5.2f};
constexpr GameTimerPlace LINE_TIMER_BRAWL{0.371f, 0.935f, 4.4f};
constexpr float GUIDE_RIGHT = 0.975f, GUIDE_Y = 0.969f;

std::string Upper(std::string_view name)
{
  std::string out(name);
  for (char& c : out)
  {
    if (c >= 'a' && c <= 'z')
      c = static_cast<char>(c - 'a' + 'A');
  }
  return out;
}

void PictureRect(ImVec2* pic, ImVec2* pic_size)
{
  *pic = ImVec2(0, 0);
  *pic_size = ImGui::GetIO().DisplaySize;
  if (s_test_picture)
  {
    *pic = ImVec2(s_test_picture->x, s_test_picture->y);
    *pic_size = ImVec2(s_test_picture->w, s_test_picture->h);
  }
  else if (g_presenter)
  {
    const MathUtil::Rectangle<int>& r = g_presenter->GetTargetRectangle();
    if (r.GetWidth() > 0 && r.GetHeight() > 0)
    {
      *pic = ImVec2(static_cast<float>(r.left), static_cast<float>(r.top));
      *pic_size = ImVec2(static_cast<float>(r.GetWidth()), static_cast<float>(r.GetHeight()));
    }
  }
}

void DrawStageCursors(ImDrawList* dl, const Orca::Engine::Display& d, ImVec2 pic, ImVec2 pic_size,
                      float unit, double now_s)
{
  namespace StageCursors = Orca::Engine::Cursors;
  const StageCursors::View& v = d.cursors;
  const StageCursors::Layout* layout = d.layout;
  if (!layout)
    return;
  const auto at16 = [&](int x16, int y16) {
    return ImVec2(
        pic.x + pic_size.x * (layout->u0 + layout->du * static_cast<float>(x16) / 16.0f),
        pic.y + pic_size.y * (layout->v0 + layout->dv * static_cast<float>(y16) / 16.0f));
  };
  for (int port = 0; port < 2; ++port)
  {
    const StageCursors::View::Player& p = v.players[port];
    if (!p.present || !Ranked::Named(p.proposal))
      continue;
    const StageCursors::Rect* rect = d.proposals[port];
    if (p.proposal == Ranked::PREF_RANDOM)
      rect = layout->random_art.x0 < layout->random_art.x1 ? &layout->random_art :
                                                             &layout->random_button;
    if (!rect || rect->x0 >= rect->x1 || rect->y0 >= rect->y1)
      continue;
    const bool both = v.players[1 - port].present && v.players[1 - port].proposal == p.proposal;
    if (both && port == 1)
      continue;
    const ImVec2 c0 = at16(rect->x0, rect->y1), c1 = at16(rect->x1, rect->y0);
    Kit::Frame(dl, ImVec2(std::min(c0.x, c1.x), std::min(c0.y, c1.y)),
               ImVec2(std::max(c0.x, c1.x), std::max(c0.y, c1.y)), unit,
               both ? Kit::Tone::Gold : Kit::PortTone(port),
               both ? Upper(p.name) + " + " + Upper(v.players[1].name) : Upper(p.name), port == 0);
  }
  static std::array<StageCursors::TurnCue::Mode, 2> s_mode{};
  static std::array<u8, 2> s_kind{};
  static std::array<double, 2> s_since{};
  static double s_last = -1, s_opened = 0;
  if (s_last < 0 || now_s - s_last > 0.5)
  {
    s_mode = {};
    s_kind = {};
    s_opened = now_s;
  }
  s_last = now_s;
  std::array<StageCursors::TurnCue, 2> cues;
  for (int port = 0; port < 2; ++port)
  {
    cues[port] = d.cues[port];
    const bool acting = cues[port].mode == StageCursors::TurnCue::Mode::Acting;
    if (acting && (s_mode[port] != StageCursors::TurnCue::Mode::Acting || s_kind[port] != v.kind))
      s_since[port] = now_s;
    s_mode[port] = cues[port].mode;
    s_kind[port] = v.kind;
  }
  const float radius = 1.7f * std::abs(layout->du) * pic_size.x;
  for (int port = 0; port < 2; ++port)
  {
    const StageCursors::View::Player& p = v.players[port];
    if (p.present)
    {
      const Kit::PointerMode mode =
          cues[port].mode == StageCursors::TurnCue::Mode::Acting  ? Kit::PointerMode::Acting :
          cues[port].mode == StageCursors::TurnCue::Mode::Waiting ? Kit::PointerMode::Waiting :
                                                                    Kit::PointerMode::Plain;
      Kit::Pointer(dl, at16(p.x, p.y), radius, unit, port,
                   fmt::format("P{} {}", port + 1, Upper(p.name)), mode, port == 0, now_s,
                   s_since[port]);
    }
  }
  const ImVec2 clamp_min(pic.x + 1.0f * unit, pic.y + 1.0f * unit);
  const ImVec2 clamp_max(pic.x + pic_size.x - 1.0f * unit, pic.y + pic_size.y - 1.0f * unit);
  for (int port = 0; port < 2; ++port)
  {
    const StageCursors::View::Player& p = v.players[port];
    const StageCursors::TurnCue& cue = cues[port];
    if (!p.present || cue.mode == StageCursors::TurnCue::Mode::Idle)
      continue;
    if (cue.mode == StageCursors::TurnCue::Mode::Waiting)
    {
      Kit::TurnTag(dl, at16(p.x, p.y), radius, unit, cue.title, {}, Kit::Tone::Grey, -1, now_s,
                   port == 0, clamp_min, clamp_max, 0, 2.6f, true);
      continue;
    }
    const Kit::Blink blink = Kit::Attention(now_s, s_since[port]);
    const bool gold = cue.local && !v.both;
    Kit::TurnTag(dl, at16(p.x, p.y), radius, unit, cue.title, cue.detail,
                 gold ? Kit::Tone::Gold : Kit::PortTone(port), cue.seconds, now_s, port == 0,
                 clamp_min, clamp_max, cue.local ? blink.on : 0.0f);
  }
  const std::string& mk = d.mk_note;
  const double shown = now_s - s_opened;
  if (!mk.empty() && shown < 3.0)
  {
    const float alpha = static_cast<float>(std::clamp(std::min(shown / 0.15, (3.0 - shown) / 0.4),
                                                      0.0, 1.0));
    const float height = 9.0f * unit;
    const char* title = "META KNIGHT CLAUSE";
    const float width = std::min(pic_size.x - 4.0f * unit,
                                 Kit::BannerWidth(height, unit, title, mk) + 6.0f * unit);
    const float cx = pic.x + pic_size.x / 2;
    Kit::Banner(dl, cx - width / 2, cx + width / 2, pic.y + pic_size.y * 0.45f - height / 2,
                height, unit, Kit::Tone::Panel, title, mk, alpha);
  }
}

void DrawKitDemo()
{
  ImVec2 pic, pic_size;
  PictureRect(&pic, &pic_size);
  const float unit = OverlayUnit(pic_size.y);
  if (unit <= 0 || !(pic_size.x >= 1))
    return;
  Kit::DrawDemo(ImGui::GetForegroundDrawList(), pic, pic_size, unit, ImGui::GetTime());
}

int TakeTimer(std::string* line)
{
  static const std::string sep = " · ";
  const std::size_t at = line->rfind(sep);
  if (at == std::string::npos)
    return -1;
  const std::string tail = line->substr(at + sep.size());
  const std::size_t colon = tail.find(':');
  if (colon == std::string::npos || colon == 0 || tail.size() != colon + 3)
    return -1;
  int minutes = 0;
  for (std::size_t i = 0; i < colon; ++i)
  {
    if (tail[i] < '0' || tail[i] > '9')
      return -1;
    minutes = minutes * 10 + (tail[i] - '0');
  }
  if (tail[colon + 1] < '0' || tail[colon + 1] > '5' || tail[colon + 2] < '0' || tail[colon + 2] > '9')
    return -1;
  line->resize(at);
  return minutes * 60 + (tail[colon + 1] - '0') * 10 + (tail[colon + 2] - '0');
}

struct Scene
{
  OverlayModel::Frame f;
  SetEnd::View set_end;
  std::string search, search_note, rules, rules_note, hint;
  int band_seconds = -1;
  int line_seconds = -1;
  bool legend = false;
  std::array<std::string, 4> labels;
  std::array<bool, 4> locked{};
  Orca::Engine::Display display;
  int picker = -1;
  std::string picker_ribbon;
  Orca::Engine::SetDots dots;
  bool searching = false;
  std::string join_title, join_note;
  bool join_cover = false;

  bool Empty() const
  {
    return !f.show_signal && !f.replay_names && f.waiting.empty() && f.toasts.empty() && f.chats.empty() &&
           f.stats.empty() && f.perf.empty() && search.empty() && search_note.empty() &&
           rules.empty() && rules_note.empty() && hint.empty() &&
           std::all_of(labels.begin(), labels.end(),
                       [](const std::string& l) { return l.empty(); }) &&
           std::none_of(locked.begin(), locked.end(), [](bool l) { return l; }) &&
           !display.cursors.on &&
           picker < 0 && !dots.on && !searching && band_seconds < 0 && line_seconds < 0 &&
           set_end.Empty() && join_title.empty();
  }
};

Scene Gather(double now)
{
  Scene s;
  s.display = Game().Show();
  const Orca::Engine::Display& game = s.display;
  s_overlay.Update(s_demo ? DemoLink(now) : ViewOf(Events::GetLinkStats()), now);
  s.f = s_overlay.View(now, s_stats.load(std::memory_order_relaxed),
                       s_perf.load(std::memory_order_relaxed));
  s.set_end = SetEnd::Current().At(SetEnd::DemoFrame(now));
  if (s.set_end.hides_waiting)
    s.f.waiting.clear();
  std::tie(s.search, s.search_note) = Search::Lines();
  const bool joining = Search::Joining();
  {
    std::lock_guard lk(s_queue_lock);
    if (!joining && (!s_queue_line.empty() || !s_queue_note.empty()))
    {
      s.search = s_queue_line;
      s.search_note = s_queue_note;
    }
    s.labels = s_queue_labels;
    s.locked = s_queue_locked;
  }
  const bool band_clock = game.band_clock;
  const auto take = [](int* seconds, std::string* line) {
    const int t = TakeTimer(line);
    if (*seconds < 0)
      *seconds = t;
  };
  if (band_clock)
  {
    take(&s.band_seconds, &s.search);
    take(&s.band_seconds, &s.search_note);
  }
  for (int port = 0; port < 4; ++port)
  {
    if (game.plates & (1 << port))
      s.labels[port].clear();
  }
  if (game.rules_bar && !joining)
  {
    s.hint = QueueApp::OnSoloCss() ? std::string() : std::move(s.search_note);
    s.search.clear();
    s.search_note.clear();
  }
  if (QueueApp::OnSoloCss())
  {
    if (const std::string& tip = game.tip; !tip.empty())
      s.hint = s.hint.empty() ? tip : s.hint + " \u00b7 " + tip;
  }
  std::string rule_line;
  {
    std::lock_guard lk(s_rules_lock);
    s.rules = s_rules_line;
    s.rules_note = s_rules_note;
  }
  {
    std::lock_guard lk(s_rule_line_lock);
    rule_line = s_rule_line;
  }
  if (s.rules.empty() && s.rules_note.empty())
  {
    s.rules = game.ranked_set;
    s.rules_note = game.ranked_turn;
  }
  if (s.rules.empty())
    s.rules = game.score_line;
  if (s.rules_note.empty())
    s.rules_note = rule_line;
  if (band_clock)
  {
    take(&s.band_seconds, &s.rules);
    take(&s.band_seconds, &s.rules_note);
  }
  if (game.line_relabelled)
  {
    take(&s.line_seconds, &s.rules);
    take(&s.line_seconds, &s.rules_note);
    const auto join = [](std::string* to, const std::string& more) {
      if (!more.empty())
        *to = to->empty() ? more : *to + " \u00b7 " + more;
    };
    join(&s.hint, s.rules_note);
    if (s.rules.find("MK clause") != std::string::npos)
      join(&s.hint, "Meta Knight clause: any legal stage");
    s.rules.clear();
    s.rules_note.clear();
  }
  s.legend = game.legend;
  if (game.rules_bar || QueueApp::OnSoloCss())
  {
    s.rules.clear();
    s.rules_note.clear();
  }
  if (QueueApp::OnQueueCss())
  {
    s.picker = game.picker;
    if (s.picker >= 0)
      s.picker_ribbon = game.picker_ribbon;
  }
  {
    std::lock_guard lk(s_join_lock);
    s.join_title = s_join_title;
    s.join_note = s_join_note;
    s.join_cover = s_join_cover;
  }
  if (!s.join_title.empty())
  {
    s.search.clear();
    s.search_note.clear();
  }
  s.searching = QueueApp::OnSoloCss() && QueueApp::SoloReady();
  if (s.searching)
  {
    const std::string waiting = Search::WaitingLine();
    if (!waiting.empty())
      s.hint = s.hint.empty() ? waiting : waiting + " · " + s.hint;
  }
  if (InTraining())
  {
    s.display.cursors.on = false;
    s.search.clear();
    s.search_note.clear();
    s.rules.clear();
    s.rules_note.clear();
    s.hint.clear();
    s.labels = {};
    s.locked = {};
    s.legend = false;
    s.picker = -1;
    s.picker_ribbon.clear();
    s.band_seconds = -1;
    s.line_seconds = -1;
    s.searching = false;
  }
  return s;
}

constexpr std::array<std::array<float, 4>, 3> HUD_LAMP_X{{
    {0.3580f, 0.5976f, 0, 0},
    {0.2618f, 0.4780f, 0.6942f, 0},
    {0.1355f, 0.3631f, 0.5910f, 0.8069f},
}};
constexpr float HUD_LAMP_DX = -0.0237f;
constexpr float HUD_NAME_DX = -0.0088f;
constexpr float HUD_ROW_Y = 0.9405f;
constexpr float HUD_NAME_PX = 0.047f;
constexpr float HUD_NAME_PX2 = 0.035f;
constexpr float HUD_NAME_MAX_W = 0.18f;
constexpr float HUD_LAMP_R = 0.01815f;

constexpr const char* HUD_NAME_FONT = "Subspace Liberation Serif Bold";
ImFont* HudNameFont()
{
  static bool s_unusable = false;
  ImGuiIO& io = ImGui::GetIO();
  for (ImFont* font : io.Fonts->Fonts)
  {
    if (font && std::string_view(font->GetDebugName()) == HUD_NAME_FONT)
      return font;
  }
  if (!s_unusable && (io.BackendFlags & ImGuiBackendFlags_RendererHasTextures))
  {
    const std::string path = File::GetSysDirectory() + "Subspace/Fonts/LiberationSerif-Bold.ttf";
    ImFont* font = nullptr;
    if (File::Exists(path))
    {
      ImFontConfig config;
      config.Flags |= ImFontFlags_NoLoadError;
      std::snprintf(config.Name, sizeof(config.Name), "%s", HUD_NAME_FONT);
      font = io.Fonts->AddFontFromFileTTF(path.c_str(), 16.0f, &config);
    }
    s_unusable = font == nullptr;
    if (font)
      return font;
  }
  return ImGui::GetFont();
}

struct HudNameFit
{
  std::array<std::string_view, 2> lines;
  int count = 1;
  float size = 1;
  float width = 0;
};
HudNameFit FitHudName(std::string_view text, float px, float px2, float max_w)
{
  ImFont* font = HudNameFont();
  HudNameFit fit;
  fit.lines = {text, {}};
  if (const std::size_t split = text.find('\n'); split != std::string_view::npos)
  {
    fit.lines = {text.substr(0, split), text.substr(split + 1)};
    fit.count = 2;
  }
  const auto widest = [&](float size) {
    float w = 0;
    for (int i = 0; i < fit.count; ++i)
    {
      const std::string_view l = fit.lines[i];
      w = std::max(w, font->CalcTextSizeA(size, FLT_MAX, 0, l.data(), l.data() + l.size()).x);
    }
    return w;
  };
  fit.size = std::max(1.0f, fit.count == 1 ? px : px2);
  fit.width = widest(fit.size);
  if (fit.width > max_w && fit.width > 0)
  {
    fit.size = std::max(1.0f, fit.size * max_w / fit.width);
    fit.width = widest(fit.size);
  }
  return fit;
}

void HudNameText(ImDrawList* dl, float x, float cy, const HudNameFit& fit, float px2, float line1)
{
  ImFont* font = HudNameFont();
  const float o = std::max(1.0f, fit.size * 0.11f);
  for (int i = 0; i < fit.count; ++i)
  {
    const char* begin = fit.lines[i].data();
    const char* end = begin + fit.lines[i].size();
    const float h = font->CalcTextSizeA(fit.size, FLT_MAX, 0, begin, end).y;
    const float line_cy = fit.count == 1 ? cy : cy + (line1 + i) * std::max(1.0f, px2);
    const ImVec2 at(std::floor(x + 0.5f), std::floor(line_cy - h / 2 + 0.5f));
    static const std::string font_path =
        File::GetSysDirectory() + "Subspace/Fonts/LiberationSerif-Bold.ttf";
    if (Kit::OutlinedText(dl, font_path, fit.size, at, fit.lines[i], o, IM_COL32_WHITE))
      continue;
    for (int k = 0; k < 24; ++k)
    {
      const bool outer = k < 16;
      const float angle = (outer ? k / 16.0f : (k - 16) / 8.0f) * 6.2831853f;
      const float radius = outer ? o : o / 2;
      dl->AddText(font, fit.size,
                  ImVec2(at.x + radius * std::cos(angle), at.y + radius * std::sin(angle)),
                  IM_COL32(0, 0, 0, 255), begin, end);
    }
    dl->AddText(font, fit.size, at, IM_COL32_WHITE, begin, end);
  }
}

constexpr float CSS_ROW_Y = 0.968f;
constexpr float CSS_NAME_PX = 0.042f;
constexpr float CSS_NAME_PX2 = 0.022f;
constexpr float CSS_NAME_MAX_W = 0.133f;
constexpr float HUD_LAMP_GAP = 0.0065f;
constexpr float HUD_BELOW_ROW_Y = 0.971f;
constexpr float HUD_FIGHTER_NAME_Y = 0.9326f;
constexpr float HUD_BELOW_NAME_PX = 0.040f;
constexpr float HUD_SMALL_NAME_PX = 0.034f;
constexpr float HUD_BELOW_NAME_PX2 = 0.0245f;
constexpr float HUD_STROKE_LEAD = 0.0297f;
constexpr float HUD_STROKE_DY = 0.003f;
constexpr float HUD_BELOW_STROKE_DY = 0.002f;
constexpr float HUD_BELOW_STROKE_H = 0.052f;
constexpr float HUD_BELOW_STROKE_W = 0.185f;
constexpr float HUD_STROKE_H = 0.0813f;
constexpr float HUD_STROKE_W = 0.215f;
constexpr std::array<ImU32, 4> PORT_STROKE{IM_COL32(230, 40, 40, 255), IM_COL32(40, 90, 230, 255),
                                           IM_COL32(230, 190, 30, 255),
                                           IM_COL32(40, 170, 60, 255)};

constexpr float HUD_PING_PX = 0.040f;

constexpr float HUD_FADED = 0.75f;

void FadeSince(ImDrawList* dl, int first, float alpha)
{
  if (alpha >= 1.0f)
    return;
  const u32 scale = static_cast<u32>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
  for (int i = first; i < dl->VtxBuffer.Size; ++i)
  {
    ImU32& col = dl->VtxBuffer[i].col;
    const u32 a = (col >> IM_COL32_A_SHIFT) & 0xFF;
    col = (col & ~IM_COL32_A_MASK) | (((a * scale + 127) / 255) << IM_COL32_A_SHIFT);
  }
}

std::string PingText(int ms)
{
  return ms >= 0 ? fmt::format("{}", ms) : std::string("--");
}

std::string CornerStats(const OverlayModel::Frame& f)
{
  return f.corner_ping ? f.stats : std::string();
}

std::string CornerPerf(const OverlayModel::Frame& f)
{
  if (f.perf.empty())
    return {};
  if (f.corner_fps && f.frame_ms)
    return f.perf;
  if (f.corner_fps)
    return f.perf_fps;
  if (f.frame_ms)
    return f.perf_ms;
  return {};
}

bool CornerLamp(const OverlayModel::Frame& f)
{
  return f.show_signal && f.corner_sprite;
}

float DrawCorner(ImDrawList* dl, const OverlayModel::Frame& f, ImVec2 at, float unit)
{
  constexpr float SIZE = 2.6f;
  const float line_h = Kit::LabelLook(unit, SIZE).px;
  const std::string stats = f.show_signal ? CornerStats(f) : std::string();
  const std::string perf = CornerPerf(f);
  if (!f.corner_set.empty())
  {
    float set_y = Kit::Label(dl, at, unit, f.corner_set, SIZE).max.y;
    set_y = Kit::Label(dl, ImVec2(at.x, set_y), unit, f.corner_best_of, SIZE).max.y;
    at.y = set_y + 0.8f * unit;
  }
  float y = at.y;
  if (CornerLamp(f))
  {
    const float r = 3.0f * unit;
    const ImVec2 c(at.x + r, at.y + r);
    Kit::Connection(dl, c, r, unit, f.lamp);
    const int lines = (stats.empty() ? 0 : 1) + (perf.empty() ? 0 : 1);
    float ty = c.y - static_cast<float>(lines) * line_h / 2;
    const float tx = c.x + r + 0.9f * unit;
    if (!stats.empty())
      ty = Kit::Label(dl, ImVec2(tx, ty), unit, stats, SIZE).max.y;
    if (!perf.empty())
      ty = Kit::Label(dl, ImVec2(tx, ty), unit, perf, SIZE, Kit::Align::Left,
                      LevelColour(f.perf_level, 1))
               .max.y;
    y = std::max(c.y + r, ty) + 1.2f * unit;
  }
  else if (!stats.empty() || !perf.empty())
  {
    float ty = at.y;
    if (!stats.empty())
      ty = Kit::Label(dl, ImVec2(at.x, ty), unit, stats, SIZE).max.y;
    if (!perf.empty())
      ty = Kit::Label(dl, ImVec2(at.x, ty), unit, perf, SIZE, Kit::Align::Left,
                      LevelColour(f.perf_level, 1))
               .max.y;
    y = ty + 0.8f * unit;
  }
  if (!f.graph.empty())
  {
    const ImVec2 size(40 * unit, 9 * unit);
    FrameGraph(dl, ImVec2(at.x, y), size, unit, f.graph);
    y += size.y + 1.2f * unit;
  }
  return y;
}

float CornerWidth(const OverlayModel::Frame& f, float unit)
{
  constexpr float SIZE = 2.6f;
  const Kit::TextLook look = Kit::LabelLook(unit, SIZE);
  float text = 0;
  const std::string stats = f.show_signal ? CornerStats(f) : std::string();
  const std::string perf = CornerPerf(f);
  if (!stats.empty())
    text = std::max(text, Kit::Measure(look, stats).x);
  if (!perf.empty())
    text = std::max(text, Kit::Measure(look, perf).x);
  float set_w = 0;
  if (!f.corner_set.empty())
  {
    set_w = std::max(Kit::Measure(look, f.corner_set).x, Kit::Measure(look, f.corner_best_of).x);
  }
  float w = CornerLamp(f) ? 2 * 3.0f * unit + 0.9f * unit + text : text;
  if (!f.graph.empty())
    w = std::max(w, 40 * unit);
  return std::max(w, set_w);
}

std::string FitNote(const Kit::TextLook& look, const std::string& note, float width)
{
  static const std::string sep = " \u00b7 ";
  std::vector<std::string> parts;
  for (std::size_t at = 0;;)
  {
    const std::size_t next = note.find(sep, at);
    parts.push_back(note.substr(at, next == std::string::npos ? std::string::npos : next - at));
    if (next == std::string::npos)
      break;
    at = next + sep.size();
  }
  std::vector<std::string> lines;
  for (const std::string& part : parts)
  {
    const std::string longer = lines.empty() ? part : lines.back() + sep + part;
    if (!lines.empty() && Kit::Measure(look, longer).x <= width)
      lines.back() = longer;
    else if (Kit::Measure(look, part).x <= width)
      lines.push_back(part);
    else
      for (std::string& l : Kit::Wrap(look, part, width))
        lines.push_back(std::move(l));
  }
  std::string out;
  for (const std::string& l : lines)
    out += (out.empty() ? "" : "\n") + l;
  return out;
}

std::pair<std::string, float> FitBanner(const std::string& title, const std::string& note,
                                        float row, float width, float unit)
{
  if (note.empty() || Kit::BannerWidth(row, unit, title, note) <= width)
    return {note, row};
  const std::string fitted =
      FitNote(Kit::InkLook(unit, row * 0.3f / unit), note, width - row * 0.6f - 4.0f * unit);
  const auto lines = static_cast<std::size_t>(std::count(fitted.begin(), fitted.end(), '\n') + 1);
  return {fitted, Kit::BannerHeight(row, lines)};
}

Kit::Box DrawTopCentre(ImDrawList* dl, const Scene& s, ImVec2 vis, ImVec2 vis_size, float unit,
                       double now_s, float first_top, std::string* guide)
{
  *guide = s.hint;
  Kit::Box drawn{ImVec2(vis.x + vis_size.x, vis.y), ImVec2(vis.x, vis.y)};
  const auto add = [&](const Kit::Box& b) {
    drawn.min.x = std::min(drawn.min.x, b.min.x);
    drawn.max.y = std::max(drawn.max.y, b.max.y);
  };
  std::vector<std::pair<std::string, std::string>> groups;
  for (const auto& [title, note] : {std::pair{s.search, s.search_note},
                                    std::pair{s.rules, s.rules_note}})
  {
    if (!title.empty())
      groups.emplace_back(title, note);
    else if (!note.empty())
      groups.emplace_back(note, std::string());
  }
  int seconds = -1;
  for (auto& [title, note] : groups)
  {
    if (seconds < 0)
      seconds = TakeTimer(&title);
    if (seconds < 0)
      seconds = TakeTimer(&note);
  }
  const float cx = vis.x + vis_size.x / 2;
  float top = first_top;
  for (std::size_t i = 0; i < groups.size(); ++i)
  {
    const auto& [title, note] = groups[i];
    const float row =
        i == 0 ? (note.empty() ? 6.4f : 8.6f) * unit : (note.empty() ? 5.0f : 7.0f) * unit;
    const float max_w = std::max(0.62f * vis_size.x, 26.0f * unit);
    const auto [fitted, h] = FitBanner(title, note, row, max_w, unit);
    const float w = std::clamp(Kit::BannerWidth(h, unit, title, fitted), 26.0f * unit, max_w);
    const Kit::Box b = Kit::Banner(dl, cx - w / 2, cx + w / 2, top, h, unit, Kit::Tone::Panel,
                                   title, fitted);
    add(b);
    if (i == 0 && seconds >= 0)
    {
      add(Kit::Timer(dl, ImVec2(b.max.x + 6.0f * unit, (b.min.y + b.max.y) / 2), unit, seconds,
                     now_s));
    }
    top = b.max.y + 1.0f * unit;
  }
  return drawn;
}

void DrawHudNames(ImDrawList* dl, const Scene& s, const OverlayModel::Frame& f, ImVec2 pic,
                  ImVec2 pic_size, float unit)
{
  if ((f.show_signal || f.replay_names) && Config::Get(Config::SYSCONF_WIDESCREEN))
  {
    const u8 ports = s.display.hud_ports & 0x0F;
    const int count = std::popcount(static_cast<unsigned>(ports));
    if (count >= 2 && !(s.display.hud_ports & 0x10))
    {
      const std::array<float, 4>& xs = HUD_LAMP_X[count - 2];
      const float r = pic_size.y * HUD_LAMP_R;
      const int mode = f.hud_names;
      const bool below = mode == 2 || mode == 3;
      const bool no_names = mode == 4;
      const float row = pic.y + pic_size.y * (no_names ? HUD_FIGHTER_NAME_Y :
                                              below    ? HUD_BELOW_ROW_Y :
                                                         HUD_ROW_Y);
      const float name_px =
          pic_size.y * (mode == 2 ? HUD_BELOW_NAME_PX : mode == 3 ? HUD_SMALL_NAME_PX : HUD_NAME_PX);
      const float name_px2 = pic_size.y * (below ? HUD_BELOW_NAME_PX2 : HUD_NAME_PX2);
      const bool port_stroke = mode == 1;
      const bool stroke = port_stroke || mode == 2;
      int slot = 0;
      for (int port = 0; port < 4; ++port)
      {
        if (!(ports & (1 << port)))
          continue;
        if (!f.port_names[port].empty())
        {
          const int first_vertex = dl->VtxBuffer.Size;
          if (stroke)
          {
            const float left = pic.x + pic_size.x * (xs[slot] + HUD_LAMP_DX) - r * 32.0f / 30.0f -
                               pic_size.y * HUD_STROKE_LEAD;
            const float cy = row + pic_size.y * (below ? HUD_BELOW_STROKE_DY : HUD_STROKE_DY);
            const float h = pic_size.y * (below ? HUD_BELOW_STROKE_H : HUD_STROKE_H);
            const float w = pic_size.x * (below ? HUD_BELOW_STROKE_W : HUD_STROKE_W);
            Kit::NameStroke(dl, ImVec2(left, cy - h / 2), ImVec2(left + w, cy + h / 2),
                            port_stroke ? PORT_STROKE[port] : IM_COL32(0, 0, 0, 230));
          }
          if (!no_names)
          {
            const HudNameFit fit =
                FitHudName(f.port_names[port], name_px, name_px2, pic_size.x * HUD_NAME_MAX_W);
            float name_x = pic.x + pic_size.x * (xs[slot] + HUD_NAME_DX);
            if (f.replay_names && !f.show_signal)
            {
              const float lamp_left =
                  pic.x + pic_size.x * (xs[slot] + HUD_LAMP_DX) - r * 32.0f / 30.0f;
              name_x = (lamp_left + name_x) / 2;
            }
            HudNameText(dl, name_x, row, fit, name_px2, below ? -0.5f : -0.1f);
          }
          const bool lamp = f.port_lamps[port] > 0 && !f.hide_ping;
          if (lamp && f.show_ping)
          {
            const std::string ping = PingText(f.port_ms[port]);
            const float px = pic_size.y * HUD_PING_PX;
            const HudNameFit pf = FitHudName(ping, px, px, FLT_MAX);
            const float right = pic.x + pic_size.x * (xs[slot] + HUD_LAMP_DX) + r * 32.0f / 30.0f;
            HudNameText(dl, right - pf.width, row, pf, px, -0.5f);
          }
          else if (lamp)
          {
            Kit::Connection(dl, ImVec2(pic.x + pic_size.x * (xs[slot] + HUD_LAMP_DX), row), r,
                            unit, f.port_lamps[port]);
          }
          FadeSince(dl, first_vertex, 1.0f - HUD_FADED * s.display.hud_fade[port] / 255.0f);
        }
        ++slot;
      }
    }
    if (s.display.hud_ports & 0x20)
    {
      const float r = pic_size.y * HUD_LAMP_R;
      const float half = r * 32.0f / 30.0f;
      const float gap = pic_size.y * HUD_LAMP_GAP;
      const float row = pic.y + pic_size.y * CSS_ROW_Y;
      for (int port = 0; port < 4; ++port)
      {
        if (f.port_names[port].empty())
          continue;
        const HudNameFit fit =
            FitHudName(f.port_names[port], pic_size.y * CSS_NAME_PX,
                       pic_size.y * CSS_NAME_PX2, pic_size.x * CSS_NAME_MAX_W);
        const bool lamp = f.port_lamps[port] > 0 && !f.hide_ping;
        const float ping_px = pic_size.y * HUD_PING_PX;
        const HudNameFit pf = FitHudName(PingText(f.port_ms[port]), ping_px, ping_px, FLT_MAX);
        const float mark = !lamp ? 0 : f.show_ping ? pf.width : 2 * half;
        const bool no_names = f.hud_names == 4;
        const float width = no_names ? mark : (lamp ? mark + gap : 0) + fit.width;
        const float left = pic.x + pic_size.x * PanelCentre(port) - width / 2;
        if (lamp && f.show_ping)
          HudNameText(dl, left, row, pf, ping_px, -0.5f);
        else if (lamp)
          Kit::Connection(dl, ImVec2(left + half, row), r, unit, f.port_lamps[port]);
        if (!no_names)
        {
          HudNameText(dl, lamp ? left + mark + gap : left, row, fit, pic_size.y * CSS_NAME_PX2,
                      -0.5f);
        }
      }
    }
  }
}

void DrawScene()
{
  Kit::BeginFrame();
  const double now = NowMs();
  const Scene s = Gather(now);
  if (Kit::DemoMode() == 1)
  {
    DrawKitDemo();
    return;
  }
  AppCard::Warm();
  const AppOrb::Model::View orb_view = AppOrb::HostView(now);
  if (!orb_view.on)
    OSD::SetObscuredPixelsTop(0);
  if (s.Empty() && !orb_view.on && !orb_view.showing)
    return;
  ImVec2 pic, pic_size;
  PictureRect(&pic, &pic_size);
  const float unit = OverlayUnit(pic_size.y);
  if (unit <= 0 || !(pic_size.x >= 1))
    return;
  const PictureArea visible = VisiblePicture({pic.x, pic.y, pic_size.x, pic_size.y},
                                      ImGui::GetIO().DisplaySize.x, ImGui::GetIO().DisplaySize.y);
  const ImVec2 vis(visible.x, visible.y), vis_size(visible.w, visible.h);
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const double now_s = ImGui::GetTime();
  const OverlayModel::Frame& f = s.f;
  if (s.display.cursors.on)
    DrawStageCursors(dl, s.display, pic, pic_size, unit, now_s);
  static int s_picker_was = -1;
  static double s_picker_since = 0;
  if (s.picker != s_picker_was)
  {
    s_picker_was = s.picker;
    s_picker_since = now_s;
  }
  for (int port = 0; port < 4; ++port)
  {
    const float centre = pic.x + pic_size.x * PanelCentre(port);
    if (!s.labels[port].empty())
    {
      Kit::LabelPlate(dl, ImVec2(centre, pic.y + pic_size.y * NAME_TAB_Y), unit, s.labels[port],
                      2.8f, Kit::Align::Centre, Kit::PortTone(port));
    }
    const Kit::Box portrait = PortraitRect(port, pic, pic_size);
    if (s.locked[port])
    {
      Kit::PortraitFrame(dl, portrait.min, portrait.max, unit, Kit::Tone::Gold);
      Kit::Ribbon(dl, ImVec2(portrait.min.x + 1.9f * unit, portrait.min.y + 1.4f * unit),
                  ImVec2(portrait.max.x - 1.9f * unit, portrait.min.y + 5.8f * unit), unit,
                  "LOCKED IN", Kit::Tone::Gold);
    }
    else if (port == s.picker)
    {
      const Kit::Blink blink = Kit::Attention(now_s, s_picker_since);
      const float g = 0.9f * unit;
      dl->AddRect(ImVec2(portrait.min.x - g, portrait.min.y - g),
                  ImVec2(portrait.max.x + g, portrait.max.y + g),
                  IM_COL32(0, 0, 0, static_cast<int>(115 * blink.on)), 1.2f * unit, 0,
                  0.9f * unit);
      dl->AddRect(ImVec2(portrait.min.x - g, portrait.min.y - g),
                  ImVec2(portrait.max.x + g, portrait.max.y + g),
                  IM_COL32(255, 255, 255, static_cast<int>(255 * blink.on)), 1.2f * unit, 0,
                  0.55f * unit);
      Kit::PortraitFrame(dl, portrait.min, portrait.max, unit, Kit::PortTone(port));
      if (!s.picker_ribbon.empty())
      {
        Kit::Ribbon(dl, ImVec2(portrait.min.x + 1.9f * unit, portrait.min.y + 1.4f * unit),
                    ImVec2(portrait.max.x - 1.9f * unit, portrait.min.y + 5.8f * unit), unit,
                    s.picker_ribbon, Kit::PortTone(port));
      }
    }
  }
  if (s.searching)
  {
    const Kit::Box seat = PortraitRect(1, pic, pic_size);
    Kit::SearchRing(dl, ImVec2((seat.min.x + seat.max.x) / 2, (seat.min.y + seat.max.y) / 2),
                    pic_size.y * 0.072f, unit, now_s);
  }
  const int names_first_index = dl->IdxBuffer.Size;
  DrawHudNames(dl, s, f, pic, pic_size, unit);
  OSD::SetHostOverlayPart(dl, names_first_index, dl->IdxBuffer.Size);
  if (const int clip_height = g_frame_dumper ? g_frame_dumper->ClipHeight() : 0;
      clip_height > 0 && !s_test_picture)
  {
    static ImDrawList* const clip_names = new ImDrawList(ImGui::GetDrawListSharedData());
    const float clip_scale = static_cast<float>(clip_height) / pic_size.y;
    const ImVec2 clip_size(pic_size.x * clip_scale, pic_size.y * clip_scale);
    clip_names->_ResetForNewFrame();
    clip_names->PushTexture(ImGui::GetIO().Fonts->TexRef);
    clip_names->PushClipRect(ImVec2(0, 0), clip_size);
    DrawHudNames(clip_names, s, f, ImVec2(0, 0), clip_size, unit * clip_scale);
    OSD::SetHostOverlayPart(clip_names, 0, clip_names->IdxBuffer.Size, clip_scale);
  }
  const float margin = 2.5f * unit;
  const Kit::Box orb = AppOrb::ButtonBox(orb_view);
  const bool orb_top = orb.max.x > orb.min.x;
  static float s_corner_w = 0;
  static double s_corner_at = 0;
  const float corner_now = CornerWidth(f, unit);
  if (corner_now >= s_corner_w || now - s_corner_at > 4000)
    s_corner_w = corner_now;
  if (corner_now >= s_corner_w)
    s_corner_at = now;
  const bool corner_right = orb_top && s_corner_w > 0;
  const float corner_x =
      corner_right ? vis.x + vis_size.x - margin - s_corner_w : vis.x + margin;
  std::string guide;
  const Kit::Box centre =
      DrawTopCentre(dl, s, vis, vis_size, unit, now_s,
                    std::max(pic.y + TOP_FIRST * unit, vis.y + TOP_FIRST * unit),
                    &guide);
  if (s.band_seconds >= 0)
  {
    const GameTimerPlace& at = BAND_TIMER_BRAWL;
    Kit::GameTimer(dl, ImVec2(pic.x + pic_size.x * at.x, pic.y + pic_size.y * at.y), unit,
                   s.band_seconds, now_s, Kit::Lettering::Band, at.size);
  }
  if (s.line_seconds >= 0)
  {
    const GameTimerPlace& at = LINE_TIMER_BRAWL;
    const float half = Kit::Measure(Kit::TitleLook(unit, at.size), "0:00").x / 2;
    Kit::GameTimer(dl, ImVec2(pic.x + pic_size.x * at.x + half, pic.y + pic_size.y * at.y), unit,
                   s.line_seconds, now_s, Kit::Lettering::Line, at.size);
  }
  if (!guide.empty())
  {
    static std::string s_hint;
    static std::vector<Kit::GuideItem> s_items;
    if (guide != s_hint)
    {
      s_hint = guide;
      s_items = Kit::GuideOf(guide);
    }
    std::vector<Kit::GuideItem> items;
    for (const Kit::GuideItem& item : s_items)
    {
      if (!(s.legend && (item.button == "X" || item.button == "A" || item.button == "B")))
        items.push_back(item);
    }
    const float right = std::min(pic.x + pic_size.x * GUIDE_RIGHT,
                                 vis.x + vis_size.x - pic_size.x * (1 - GUIDE_RIGHT));
    const float cy =
        std::min(pic.y + pic_size.y * GUIDE_Y, vis.y + vis_size.y - pic_size.y * (1 - GUIDE_Y));
    Kit::Guide(dl, right, cy, unit, items, 1,
               std::max(right - vis.x - pic_size.x * 0.025f, 1.0f));
  }
  const float left = vis.x + margin;
  float y = DrawCorner(dl, f, ImVec2(corner_x, vis.y + margin), unit);
  if (!orb_top && corner_now > 0)
    OSD::SetObscuredPixelsTop(static_cast<int>(y));
  if (!f.waiting.empty())
  {
    const float top = std::max(vis.y + vis_size.y * 0.18f, centre.max.y + 1.5f * unit);
    Kit::TextLook look = Kit::TitleLook(unit, 7.0f);
    look.face = Kit::Face::Body;
    Kit::Text(dl, ImVec2(vis.x + vis_size.x / 2, top), look, f.waiting, 1.0f, Kit::Align::Centre);
  }
  if (orb_top)
  {
    std::array<AppOrb::PillRow, 12> rows;
    std::size_t n = 0;
    for (const OverlayModel::Toast& t : f.toasts)
    {
      if (n < rows.size())
        rows[n++] = AppOrb::PillRow{AppOrb::PillRow::Type::Toast, {}, t.text, {}, {},
                                   AppOrb::Kind::Join, t.alpha, t.at};
    }
    for (const OverlayModel::ChatToast& c : f.chats)
    {
      if (n < rows.size())
        rows[n++] = AppOrb::PillRow{AppOrb::PillRow::Type::Chat, c.name, c.text, {}, {},
                                   AppOrb::Kind::Join, c.alpha, c.at};
    }
    const float pill_right = centre.max.y > vis.y && centre.min.x > orb.min.x ?
                                 centre.min.x - 1.2f * unit :
                                 vis.x + vis_size.x;
    const Kit::Box pill =
        AppOrb::DrawPill(dl, orb_view, std::span<const AppOrb::PillRow>(rows.data(), n), now, pill_right);
    const float under = std::max(orb.max.y, pill.max.y > pill.min.y ? pill.max.y : 0.0f);
    OSD::SetObscuredPixelsTop(static_cast<int>(under + 0.8f * unit));
  }
  else if (!f.toasts.empty() || !f.chats.empty())
  {
    y = std::max(y, OSD::MessagesBottom() + unit);
    const float wrap =
        std::max(std::min(0.36f * pic_size.x, vis.x + vis_size.x - margin - left), 12.0f * unit);
    if (centre.max.y > vis.y && centre.min.x < left + wrap + 3.0f * unit)
      y = std::max(y, centre.max.y + 1.2f * unit);
    const float bottom = vis.y + vis_size.y - margin;
    for (const OverlayModel::Toast& t : f.toasts)
    {
      if (y >= bottom)
        break;
      y = AppCard::NoticeCard(dl, ImVec2(left, y), unit, t.text, wrap, t.alpha).max.y +
          0.8f * unit;
    }
    for (const OverlayModel::ChatToast& c : f.chats)
    {
      if (y >= bottom)
        break;
      y = AppCard::ChatCard(dl, ImVec2(left, y), unit, c.name, c.text, wrap, c.alpha).max.y +
          0.8f * unit;
    }
  }
  if (!s.set_end.Empty())
    SetEnd::Draw(dl, unit, vis.x, vis.y, vis_size.x, vis_size.y, s.set_end);
  if (!s.join_title.empty())
  {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    Kit::TextLook title;
    title.px = std::max(1.0f, 6.0f * unit);
    Kit::TextLook note = title;
    title.face = Kit::Face::Heavy;
    note.px = std::max(1.0f, 6.0f * unit);
    const std::string_view spin = LoadCover::SPINNER;
    const std::string_view full_title = s.join_title;
    const bool title_logo = full_title.starts_with(spin);
    const std::string_view title_text = title_logo ? full_title.substr(spin.size()) : full_title;
    const bool quoted =
        title_text.size() >= 2 && title_text.front() == '"' && title_text.back() == '"';
    if (quoted)
      title.px = std::max(1.0f, 8.0f * unit);
    const std::string_view inner = quoted ? title_text.substr(1, title_text.size() - 2) : title_text;
    static const std::string quote_font =
        File::GetSysDirectory() + "Subspace/Fonts/LiberationSerif-Bold.ttf";
    constexpr std::string_view OPEN_QUOTE = "\xE2\x80\x9C";
    constexpr std::string_view CLOSE_QUOTE = "\xE2\x80\x9D";
    const auto quote_width = [](float px, std::string_view q) {
      return HudNameFont()->CalcTextSizeA(px, FLT_MAX, 0, q.data(), q.data() + q.size()).x;
    };
    constexpr float LOGO_SCALE = 1.2f;
    constexpr float LOGO_GAP = 0.4f;
    const auto logo_of = [&](const Kit::TextLook& look) {
      return LOGO_SCALE * Kit::Measure(look, "Ag").y;
    };
    const auto text_width = [&] {
      return quoted ? quote_width(title.px, OPEN_QUOTE) + Kit::Measure(title, inner).x +
                          quote_width(title.px, CLOSE_QUOTE) :
                      Kit::Measure(title, inner).x;
    };
    const auto lead_of = [&](const Kit::TextLook& look, bool logo, bool text) {
      return logo ? logo_of(look) * (text ? 1 + LOGO_GAP : 1) : 0.0f;
    };
    const auto title_width = [&] {
      return lead_of(title, title_logo, !title_text.empty()) +
             (title_text.empty() ? 0 : text_width());
    };
    const float title_room = 0.9f * vis_size.x;
    if (const float wide = title_width(); wide > title_room)
      title.px = std::max(1.0f, title.px * title_room / wide);
    note.top = note.bottom = IM_COL32(200, 200, 200, 255);
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < s.join_note.size();)
    {
      const std::size_t end = std::min(s.join_note.find('\n', at), s.join_note.size());
      const std::string_view part = std::string_view(s.join_note).substr(at, end - at);
      if (part.starts_with(spin))
        lines.emplace_back(part);
      else
      {
        for (std::string& line : Kit::Wrap(note, part, 0.8f * vis_size.x))
          lines.push_back(std::move(line));
      }
      at = end + 1;
    }
    const float gap = 3.0f * unit;
    const float title_text_h = Kit::Measure(title, "Ag").y;
    const float title_h = std::max(title_logo ? logo_of(title) : 0.0f,
                                   title_text.empty() ? 0.0f : Kit::Measure(title, title_text).y);
    const float line_h = Kit::Measure(note, "Ag").y;
    const auto line_logo = [&](const std::string& line) { return line.starts_with(spin); };
    const auto line_text = [&](const std::string& line) {
      return line_logo(line) ? std::string_view(line).substr(spin.size()) : std::string_view(line);
    };
    const auto height_of = [&](const std::string& line) {
      return line_logo(line) ? std::max(logo_of(note), line_h) : line_h;
    };
    const auto width_of = [&](const std::string& line) {
      const std::string_view t = line_text(line);
      return lead_of(note, line_logo(line), !t.empty()) + (t.empty() ? 0 : Kit::Measure(note, t).x);
    };
    float lines_h = 0;
    for (const std::string& line : lines)
      lines_h += height_of(line);
    const float total = title_h + (lines.empty() ? 0 : gap + lines_h);
    const float cx = vis.x + vis_size.x / 2;
    float card_y = vis.y + (vis_size.y - total) / 2;
    if (s.join_cover)
    {
      dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 255));
    }
    else
    {
      float width = title_width();
      for (const std::string& line : lines)
        width = std::max(width, width_of(line));
      const float pad = 2.0f * unit;
      dl->AddRectFilled(ImVec2(cx - width / 2 - pad, card_y - pad),
                        ImVec2(cx + width / 2 + pad, card_y + total + pad), IM_COL32(0, 0, 0, 255));
    }
    const bool need_logo = title_logo || std::ranges::any_of(lines, line_logo);
    if (Kit::HasGameFont(title.face) && Kit::HasGameFont(note.face) &&
        (!need_logo || Kit::HasLoadingLogo()))
    {
      float left_x = cx - title_width() / 2;
      if (title_logo)
      {
        const float size = logo_of(title);
        Kit::LoadingLogo(dl, ImVec2(left_x + size / 2, card_y + title_h / 2), size, now_s,
                         IM_COL32_WHITE);
        left_x += lead_of(title, true, !title_text.empty());
      }
      const float text_y = card_y + (title_h - title_text_h) / 2;
      const float open_w = quote_width(title.px, OPEN_QUOTE);
      const float inner_w = Kit::Measure(title, inner).x;
      const float quote_h =
          HudNameFont()->CalcTextSizeA(title.px, FLT_MAX, 0, OPEN_QUOTE.data(),
                                       OPEN_QUOTE.data() + OPEN_QUOTE.size()).y;
      const float quote_y = std::floor(text_y + (title_text_h - quote_h) / 2 + 0.5f);
      if (!title_text.empty())
      {
        if (quoted &&
            Kit::OutlinedText(dl, quote_font, title.px, ImVec2(left_x, quote_y), OPEN_QUOTE, 0,
                              IM_COL32_WHITE) &&
            Kit::OutlinedText(dl, quote_font, title.px, ImVec2(left_x + open_w + inner_w, quote_y),
                              CLOSE_QUOTE, 0, IM_COL32_WHITE))
        {
          Kit::Text(dl, ImVec2(left_x + open_w, text_y), title, inner, 1, Kit::Align::Left);
        }
        else
        {
          Kit::Text(dl, ImVec2(left_x, text_y), title, title_text, 1, Kit::Align::Left);
        }
      }
      card_y += title_h + gap;
      for (const std::string& line : lines)
      {
        const float h = height_of(line);
        if (line_logo(line))
        {
          const std::string_view t = line_text(line);
          float x = cx - width_of(line) / 2;
          const float size = logo_of(note);
          Kit::LoadingLogo(dl, ImVec2(x + size / 2, card_y + h / 2), size, now_s, IM_COL32_WHITE);
          x += lead_of(note, true, !t.empty());
          if (!t.empty())
            Kit::Text(dl, ImVec2(x, card_y + (h - line_h) / 2), note, t, 1, Kit::Align::Left);
        }
        else
        {
          Kit::Text(dl, ImVec2(cx, card_y), note, line, 1, Kit::Align::Centre);
        }
        card_y += h;
      }
    }
  }
  AppOrb::DrawButton(dl, orb_view);
  AppOrb::DrawHostControls(dl, orb_view);
}

void DrawDim()
{
  const float target = static_cast<float>(s_dim.load(std::memory_order_relaxed)) / 100.0f;
  const double now = ImGui::GetTime();
  const double since = s_dim_at < 0 || now < s_dim_at ? DIM_EASE_S : now - s_dim_at;
  s_dim_at = now;
  const float step = static_cast<float>(since / DIM_EASE_S * 0.5);
  s_dim_shown = s_dim_shown < target ? std::min(target, s_dim_shown + step) :
                                       std::max(target, s_dim_shown - step);
  if (!(s_dim_shown > 0))
    return;
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  if (!(display.x > 0 && display.y > 0))
    return;
  ImGui::GetForegroundDrawList()->AddRectFilled(
      ImVec2(0, 0), display,
      IM_COL32(0, 0, 0, static_cast<int>(std::lround(255.0f * std::min(s_dim_shown, 1.0f)))));
}

ImU32 HitboxFill(const ::Orca::Brawl::HitboxView::Capsule& capsule, int alpha)
{
  if (capsule.shape == ::Orca::Brawl::HitboxView::Shape::Hit)
    return capsule.status == 2 ? IM_COL32(240, 40, 40, alpha) : IM_COL32(240, 140, 140, alpha);
  if (capsule.shape == ::Orca::Brawl::HitboxView::Shape::Grab)
    return IM_COL32(170, 60, 240, alpha);
  switch (capsule.status)
  {
  case 1:
    return IM_COL32(60, 220, 80, alpha);
  case 2:
  case 3:
    return IM_COL32(70, 130, 255, alpha);
  default:
    return IM_COL32(250, 220, 40, alpha);
  }
}

void CapsulePath(ImDrawList* dl, ImVec2 a, float radius_a, ImVec2 b, float radius_b)
{
  const float dx = b.x - a.x;
  const float dy = b.y - a.y;
  const float length = std::sqrt(dx * dx + dy * dy);
  const float pi = 3.14159265f;
  const float side = length > 0.01f ? std::atan2(dx, -dy) : 0.0f;
  dl->PathArcTo(a, radius_a, side, side + pi, 24);
  dl->PathArcTo(b, radius_b, side + pi, side + 2 * pi, 24);
}

void DrawHitboxes()
{
  if (!::Orca::Brawl::HitboxView::Enabled())
    return;
  const std::optional<::Orca::Brawl::HitboxView::Snapshot> snapshot =
      ::Orca::Brawl::HitboxView::Latest();
  if (!snapshot)
    return;
  ImVec2 pic, pic_size;
  PictureRect(&pic, &pic_size);
  const float unit = OverlayUnit(pic_size.y);
  if (unit <= 0 || !(pic_size.x >= 1))
    return;
  const bool show_hurts = ::Orca::Brawl::HitboxView::ShowHurts();
  const bool show_ecb = ::Orca::Brawl::HitboxView::ShowEcb();
  struct Alphas
  {
    int fill;
    int line;
  };
  const auto alphas = [](int percent) {
    const float opacity = std::clamp(percent, 0, 100) / 100.0f;
    return Alphas{static_cast<int>(std::lround(255.0f * opacity)),
                  static_cast<int>(std::lround(255.0f * std::min(1.0f, 2.0f * opacity)))};
  };
  const Alphas hit_alphas = alphas(::Orca::Online::HitboxOpacity());
  const Alphas hurt_alphas = alphas(::Orca::Online::HurtboxOpacity());
  const Alphas ecb_alphas = alphas(::Orca::Online::EcbOpacity());
  const bool show_hits = ::Orca::Brawl::HitboxView::ShowHits();
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  dl->PushClipRect(pic, ImVec2(pic.x + pic_size.x, pic.y + pic_size.y), true);
  const auto to_screen = [&](const ::Orca::Brawl::HitboxView::Circle& c) {
    return ImVec2(pic.x + (c.x + 1.0f) * 0.5f * pic_size.x,
                  pic.y + (1.0f - c.y) * 0.5f * pic_size.y);
  };
  for (const ::Orca::Brawl::HitboxView::Shape pass :
       {::Orca::Brawl::HitboxView::Shape::Hurt, ::Orca::Brawl::HitboxView::Shape::Grab,
        ::Orca::Brawl::HitboxView::Shape::Hit})
  {
    for (const ::Orca::Brawl::HitboxView::Capsule& capsule : snapshot->capsules)
    {
      if (capsule.shape != pass)
        continue;
      if (pass == ::Orca::Brawl::HitboxView::Shape::Hurt ? !show_hurts : !show_hits)
        continue;
      const auto a = ::Orca::Brawl::HitboxView::ProjectSphere(snapshot->camera, capsule.start,
                                                              capsule.radius);
      const auto b = ::Orca::Brawl::HitboxView::ProjectSphere(snapshot->camera, capsule.end,
                                                              capsule.radius);
      if (!a || !b)
        continue;
      const ImVec2 at_a = to_screen(*a);
      const ImVec2 at_b = to_screen(*b);
      const float radius_a = std::max(a->radius * 0.5f * pic_size.y, 1.0f);
      const float radius_b = std::max(b->radius * 0.5f * pic_size.y, 1.0f);
      CapsulePath(dl, at_a, radius_a, at_b, radius_b);
      const Alphas& shape_alphas =
          pass == ::Orca::Brawl::HitboxView::Shape::Hurt ? hurt_alphas : hit_alphas;
      dl->PathFillConvex(HitboxFill(capsule, shape_alphas.fill));
      CapsulePath(dl, at_a, radius_a, at_b, radius_b);
      dl->PathStroke(HitboxFill(capsule, shape_alphas.line), ImDrawFlags_Closed,
                     std::max(0.15f * unit, 1.0f));
    }
  }
  for (const ::Orca::Brawl::HitboxView::Ecb& ecb : snapshot->ecbs)
  {
    if (!show_ecb)
      break;
    std::array<ImVec2, 4> points{};
    bool visible = true;
    for (std::size_t i = 0; i < points.size(); ++i)
    {
      const auto at = ::Orca::Brawl::HitboxView::ProjectSphere(snapshot->camera, ecb.corners[i], 0);
      if (!at)
      {
        visible = false;
        break;
      }
      points[i] = to_screen(*at);
    }
    if (!visible)
      continue;
    dl->AddConvexPolyFilled(points.data(), static_cast<int>(points.size()),
                            IM_COL32(255, 255, 255, ecb_alphas.fill));
    dl->AddPolyline(points.data(), static_cast<int>(points.size()),
                    IM_COL32(0, 0, 0, ecb_alphas.line),
                    ImDrawFlags_Closed, std::max(0.15f * unit, 1.0f));
  }
  const Kit::TextLook mark_look = Kit::LabelLook(unit, 2.6f);
  const float mark_gap = 0.5f * unit;
  if (show_hits && ::Orca::Brawl::HitboxView::ShowAngles())
  {
    constexpr int SAKURAI_ANGLE = 361;
    constexpr int LAST_ANGLE = 368;
    constexpr int MIXED = -2;
    constexpr float SAKURAI_HIGH = 45.0f;
    std::unordered_map<int, int> group_angles;
    for (const ::Orca::Brawl::HitboxView::Capsule& capsule : snapshot->capsules)
    {
      if (capsule.shape != ::Orca::Brawl::HitboxView::Shape::Hit || capsule.angle < 0)
        continue;
      const auto [found, added] = group_angles.try_emplace(capsule.group, capsule.angle);
      if (!added && found->second != capsule.angle)
        found->second = MIXED;
    }
    std::set<int> printed;
    const ImU32 mark_colour = IM_COL32(255, 255, 255, 255);
    const float mark_thickness = std::max(0.2f * unit, 1.5f);
    for (const ::Orca::Brawl::HitboxView::Capsule& capsule : snapshot->capsules)
    {
      if (capsule.shape != ::Orca::Brawl::HitboxView::Shape::Hit || capsule.angle < 0 ||
          capsule.angle > LAST_ANGLE)
      {
        continue;
      }
      const auto centre = ::Orca::Brawl::HitboxView::ProjectSphere(snapshot->camera, capsule.end,
                                                                   capsule.radius);
      if (!centre)
        continue;
      const ImVec2 at = to_screen(*centre);
      const float radius = std::max(centre->radius * 0.5f * pic_size.y, 1.0f);
      const auto line_to = [&](float degrees) {
        const float radians = degrees * 3.14159265f / 180.0f;
        const ::Orca::Brawl::HitboxView::Vec3 tip{
            capsule.end[0] + std::cos(radians) * capsule.facing * capsule.radius,
            capsule.end[1] + std::sin(radians) * capsule.radius, capsule.end[2]};
        const auto end = ::Orca::Brawl::HitboxView::ProjectSphere(snapshot->camera, tip, 0);
        if (end)
          dl->AddLine(at, to_screen(*end), mark_colour, mark_thickness);
      };
      bool number_above = false;
      if (capsule.angle < SAKURAI_ANGLE)
      {
        line_to(static_cast<float>(capsule.angle));
        const int drawn =
            ((capsule.facing < 0 ? 180 - capsule.angle : capsule.angle) % 360 + 360) % 360;
        number_above = drawn >= 180;
      }
      else if (capsule.angle == SAKURAI_ANGLE)
      {
        line_to(0.0f);
        line_to(SAKURAI_HIGH);
      }
      else
      {
        const float link_w = std::max(radius * 0.7f, 1.2f * unit);
        const float link_h = link_w * 0.55f;
        const float step = link_w * 0.75f;
        const float left = at.x - (link_w + 2 * step) / 2;
        for (int link = 0; link < 3; ++link)
        {
          const float x = left + step * static_cast<float>(link);
          dl->AddRect(ImVec2(x, at.y - link_h / 2), ImVec2(x + link_w, at.y + link_h / 2),
                      mark_colour, link_h * 0.3f, 0, mark_thickness);
        }
      }
      const int group_angle = group_angles[capsule.group];
      if (group_angle != MIXED && !printed.insert(capsule.group).second)
        continue;
      const std::string number = fmt::format("{}", capsule.angle);
      const float number_h = Kit::Measure(mark_look, number).y;
      const float number_y =
          number_above ? at.y - radius - mark_gap - number_h : at.y + radius + mark_gap;
      Kit::Text(dl, ImVec2(at.x, number_y), mark_look, number, 1, Kit::Align::Centre);
    }
  }
  if (show_hits)
  {
    for (const ::Orca::Brawl::HitboxView::MoveFrame& move : snapshot->move_frames)
    {
      const auto anchor =
          ::Orca::Brawl::HitboxView::ProjectSphere(snapshot->camera, move.anchor, 0);
      if (!anchor)
        continue;
      const ImVec2 at = to_screen(*anchor);
      const std::string text = fmt::format("Frame: {}", move.frame);
      const float line_h = Kit::Measure(mark_look, text).y + 0.2f * unit;
      Kit::Text(dl, ImVec2(at.x, at.y + mark_gap + line_h * static_cast<float>(move.line)),
                mark_look, text, 1, Kit::Align::Centre);
    }
  }
  dl->PopClipRect();
}

void DrawTrainingHelp();

void DrawHitboxesOnly()
{
  DrawHitboxes();
  DrawTrainingHelp();
}

std::string ReplayTime(int frames)
{
  const int seconds = std::max(frames, 0) / 60;
  return fmt::format("{}:{:02}", seconds / 60, seconds % 60);
}

void DrawReplayControls()
{
  using ReplayPlayback::BarItem;
  const ReplayPlayback::BarView view = ReplayPlayback::Bar();
  if (!view.on)
    return;
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float unit = OverlayUnit(display.y);
  if (unit <= 0 || display.x < 1 || display.y < 1)
    return;
  const ReplayPlayback::BarLayout layout = ReplayPlayback::LayoutBar(display.x, display.y);
  const float k = layout.scale;
  const float alpha = view.alpha;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const auto white = [alpha](float strength) {
    return IM_COL32(255, 255, 255, static_cast<int>(255.0f * alpha * strength));
  };
  const auto rect_of = [&layout](BarItem item) {
    return layout.items[static_cast<std::size_t>(item)];
  };
  const auto label = [&](float x, float centre_y, std::string_view text, Kit::Align align,
                         ImU32 colour, float px) {
    const float size = px / unit;
    const ImVec2 measured = Kit::Measure(Kit::LabelLook(unit, size), text);
    Kit::Label(dl, ImVec2(x, centre_y - measured.y / 2), unit, text, size, align, colour, alpha);
  };
  dl->AddRectFilled(ImVec2(layout.panel.x0, layout.panel.y0),
                    ImVec2(layout.panel.x1, layout.panel.y1),
                    IM_COL32(0, 0, 0, static_cast<int>(150.0f * alpha)));

  const ReplayPlayback::BarRect& track = layout.track;
  const float track_y = (track.y0 + track.y1) / 2;
  const float played = view.dragging ? view.drag :
                       view.total > 0 ? std::clamp(static_cast<float>(view.position) /
                                                       static_cast<float>(view.total),
                                                   0.0f, 1.0f) :
                                        0.0f;
  const float knob_x = track.x0 + (track.x1 - track.x0) * played;
  dl->AddRectFilled(ImVec2(track.x0, track.y0), ImVec2(track.x1, track.y1), white(0.3f), 3 * k);
  dl->AddRectFilled(ImVec2(track.x0, track.y0), ImVec2(knob_x, track.y1), white(0.95f), 3 * k);
  const bool on_track = view.dragging || view.hover == BarItem::Scrubber;
  dl->AddCircleFilled(ImVec2(knob_x, track_y), (on_track ? 8.0f : 6.0f) * k, white(1.0f), 24);
  if (on_track && view.pointer_x >= 0)
  {
    const float pointer_x = std::clamp(view.pointer_x * display.x, track.x0, track.x1);
    const float at = (pointer_x - track.x0) / std::max(1.0f, track.x1 - track.x0);
    label(std::clamp(pointer_x, track.x0 + 24 * k, track.x1 - 24 * k), track_y - 26 * k,
          ReplayTime(static_cast<int>(at * static_cast<float>(view.total))), Kit::Align::Centre,
          IM_COL32_WHITE, 17 * k);
  }

  const std::string clip_saving = view.clip_render ? "Saving render..." : "Saving clip...";
  const std::string clip_making =
      fmt::format("{}... {}%", view.clip_render ? "Rendering" : "Clipping", view.clip_percent);
  const std::string clip_progress = view.clip_percent >= 100 ? clip_saving : clip_making;
  const std::string clip_text = view.clip_naming ? std::string("Choose a name...") : clip_progress;
  const std::string time =
      view.seeking ? fmt::format("Seeking... {}%", view.seek_percent) :
      view.clip_busy ?
                     clip_text :
                     fmt::format("{} / {}", ReplayTime(view.position), ReplayTime(view.total));
  const float row_y = (rect_of(BarItem::Play).y0 + rect_of(BarItem::Play).y1) / 2;
  label(track.x0, row_y, time, Kit::Align::Left, IM_COL32_WHITE, 17 * k);
  if (view.clip_shown)
  {
    const ReplayPlayback::BarRect r = rect_of(BarItem::Clip);
    const ImVec2 min(r.x0, r.y0), max(r.x1, r.y1);
    if (view.clip_menu || view.pressed == BarItem::Clip)
      dl->AddRectFilled(min, max, white(0.3f), 6 * k);
    else if (view.hover == BarItem::Clip)
      dl->AddRectFilled(min, max, white(0.16f), 6 * k);
    dl->AddRect(min, max, white(0.7f), 6 * k, 0, std::max(1.0f, 1.5f * k));
    const float cx = (r.x0 + r.x1) / 2, cy = (r.y0 + r.y1) / 2;
    if (view.clip_busy && !view.clip_render)
    {
      dl->AddRectFilled(ImVec2(cx - 6 * k, cy - 6 * k), ImVec2(cx + 6 * k, cy + 6 * k),
                        white(1.0f), 2 * k);
    }
    else
    {
      const float stroke = std::max(1.5f, 1.8f * k);
      const float ring = 3.6f * k;
      const ImVec2 upper(cx - 7 * k, cy - 5 * k), lower(cx - 7 * k, cy + 5 * k);
      dl->AddCircle(upper, ring, white(1.0f), 16, stroke);
      dl->AddCircle(lower, ring, white(1.0f), 16, stroke);
      dl->AddLine(ImVec2(upper.x + 2.8f * k, upper.y + 2.2f * k),
                  ImVec2(cx + 10 * k, cy + 5.5f * k), white(1.0f), stroke);
      dl->AddLine(ImVec2(lower.x + 2.8f * k, lower.y - 2.2f * k),
                  ImVec2(cx + 10 * k, cy - 5.5f * k), white(1.0f), stroke);
      dl->AddCircleFilled(ImVec2(cx + 1.4f * k, cy), 1.2f * k, white(1.0f), 8);
    }
  }

  const auto backing = [&](BarItem item) {
    const ReplayPlayback::BarRect r = rect_of(item);
    if (view.pressed == item)
      dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), white(0.3f), 6 * k);
    else if (view.hover == item)
      dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), white(0.16f), 6 * k);
    return ImVec2((r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2);
  };
  const auto triangle = [&](ImVec2 centre, float half, bool right) {
    const float tip = right ? half : -half;
    dl->AddTriangleFilled(ImVec2(centre.x - tip, centre.y - half),
                          ImVec2(centre.x - tip, centre.y + half),
                          ImVec2(centre.x + tip, centre.y), white(1.0f));
  };
  label(backing(BarItem::Back10).x, row_y, "-10s", Kit::Align::Centre, IM_COL32_WHITE, 16 * k);
  label(backing(BarItem::Ahead10).x, row_y, "+10s", Kit::Align::Centre, IM_COL32_WHITE, 16 * k);
  {
    const ImVec2 c = backing(BarItem::StepBack);
    triangle(ImVec2(c.x + 3 * k, c.y), 7 * k, false);
    dl->AddRectFilled(ImVec2(c.x - 8 * k, c.y - 7 * k), ImVec2(c.x - 5 * k, c.y + 7 * k),
                      white(1.0f));
  }
  {
    const ImVec2 c = backing(BarItem::StepForward);
    triangle(ImVec2(c.x - 3 * k, c.y), 7 * k, true);
    dl->AddRectFilled(ImVec2(c.x + 5 * k, c.y - 7 * k), ImVec2(c.x + 8 * k, c.y + 7 * k),
                      white(1.0f));
  }
  {
    const ImVec2 c = backing(BarItem::Play);
    if (view.ended)
    {
      const float pi = 3.14159265f;
      const float radius = 9 * k;
      const float from = -pi / 2 - 0.5f;
      dl->PathArcTo(c, radius, from, from + 2 * pi - 1.1f, 28);
      dl->PathStroke(white(1.0f), 0, std::max(1.5f, 2.6f * k));
      const ImVec2 out(std::cos(from), std::sin(from));
      const ImVec2 along(std::sin(from), -std::cos(from));
      const ImVec2 at(c.x + out.x * radius, c.y + out.y * radius);
      dl->AddTriangleFilled(ImVec2(at.x + along.x * 7 * k, at.y + along.y * 7 * k),
                            ImVec2(at.x + out.x * 5 * k, at.y + out.y * 5 * k),
                            ImVec2(at.x - out.x * 5 * k, at.y - out.y * 5 * k), white(1.0f));
    }
    else if (view.paused)
    {
      triangle(ImVec2(c.x + 1 * k, c.y), 9 * k, true);
    }
    else
    {
      dl->AddRectFilled(ImVec2(c.x - 8 * k, c.y - 9 * k), ImVec2(c.x - 3 * k, c.y + 9 * k),
                        white(1.0f));
      dl->AddRectFilled(ImVec2(c.x + 3 * k, c.y - 9 * k), ImVec2(c.x + 8 * k, c.y + 9 * k),
                        white(1.0f));
    }
  }

  const bool hitboxes = ::Orca::Online::ShowHitboxes();
  const bool hurtboxes = ::Orca::Online::ShowHurtboxes();
  const bool ecb = ::Orca::Online::ShowEcb();
  const bool names = ::Orca::Online::HudNames() != 4;
  const bool angles = ::Orca::Online::ShowHitboxAngles();
  const auto tick_at = [&](float box_left, float centre, bool on) {
    const ImVec2 box_min(box_left, centre - 8 * k);
    const ImVec2 box_max(box_left + 16 * k, centre + 8 * k);
    if (!on)
    {
      dl->AddRect(box_min, box_max, white(0.8f), 3 * k, 0, std::max(1.0f, 1.5f * k));
      return;
    }
    dl->AddRectFilled(box_min, box_max, white(0.95f), 3 * k);
    const ImU32 ink = IM_COL32(20, 22, 32, static_cast<int>(255.0f * alpha));
    const float thick = std::max(1.5f, 2.2f * k);
    dl->AddLine(ImVec2(box_min.x + 3 * k, centre), ImVec2(box_min.x + 7 * k, centre + 4 * k), ink,
                thick);
    dl->AddLine(ImVec2(box_min.x + 7 * k, centre + 4 * k),
                ImVec2(box_max.x - 3 * k, centre - 4 * k), ink, thick);
  };
  const auto tick_box = [&](const ReplayPlayback::BarRect& r, bool on) {
    tick_at(r.x1 - 30 * k, (r.y0 + r.y1) / 2, on);
  };
  {
    const ReplayPlayback::BarRect r = rect_of(BarItem::Overlays);
    const ImVec2 min(r.x0, r.y0), max(r.x1, r.y1);
    if (view.overlay_menu || view.pressed == BarItem::Overlays)
      dl->AddRectFilled(min, max, white(0.3f), 6 * k);
    else if (view.hover == BarItem::Overlays)
      dl->AddRectFilled(min, max, white(0.16f), 6 * k);
    dl->AddRect(min, max, white(0.7f), 6 * k, 0, std::max(1.0f, 1.5f * k));
    Kit::TextLook look = Kit::LabelLook(unit, std::max(11.0f, 17 * k) / unit);
    look.top = IM_COL32_WHITE;
    look.bottom = IM_COL32(224, 224, 224, 255);
    const std::string_view text = "Overlays";
    const ImVec2 measured = Kit::Measure(look, text);
    Kit::Text(dl,
              ImVec2(std::round((r.x0 + r.x1 - measured.x) / 2),
                     std::round((r.y0 + r.y1 - measured.y) / 2)),
              look, text, alpha);
  }
  if (view.clip_shown)
  {
    const ReplayPlayback::BarRect r = rect_of(BarItem::Render);
    const ImVec2 min(r.x0, r.y0), max(r.x1, r.y1);
    if (view.render_menu || view.pressed == BarItem::Render)
      dl->AddRectFilled(min, max, white(0.3f), 6 * k);
    else if (view.hover == BarItem::Render)
      dl->AddRectFilled(min, max, white(0.16f), 6 * k);
    dl->AddRect(min, max, white(0.7f), 6 * k, 0, std::max(1.0f, 1.5f * k));
    const float cx = (r.x0 + r.x1) / 2, cy = (r.y0 + r.y1) / 2;
    const float lit = view.render_locked ? 0.35f : 1.0f;
    if (view.clip_busy && view.clip_render)
    {
      dl->AddRectFilled(ImVec2(cx - 6 * k, cy - 6 * k), ImVec2(cx + 6 * k, cy + 6 * k),
                        white(1.0f), 2 * k);
    }
    else
    {
      const float stroke = std::max(1.5f, 1.8f * k);
      const ImVec2 body_min(cx - 10 * k, cy - 2 * k), body_max(cx + 10 * k, cy + 9 * k);
      dl->AddRect(body_min, body_max, white(lit), 1.5f * k, 0, stroke);
      const ImVec2 hinge(cx - 10 * k, cy - 3.5f * k);
      const ImVec2 arm(20 * k, -5.5f * k);
      const ImVec2 thick(0.9f * k, 3.4f * k);
      const auto along = [&](float t) { return ImVec2(hinge.x + arm.x * t, hinge.y + arm.y * t); };
      const auto lifted = [&](float t) {
        const ImVec2 at = along(t);
        return ImVec2(at.x - thick.x, at.y - thick.y);
      };
      dl->AddQuad(along(0), along(1), lifted(1), lifted(0), white(lit), stroke);
      for (const float t : {0.2f, 0.5f, 0.8f})
        dl->AddLine(along(t - 0.08f), lifted(t + 0.08f), white(lit), stroke);
    }
  }
  if (view.overlay_menu)
  {
    const ReplayPlayback::BarRect& m = layout.overlay_menu;
    dl->AddRectFilled(ImVec2(m.x0, m.y0), ImVec2(m.x1, m.y1),
                      IM_COL32(20, 22, 32, static_cast<int>(240.0f * alpha)), 8 * k);
    dl->AddRect(ImVec2(m.x0, m.y0), ImVec2(m.x1, m.y1), white(0.3f), 8 * k);
    const std::array<std::tuple<BarItem, std::string_view, bool>, 5> overlay_rows{
        {{BarItem::Hitboxes, "Hitboxes", hitboxes},
         {BarItem::Angles, "Hitbox Angles", angles},
         {BarItem::Hurtboxes, "Hurtboxes", hurtboxes},
         {BarItem::Ecb, "ECB", ecb},
         {BarItem::Names, "Display Names", names}}};
    for (const auto& [row_item, row_text, row_on] : overlay_rows)
    {
      const ReplayPlayback::BarRect r = rect_of(row_item);
      if (view.hover == row_item)
      {
        dl->AddRectFilled(ImVec2(r.x0 + 4 * k, r.y0), ImVec2(r.x1 - 4 * k, r.y1), white(0.16f),
                          5 * k);
      }
      label(r.x0 + 14 * k, (r.y0 + r.y1) / 2, row_text, Kit::Align::Left, IM_COL32_WHITE,
            16 * k);
      tick_box(r, row_on);
    }
  }

  if (view.clip_shown && view.clip_menu)
  {
    const ReplayPlayback::BarRect& m = layout.menu;
    dl->AddRectFilled(ImVec2(m.x0, m.y0), ImVec2(m.x1, m.y1),
                      IM_COL32(20, 22, 32, static_cast<int>(240.0f * alpha)), 8 * k);
    dl->AddRect(ImVec2(m.x0, m.y0), ImVec2(m.x1, m.y1), white(0.3f), 8 * k);
    const ImU32 dim_text = IM_COL32(190, 194, 208, 255);
    const auto row_centre = [&](BarItem item) {
      const ReplayPlayback::BarRect r = rect_of(item);
      return (r.y0 + r.y1) / 2;
    };
    const auto hover_fill = [&](const ReplayPlayback::BarRect& r) {
      dl->AddRectFilled(ImVec2(r.x0 + 2 * k, r.y0 + 2 * k), ImVec2(r.x1 - 2 * k, r.y1 - 2 * k),
                        white(0.16f), 5 * k);
    };
    label(m.x0 + 14 * k, row_centre(BarItem::Clip10), "Length", Kit::Align::Left, dim_text,
          15 * k);
    label(m.x0 + 14 * k, row_centre(BarItem::ClipQ360), "Resolution", Kit::Align::Left,
          dim_text, 15 * k);
    const std::array<std::tuple<BarItem, std::string_view, bool>, 7> cells{
        {{BarItem::Clip10, "10 s", view.clip_length == 10},
         {BarItem::Clip20, "20 s", view.clip_length == 20},
         {BarItem::Clip30, "30 s", view.clip_length == 30},
         {BarItem::ClipQ360, "360p", view.clip_resolution == 360},
         {BarItem::ClipQ480, "480p", view.clip_resolution == 480},
         {BarItem::ClipQ720, "720p", view.clip_resolution == 720},
         {BarItem::ClipQ1080, "1080p", view.clip_resolution == 1080}}};
    for (const auto& [cell_item, cell_text, cell_on] : cells)
    {
      const ReplayPlayback::BarRect r = rect_of(cell_item);
      if (view.hover == cell_item)
        hover_fill(r);
      const float centre = (r.y0 + r.y1) / 2;
      tick_at(r.x0 + 4 * k, centre, cell_on);
      label(r.x0 + 24 * k, centre, cell_text, Kit::Align::Left, IM_COL32_WHITE, 14 * k);
    }
    {
      const ReplayPlayback::BarRect r = rect_of(BarItem::ClipSmall);
      if (view.hover == BarItem::ClipSmall)
        hover_fill(r);
      label(r.x0 + 14 * k, (r.y0 + r.y1) / 2, "Keep Under 10mb", Kit::Align::Left,
            IM_COL32_WHITE, 16 * k);
      tick_box(r, view.clip_small);
    }
    {
      const ReplayPlayback::BarRect r = rect_of(BarItem::ClipRenderAs);
      const ImVec2 button_min(r.x0, r.y0), button_max(r.x1, r.y1);
      if (view.pressed == BarItem::ClipRenderAs)
        dl->AddRectFilled(button_min, button_max, white(0.3f), 6 * k);
      else if (view.hover == BarItem::ClipRenderAs)
        dl->AddRectFilled(button_min, button_max, white(0.16f), 6 * k);
      dl->AddRect(button_min, button_max, white(0.7f), 6 * k, 0, std::max(1.0f, 1.5f * k));
      label((r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2, "Render As...", Kit::Align::Centre,
            IM_COL32_WHITE, 16 * k);
    }
  }
  else if (view.clip_shown && view.render_menu)
  {
    const ReplayPlayback::BarRect& m = layout.render_menu;
    dl->AddRectFilled(ImVec2(m.x0, m.y0), ImVec2(m.x1, m.y1),
                      IM_COL32(20, 22, 32, static_cast<int>(240.0f * alpha)), 8 * k);
    dl->AddRect(ImVec2(m.x0, m.y0), ImVec2(m.x1, m.y1), white(0.3f), 8 * k);
    const ReplayPlayback::BarRect first = rect_of(BarItem::RenderQ360);
    label(m.x0 + 14 * k, (first.y0 + first.y1) / 2, "Resolution", Kit::Align::Left,
          IM_COL32(190, 194, 208, 255), 15 * k);
    const std::array<std::tuple<BarItem, std::string_view, int>, 4> cells{
        {{BarItem::RenderQ360, "360p", 360},
         {BarItem::RenderQ480, "480p", 480},
         {BarItem::RenderQ720, "720p", 720},
         {BarItem::RenderQ1080, "1080p", 1080}}};
    for (const auto& [cell_item, cell_text, cell_height] : cells)
    {
      const ReplayPlayback::BarRect r = rect_of(cell_item);
      if (view.hover == cell_item)
      {
        dl->AddRectFilled(ImVec2(r.x0 + 2 * k, r.y0 + 2 * k), ImVec2(r.x1 - 2 * k, r.y1 - 2 * k),
                          white(0.16f), 5 * k);
      }
      const float centre = (r.y0 + r.y1) / 2;
      tick_at(r.x0 + 4 * k, centre, view.render_resolution == cell_height);
      label(r.x0 + 24 * k, centre, cell_text, Kit::Align::Left, IM_COL32_WHITE, 14 * k);
    }
    const ReplayPlayback::BarRect r = rect_of(BarItem::RenderAs);
    const ImVec2 button_min(r.x0, r.y0), button_max(r.x1, r.y1);
    if (view.pressed == BarItem::RenderAs)
      dl->AddRectFilled(button_min, button_max, white(0.3f), 6 * k);
    else if (view.hover == BarItem::RenderAs)
      dl->AddRectFilled(button_min, button_max, white(0.16f), 6 * k);
    dl->AddRect(button_min, button_max, white(0.7f), 6 * k, 0, std::max(1.0f, 1.5f * k));
    label((r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2, "Render As...", Kit::Align::Centre,
          IM_COL32_WHITE, 16 * k);
  }
  else if (!view.clip_note.empty())
  {
    const float note_px = std::max(12.0f, 15 * k);
    const ImVec2 note_size = Kit::Measure(Kit::LabelLook(unit, note_px / unit), view.clip_note);
    const float note_pad_x = 10 * k, note_pad_y = 6 * k;
    const float note_w = note_size.x + 2 * note_pad_x, note_h = note_size.y + 2 * note_pad_y;
    const float note_room = std::max(8 * k, display.x - 8 * k - note_w);
    const float note_x = std::round(std::min(track.x0, note_room));
    const float note_y = std::round(layout.panel.y0 - 6 * k - note_h);
    dl->AddRectFilled(ImVec2(note_x, note_y), ImVec2(note_x + note_w, note_y + note_h),
                      IM_COL32(20, 22, 32, static_cast<int>(235.0f * alpha)), 5 * k);
    dl->AddRect(ImVec2(note_x, note_y), ImVec2(note_x + note_w, note_y + note_h), white(0.25f),
                5 * k);
    label(note_x + note_pad_x, note_y + note_h / 2, view.clip_note, Kit::Align::Left,
          IM_COL32_WHITE, note_px);
  }

  constexpr double HELP_AFTER_MS = 500;
  constexpr double HELP_FOR_MS = 2000;
  constexpr double LONG_HELP_FOR_MS = 5000;
  std::string_view help;
  switch (view.hover)
  {
  case BarItem::Clip:
    help = !view.clip_busy ? "Create a clip" : view.clip_render ? "" : "Stop making the clip";
    break;
  case BarItem::Render:
    help = view.clip_busy ? (view.clip_render ? "Stop rendering" : "") :
           view.render_locked ? "Render the whole replay (after the game has finished)" :
                                "Render the whole replay";
    break;
  case BarItem::RenderAs:
    help = "Choose a name, then render the whole replay";
    break;
  case BarItem::ClipRenderAs:
    help = "Choose a name, then make the clip";
    break;
  case BarItem::ClipSmall:
    help = "Attempts to limit file sizes so clips can be uploaded to Discord without Nitro.\n"
           "Quality is sacrificed first, then resolution is reduced if needed.\n"
           "Reduction(s) only apply if clip would have been over 10mb.";
    break;
  case BarItem::Back10:
    help = "Back 10 seconds (J)";
    break;
  case BarItem::StepBack:
    help = "Back 1 frame (Left arrow)";
    break;
  case BarItem::Play:
    help = view.ended ? "Restart (Space)" : view.paused ? "Play (Space)" : "Pause (Space)";
    break;
  case BarItem::StepForward:
    help = "Forward 1 frame (Right arrow)";
    break;
  case BarItem::Ahead10:
    help = "Forward 10 seconds (L)";
    break;
  case BarItem::Hitboxes:
    help = hitboxes ? "Hide hitboxes (Ctrl+H)" : "Show hitboxes (Ctrl+H)";
    break;
  case BarItem::Hurtboxes:
    help = hurtboxes ? "Hide hurtboxes (Ctrl+J)" : "Show hurtboxes (Ctrl+J)";
    break;
  case BarItem::Ecb:
    help = ecb ? "Hide ECB (Ctrl+K)" : "Show ECB (Ctrl+K)";
    break;
  case BarItem::Names:
    help = names ? "Hide display names" : "Show display names";
    break;
  case BarItem::Angles:
    help = angles ? "Hide hitbox angles (Ctrl+Shift+H)" : "Show hitbox angles (Ctrl+Shift+H)";
    break;
  case BarItem::Overlays:
    help = "Choose what is drawn over the game";
    break;
  default:
    break;
  }
  const double help_for_ms = view.hover == BarItem::ClipSmall ? LONG_HELP_FOR_MS : HELP_FOR_MS;
  if (help.empty() || view.hover_ms < HELP_AFTER_MS ||
      view.hover_ms >= HELP_AFTER_MS + help_for_ms || view.pressed != BarItem::None ||
      view.dragging)
  {
    return;
  }
  const float help_px = std::max(12.0f, 15 * k);
  const Kit::TextLook help_look = Kit::LabelLook(unit, help_px / unit);
  const float line_gap = 4 * k;
  std::vector<std::string_view> help_lines;
  float lines_w = 0, lines_h = 0;
  for (std::string_view rest = help; !rest.empty();)
  {
    const std::size_t split = rest.find('\n');
    const std::string_view line = rest.substr(0, split);
    rest = split == std::string_view::npos ? std::string_view{} : rest.substr(split + 1);
    const ImVec2 line_size = Kit::Measure(help_look, line);
    lines_w = std::max(lines_w, line_size.x);
    lines_h += line_size.y + (help_lines.empty() ? 0.0f : line_gap);
    help_lines.push_back(line);
  }
  const ReplayPlayback::BarRect over = rect_of(view.hover);
  const float pad_x = 10 * k, pad_y = 6 * k, edge = 8 * k;
  const float plate_w = lines_w + 2 * pad_x, plate_h = lines_h + 2 * pad_y;
  const float plate_x = std::round(std::clamp((over.x0 + over.x1 - plate_w) / 2, edge,
                                              std::max(edge, display.x - edge - plate_w)));
  const float plate_top = view.clip_menu      ? layout.menu.y0 :
                          view.render_menu  ? layout.render_menu.y0 :
                          view.overlay_menu ? layout.overlay_menu.y0 :
                                              layout.panel.y0;
  const float plate_y = std::round(plate_top - 6 * k - plate_h);
  dl->AddRectFilled(ImVec2(plate_x, plate_y), ImVec2(plate_x + plate_w, plate_y + plate_h),
                    IM_COL32(20, 22, 32, static_cast<int>(235.0f * alpha)), 5 * k);
  dl->AddRect(ImVec2(plate_x, plate_y), ImVec2(plate_x + plate_w, plate_y + plate_h),
              white(0.25f), 5 * k);
  float line_y = plate_y + pad_y;
  for (const std::string_view line : help_lines)
  {
    const float line_h = Kit::Measure(help_look, line).y;
    label(plate_x + pad_x, line_y + line_h / 2, line, Kit::Align::Left, IM_COL32_WHITE, help_px);
    line_y += line_h + line_gap;
  }
}

void DrawTrainingHelp()
{
  const ::Orca::Brawl::HitboxView::TrainingHelp help = ::Orca::Brawl::HitboxView::TrainingHelpNow();
  if (!help.shown)
    return;
  ImVec2 pic, pic_size;
  PictureRect(&pic, &pic_size);
  const float unit = OverlayUnit(ImGui::GetIO().DisplaySize.y);
  if (unit <= 0 || pic_size.x < 1 || pic_size.y < 1)
    return;
  constexpr float HALF_HEIGHT = 24.069f;
  constexpr float WIDE_ASPECT = 1.7323f, NARROW_ASPECT = 1.2689f;
  constexpr float PANEL_RIGHT = 34.5f, RIGHT_MARGIN = 7.2f;
  constexpr float ROW_TOP = 16.4f, ROW_PITCH = 5.7f;
  const bool wide = pic_size.x > pic_size.y * 1.5f;
  const float half_width = HALF_HEIGHT * (wide ? WIDE_ASPECT : NARROW_ASPECT);
  const float shift = wide ? 0.0f : half_width - RIGHT_MARGIN - PANEL_RIGHT;
  const float game_unit = pic_size.y / (2 * HALF_HEIGHT);
  const auto at = [&](float x, float y) {
    return ImVec2(pic.x + pic_size.x / 2 * (1 + (x + shift) / half_width),
                  pic.y + pic_size.y / 2 * (1 - y / HALF_HEIGHT));
  };
  struct Row
  {
    std::string_view label;
    std::string_view value;
  };
  constexpr std::array<std::string_view, 4> buttons{"L", "R", "X", "Y"};
  const std::string_view button = buttons[static_cast<std::size_t>(help.button) & 3];
  const std::array<Row, 5> rows{{{"Frame Advance", button},
                                 {"Show Hitboxes/Angles", "Dpad Up"},
                                 {"Show Hurtboxes", "Dpad Down"},
                                 {"Show ECB", "Dpad Left"},
                                 {"Change Frame Adv. Button", "Dpad Right"}}};
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const auto plate = [&](float x0, float x1, float y0, float y1, ImU32 colour) {
    constexpr float LEAN = 0.7f;
    dl->AddQuadFilled(at(x0 + LEAN, y1), at(x1 + LEAN, y1), at(x1, y0), at(x0, y0), colour);
  };
  const auto fitted = [&](std::string_view text, float units, float room_units) {
    Kit::TextLook look = Kit::LabelLook(unit, units * game_unit / unit);
    const float width = Kit::Measure(look, text).x;
    const float room = room_units * game_unit * (pic_size.x / pic_size.y) /
                       (wide ? WIDE_ASPECT : NARROW_ASPECT);
    if (width > room && width > 0)
      look = Kit::LabelLook(unit, units * game_unit * room / width / unit);
    return look;
  };
  for (std::size_t i = 0; i < rows.size(); ++i)
  {
    const float y = ROW_TOP - ROW_PITCH * static_cast<float>(i);
    plate(16.0f, 34.3f, y + 1.25f, y + 4.0f, IM_COL32(18, 20, 30, 205));
    Kit::TextLook label = fitted(rows[i].label, 1.9f, 16.2f);
    label.top = IM_COL32(255, 222, 60, 255);
    label.bottom = IM_COL32(246, 190, 24, 255);
    const ImVec2 label_size = Kit::Measure(label, rows[i].label);
    const ImVec2 label_at = at(17.4f, y + 2.6f);
    Kit::Text(dl, ImVec2(std::round(label_at.x), std::round(label_at.y - label_size.y / 2)), label,
              rows[i].label);
    plate(20.4f, 33.6f, y - 1.15f, y + 1.2f, IM_COL32(206, 208, 214, 240));
    Kit::TextLook value = fitted(rows[i].value, 1.35f, 11.5f);
    value.top = IM_COL32(0, 0, 0, 255);
    value.bottom = IM_COL32(0, 0, 0, 255);
    value.outline = 0;
    value.shadow = ImVec2(0, 0);
    const ImVec2 value_size = Kit::Measure(value, rows[i].value);
    const ImVec2 value_at = at(27.35f, y + 0.05f);
    Kit::Text(dl,
              ImVec2(std::round(value_at.x - value_size.x / 2),
                     std::round(value_at.y - value_size.y / 2)),
              value, rows[i].value);
  }
}

void Draw()
{
  DrawScene();
  DrawHitboxes();
  DrawTrainingHelp();
  DrawReplayControls();
  DrawDim();
}
}

OverlayModel& Overlay()
{
  return s_overlay;
}

PortColour PortColourOf(int port)
{
  switch (port)
  {
  case 0:
    return {224, 44, 44};
  case 1:
    return {40, 104, 236};
  case 2:
    return {232, 180, 24};
  default:
    return {44, 168, 64};
  }
}

PictureArea VisiblePicture(const PictureArea& picture, float display_w, float display_h)
{
  const float x0 = std::max(picture.x, 0.0f), y0 = std::max(picture.y, 0.0f);
  const float x1 = std::min(picture.x + picture.w, display_w);
  const float y1 = std::min(picture.y + picture.h, display_h);
  if (!(x1 > x0 && y1 > y0))
    return picture;
  return {x0, y0, x1 - x0, y1 - y0};
}

void SetPictureForTests(std::optional<PictureArea> picture)
{
  s_test_picture = picture;
}

void SetDim(int percent)
{
  s_dim.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
}

int Dim()
{
  return s_dim.load(std::memory_order_relaxed);
}

float OverlayUnit(float display_height)
{
  if (!(display_height >= OVERLAY_MIN_HEIGHT))
    return 0;
  return display_height / 100;
}

void SetRulesLines(std::string line, std::string note)
{
  std::lock_guard lk(s_rules_lock);
  s_rules_line = std::move(line);
  s_rules_note = std::move(note);
}

void SetStats(Stats stats)
{
  s_stats = stats;
}

void SetPerf(Perf perf)
{
  s_perf = perf;
}

void FrameBoundary(bool shown, double game_held_ms, int game_held_frames)
{
  s_overlay.OnFrame(NowMs(), shown, game_held_ms, game_held_frames);
}

void ShowToast(std::string text)
{
  s_overlay.AddToast(std::move(text), NowMs());
}

void ShowRestartForMatch()
{
  ShowToast("Restarting the game for this match");
}

void ShowRestartForJoin(std::string_view name)
{
  ShowToast(fmt::format("Restarting the game in 3 seconds so {} can join. "
                       "Unsaved progress will be lost.", name.empty() ? "your friend" : name));
}

void SetQueueLines(std::string line, std::string note, std::array<std::string, 4> labels,
                   std::array<bool, 4> locked)
{
  std::lock_guard lk(s_queue_lock);
  s_queue_line = std::move(line);
  s_queue_note = std::move(note);
  s_queue_labels = std::move(labels);
  s_queue_locked = locked;
}

void ShowChat(std::string name, std::string text)
{
  s_overlay.AddChat(std::move(name), std::move(text), NowMs());
}

void SetRuleLine(std::string text)
{
  std::lock_guard lk(s_rule_line_lock);
  s_rule_line = std::move(text);
}

void ShutdownOverlay()
{
  OSD::SetHostOverlay({});
  Kit::Shutdown();
  s_state_hook.reset();
  s_test_picture.reset();
}

void SetHostVisible(bool visible)
{
  s_visible = visible;
}

bool HostVisible()
{
  return s_visible;
}

void RepresentDuringStall(int stalled_ms)
{
  static double s_last = 0;
  static double s_every = 66;
  static int s_stall_ms = 0;
  static bool s_off_this_stall = false;
  if (stalled_ms < s_stall_ms)
    s_off_this_stall = false;
  s_stall_ms = stalled_ms;
  if (s_off_this_stall || !s_visible.load(std::memory_order_relaxed) ||
      !VideoCommon::Presenter::IsSurfaceVisible() ||
      stalled_ms < OverlayModel::WAITING_AFTER_MS - 50)
  {
    return;
  }
  const double now = NowMs();
  if (now - s_last < s_every)
    return;
  AsyncRequests::GetInstance()->PushEvent([] {
    if (g_presenter)
      g_presenter->RepresentLast();
  });
  const double took = NowMs() - now;
  s_every = took > 12 ? 250 : 66;
  if (took > 50)
    s_off_this_stall = true;
  s_last = NowMs();
}

void SetJoinCard(std::string title, std::string note, bool cover)
{
  std::lock_guard lk(s_join_lock);
  s_join_title = std::move(title);
  s_join_note = std::move(note);
  s_join_cover = cover;
}

void ClearJoinCard()
{
  std::lock_guard lk(s_join_lock);
  s_join_title.clear();
  s_join_note.clear();
  s_join_cover = false;
}

void RepresentForJoin()
{
  static double s_last = 0;
  if (!s_visible.load(std::memory_order_relaxed) || !VideoCommon::Presenter::IsSurfaceVisible())
    return;
  const double now = NowMs();
  if (now - s_last < 100)
    return;
  s_last = now;
  AsyncRequests::GetInstance()->PushEvent([] {
    if (g_presenter)
      g_presenter->RepresentAny();
  });
}

void RepresentForReplay()
{
  static double s_last = 0;
  if (!s_visible.load(std::memory_order_relaxed) || !VideoCommon::Presenter::IsSurfaceVisible())
    return;
  const double now = NowMs();
  if (now - s_last < 33)
    return;
  s_last = now;
  AsyncRequests::GetInstance()->PushEvent([] {
    if (g_presenter)
      g_presenter->RepresentLast();
  });
}

void InitHitboxOverlay()
{
  OSD::SetHostOverlay(&DrawHitboxesOnly, &Kit::ReleaseGpu);
}

void InitOverlay()
{
  s_dim = 0;
  s_dim_shown = 0;
  s_dim_at = -1;
  if (const char* v = std::getenv("ORCA_UX_STATS"); v && (v[0] == '1' || v[0] == '2'))
    s_stats = v[0] == '2' ? Stats::Full : Stats::Ping;
  if (const char* v = std::getenv("ORCA_UX_OVERLAY_DEMO"); v && v[0] == '1')
    s_demo = true;
  s_state_hook = Core::AddOnStateChangedCallback([](Core::State state) {
    if (state == Core::State::Paused)
      s_overlay.Pause(NowMs());
    else if (state == Core::State::Running)
      s_overlay.Resume(NowMs());
    if (state == Core::State::Paused || state == Core::State::Stopping)
      LocalPadStopped();
  });
  OSD::SetHostOverlay(&Draw, &Kit::ReleaseGpu);
}
}
