// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/WatchRowDelegate.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QAbstractItemView>
#include <QApplication>
#include <QChar>
#include <QColor>
#include <QEvent>
#include <QFont>
#include <QFontMetrics>
#include <QHelpEvent>
#include <QImage>
#include <QModelIndex>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QPointer>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QToolTip>

#include "Common/Logging/Log.h"
#include "Core/Orca/Games/Brawl/ReplayArt.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/WatchList.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/NetPlay/WatchListModel.h"
#include "DolphinQt/ReplayLaunch.h"

namespace Art = Orca::UX::ReplayArt;
namespace Info = Orca::UX::ReplayInfo;

namespace
{
// As in the Replays window: the trainer's three Pokemon share the trainer's portrait, which no
// character number leads to; a number without a name gets the disc's "no entry" plate.
constexpr std::array<int, 3> TRAINER_ICONS{28, 29, 30};
constexpr int TRAINER_FACE = 27;
constexpr int NO_FACE = -1;
// The facts' column is measured over this many rows at most (a list has far fewer).
constexpr int FACTS_ROWS_MEASURED = 300;

using HomeLook::CELL_PAD;

QPixmap ToPixmap(const std::optional<Art::Image>& image)
{
  if (!image || image->width <= 0 || image->height <= 0 ||
      image->rgba.size() < static_cast<size_t>(image->width) * static_cast<size_t>(image->height) * 4)
  {
    return {};
  }
  const QImage view(image->rgba.data(), image->width, image->height, image->width * 4,
                    QImage::Format_RGBA8888);
  return QPixmap::fromImage(view.copy());
}
}  // namespace

WatchArt::WatchArt(QObject* parent) : QObject(parent)
{
}

void WatchArt::Load()
{
  if (m_ready || m_loading)
    return;
  // For the test of a window without pictures.
  if (!Chat::TestSwitch("ORCA_TEST_WATCH_NO_ART").isEmpty())
  {
    if (!m_said)
      NOTICE_LOG_FMT(COMMON, "Watch: no pictures: switched off for a test");
    m_said = true;
    return;
  }
  m_loading = true;
  QPointer<WatchArt> self(this);
  std::thread([self] {
    const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc();
    const bool loaded = disc && Art::Load(*disc);
    QMetaObject::invokeMethod(
        qApp,
        [self, found = disc.has_value(), loaded] {
          if (self)
            self->Done(found, loaded);
        },
        Qt::QueuedConnection);
  }).detach();
}

void WatchArt::Done(bool found, bool loaded)
{
  m_loading = false;
  if (!loaded)
  {
    // Every opening looks again; said once.
    if (!m_said)
    {
      NOTICE_LOG_FMT(COMMON, "Watch: no pictures: {}",
                     found ? "the disc's pictures couldn't be read" :
                             "no Brawl disc in the game folders");
    }
    m_said = true;
    emit NotLoaded();
    return;
  }
  m_ready = true;
  m_faces.clear();
  m_stages.clear();
  m_stocks.clear();
  NOTICE_LOG_FMT(COMMON, "Watch: pictures ready");
  emit Loaded();
}

QPixmap WatchArt::Face(int character)
{
  if (!m_ready || character < 0)
    return {};
  int number = Info::CharacterName(character).empty() ? NO_FACE : Info::IconNumber(character);
  if (std::find(TRAINER_ICONS.begin(), TRAINER_ICONS.end(), number) != TRAINER_ICONS.end())
    number = TRAINER_FACE;
  auto it = m_faces.find(number);
  if (it == m_faces.end())
    it = m_faces.emplace(number, ToPixmap(Art::Face(number))).first;
  return it->second;
}

QPixmap WatchArt::Stage(int stage)
{
  if (!m_ready || stage < 0)
    return {};
  const int frame = Info::StageFrame(stage);
  auto it = m_stages.find(frame);
  if (it == m_stages.end())
    it = m_stages.emplace(frame, ToPixmap(Art::Stage(frame))).first;
  return it->second;
}

QPixmap WatchArt::Stock(int character, int colour)
{
  if (!m_ready || Info::CharacterName(character).empty())
    return {};
  int number = Info::IconNumber(character);
  if (std::find(TRAINER_ICONS.begin(), TRAINER_ICONS.end(), number) != TRAINER_ICONS.end())
    number = TRAINER_FACE;
  const int picture = Art::StockPictureNumber(number, colour);
  auto it = m_stocks.find(picture);
  if (it == m_stocks.end())
    it = m_stocks.emplace(picture, ToPixmap(Art::Stock(number, colour))).first;
  return it->second;
}

WatchRowDelegate::WatchRowDelegate(const WatchListModel* model, WatchArt* art, QObject* parent)
    : QStyledItemDelegate(parent), m_model(model), m_art(art)
{
}

QSize WatchRowDelegate::sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const
{
  // Three lines of facts need this much with large letters.
  return {200, HomeLook::CellRowHeight(option.fontMetrics, 3)};
}

bool WatchRowDelegate::helpEvent(QHelpEvent* event, QAbstractItemView* view,
                                 const QStyleOptionViewItem& option, const QModelIndex& index)
{
  // Names and facts are cut to the room they have: the whole row can be read here. A tool tip takes
  // what looks like markup for markup, and the names are the server's: escaped, so it is plain text.
  if (!event || !view || event->type() != QEvent::ToolTip || !index.isValid())
    return QStyledItemDelegate::helpEvent(event, view, option, index);
  QString line = index.data(Qt::DisplayRole).toString();
  QRect place = view->visualRect(index);
  // The stage's picture says its name here: the row does not write it beside the picture.
  if (const Orca::WatchList::Game* const game = m_model->GameAt(index);
      game && !m_art->Stage(game->stage).isNull())
  {
    const QRect picture = HomeLook::CellStagePlace(QRectF(place)).toAlignedRect();
    // A custom stage has a picture of its own and no name.
    const std::string name = Orca::WatchList::StageName(game->stage);
    const QString said = !name.empty()                      ? QString::fromStdString(name) :
                         game->stage == Info::CUSTOM_STAGE ? tr("Custom Stage") :
                                                             QString();
    if (picture.contains(event->pos()) && !said.isEmpty())
    {
      line = said;
      place = picture;
    }
  }
  if (line.isEmpty())
  {
    QToolTip::hideText();
    return true;
  }
  const QString shown = QStringLiteral("<qt>") + line.toHtmlEscaped() + QStringLiteral("</qt>");
  QToolTip::showText(event->globalPos(), shown, view->viewport(), place);
  return true;
}

QStringList WatchRowDelegate::FactsOf(const QModelIndex& index) const
{
  const Orca::WatchList::Game* const game = m_model->GameAt(index);
  if (!game)
    return {};
  const QChar dot(0x00B7);
  const QString between = QStringLiteral("  ") + dot + QStringLiteral("  ");
  QStringList second{WatchListModel::ModeText(game->kind)};
  if (const QString score = WatchListModel::ScoreText(*game); !score.isEmpty())
    second.append(score);
  QStringList third;
  if (const std::string name = Orca::WatchList::StageName(game->stage);
      !name.empty() && m_art->Stage(game->stage).isNull())
  {
    third.append(QString::fromStdString(name));
  }
  third.append(WatchListModel::SpectatorsText(*game));
  return {WatchListModel::StatusText(*game, m_model->ClockSecondsAt(index)), second.join(between),
          third.join(between)};
}

void WatchRowDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                             const QModelIndex& index) const
{
  const Orca::WatchList::Game* const game = m_model->GameAt(index);
  if (!game)
    return;

  painter->save();
  painter->setClipRect(option.rect);
  painter->setRenderHint(QPainter::Antialiasing);
  painter->setRenderHint(QPainter::SmoothPixmapTransform);

  // The window's colours, not the list's own: the rule that makes the list see-through also turns
  // its own Window colour into "nothing", which would be drawn as black behind dark letters.
  const QPalette colors = option.widget ? option.widget->window()->palette() : option.palette;
  // A row that cannot be spectated is quieter as a whole, and its sentence stays readable: it says
  // why Spectate is off.
  const HomeLook::Cell cell =
      HomeLook::PaintCell(painter, QRectF(option.rect), colors,
                          option.state.testFlag(QStyle::State_Selected),
                          option.state.testFlag(QStyle::State_MouseOver),
                          game->playable == Orca::WatchList::Playable::Yes);
  double left = cell.panel.left() + CELL_PAD;
  double right = cell.panel.right() - CELL_PAD;

  // The stage's picture, when the disc gave one.
  const QPixmap stage = m_art->Stage(game->stage);
  left = HomeLook::PaintCellStage(painter, cell, option.font, left, stage);

  // The game's facts, at the cell's right edge: what is not known leaves no empty line. The
  // stage's name is written only where no picture says it. The column is as wide as the longest
  // line of the list's rows, so that the facts of every row begin at the same place.
  int column = 0;
  const int rows = std::min(m_model->rowCount(), FACTS_ROWS_MEASURED);
  for (int row = 0; row < rows; ++row)
  {
    const QModelIndex other = m_model->index(row, 0);
    if (other.isValid() && m_model->GameAt(other))
      column = std::max(column, HomeLook::CellFactsWidth(option.font, FactsOf(other)));
  }
  right = HomeLook::PaintCellFacts(painter, cell, option.font, left, right, FactsOf(index),
                                   HomeLook::CellPlayersLeast(option.font, tr("vs.")), column);

  // The players: each one's portrait over the name, "vs." between them. Without portraits the
  // names stand alone, on the panel's middle.
  std::vector<HomeLook::CellPlayer> players;
  for (size_t i = 0; i < game->players.size(); ++i)
  {
    HomeLook::CellPlayer player;
    player.name = WatchListModel::ShownName(game->players[i]);
    if (i < game->fighters.size())
      player.face = m_art->Face(game->fighters[i]);
    players.push_back(std::move(player));
  }
  if (players.empty())
  {
    HomeLook::CellPlayer nobody;
    nobody.name = QStringLiteral("?");
    players.push_back(std::move(nobody));
  }
  HomeLook::PaintCellPlayers(painter, cell, option.font, left, right, players, tr("vs."));

  painter->restore();
}