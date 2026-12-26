// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/WatchListModel.h"

#include <algorithm>
#include <utility>

#include <QChar>
#include <QList>
#include <QStringList>

namespace
{
constexpr int MAX_NAME = 24;
constexpr int MAX_SEARCH = 64;
// A list's clocks run on for this long at most: longer than three missed answers (the window drops
// the list then). A list kept over a closed window or a sleeping PC stops instead of running away.
constexpr s64 MAX_RUN_MS = 45000;
// A new answer this many seconds behind the shown clock does not turn it back.
constexpr int MAX_STEP_BACK = 2;
}

WatchListModel::WatchListModel(QObject* parent) : QAbstractListModel(parent)
{
}

int WatchListModel::rowCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : static_cast<int>(m_order.size());
}

QVariant WatchListModel::data(const QModelIndex& index, int role) const
{
  const Orca::WatchList::Game* const game = GameAt(index);
  if (!game || role != Qt::DisplayRole)
    return {};
  QStringList parts{PlayersText(*game), ModeText(game->kind)};
  // The stage's name, unless its picture is shown and says it.
  if (const std::string stage = Orca::WatchList::StageName(game->stage);
      !stage.empty() && !(m_stage_pictured && m_stage_pictured(game->stage)))
  {
    parts.append(QString::fromStdString(stage));
  }
  if (const QString score = ScoreText(*game); !score.isEmpty())
    parts.append(score);
  parts.append(StatusText(*game, ClockSecondsAt(index)));
  parts.append(SpectatorsText(*game));
  return parts.join(QStringLiteral(", "));
}

void WatchListModel::SetList(Orca::WatchList::List list)
{
  // The server's "seconds" is whole and up to a second old (its answer is shared for that long), so
  // a new answer can be a second or two behind what the row shows by now. A running clock does not
  // step back for that: the same game of the same room keeps the shown time. A larger difference
  // is the server's correction and is taken.
  const s64 elapsed = Elapsed();
  for (Orca::WatchList::Game& fresh : list.games)
  {
    if (!fresh.live)
      continue;
    for (const Orca::WatchList::Game& old : m_list.games)
    {
      if (old.id != fresh.id)
        continue;
      if (old.live && old.game == fresh.game)
      {
        const int shown = Orca::WatchList::ClockSeconds(old, elapsed);
        if (shown > fresh.seconds && shown - fresh.seconds <= MAX_STEP_BACK)
          fresh.seconds = shown;
      }
      break;
    }
  }
  beginResetModel();
  m_list = std::move(list);
  m_since.start();
  Reorder();
  endResetModel();
}

void WatchListModel::SetStagePictured(std::function<bool(int)> pictured)
{
  m_stage_pictured = std::move(pictured);
}

void WatchListModel::Clear()
{
  SetList({});
}

void WatchListModel::SetSearch(const QString& search)
{
  std::string wanted = search.trimmed().left(MAX_SEARCH).toStdString();
  if (wanted == m_filter.search)
    return;
  beginResetModel();
  m_filter.search = std::move(wanted);
  Reorder();
  endResetModel();
}

void WatchListModel::SetKind(std::optional<Orca::WatchList::Kind> kind)
{
  if (kind == m_filter.kind)
    return;
  beginResetModel();
  m_filter.kind = kind;
  Reorder();
  endResetModel();
}

// [accounts] The "Friends" button of the Spectate window.
void WatchListModel::SetFriendsOnly(bool on)
{
  if (on == m_friends_only)
    return;
  beginResetModel();
  m_friends_only = on;
  Reorder();
  endResetModel();
}

void WatchListModel::SetFriendWatchIds(const QSet<QString>& ids)
{
  if (ids == m_friend_ids)
    return;
  // The rows change only while the Friends button is on.
  if (m_friends_only)
    beginResetModel();
  m_friend_ids = ids;
  if (m_friends_only)
  {
    Reorder();
    endResetModel();
  }
}

void WatchListModel::SetSort(Orca::WatchList::Sort sort)
{
  if (sort == m_sort)
    return;
  beginResetModel();
  m_sort = sort;
  Reorder();
  endResetModel();
}

void WatchListModel::Tick()
{
  const int rows = static_cast<int>(m_order.size());
  const QList<int> roles{Qt::DisplayRole};
  for (int row = 0; row < rows; ++row)
  {
    if (!m_list.games[m_order[row]].live)
      continue;
    int last = row;
    while (last + 1 < rows && m_list.games[m_order[last + 1]].live)
      ++last;
    emit dataChanged(index(row), index(last), roles);
    row = last;
  }
}

const Orca::WatchList::Game* WatchListModel::GameAt(const QModelIndex& index) const
{
  if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 ||
      index.row() >= static_cast<int>(m_order.size()))
  {
    return nullptr;
  }
  return &m_list.games[m_order[index.row()]];
}

QModelIndex WatchListModel::IndexOf(const std::string& id) const
{
  if (id.empty())
    return {};
  for (size_t row = 0; row < m_order.size(); ++row)
  {
    if (m_list.games[m_order[row]].id == id)
      return index(static_cast<int>(row));
  }
  return {};
}

int WatchListModel::ClockSecondsAt(const QModelIndex& index) const
{
  const Orca::WatchList::Game* const game = GameAt(index);
  return game ? Orca::WatchList::ClockSeconds(*game, Elapsed()) : 0;
}

bool WatchListModel::Full() const
{
  return m_list.full;
}

int WatchListModel::Total() const
{
  return static_cast<int>(m_list.games.size());
}

QString WatchListModel::ShownName(const std::string& name)
{
  QString shown;
  for (const QChar c : QString::fromStdString(name))
  {
    if (c.isPrint() || c.isSurrogate())
      shown.append(c);
  }
  shown = shown.trimmed();
  const bool cut = shown.size() > MAX_NAME;
  shown = shown.left(MAX_NAME);
  // Not half of a character that takes two.
  if (!shown.isEmpty() && shown.back().isHighSurrogate())
    shown.chop(1);
  // A cut name says that it is cut.
  if (cut)
    shown.append(QChar(0x2026));
  return shown.isEmpty() ? QStringLiteral("?") : shown;
}

QString WatchListModel::PlayersText(const Orca::WatchList::Game& game)
{
  QStringList names;
  for (const std::string& name : game.players)
    names.append(ShownName(name));
  return names.isEmpty() ? QStringLiteral("?") : names.join(tr(" vs. "));
}

QString WatchListModel::ModeText(Orca::WatchList::Kind kind)
{
  switch (kind)
  {
  case Orca::WatchList::Kind::Tournament:
    return tr("Tournament");
  case Orca::WatchList::Kind::Ranked:
    return tr("Ranked");
  case Orca::WatchList::Kind::Friends:
    return tr("With Friends");
  case Orca::WatchList::Kind::Casual:
    break;
  }
  return tr("Casual");
}

QString WatchListModel::ScoreText(const Orca::WatchList::Game& game)
{
  if (game.score[0] < 0 || game.score[1] < 0)
    return {};
  if (game.best_of > 0)
    return tr("%1 - %2 (best of %3)").arg(game.score[0]).arg(game.score[1]).arg(game.best_of);
  return tr("%1 - %2").arg(game.score[0]).arg(game.score[1]);
}

QString WatchListModel::StatusText(const Orca::WatchList::Game& game, int clock_seconds)
{
  QString status;
  if (game.playable == Orca::WatchList::Playable::NeedsUpdate)
    status = tr("Update to spectate this game");
  else if (game.playable == Orca::WatchList::Playable::TooOld)
    status = tr("Older version");
  else if (game.live)
    status = tr("Game %1, %2").arg(game.game).arg(TimeText(clock_seconds));
  else
    status = tr("Between games");
  return game.disputed ? tr("%1, Disputed").arg(status) : status;
}

QString WatchListModel::SpectatorsText(const Orca::WatchList::Game& game)
{
  return tr("Spectators: %1").arg(game.watchers);
}

QString WatchListModel::TimeText(int seconds)
{
  if (seconds < 0)
    seconds = 0;
  const QString tail = QStringLiteral("%1").arg(seconds % 60, 2, 10, QLatin1Char('0'));
  if (seconds < 3600)
    return QStringLiteral("%1:%2").arg(seconds / 60).arg(tail);
  return QStringLiteral("%1:%2:%3")
      .arg(seconds / 3600)
      .arg(seconds / 60 % 60, 2, 10, QLatin1Char('0'))
      .arg(tail);
}

void WatchListModel::Reorder()
{
  m_order = Orca::WatchList::Order(m_list, m_filter, m_sort, Elapsed());
  // [accounts] Friends: only the games whose id a friend's entry names.
  if (m_friends_only)
  {
    std::erase_if(m_order, [this](size_t at) {
      return !m_friend_ids.contains(QString::fromStdString(m_list.games[at].id));
    });
  }
}

s64 WatchListModel::Elapsed() const
{
  return m_since.isValid() ? std::min<s64>(m_since.elapsed(), MAX_RUN_MS) : 0;
}
