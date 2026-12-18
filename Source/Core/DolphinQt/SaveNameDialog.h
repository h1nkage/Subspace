// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include <QStringList>

namespace SaveNameDialog
{
std::optional<int> Run(const QStringList& arguments);
}
