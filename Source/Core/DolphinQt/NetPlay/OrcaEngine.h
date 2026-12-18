// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include <QString>

namespace OrcaEngine
{
QString Find();
QString PrepareUserFolder(const std::string& game_id, QString* error);
inline const QString GAME_LOG = QStringLiteral("orca-engine");
inline const QString PLAYBACK_LOG = QStringLiteral("playback");
QString NextLogPath(const QString& name = GAME_LOG);
}
