// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

#include <QString>

#include "DolphinQt/NetPlay/FolderUse.h"

namespace OrcaEngine
{
QString Find();
// The most places there are: other launchers and a crashed one's games have some too.
constexpr int PLACES_MOST = 12;
// The engine's user folder of that place: User/Rollback, User/Rollback-2, ...
QString PlaceFolder(int place);
// Whether a watched game can't start there: a running game has the folder, or another running
// launcher made it (its mark). Ask with a FolderUse::Lock held, until the game runs.
bool PlaceTaken(int place);
// THE RULE: a game may start only when no running game program has the folder that its start makes
// anew, whoever started that one. Returns the sentence to show, or "" when the game may start.
// `place`: 1 for a match, a replay and the first watched game; 2 and up for further games watched
// at the same time, which each have a folder of their own; 0 for a watched game that takes a free
// place. A replay is also refused while games are watched in further folders, and a match while
// this launcher has any open. Asked when a window opens or a button is pressed, to say it early;
// what counts is GameStart.
QString Refusal(FolderUse::Kind wanted, int place = 1);
// The sentence when the folders' lock could not be had: another launcher is still busy with a start,
// or Windows did not open the lock. Nothing is started without it.
QString LockRefusal();

// The only way to a user folder for a game: asks the rule at the moment the game starts, makes the
// folder ready, and keeps other launchers from looking at the folders until the game has it.
class GameStart
{
public:
  explicit GameStart(FolderUse::Kind wanted, int place = 1);
  // The sentence of a refused start: nothing was touched, and PrepareUserFolder does nothing.
  const QString& Refusal() const { return m_refusal; }
  QString PrepareUserFolder(const std::string& game_id, QString* error);
  // The game program runs: notes it in the folder and lets go of the lock.
  void Started(qint64 pid);

private:
  std::optional<FolderUse::Lock> m_lock;
  FolderUse::Kind m_kind;
  int m_place;
  QString m_refusal;
};
// Removes that place's folder after its engine has ended; pictures the player took there stay. Only
// a folder that this launcher's GameStart made for a watched game and that no running game
// has; never the usual one (place 1).
void RemoveWatchFolder(int place);
inline const QString GAME_LOG = QStringLiteral("orca-engine");
inline const QString PLAYBACK_LOG = QStringLiteral("playback");
// The log of a watched game in that place: playback, playback-2, ...
inline QString WatchLog(int place)
{
  return place <= 1 ? PLAYBACK_LOG : QStringLiteral("%1-%2").arg(PLAYBACK_LOG).arg(place);
}
QString NextLogPath(const QString& name = GAME_LOG);
}
