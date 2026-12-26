// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}

// "Z to save" on Brawl's results screen in an online session: the prompt always shows, Brawl's own
// save to the Wii memory never runs, and the launcher is told which game this PC's player wants
// kept (orca-ui <key> save-key {"g","port","room"}). Both hooks change what the game runs, so they
// are in the room's compatibility key (KeyOn). CPU thread, except On and KeyOn.
namespace Orca::UX::ResultsSave
{
// The call that asks whether the game was short enough to save; from PROMPT_NEXT on the prompt is on.
constexpr u32 PROMPT = 0x800E5DD4;
constexpr u32 PROMPT_WORD = 0x4BF6497D;
constexpr u32 PROMPT_NEXT = 0x800E5E00;
// Brawl's save block, run when a player pressed Z, and its end.
constexpr u32 PRESS = 0x800EB888;
constexpr u32 PRESS_WORD = 0x3860002A;
constexpr u32 PRESS_NEXT = 0x800EB934;

// Whether the hooks go in; the words are those at PROMPT and PRESS. Once off, it stays off.
bool Decide(u32 prompt_word, u32 press_word);
bool On();
// For the compatibility key. Not decided yet: off from here on, so key and hooks never disagree.
bool KeyOn();

// Every frame about to run, re-runs included: what was pressed in it before counts no more.
// `local_ports`: a bit for each port played on this PC.
void Frame(int frame, u8 local_ports);
// The hook at PRESS. Reads only.
void Press(const Core::CPUThreadGuard& guard);
void NotePress(int slot, int port);

// The counted game the results screen will belong to, as the launcher knows it.
void GameBegan(const std::string& room, const std::string& g);
// A new fight, counted or not.
void FightBegan();
void Forget();

// Acts on the presses of every frame before `end`: those can't be run again.
void Settle(int end);

void ResetForTest();
}
