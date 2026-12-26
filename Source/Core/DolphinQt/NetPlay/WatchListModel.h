// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QModelIndex>
#include <QSet>
#include <QString>
#include <QVariant>

#include "Core/Orca/WatchList.h"

// The Spectate window's rows: the server's list (Orca::WatchList), searched, filtered and sorted
// here. Every change of the rows is a model reset, so the window selects its game again by id
// (IndexOf) after each one.
class WatchListModel final : public QAbstractListModel
{
  Q_OBJECT
public:
  explicit WatchListModel(QObject* parent = nullptr);

  int rowCount(const QModelIndex& parent = QModelIndex()) const override;
  // Qt::DisplayRole: the whole row as one plain line.
  QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;

  // A new answer from the server. The running games' clocks count from this call.
  void SetList(Orca::WatchList::List list);
  void Clear();
  // Whether a stage's picture is shown in the rows: then the plain line leaves its name out, as
  // the row does.
  void SetStagePictured(std::function<bool(int)> pictured);
  void SetSearch(const QString& search);
  void SetKind(std::optional<Orca::WatchList::Kind> kind);
  // [accounts] Only the games friends are in (the ids from the friends list).
  void SetFriendsOnly(bool on);
  void SetFriendWatchIds(const QSet<QString>& ids);
  void SetSort(Orca::WatchList::Sort sort);
  // Once a second while the window is shown: dataChanged for the rows of running games only.
  // Nothing is asked from the server.
  void Tick();

  // Null for an index that is not a row. The pointer is good until the next reset.
  const Orca::WatchList::Game* GameAt(const QModelIndex& index) const;
  // Invalid when the game is not in the list or is filtered out.
  QModelIndex IndexOf(const std::string& id) const;
  int ClockSecondsAt(const QModelIndex& index) const;
  // The server has no room for another spectator.
  bool Full() const;
  // The games the server sent, shown or not.
  int Total() const;

  // A name from the server as it may be shown: printable characters only, at most 24, "?" for
  // none. Plain text, never markup.
  static QString ShownName(const std::string& name);
  // The parts of a row, for the picture of it (WatchRowDelegate) and for the plain line.
  static QString PlayersText(const Orca::WatchList::Game& game);
  static QString ModeText(Orca::WatchList::Kind kind);
  // Empty when the server keeps no score for the game.
  static QString ScoreText(const Orca::WatchList::Game& game);
  static QString StatusText(const Orca::WatchList::Game& game, int clock_seconds);
  static QString SpectatorsText(const Orca::WatchList::Game& game);
  static QString TimeText(int seconds);

private:
  void Reorder();
  s64 Elapsed() const;

  Orca::WatchList::List m_list;
  Orca::WatchList::Filter m_filter;
  // [accounts] The Spectate window's "Friends" button.
  bool m_friends_only = false;
  QSet<QString> m_friend_ids;
  Orca::WatchList::Sort m_sort = Orca::WatchList::Sort::Server;
  // The shown rows, as indexes into m_list.games.
  std::vector<size_t> m_order;
  QElapsedTimer m_since;
  std::function<bool(int)> m_stage_pictured;
};
