// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Orca::UX
{
class GuestMemory;
}

namespace Orca::Brawl::HitboxLog
{
bool Enabled();
void Frame(const UX::GuestMemory& memory, int frame);
}  // namespace Orca::Brawl::HitboxLog
