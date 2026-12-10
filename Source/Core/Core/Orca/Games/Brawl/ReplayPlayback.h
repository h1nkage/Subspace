// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::UX::ReplayPlayback
{
constexpr const char* GAME_ID = "RSBE01";
constexpr std::string_view NAMES_MAGIC = "SSEN";
constexpr u8 NAMES_VERSION = 1;

std::optional<std::vector<u8>> ReadReplay(const std::string& path, std::string* error);
bool SetPending(const std::string& path, std::string* error);
bool Pending();
bool Covering();
void Frame(const Core::CPUThreadGuard& guard, int frame);
std::optional<GCPadStatus> PadOverride(int port);
std::array<std::string, 4> PortNames();

enum class Control
{
  PlayPause,
  Forward,
  Back,
  FastOn,
  FastOff,
};

bool Press(Control control);
int Clock();
void Hold(const Core::CPUThreadGuard& guard);
}
