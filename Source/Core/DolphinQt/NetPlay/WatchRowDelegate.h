// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>

#include <QObject>
#include <QPixmap>
#include <QSize>
#include <QStringList>
#include <QStyledItemDelegate>

class QAbstractItemView;
class QHelpEvent;
class QModelIndex;
class QPainter;
class QStyleOptionViewItem;
class WatchListModel;

// The fighters' portraits and the stages' pictures from the Brawl disc, as the Replays window shows
// them. Without a disc there are none, and every picture asked for is empty.
class WatchArt final : public QObject
{
  Q_OBJECT
public:
  explicit WatchArt(QObject* parent = nullptr);

  // Reads the disc's pictures on a thread of its own, once; Loaded() follows when they are there.
  // Does nothing while it reads or after it has them, so it may be called at every opening.
  void Load();
  bool Ready() const { return m_ready; }
  // Being read, and not looked for in vain before: what stands in for them can wait a moment.
  bool FirstLoading() const { return m_loading && !m_said; }
  // `character`, `stage`: a replay header's numbers, as the list has them. Empty when there is none.
  QPixmap Face(int character);
  QPixmap Stage(int stage);
  // The small face, 32x32, in one of the fighter's colours (the Ladder window).
  QPixmap Stock(int character, int colour);

signals:
  void Loaded();
  // There are none for now (a later Load looks again).
  void NotLoaded();

private:
  void Done(bool found, bool loaded);

  bool m_ready = false;
  bool m_loading = false;
  bool m_said = false;
  std::map<int, QPixmap> m_faces;
  std::map<int, QPixmap> m_stages;
  // By the picture's number.
  std::map<int, QPixmap> m_stocks;
};

// One game of the Spectate window's list: a panel with the stage's picture, each player's portrait
// over the name, and what is known of the game beside them. What is not known takes no room.
class WatchRowDelegate final : public QStyledItemDelegate
{
  Q_OBJECT
public:
  // Both outlive the delegate.
  WatchRowDelegate(const WatchListModel* model, WatchArt* art, QObject* parent = nullptr);

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override;
  QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override;
  // The whole row as a tool tip: in the row itself long names and facts are cut.
  bool helpEvent(QHelpEvent* event, QAbstractItemView* view, const QStyleOptionViewItem& option,
                 const QModelIndex& index) override;

private:
  // The three lines of facts of this row's game (status, mode and score, spectators).
  QStringList FactsOf(const QModelIndex& index) const;

  const WatchListModel* const m_model;
  WatchArt* const m_art;
};
