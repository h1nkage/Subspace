// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>

#include <QString>

class QProcess;
class QProcessEnvironment;

namespace ReplayLaunch
{
void LinkReplayFiles();
// Makes Windows open subspace:// links (DolphinQt/WatchLink.h) with this build, for this user.
// Call it after LinkReplayFiles: where another build has the links, the one that opens replay
// files gets them. usual_start: false for a launcher that was given a user folder of its own (a
// test or a special start), which takes no links.
void LinkWatchLinks(bool usual_start);
bool IsReplayPath(const std::string& path);
std::optional<std::string> FindBrawlDisc(int least_revision = 1);
// Refused: *error is the whole sentence to show (OrcaEngine::Refusal). Failed: *error is the reason.
enum class Result
{
  Started,
  Refused,
  Failed,
};
Result StartEngine(const std::string& replay, const std::string& disc, std::string* error,
                   const std::string& mode = {});
// Opens a game of the public watch list in the match engine. site: the server the id came from.
// process is started with its output on a pipe; prepare gets its variables just before.
// place: which of the user folders it runs in (OrcaEngine::GameStart); no two at once in
// the same.
Result StartWatching(const std::string& watch_id, const std::string& site, bool catch_up,
                     const std::string& disc, std::string* error, const std::string& mode,
                     QProcess* process, const std::function<void(QProcessEnvironment*)>& prepare,
                     int place);
// How many of the engines StartWatching opened are still open.
int WatchCount();
// The sentence for what can't be done until they are closed.
QString CloseWatchersFirst();
}
