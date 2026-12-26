// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include <QString>
#include <QStringList>

// Which launcher and which game program use a user folder of the match engine. Several launchers can
// have the same User folder, and a game outlives a launcher that crashed.
namespace FolderUse
{
// The file names the game program can have, the usual one first. All that OrcaEngine::Find() starts,
// and all that count as a game here.
const QStringList& GamePrograms();
// Names a process for good: its number and its start time ("<id> <time>"; Windows uses numbers
// again). "" when it does not run.
QString Name(qint64 pid);
// This launcher's.
QString OwnName();
// Whether the launcher named so still runs.
bool LauncherRuns(const QString& name);

// What plays in a folder, noted there at the start of a game.
enum class Kind
{
  Match,
  Watch,
  Replay,
};
const char* Word(Kind kind);
// What the running game program that has this folder as its user folder plays, whoever started it;
// nullopt when none has it. Only a game program that runs counts. One without a note is taken for
// a match. When Windows gives no list of the processes, the notes in the folder decide: a game noted
// there counts while its process is there.
std::optional<Kind> GameIn(const QString& folder);
void NoteGame(const QString& folder, Kind kind, qint64 pid);
// Takes the games that ended off the folder's list. With a Lock held.
void CleanNotes(const QString& folder);
// Whether the window in front is a game's.
bool GameInFront();

// Held from the choice of a folder until its game has it (its note is written), and while a folder
// is removed: by one launcher at a time. Waited for at most 20 s.
class Lock
{
public:
  Lock();
  ~Lock();
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
  // Without it nothing may be started in the folders and none may be removed.
  bool Held() const { return m_held; }

private:
  void* m_mutex = nullptr;
  bool m_held = false;
};
}
