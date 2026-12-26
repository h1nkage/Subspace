// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/SessionPort.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <thread>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Session/Replay.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/InputAge.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Rollback
{
namespace
{
RingPort* s_active = nullptr;

constexpr std::chrono::microseconds FRAME_PERIOD{16'667};
}

RingPort::RingPort(Core::System& system, int max_rollback, bool unthrottled)
    : m_system(system), m_ring(static_cast<std::size_t>(max_rollback) + 2),
      m_unthrottled(unthrottled)
{
  m_pads.fill(Orca::Net::DecodePad(Orca::Net::Pad{}));
  s_active = this;
  m_system.GetCoreTiming().SetTimesyncScale(1.0f);
  if (m_unthrottled)
    Core::SetIsThrottlerTempDisabled(true);
}

RingPort::~RingPort()
{
  if (s_active == this)
    s_active = nullptr;
  m_ring.Reset(m_system);
  m_system.GetCoreTiming().SetTimesyncScale(1.0f);
  Rollback::SetResimulating(false);
  if (m_unthrottled)
    Core::SetIsThrottlerTempDisabled(false);
}

RingPort* RingPort::Active()
{
  return s_active;
}

bool RingPort::Save(int frame)
{
  if (m_saved_since_run == frame)
    return true;
  const auto start = std::chrono::steady_clock::now();
  const bool allocated = m_ring.Save(m_system, frame);
  double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  Rollback::GapAddMs(Rollback::GapCause::SnapshotSave, ms);
  if (Diag::SnapTime())
    Diag::AddPortSave(ms);
  if (!allocated)
  {
    if (m_save_ms > 0)
      ms = std::min(ms, 4 * m_save_ms);
    m_save_ms = m_save_ms == 0 ? ms : m_save_ms + (ms - m_save_ms) / 8;
  }
  m_saved_since_run = frame;
  return true;
}

bool RingPort::Load(int frame)
{
  if (!m_resimulating && !m_reference_before_load)
  {
    m_reference_before_load = m_system.GetCoreTiming().GetThrottleReference();
    m_ticks_before_load = static_cast<s64>(m_system.GetCoreTiming().GetTicks());
    m_region_load = false;
  }
  m_saved_since_run = -1;
  ++m_loads;
  const auto start = std::chrono::steady_clock::now();
  const bool loaded = m_ring.Load(m_system, frame);
  m_region_load = m_region_load || m_ring.LastLoadWasRegion();
  if (Diag::SnapTime() || Rollback::GapTimeOn())
  {
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    Rollback::GapAddMs(Rollback::GapCause::RollbackLoad, ms);
    if (Diag::SnapTime())
      Diag::AddPortLoad(ms);
  }
  return loaded;
}

void RingPort::SetPads(int frame, const Orca::Net::Pads& pads)
{
  Orca::Net::ReplayRecordingScope::RecordPads(frame, pads);
  for (std::size_t seat = 0; seat < pads.size(); ++seat)
    m_pads[Orca::Online::SeatPort(static_cast<int>(seat))] = Orca::Net::DecodePad(pads[seat]);
  m_saved_since_run = -1;
  m_pads_frame = frame;
}

void RingPort::SetCatchingUp(bool catching_up)
{
  if (catching_up == m_catching_up)
    return;
  m_catching_up = catching_up;
  Rollback::SetResimulating(m_catching_up || m_resimulating);
  if (!catching_up)
  {
    m_reference_before_load.reset();
    ResetPacing();
  }
}

bool RingPort::LoadImage(MachineImage image, int frame)
{
  m_saved_since_run = -1;
  return m_ring.LoadMachineImage(m_system, std::move(image), frame);
}

void RingPort::SetFinalResimFrame(bool final_frame)
{
  Rollback::SetFinalResimFrame(final_frame && !m_catching_up);
}

void RingPort::SetResimulating(bool resimulating)
{
  m_resimulating = resimulating;
  Rollback::SetResimulating(resimulating || m_catching_up);
  if (!resimulating && m_reference_before_load)
  {
    // A region load leaves emulated time running: the re-run's cycles are extra, so the old
    // reference moves on by them (else the throttler would sleep them off on the next frames).
    if (m_region_load)
    {
      m_reference_before_load->first +=
          static_cast<s64>(m_system.GetCoreTiming().GetTicks()) - m_ticks_before_load;
    }
    m_system.GetCoreTiming().SetThrottleReference(*m_reference_before_load);
    m_reference_before_load.reset();
    m_region_load = false;
  }
}

std::optional<u64> RingPort::SnapshotChecksum(int frame)
{
  return m_ring.RamChecksum(frame);
}

void RingPort::ResetPacing()
{
  m_reference_before_load.reset();
  m_system.GetCoreTiming().ResetThrottleToNow();
}

void RingPort::SetSpeedScale(double scale)
{
  if (m_unthrottled || m_catching_up || m_resimulating)
    scale = 1.0;
  m_system.GetCoreTiming().SetTimesyncScale(static_cast<float>(scale));
}

Orca::Net::Step StepSession(Orca::Net::Session& session, Orca::Net::Game& game, int completed_frame,
                            const std::function<Orca::Net::Pad()>& sample_local,
                            const std::function<bool()>& stopping,
                            std::chrono::microseconds stall_wait,
                            std::chrono::milliseconds give_up_after, bool* gave_up,
                            std::chrono::nanoseconds* waited_time,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                hold_silence,
                            OnlineMatch::StallBudget* stall_budget,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                room_recovering)
{
  return StepSession(session, game, completed_frame,
      std::function<Orca::Net::Pad(int)>([&](int seat) {
        return seat == session.LocalSeat() ? sample_local() : Orca::Net::Pad{};
      }), stopping, stall_wait, give_up_after, gave_up, waited_time, hold_silence,
      stall_budget, room_recovering);
}

Orca::Net::Step StepSession(Orca::Net::Session& session, Orca::Net::Game& game, int completed_frame,
                            const std::function<Orca::Net::Pad(int)>& sample_local,
                            const std::function<bool()>& stopping,
                            std::chrono::microseconds stall_wait,
                            std::chrono::milliseconds give_up_after, bool* gave_up,
                            std::chrono::nanoseconds* waited_time,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                hold_silence,
                            OnlineMatch::StallBudget* stall_budget,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                room_recovering)
{
  const auto step_start = std::chrono::steady_clock::now();
  Orca::Net::Pads local_pads{};
  const auto sample = [&] {
    const int lead = session.LocalSeat();
    local_pads[lead] = sample_local(lead);
    for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
      if (seat != lead && session.IsLocal(seat))
        local_pads[seat] = sample_local(seat);
  };
  if (session.NeedsBoundarySample())
    sample();
  bool waited = false;
  std::optional<std::chrono::steady_clock::time_point> wait_from;
  const auto end_wait = [&](std::chrono::steady_clock::time_point until) {
    if (waited_time && wait_from && until > *wait_from)
      *waited_time += until - *wait_from;
  };
  std::optional<std::chrono::steady_clock::time_point> held_since;
  std::optional<std::chrono::steady_clock::time_point> stall_start;
  const auto finish = [&](Orca::Net::Step result) {
    if (stall_budget)
      stall_budget->FinishStep(stall_start, std::chrono::steady_clock::now(), session.InputStalled(),
                               result.kind != Orca::Net::StepKind::Ended);
    return result;
  };
  // Read gaps (log only, Rollback.h GapCause): the time held in the stall below, from clock
  // reads this loop takes anyway. Handed over before anything that reads the controller.
  std::optional<std::chrono::steady_clock::time_point> gap_stall_from;
  const auto gap_stall_until = [&](std::chrono::steady_clock::time_point until) {
    if (gap_stall_from && until > *gap_stall_from)
      Rollback::GapAdd(Rollback::GapCause::PeerInput, until - *gap_stall_from);
    gap_stall_from.reset();
  };
  std::chrono::steady_clock::time_point last_poll;
  const auto held_too_long = [&] {
    const auto now = std::chrono::steady_clock::now();
    if (!held_since || now - last_poll > std::chrono::seconds(1))
      held_since = now;
    last_poll = now;
    if (give_up_after.count() <= 0 || now - *held_since <= give_up_after)
      return false;
    if (hold_silence && hold_silence(now))
    {
      if (stall_budget)
        stall_budget->ObserveRecovery(true);
      return false;
    }
    if (gave_up)
      *gave_up = true;
    return true;
  };
  const auto budget_too_long = [&](std::chrono::steady_clock::time_point now,
                                   std::chrono::steady_clock::time_point since) {
    if (!stall_budget || !stall_budget->Poll(now, since, room_recovering && room_recovering(now)))
      return false;
    NOTICE_LOG_FMT(ROLLBACK,
                 "Online: held on the other players for {} s of the last {} s: they count "
                 "as silent",
                 OnlineMatch::StallBudget::STALL_BUDGET.count(),
                 OnlineMatch::StallBudget::STALL_WINDOW.count());
    if (gave_up)
      *gave_up = true;
    return true;
  };
  while (true)
  {
    const auto call_start = std::chrono::steady_clock::now();
    const Orca::Net::Step step = session.OnBoundary(completed_frame, local_pads[session.LocalSeat()], &local_pads);
    if (step.kind != Orca::Net::StepKind::Stall)
      gap_stall_until(call_start);
    if (step.kind == Orca::Net::StepKind::IdleDone)
    {
      Rollback::FinishIdleWait();
      if (session.NeedsBoundarySample())
        sample();
      continue;
    }
    if (step.kind == Orca::Net::StepKind::Wait || step.kind == Orca::Net::StepKind::Stall)
    {
      if (!wait_from)
        wait_from = std::chrono::steady_clock::now();
    }
    if (step.kind == Orca::Net::StepKind::Wait)
    {
      if (stopping() || budget_too_long(std::chrono::steady_clock::now(), step_start) ||
          held_too_long())
      {
        end_wait(std::chrono::steady_clock::now());
        return finish({Orca::Net::StepKind::Ended, step.frame});
      }
      {
        const Rollback::GapTime gap_time(Rollback::GapCause::TimeSync);
        std::this_thread::sleep_for(FRAME_PERIOD);
      }
      waited = true;
      sample();
      continue;
    }
    if (step.kind != Orca::Net::StepKind::Stall)
    {
      end_wait(call_start);
      if (waited)
        game.ResetPacing();
      if (step.kind == Orca::Net::StepKind::Run && !session.Resimulating())
      {
        game.SetSpeedScale(session.SpeedScale());
        if (const auto sampled = session.TakeAppliedSample())
          Rollback::InputAge::Applied(*sampled);
      }
      return finish(step);
    }
    const auto poll_time = std::chrono::steady_clock::now();
    if (!stall_start)
      stall_start = step_start;
    // From after the first stalling call: that call did the step's own work (the frame's save,
    // counted on its own; packets, checksums) before it found it had to wait.
    if (!gap_stall_from && Rollback::GapTimeOn())
      gap_stall_from = poll_time;
    if (stopping() || budget_too_long(poll_time, *stall_start) || held_too_long())
    {
      gap_stall_until(poll_time);
      end_wait(std::chrono::steady_clock::now());
      return finish({Orca::Net::StepKind::Ended, step.frame});
    }
    if (stall_wait.count() > 0)
      std::this_thread::sleep_for(stall_wait);
  }
}
}
