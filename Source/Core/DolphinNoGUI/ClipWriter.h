// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "Core/Orca/Games/Brawl/ReplayClip.h"

namespace ClipWriter
{
std::shared_ptr<Orca::UX::ReplayClip::Encoder> Make(const Orca::UX::ReplayClip::Job& job);
}
