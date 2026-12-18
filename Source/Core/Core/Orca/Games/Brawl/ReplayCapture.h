// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/Engine/MatchTypes.h"
#include "Core/Orca/Session/Events.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::UX::ReplayCapture
{
constexpr const char* EXTENSION = ".sse";

void Frame(const Core::CPUThreadGuard& guard, int frame,
           const std::vector<Orca::Events::PortInfo>& ports);
void GameEnded(const Orca::Engine::GameResult& result);
std::string ReplayFolder();
void MoveOldReplays();

u32 RecordSize(u8 flag);
std::vector<u8> Lz11(const std::vector<u8>& src);
std::vector<u8> BuildFile(const std::vector<u8>& body, u64 os_time);
}
