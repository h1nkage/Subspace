// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/LadderDialog.h"

#include <chrono>
#include <optional>
#include <vector>

#include <QApplication>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFont>
#include <QHeaderView>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QShowEvent>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <picojson.h>

#include "Common/Config/Config.h"
#include "Common/HttpRequest.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/SafeJson.h"
#include "DolphinQt/Account/AvatarArt.h"
#include "DolphinQt/NetPlay/MatchDialog.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"

namespace
{
constexpr size_t FORMER_NAMES_SHOWN = 10;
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
    QStyleOptionViewItem item(option);
    initStyleOption(&item, index);
    const QWidget* const table = option.widget;
    const QStyle* const style = table ? table->style() : QApplication::style();
    const QRect place = style->subElementRect(QStyle::SE_ItemViewItemDecoration, &item, table);
    AvatarArt::Instance()->Paint(painter, place.topLeft(), index.data(AVATAR_ROLE).toInt(),
                                 table ? table->window()->palette() : option.palette);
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

QString SeasonTitle(const std::string& season)
{
  QString text = QString::fromStdString(season).replace(QLatin1Char('-'), QLatin1Char(' '));
  if (!text.isEmpty())
    text[0] = text[0].toUpper();
  return QObject::tr("%1 Season").arg(text);
}

QString FormerlyText(const std::vector<QString>& names)
{
  if (names.empty())
    return {};
  if (names.size() > FORMER_NAMES_SHOWN)
    return QObject::tr("Formerly: %1 ... %2").arg(names.front(), names.back());
  QStringList list;
  for (const QString& name : names)
    list.append(name);
  return QObject::tr("Formerly: %1").arg(list.join(QStringLiteral(", ")));
}

double NumberOf(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<double>() ? it->second.get<double>() : 0.0;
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

  m_table = new QTableWidget(0, 5);
  m_table->setHorizontalHeaderLabels(
      {QString(), tr("Name"), tr("Elo"), tr("GXE"), tr("Glicko-1")});
  m_table->verticalHeader()->setVisible(false);
  m_table->setSelectionMode(QAbstractItemView::NoSelection);
  m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_table->setFocusPolicy(Qt::NoFocus);
  m_table->setAlternatingRowColors(true);
  m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
  m_table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
  m_table->setItemDelegateForColumn(1, new NameDelegate(m_table));
  m_table->verticalHeader()->setDefaultSectionSize(AvatarArt::SIDE + 1 + 2 * AVATAR_PAD);
  connect(AvatarArt::Instance(), &AvatarArt::Loaded, m_table->viewport(),
          qOverload<>(&QWidget::update));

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
  resize(520, 640);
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
  picojson::value value;
  if (!Orca::Json::ParseJson(body, &value) || !value.is<picojson::object>())
  {
    Failed(site);
    return;
  }
  m_loading = false;
  const picojson::object& root = value.get<picojson::object>();
  const auto season = root.find("season");
  m_season->setText(season != root.end() && season->second.is<std::string>() ?
                        SeasonTitle(season->second.get<std::string>()) :
                        QString());
  m_table->setRowCount(0);
  const auto players = root.find("players");
  if (players != root.end() && players->second.is<picojson::array>())
  {
    for (const picojson::value& entry : players->second.get<picojson::array>())
    {
      if (!entry.is<picojson::object>())
        continue;
      const picojson::object& player = entry.get<picojson::object>();
      const auto name = player.find("name");
      if (name == player.end() || !name->second.is<std::string>())
        continue;
      double glicko_r = 0.0;
      double glicko_rd = 0.0;
      if (const auto glicko = player.find("glicko");
          glicko != player.end() && glicko->second.is<picojson::object>())
      {
        glicko_r = NumberOf(glicko->second.get<picojson::object>(), "r");
        glicko_rd = NumberOf(glicko->second.get<picojson::object>(), "rd");
      }
      std::vector<QString> former;
      if (const auto formerly = player.find("formerly");
          formerly != player.end() && formerly->second.is<picojson::array>())
      {
        for (const picojson::value& old : formerly->second.get<picojson::array>())
        {
          if (old.is<std::string>())
            former.push_back(QString::fromStdString(old.get<std::string>()));
        }
      }
      const int row = m_table->rowCount();
      m_table->insertRow(row);
      m_table->setItem(row, 0,
                       Cell(QString::number(static_cast<int>(NumberOf(player, "rank"))),
                            Qt::AlignRight | Qt::AlignVCenter));
      QTableWidgetItem* name_cell = Cell(QString::fromStdString(name->second.get<std::string>()));
      // A server of before sends none: .000, as everywhere else.
      const double avatar = NumberOf(player, "avatar");
      name_cell->setData(AVATAR_ROLE,
                         avatar >= 0.0 && avatar <= Orca::Account::AVATAR_EXTRA ?
                             Orca::Account::AvatarOrDefault(static_cast<int>(avatar)) :
                             Orca::Account::AVATAR_DEFAULT);
      QFont bold = name_cell->font();
      bold.setBold(true);
      name_cell->setFont(bold);
      if (!former.empty())
      {
        name_cell->setToolTip(FormerlyText(former));
        QFont underlined = bold;
        underlined.setUnderline(true);
        name_cell->setFont(underlined);
      }
      m_table->setItem(row, 1, name_cell);
      m_table->setItem(row, 2, Cell(QString::number(static_cast<int>(NumberOf(player, "elo")))));
      m_table->setItem(row, 3, Cell(QStringLiteral("%1%").arg(NumberOf(player, "gxe"), 0, 'f', 1)));
      m_table->setItem(row, 4, Cell(QStringLiteral("%1 %2 %3")
                                        .arg(static_cast<int>(glicko_r))
                                        .arg(QChar(0x00B1))
                                        .arg(static_cast<int>(glicko_rd))));
    }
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
