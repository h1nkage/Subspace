// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/Rumble.h"

#include <array>
#include <mutex>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/SI/SI.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/GCAdapter.h"

namespace Orca::UX::Rumble
{
namespace
{
std::mutex s_mutex;
Tracker s_tracker;
std::array<Tracker, SerialInterface::MAX_SI_CHANNELS> s_port_trackers;

constexpr u8 ADAPTER_MOTOR_ON = 1;
constexpr u8 ADAPTER_MOTOR_OFF = 0;

void Print(const std::optional<State>& state)
{
  if (state)
    Status::Line(FormatLine(*state));
}

constexpr u64 DRIVE_LOG_FIRST = 40;
constexpr u64 DRIVE_LOG_EVERY = 100;

void Drive(const State& state)
{
  static u64 s_drives = 0;
  if (++s_drives <= DRIVE_LOG_FIRST || s_drives % DRIVE_LOG_EVERY == 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Rumble: port {} motor {} on {} {} ({} changes)", state.port + 1,
                   state.on ? "on" : "off",
                   state.target.device == Device::Adapter ? "adapter port" : "controller",
                   state.target.index + 1, s_drives);
  }
  if (state.target.device == Device::Adapter)
    GCAdapter::Output(state.target.index, state.on ? ADAPTER_MOTOR_ON : ADAPTER_MOTOR_OFF);
  else if (state.target.device == Device::Pad)
    Pad::Rumble(state.target.index, state.on ? 1.0 : 0.0);
}

Target OwnDeviceTarget()
{
  if (const std::optional<int> channel = OwnAdapterChannel())
    return {Device::Adapter, *channel};
  return {Device::Pad, 0};
}

constexpr u32 PAD_SYSTEM_POINTER = 0x805A0040;
constexpr u32 PAD_MOTOR_FLAGS = 0x35;
constexpr u8 PAD_MOTOR_ENABLED = 0x40;
constexpr u32 PAD_MOTOR_MASK = 0xB4A;
constexpr u32 PAD_MOTOR_TIME = 0xB58;
constexpr u64 CHECK_EVERY = 600;
constexpr u32 GAME_GLOBAL_POINTER = 0x805A00E0;
constexpr u32 GAME_GLOBAL_MELEE = 0x08;
constexpr u32 MELEE_PLAYERS = 0x98;
constexpr u32 MELEE_PLAYER_BYTES = 0x5C;
constexpr u32 PLAYER_STATE = 0x01;
constexpr u32 PLAYER_RUMBLE_FLAGS = 0x1B;
constexpr u32 PLAYER_CONTROLLER = 0x3D;
constexpr u32 PLAYER_CONTROLLER_FLAGS = 0x3E;

std::string PlayerRumbleBytes(const Core::CPUThreadGuard& guard)
{
  const u32 global = PowerPC::MMU::HostRead<u32>(guard, GAME_GLOBAL_POINTER);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, global))
    return "no game global";
  const u32 melee = PowerPC::MMU::HostRead<u32>(guard, global + GAME_GLOBAL_MELEE);
  if (!PowerPC::MMU::HostIsRAMAddress(guard, melee))
    return "no melee setup";
  std::string text = "players (state, flags 1b, controller, flags 3e):";
  for (u32 port = 0; port < SerialInterface::MAX_SI_CHANNELS; ++port)
  {
    const u32 player = melee + MELEE_PLAYERS + port * MELEE_PLAYER_BYTES;
    text += fmt::format(" P{} {:02x} {:02x} {:02x} {:02x}", port + 1,
                        PowerPC::MMU::HostRead<u8>(guard, player + PLAYER_STATE),
                        PowerPC::MMU::HostRead<u8>(guard, player + PLAYER_RUMBLE_FLAGS),
                        PowerPC::MMU::HostRead<u8>(guard, player + PLAYER_CONTROLLER),
                        PowerPC::MMU::HostRead<u8>(guard, player + PLAYER_CONTROLLER_FLAGS));
  }
  return text;
}

void LogCheck(const Core::CPUThreadGuard& guard, bool online, int own_port, bool live,
              bool any_motor)
{
  if (Orca::TestRumbleEveryFrame())
  {
    static u64 s_untranslated = 0;
    if (!guard.GetSystem().GetPPCState().msr.DR &&
        (++s_untranslated <= 20 || s_untranslated % 100 == 0))
    {
      NOTICE_LOG_FMT(ROLLBACK,
                     "Rumble test: game memory read with address translation off ({} so far)",
                     s_untranslated);
    }
    PlayerRumbleBytes(guard);
    PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  }
  static u64 s_checks = 0;
  static bool s_motor_seen = false;
  const bool first_motor = any_motor && !s_motor_seen;
  s_motor_seen |= any_motor;
  if (++s_checks % CHECK_EVERY != 1 && !first_motor)
    return;
  if (!guard.GetSystem().GetPPCState().msr.DR)
    return;
  auto& serial_interface = guard.GetSystem().GetSerialInterface();
  std::string outs;
  for (int port = 0; port < SerialInterface::MAX_SI_CHANNELS; ++port)
    outs += fmt::format(" {:08x}", serial_interface.GetChannelOut(port));
  std::string pad = "no pad system";
  const u32 pad_system = PowerPC::MMU::HostRead<u32>(guard, PAD_SYSTEM_POINTER);
  if (PowerPC::MMU::HostIsRAMAddress(guard, pad_system))
  {
    std::string times;
    for (u32 port = 0; port < SerialInterface::MAX_SI_CHANNELS; ++port)
      times += fmt::format(" {}", PowerPC::MMU::HostRead<u16>(guard, pad_system + PAD_MOTOR_TIME + 2 * port));
    pad = fmt::format("motors {}, mask {:04x}, frames left{}",
                      (PowerPC::MMU::HostRead<u8>(guard, pad_system + PAD_MOTOR_FLAGS) &
                       PAD_MOTOR_ENABLED) != 0 ? "enabled" : "disabled",
                      PowerPC::MMU::HostRead<u16>(guard, pad_system + PAD_MOTOR_MASK), times);
  }
  const Target own_device = OwnDeviceTarget();
  NOTICE_LOG_FMT(ROLLBACK, "Rumble check{}: {}, own port {} on {} {}, input {}, SI out{}; {}; {}",
                 first_motor ? " (first motor command)" : "", online ? "online" : "offline",
                 own_port + 1,
                 own_device.device == Device::Adapter ? "adapter port" : "controller",
                 own_device.index + 1, live ? "live" : "gated", outs, pad,
                 PlayerRumbleBytes(guard));
}

Target PortTarget(int port)
{
  const SerialInterface::SIDevices device = Config::Get(Config::GetInfoForSIDevice(port));
  if (device == SerialInterface::SIDEVICE_WIIU_ADAPTER)
    return {Device::Adapter, port};
  if (device == SerialInterface::SIDEVICE_NONE)
    return {};
  return {Device::Pad, port};
}

Target LocalTarget()
{
  const std::optional<LocalDevice> device = LastLocalDevice();
  if (!device)
    return {};
  return {device->source == PadSource::Adapter ? Device::Adapter : Device::Pad, device->index};
}
}

bool MotorOn(u32 channel_out)
{
  return ((channel_out >> 16) & 0xff) == 0x40 && (channel_out & 0xff) == 1;
}

std::optional<State> Tracker::Boundary(bool motor, bool live, int port, Target target)
{
  if (m_since_on < RESEND_FRAMES)
    ++m_since_on;
  if (motor && live && target.device != Device::None)
  {
    m_off_run = 0;
    const State want{true, port, target};
    if (m_since_on < MIN_GAP_FRAMES || (want == m_sent && m_since_on < RESEND_FRAMES))
      return std::nullopt;
    m_sent = want;
    m_since_on = 0;
    return m_sent;
  }
  if (!m_sent.on || ++m_off_run < OFF_FRAMES)
    return std::nullopt;
  m_sent.on = false;
  m_off_run = 0;
  return m_sent;
}

std::optional<State> Tracker::Halt()
{
  m_off_run = 0;
  if (!m_sent.on)
    return std::nullopt;
  m_sent.on = false;
  return m_sent;
}

std::string FormatLine(const State& state)
{
  const char* device = state.target.device == Device::Adapter ? "adapter" :
                       state.target.device == Device::Pad     ? "pad" :
                                                                "none";
  return fmt::format("orca rumble {} {} {} {}", state.port + 1, state.on ? 1 : 0, device,
                     state.target.device == Device::None ? 0 : state.target.index);
}

void Frame(const Core::CPUThreadGuard& guard, int local_port)
{
  if (local_port < 0 || local_port >= SerialInterface::MAX_SI_CHANNELS ||
      Rollback::IsResimulating() || !Status::Cap(Status::RUMBLE_CAP))
  {
    return;
  }
  const u32 out = guard.GetSystem().GetSerialInterface().GetChannelOut(local_port);
  const bool live = ControlReference::GetInputGate();
  std::optional<State> state;
  {
    std::lock_guard lock(s_mutex);
    state = s_tracker.Boundary(MotorOn(out), live, local_port, LocalTarget());
  }
  Print(state);
}

void Boundary(const Core::CPUThreadGuard& guard)
{
  if (Rollback::IsResimulating() || Status::Cap(Status::RUMBLE_CAP) ||
      Rollback::ReplayStream::ProductMode() || ReplayPlayback::Pending())
  {
    return;
  }
  const bool online = Orca::Online::Enabled();
  const int own_port = online ? Rollback::OnlineMatch::LocalSeat() : -1;
  const bool live = ControlReference::GetInputGate();
  auto& serial_interface = guard.GetSystem().GetSerialInterface();
  bool any_motor = false;
  for (int port = 0; port < SerialInterface::MAX_SI_CHANNELS; ++port)
    any_motor |= MotorOn(serial_interface.GetChannelOut(port));
  LogCheck(guard, online, own_port, live, any_motor);
  for (int port = 0; port < SerialInterface::MAX_SI_CHANNELS; ++port)
  {
    if (online && port != own_port)
      continue;
    const Target target = online ? OwnDeviceTarget() : PortTarget(port);
    std::optional<State> state;
    {
      std::lock_guard lock(s_mutex);
      const bool target_live = target.device == Device::Adapter || live;
      state = s_port_trackers[port].Boundary(MotorOn(serial_interface.GetChannelOut(port)),
                                             target_live, port, target);
    }
    if (state)
      Drive(*state);
  }
}

void Stall(int stalled_ms)
{
  if (stalled_ms >= STALL_HALT_MS)
    Halt();
}

void Halt()
{
  std::optional<State> state;
  std::array<std::optional<State>, SerialInterface::MAX_SI_CHANNELS> port_states;
  {
    std::lock_guard lock(s_mutex);
    state = s_tracker.Halt();
    for (std::size_t port = 0; port < port_states.size(); ++port)
      port_states[port] = s_port_trackers[port].Halt();
  }
  Print(state);
  for (const std::optional<State>& port_state : port_states)
  {
    if (port_state)
      Drive(*port_state);
  }
}
}
