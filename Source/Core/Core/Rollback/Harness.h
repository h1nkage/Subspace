// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

#include "Core/Rollback/Rollback.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Rollback::Harness
{
bool Active();
std::optional<GCPadStatus> InputOverride(int port);
bool SetInputScriptForTest(const std::string& path);
void RewindTo(int frame);
void Restart();
// The online match renumbered its frames by `delta` (local menus: a fight's session starts at a
// frame number both PCs agreed on). The harness's own count and its scene history move with it,
// so a script's scene-relative frames and a later RewindTo keep meaning the same frames.
void ShiftFrames(int delta);
void OnFrameBoundary(const Core::CPUThreadGuard& guard);
int ShownFrame();
std::string GameplayLine(Core::System& system);
u64 GameplaySum(Core::System& system);
// A replay's check (2026-12-21): the third random-number word (the only one Brawl's replay
// restores) and the fighters. GameplayLine also holds the first two words, which playback never
// has equal, so its sum could not match in any mode, 1.2.0's included.
std::string ReplayCheckLine(Core::System& system);
u64 ReplayCheckSum(Core::System& system);
u64 HashBytes(const u8* data, std::size_t size);
// The game's three random-number words (the ones GameplayLine prints as "seeds="), and where
// they live. A replay file carries them for its first record: Brawl's own replay header restores
// only the third, and playback ran the fight on other numbers (2026-12-21).
std::array<u32, 3> GameSeedAddresses();
std::array<u32, 3> GameSeeds(Core::System& system);
// The game's heaps as "name start-end; ..." (guest addresses), for naming memory that differs.
std::string HeapMap(Core::System& system);
}
