// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Core
{
class System;
}

namespace Orca::UX::ReplaySeekStats
{
bool On();
void Mark(Core::System& system, int fight_frame);
void Finish();
}
