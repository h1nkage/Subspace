// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Orca/Session/Session.h"
#include "InputCommon/GCPadStatus.h"

namespace Orca::Net
{
constexpr u16 PAD_WIRE_BUTTONS = 0x1F7F;
static_assert((PAD_WIRE_BUTTONS >> 8 & PAD_WIRE_UNPLUGGED) == 0,
              "the unplugged mark must not be a button bit");

inline Pad EncodePad(const GCPadStatus& status)
{
  const u16 buttons = status.button & PAD_WIRE_BUTTONS;
  return Pad{static_cast<u8>(buttons >> 8),
             static_cast<u8>(buttons & 0xFF),
             static_cast<u8>(status.stickX - GCPadStatus::MAIN_STICK_CENTER_X),
             static_cast<u8>(status.stickY - GCPadStatus::MAIN_STICK_CENTER_Y),
             static_cast<u8>(status.substickX - GCPadStatus::C_STICK_CENTER_X),
             static_cast<u8>(status.substickY - GCPadStatus::C_STICK_CENTER_Y),
             status.triggerLeft,
             status.triggerRight};
}

inline u8 SnapFightAxis(u8 wire)
{
  const int offset = static_cast<s8>(wire);
  if (offset >= -22 && offset <= 22)
    return 0;
  if (offset >= 80)
    return 80;
  if (offset <= -80)
    return static_cast<u8>(-80);
  return wire;
}

inline Pad SnapFightPad(Pad pad)
{
  if (IsUnplugged(pad))
    return pad;
  pad[2] = SnapFightAxis(pad[2]);
  pad[3] = SnapFightAxis(pad[3]);
  const int c_stick_x = static_cast<s8>(pad[4]);
  const int c_stick_y = static_cast<s8>(pad[5]);
  const int c_stick_dist_sq = c_stick_x * c_stick_x + c_stick_y * c_stick_y;
  if (c_stick_dist_sq < 20)
  {
    pad[4] = 0;
    pad[5] = 0;
  }
  else if (c_stick_dist_sq <= 2500)
  {
    pad[4] = 0;
    pad[5] = 5;
  }
  pad[6] = 0;
  pad[7] = 0;
  return pad;
}

inline GCPadStatus DecodePad(const Pad& pad)
{
  GCPadStatus status;
  if (IsUnplugged(pad))
  {
    status.isConnected = false;
    return status;
  }
  status.button = static_cast<u16>((pad[0] << 8) | pad[1]) & PAD_WIRE_BUTTONS;
  status.stickX = static_cast<u8>(pad[2] + GCPadStatus::MAIN_STICK_CENTER_X);
  status.stickY = static_cast<u8>(pad[3] + GCPadStatus::MAIN_STICK_CENTER_Y);
  status.substickX = static_cast<u8>(pad[4] + GCPadStatus::C_STICK_CENTER_X);
  status.substickY = static_cast<u8>(pad[5] + GCPadStatus::C_STICK_CENTER_Y);
  status.triggerLeft = pad[6];
  status.triggerRight = pad[7];
  status.analogA = 0;
  status.analogB = 0;
  status.isConnected = true;
  return status;
}
}
