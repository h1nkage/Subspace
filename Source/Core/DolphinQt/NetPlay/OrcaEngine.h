// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include <QString>

namespace OrcaEngine
{
QString Find();
QString PrepareUserFolder(const std::string& game_id, QString* error);
QString NextLogPath();
}
