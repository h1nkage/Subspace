// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

namespace Core
{
class System;
}

namespace Orca::UX::LoadCover
{
inline constexpr std::string_view SPINNER = "\x1F";
void Begin(std::string text, int limit_frames, std::string note = {});
void End(Core::System& system, const char* why);
void Lift(const char* why);
void Unmute(Core::System& system, const char* why);
bool Muting();
bool Active();
void SetNote(std::string note);
std::string Text();
void Tick(Core::System& system);
void NotePlayScene();
bool PlaySceneSeen();
}
