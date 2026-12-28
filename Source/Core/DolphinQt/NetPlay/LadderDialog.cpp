// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/LadderDialog.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

#include <QApplication>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFont>
#include <QFontInfo>
#include <QFontMetrics>
#include <QHeaderView>
#include <QLabel>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QShowEvent>
#include <QStringList>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "Common/Config/Config.h"
#include "Common/HttpRequest.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/Games/Brawl/LadderList.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/NetPlay/MatchDialog.h"
#include "DolphinQt/NetPlay/WatchRowDelegate.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"

namespace Ladder = Orca::UX::LadderList;

namespace
{
enum Column
{
  RANK,
  NAME,
  MOST_USED,
  ELO,
  GXE,
  GLICKO,
  COLUMNS,
};

constexpr int REFRESH_COOLDOWN_SECONDS = 10;
constexpr int AVATAR_ROLE = Qt::UserRole + 1;
constexpr int AVATAR_PAD = 4;

// The player's avatar left of the name, at its own size (AvatarArt draws it).
class NameDelegate final : public QStyledItemDelegate
{
public:
  using QStyledItemDelegate::QStyledItemDelegate;

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override
  {
    QStyledItemDelegate::paint(painter, option, index);
    // In a narrow window the picture ends with its cell: the table itself does not cut it there.
    painter->save();
    painter->setClipRect(option.rect, Qt::IntersectClip);
    QStyleOptionViewItem item(option);
    initStyleOption(&item, index);
    const QWidget* const table = option.widget;
    const QStyle* const style = table ? table->style() : QApplication::style();
    const QRect place = style->subElementRect(QStyle::SE_ItemViewItemDecoration, &item, table);
    AvatarArt::Instance()->Paint(painter, place.topLeft(), index.data(AVATAR_ROLE).toInt(),
                                 table ? table->window()->palette() : option.palette);
    painter->restore();
  }

protected:
  // The picture's place is kept free as an icon's is.
  void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override
  {
    QStyledItemDelegate::initStyleOption(option, index);
    option->features |= QStyleOptionViewItem::HasDecoration;
    // .076 is one row higher than the others.
    option->decorationSize = QSize(AvatarArt::SIDE, AvatarArt::SIDE + 1);
  }
};

// A player's most used fighters, the most used on the left. Without the disc's pictures their names,
// the most used on top.
class MostUsedDelegate final : public QStyledItemDelegate
{
public:
  MostUsedDelegate(const std::vector<Ladder::Player>* players, WatchArt* art, QObject* parent)
      : QStyledItemDelegate(parent), m_players(players), m_art(art)
  {
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override
  {
    QStyledItemDelegate::paint(painter, option, index);
    const auto row = static_cast<size_t>(index.row());
    // The first time the pictures are read the cell waits for them: no names that jump to pictures.
    if (row >= m_players->size() || (*m_players)[row].most_used.empty() || m_art->FirstLoading())
      return;
    const std::vector<Ladder::Fighter>& fighters = (*m_players)[row].most_used;
    std::vector<QPixmap> pictures;
    bool all = true;
    for (const Ladder::Fighter& fighter : fighters)
    {
      pictures.push_back(m_art->Stock(fighter.character, fighter.colour));
      all = all && !pictures.back().isNull();
    }
    painter->save();
    painter->setClipRect(option.rect, Qt::IntersectClip);
    if (all)
      PaintPictures(painter, option.rect, pictures);
    else
      PaintNames(painter, option, fighters);
    painter->restore();
  }

private:
  static void PaintPictures(QPainter* painter, const QRect& cell,
                            const std::vector<QPixmap>& pictures)
  {
    // On a display of 200 % each pixel is repeated and stays sharp; 125 % and 150 % are smoothed.
    const double ratio = painter->device()->devicePixelRatioF();
    painter->setRenderHint(QPainter::SmoothPixmapTransform, ratio != std::floor(ratio));
    const int top = cell.top() + (cell.height() - Ladder::STOCK_SIDE) / 2;
    int place = 0;
    for (const QPixmap& picture : pictures)
    {
      painter->drawPixmap(QRect(cell.left() + Ladder::StockLeft(place++), top, Ladder::STOCK_SIDE,
                                Ladder::STOCK_SIDE),
                          picture);
    }
  }

  static void PaintNames(QPainter* painter, const QStyleOptionViewItem& option,
                         const std::vector<Ladder::Fighter>& fighters)
  {
    const QRect room = option.rect.adjusted(Ladder::STOCK_PAD, 0, -Ladder::STOCK_PAD, 0);
    const int own = QFontMetrics(option.font).height();
    const Ladder::NameLines lines =
        Ladder::PlaceNames(room.height(), own, static_cast<int>(fighters.size()));
    // With large letters (a setting of Windows) three lines are higher than the row: smaller ones.
    QFont font = option.font;
    if (lines.height < own)
      font.setPixelSize(std::max(1, QFontInfo(font).pixelSize() * lines.height / own));
    const QFontMetrics metrics(font);
    int top = room.top() + lines.top;
    painter->setFont(font);
    painter->setPen(option.palette.color(QPalette::Text));
    for (const Ladder::Fighter& fighter : fighters)
    {
      const QString name =
          QString::fromStdString(Orca::UX::ReplayInfo::FighterName(fighter.character));
      painter->drawText(QRect(room.left(), top, room.width(), lines.height),
                        Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine,
                        metrics.elidedText(name, Qt::ElideRight, room.width()));
      top += lines.height;
    }
  }

  const std::vector<Ladder::Player>* const m_players;
  WatchArt* const m_art;
};

// Each fighter's name and number of games, one below the other.
QString MostUsedText(const std::vector<Ladder::Fighter>& fighters)
{
  QStringList lines;
  for (const Ladder::Fighter& fighter : fighters)
  {
    const QString name =
        QString::fromStdString(Orca::UX::ReplayInfo::FighterName(fighter.character));
    lines.append(fighter.games == 1 ? QObject::tr("%1: 1 game").arg(name) :
                                      QObject::tr("%1: %2 games").arg(name).arg(fighter.games));
  }
  return lines.join(QLatin1Char('\n'));
}

QString SeasonTitle(const std::string& season)
{
  QString text = QString::fromStdString(season).replace(QLatin1Char('-'), QLatin1Char(' '));
  if (!text.isEmpty())
    text[0] = text[0].toUpper();
  return QObject::tr("%1 Season").arg(text);
}

QTableWidgetItem* Cell(const QString& text, Qt::Alignment alignment = Qt::AlignLeft | Qt::AlignVCenter)
{
  auto* item = new QTableWidgetItem(text);
  item->setFlags(Qt::ItemIsEnabled);
  item->setTextAlignment(alignment);
  return item;
}
}

LadderDialog::LadderDialog(QWidget* parent) : QDialog(parent)
{
  setWindowTitle(tr("Ladder"));

  m_title = new QLabel(tr("Subspace Ranked Ladder"));
  QFont title_font = m_title->font();
  title_font.setPointSizeF(title_font.pointSizeF() * 1.5);
  title_font.setBold(true);
  m_title->setFont(title_font);
  m_season = new QLabel;

  m_table = new QTableWidget(0, COLUMNS);
  m_table->setHorizontalHeaderLabels(
      {QString(), tr("Name"), tr("Most Used"), tr("Elo"), tr("GXE"), tr("Glicko-1")});
  m_table->verticalHeader()->setVisible(false);
  m_table->setSelectionMode(QAbstractItemView::NoSelection);
  m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_table->setFocusPolicy(Qt::NoFocus);
  m_table->setAlternatingRowColors(true);
  m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  m_table->horizontalHeader()->setSectionResizeMode(NAME, QHeaderView::Stretch);
  m_table->horizontalHeader()->setSectionResizeMode(MOST_USED, QHeaderView::Fixed);
  m_table->horizontalHeader()->resizeSection(MOST_USED, Ladder::MOST_USED_WIDTH);
  m_table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
  m_table->setItemDelegateForColumn(NAME, new NameDelegate(m_table));
  m_art = new WatchArt(this);
  m_table->setItemDelegateForColumn(MOST_USED, new MostUsedDelegate(&m_players, m_art, m_table));
  m_table->verticalHeader()->setDefaultSectionSize(AvatarArt::SIDE + 1 + 2 * AVATAR_PAD);
  connect(AvatarArt::Instance(), &AvatarArt::Loaded, m_table->viewport(),
          qOverload<>(&QWidget::update));
  connect(m_art, &WatchArt::Loaded, m_table->viewport(), qOverload<>(&QWidget::update));
  connect(m_art, &WatchArt::NotLoaded, m_table->viewport(), qOverload<>(&QWidget::update));

  m_status = new QLabel;
  m_status->setWordWrap(true);
  m_status->setAlignment(Qt::AlignCenter);

  auto* buttons = new QDialogButtonBox;
  m_refresh = buttons->addButton(tr("Refresh"), QDialogButtonBox::ActionRole);
  m_browser = buttons->addButton(tr("Open in Browser"), QDialogButtonBox::ActionRole);
  buttons->addButton(QDialogButtonBox::Close);
  connect(m_refresh, &QPushButton::clicked, this, &LadderDialog::Refresh);
  connect(m_browser, &QPushButton::clicked, this, [this] {
    const std::string site =
        MatchServerSite(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER));
    QDesktopServices::openUrl(QUrl(QString::fromStdString(site + "/ladder")));
  });
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  m_cooldown = new QTimer(this);
  m_cooldown->setInterval(1000);
  connect(m_cooldown, &QTimer::timeout, this, &LadderDialog::Tick);

  auto* layout = new QVBoxLayout;
  layout->addWidget(m_title);
  layout->addWidget(m_season);
  layout->addWidget(m_table, 1);
  layout->addWidget(m_status);
  layout->addWidget(buttons);
  setLayout(layout);
  resize(640, 640);
}

LadderDialog::~LadderDialog()
{
  m_closing = true;
  if (m_worker.joinable())
    m_worker.join();
}

void LadderDialog::showEvent(QShowEvent* event)
{
  QDialog::showEvent(event);
  if (!event->spontaneous())
    Refresh();
}

void LadderDialog::Refresh()
{
  AvatarArt::Instance()->Load();
  m_art->Load();
  const auto now = std::chrono::steady_clock::now();
  if (m_loading ||
      (m_loaded_once && now - m_last_load < std::chrono::seconds(REFRESH_COOLDOWN_SECONDS)))
  {
    return;
  }
  if (m_worker.joinable())
    m_worker.join();
  m_loading = true;
  m_loaded_once = true;
  m_last_load = now;
  m_cooldown_left = REFRESH_COOLDOWN_SECONDS;
  m_refresh->setEnabled(false);
  m_refresh->setText(tr("Refresh (%1)").arg(m_cooldown_left));
  m_cooldown->start();
  m_site = MatchServerSite(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER));
  m_status->setText(tr("Loading..."));
  m_status->setVisible(true);
  m_worker = std::thread(&LadderDialog::Fetch, this, m_site);
}

void LadderDialog::Tick()
{
  if (--m_cooldown_left > 0)
  {
    m_refresh->setText(tr("Refresh (%1)").arg(m_cooldown_left));
    return;
  }
  m_cooldown->stop();
  m_refresh->setText(tr("Refresh"));
  m_refresh->setEnabled(true);
}

void LadderDialog::Fetch(std::string site)
{
  Common::HttpRequest http(std::chrono::seconds(8));
  const Common::HttpRequest::Response response = http.Get(site + "/v1/ladder");
  if (m_closing)
    return;
  if (!response)
  {
    QueueOnObject(this, [this, site] { Failed(site); });
    return;
  }
  std::string body(response->begin(), response->end());
  QueueOnObject(this, [this, site, body = std::move(body)] { Show(site, body); });
}

void LadderDialog::Failed(const std::string& site)
{
  m_loading = false;
  m_status->setText(tr("Couldn't load the ladder from %1.").arg(QString::fromStdString(site)));
  m_status->setVisible(true);
}

void LadderDialog::Show(const std::string& site, const std::string& body)
{
  Ladder::List list;
  if (!Ladder::Parse(body, &list))
  {
    Failed(site);
    return;
  }
  m_loading = false;
  m_season->setText(list.season.empty() ? QString() : SeasonTitle(list.season));
  m_table->setRowCount(0);
  m_players = std::move(list.players);
  for (const Ladder::Player& player : m_players)
  {
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    m_table->setItem(row, RANK, Cell(QString::number(player.rank)));
    QTableWidgetItem* name_cell = Cell(QString::fromStdString(player.name));
    // A server of before sends none: .000, as everywhere else.
    name_cell->setData(AVATAR_ROLE, Orca::Account::AvatarOrDefault(player.avatar));
    QFont bold = name_cell->font();
    bold.setBold(true);
    name_cell->setFont(bold);
    m_table->setItem(row, NAME, name_cell);
    // Drawn by the delegate; the text is there as the tool tip and for a screen reader.
    QTableWidgetItem* most_used = Cell(QString());
    const QString used = MostUsedText(player.most_used);
    most_used->setToolTip(used);
    most_used->setData(Qt::AccessibleTextRole, used);
    m_table->setItem(row, MOST_USED, most_used);
    m_table->setItem(row, ELO, Cell(QString::number(player.elo)));
    m_table->setItem(row, GXE, Cell(QStringLiteral("%1%").arg(player.gxe, 0, 'f', 1)));
    m_table->setItem(row, GLICKO, Cell(QStringLiteral("%1 %2 %3")
                                           .arg(player.glicko_r)
                                           .arg(QChar(0x00B1))
                                           .arg(player.glicko_rd)));
  }
  if (m_table->rowCount() == 0)
  {
    m_status->setText(tr("No sets have been played yet for this season--YOU could be the first!"));
    m_status->setVisible(true);
  }
  else
  {
    m_status->clear();
    m_status->setVisible(false);
  }
}
