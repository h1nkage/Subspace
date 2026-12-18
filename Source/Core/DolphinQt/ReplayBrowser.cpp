// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ReplayBrowser.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#include <QApplication>
#include <QButtonGroup>
#include <QCalendarWidget>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDate>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QImage>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStyle>
#include <QTextCharFormat>
#include <QTabWidget>
#include <QTime>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidgetAction>

#include "Common/Config/Config.h"
#include "Common/StringUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/Games/Brawl/ReplayArt.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"
#include "DolphinQt/ReplayLaunch.h"

namespace
{
namespace Info = Orca::UX::ReplayInfo;
namespace Art = Orca::UX::ReplayArt;

constexpr int PAGE_SIZE = 20;
constexpr int STAGE_W = 64;
constexpr int STAGE_H = 50;
constexpr int LENGTH_W = 72;
constexpr int FILE_SEARCH_WIDTH = 320;
constexpr int PLAYER_GAP = 20;
constexpr int SIDE_GAP = 18;
constexpr int STOCK_ICON = 16;
constexpr int MOST_STOCK_ICONS = 3;
constexpr int CPU_STOCK_ICON = 4;
constexpr int LONGEST_GAME_SECONDS = 600;
constexpr int ICON = 24;
constexpr int RESCAN_MS = 1500;
constexpr int FRAMES_PER_SECOND = 60;
const QString ALL = QStringLiteral("All");
const QString FRIENDS = QStringLiteral("Friends");
const QString CASUAL = QStringLiteral("Casual");
const QString RANKED = QStringLiteral("Ranked");
const QString TOURNAMENT = QStringLiteral("Tournament");
constexpr const char* FOLDERS = "My Folders";
constexpr const char* OLD_FOLDERS = "Folders";
constexpr const char* ROW_NAME = "replayRow";
constexpr const char* SELECTED = "selected";
constexpr const char* FIRST_ROW = "firstRow";
constexpr const char* HOVER_COLOUR = "rgba(51, 153, 255, 56)";
constexpr const char* MODE_INDEX = "modes.txt";
constexpr const char* RENDERS_DIR = "Renders";
constexpr const char* CLIPS_DIR = "Clips";
constexpr int TOP_SPACING = 12;
constexpr int CHIP_ICON = 20;
constexpr int PICK_ICON = 32;
constexpr int CHARACTER_COLUMNS = 8;
constexpr int STAGE_COLUMNS = 5;
constexpr int MAX_SAME_CHARACTER = 4;
constexpr int FEWEST_PLAYERS = 2;
constexpr int COUNT_BUTTON_WIDTH = 36;
constexpr int OLDEST = 1;
constexpr int TRAINER_GROUP = 28;
constexpr std::array<int, 3> TRAINER_ICONS{28, 29, 30};

class Row final : public QFrame
{
public:
  Row(std::function<void(Qt::KeyboardModifiers)> click, std::function<void()> open,
      std::function<void(const QPoint&)> menu, QWidget* parent)
      : QFrame(parent), m_click(std::move(click)), m_open(std::move(open)),
        m_menu(std::move(menu))
  {
    setObjectName(QString::fromLatin1(ROW_NAME));
    setAttribute(Qt::WA_Hover);
  }

protected:
  void mousePressEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::LeftButton)
      m_click(event->modifiers());
    QFrame::mousePressEvent(event);
  }
  void mouseDoubleClickEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::LeftButton)
      m_open();
  }
  void contextMenuEvent(QContextMenuEvent* event) override { m_menu(event->globalPos()); }

private:
  std::function<void(Qt::KeyboardModifiers)> m_click;
  std::function<void()> m_open;
  std::function<void(const QPoint&)> m_menu;
};

std::filesystem::path Root()
{
  return StringToPath(Orca::UX::ReplayCapture::ReplayFolder());
}

std::filesystem::path FolderPath(const QString& folder)
{
  return Root() / FOLDERS / StringToPath(folder.toStdString());
}

void MakeFolders()
{
  const std::filesystem::path root = Root();
  std::error_code ec;
  std::filesystem::create_directories(root / "Friends", ec);
  std::filesystem::create_directories(root / "Anyone" / "Casual", ec);
  std::filesystem::create_directories(root / "Anyone" / "Ranked", ec);
  std::filesystem::create_directories(root / "Tournament", ec);
  if (std::filesystem::is_directory(root / OLD_FOLDERS, ec) &&
      !std::filesystem::exists(root / FOLDERS, ec))
  {
    std::filesystem::rename(root / OLD_FOLDERS, root / FOLDERS, ec);
  }
  ec.clear();
  std::filesystem::create_directories(root / FOLDERS, ec);
}

std::vector<std::string> Parts(const std::filesystem::path& file)
{
  std::error_code ec;
  const std::filesystem::path relative = std::filesystem::relative(file, Root(), ec);
  std::vector<std::string> parts;
  if (ec)
    return parts;
  for (const std::filesystem::path& part : relative)
    parts.push_back(PathToString(part));
  return parts;
}

QString ModeOf(const std::filesystem::path& file)
{
  const std::vector<std::string> parts = Parts(file);
  if (parts.empty())
    return FRIENDS;
  if (parts[0] == FOLDERS)
    return {};
  if (parts[0] == "Tournament")
    return TOURNAMENT;
  if (parts[0] == "Anyone" && parts.size() > 1)
    return parts[1] == "Ranked" ? RANKED : CASUAL;
  return FRIENDS;
}

QString FolderOf(const std::filesystem::path& file)
{
  const std::vector<std::string> parts = Parts(file);
  if (parts.size() < 3 || parts[0] != FOLDERS)
    return {};
  return QString::fromStdString(parts[1]);
}

QString ModeName(int code)
{
  switch (code)
  {
  case 1:
    return FRIENDS;
  case 2:
    return CASUAL;
  case 3:
    return RANKED;
  case 4:
    return TOURNAMENT;
  default:
    return {};
  }
}

bool KnownMode(const QString& mode)
{
  return mode == FRIENDS || mode == CASUAL || mode == RANKED || mode == TOURNAMENT;
}

int GroupOf(int character)
{
  const int number = Info::IconNumber(character);
  const bool trainer =
      std::find(TRAINER_ICONS.begin(), TRAINER_ICONS.end(), number) != TRAINER_ICONS.end();
  return trainer ? TRAINER_GROUP : number;
}

QString OutlineColour(const QWidget* widget)
{
  constexpr int DARK_BELOW = 128;
  return widget->palette().color(QPalette::Window).lightness() < DARK_BELOW ?
             QStringLiteral("white") :
             QStringLiteral("black");
}

QIcon CalendarIcon(const QColor& ink)
{
  constexpr int SIZE = 40;
  QPixmap pixmap(SIZE, SIZE);
  pixmap.fill(Qt::transparent);
  QPainter painter(&pixmap);
  painter.setRenderHint(QPainter::Antialiasing);
  const QRectF page(5, 8, 30, 28);
  painter.setPen(QPen(ink, 2.5));
  painter.setBrush(Qt::NoBrush);
  painter.drawRoundedRect(page, 3, 3);
  painter.fillRect(QRectF(page.left(), page.top(), page.width(), 7), ink);
  painter.setPen(QPen(ink, 3, Qt::SolidLine, Qt::RoundCap));
  painter.drawLine(QPointF(13, 4), QPointF(13, 11));
  painter.drawLine(QPointF(27, 4), QPointF(27, 11));
  painter.setPen(Qt::NoPen);
  painter.setBrush(ink);
  for (int row = 0; row < 3; ++row)
  {
    for (int column = 0; column < 4; ++column)
      painter.drawRect(QRectF(9 + column * 6.0, 19 + row * 5.0, 3.5, 3));
  }
  painter.end();
  pixmap.setDevicePixelRatio(2);
  return QIcon(pixmap);
}

QDate DateOf(s64 seconds)
{
  return QDateTime(QDate(2000, 1, 1), QTime(0, 0)).addSecs(seconds).date();
}

std::filesystem::path UsualDir(const ReplayBrowser::Entry& entry)
{
  std::filesystem::path dir = Root();
  if (entry.mode == FRIENDS)
    dir /= "Friends";
  else if (entry.mode == CASUAL)
    dir = dir / "Anyone" / "Casual";
  else if (entry.mode == RANKED)
    dir = dir / "Anyone" / "Ranked";
  else if (entry.mode == TOURNAMENT)
    dir /= "Tournament";
  const QDate date = DateOf(entry.seconds);
  return dir / QStringLiteral("%1").arg(date.year(), 4, 10, QLatin1Char('0')).toStdString() /
         QStringLiteral("%1").arg(date.month(), 2, 10, QLatin1Char('0')).toStdString();
}

std::optional<std::filesystem::path> MoveInto(const std::string& path,
                                              const std::filesystem::path& dir)
{
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::filesystem::path source = StringToPath(path);
  const std::filesystem::path stem = source.stem();
  const std::filesystem::path extension = source.extension();
  std::filesystem::path target = dir / source.filename();
  for (int n = 2; std::filesystem::exists(target, ec) && n < 1000; ++n)
  {
    target = dir / StringToPath(PathToString(stem) + "-" + std::to_string(n) +
                                PathToString(extension));
  }
  if (std::filesystem::exists(target, ec))
    return std::nullopt;
  std::filesystem::rename(source, target, ec);
  if (ec)
    return std::nullopt;
  return target;
}

std::map<QString, QString> ReadModes(const std::filesystem::path& dir)
{
  std::map<QString, QString> modes;
  QFile file(QString::fromStdString(PathToString(dir / MODE_INDEX)));
  if (!file.open(QIODevice::ReadOnly))
    return modes;
  const QStringList lines =
      QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
  for (const QString& line : lines)
  {
    const qsizetype tab = line.indexOf(QLatin1Char('\t'));
    if (tab > 0)
      modes[line.left(tab)] = line.mid(tab + 1).trimmed();
  }
  return modes;
}

void WriteModes(const std::filesystem::path& dir, const std::map<QString, QString>& modes)
{
  const std::filesystem::path index = dir / MODE_INDEX;
  std::error_code ec;
  QByteArray text;
  for (const auto& line : modes)
  {
    if (!std::filesystem::exists(dir / StringToPath(line.first.toStdString()), ec))
      continue;
    text += line.first.toUtf8();
    text += '\t';
    text += line.second.toUtf8();
    text += '\n';
  }
  if (text.isEmpty())
  {
    std::filesystem::remove(index, ec);
    return;
  }
  QFile file(QString::fromStdString(PathToString(index)));
  if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    file.write(text);
}

void PruneModes(const QString& folder)
{
  const std::filesystem::path dir = FolderPath(folder);
  WriteModes(dir, ReadModes(dir));
}

QString NameProblem(const QString& name)
{
  if (name.isEmpty())
    return QObject::tr("Type a name for the folder.");
  if (name.contains(QRegularExpression(QStringLiteral("[<>:\"/\\\\|?*\\x00-\\x1F]"))))
    return QObject::tr("A name can't contain any of these characters: < > : \" / \\ | ? *");
  if (name.endsWith(QLatin1Char('.')) || name.endsWith(QLatin1Char(' ')))
    return QObject::tr("A name can't end with a dot or a space.");
  static const QRegularExpression reserved(QStringLiteral("^(CON|PRN|AUX|NUL|COM\\d|LPT\\d)$"),
                                           QRegularExpression::CaseInsensitiveOption);
  if (reserved.match(name).hasMatch())
    return QObject::tr("Windows doesn't allow that name.");
  return {};
}

QString DisplayName(const Info::Player& player)
{
  return player.cpu ? QObject::tr("CPU") : QString::fromStdString(player.name);
}

bool Quoted(const QString& term)
{
  return term.size() >= 2 && term.startsWith(QLatin1Char('"')) && term.endsWith(QLatin1Char('"'));
}

bool NameMatches(const Info::Player& player, const QString& term)
{
  if (!player.present)
    return false;
  const QString name = DisplayName(player);
  if (Quoted(term))
    return name.compare(term.mid(1, term.size() - 2).trimmed(), Qt::CaseInsensitive) == 0;
  return name.contains(term, Qt::CaseInsensitive);
}

QPixmap ToPixmap(const std::optional<Art::Image>& image)
{
  if (!image)
    return {};
  const QImage view(image->rgba.data(), image->width, image->height, image->width * 4,
                    QImage::Format_RGBA8888);
  return QPixmap::fromImage(view.copy());
}

QString Length(int frames)
{
  const int seconds = frames / FRAMES_PER_SECOND;
  return QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

QString When(s64 seconds)
{
  const QDateTime start(QDate(2000, 1, 1), QTime(0, 0));
  return QLocale().toString(start.addSecs(seconds), QLocale::ShortFormat);
}
}

bool ReplayBrowser::Videos() const
{
  return m_kind == Kind::Renders || m_kind == Kind::Clips;
}

QString ReplayBrowser::One() const
{
  return m_kind == Kind::Renders ? tr("render") : m_kind == Kind::Clips ? tr("clip") : tr("replay");
}

QString ReplayBrowser::Many() const
{
  return m_kind == Kind::Renders ? tr("renders") :
         m_kind == Kind::Clips   ? tr("clips") :
                                   tr("replays");
}

std::filesystem::path ReplayBrowser::Base() const
{
  if (m_kind == Kind::Renders)
    return Root() / RENDERS_DIR;
  if (m_kind == Kind::Clips)
    return Root() / CLIPS_DIR;
  return Root();
}

std::filesystem::path ReplayBrowser::FolderDir(const QString& folder) const
{
  return Videos() ? Base() / StringToPath(folder.toStdString()) : FolderPath(folder);
}

ReplayBrowser::ReplayBrowser(QWidget* parent, Kind kind)
    : QWidget(parent), m_kind(kind), m_mode(ALL)
{
  if (kind != Kind::Host)
  {
    BuildList();
    return;
  }
  ApplyRowStyle();
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(0, 0, 0, 0);
  auto* tabs = new QTabWidget;
  outer->addWidget(tabs);
  m_replays = new ReplayBrowser(nullptr, Kind::Replays);
  m_renders = new ReplayBrowser(nullptr, Kind::Renders);
  m_clips = new ReplayBrowser(nullptr, Kind::Clips);
  tabs->addTab(m_replays, tr("Replays"));
  tabs->addTab(m_renders, tr("Renders"));
  tabs->addTab(m_clips, tr("Clips"));
}

void ReplayBrowser::BuildList()
{
  m_inputs = this;
  auto* layout = new QVBoxLayout(m_inputs);
  m_top_holder = new QWidget;
  m_top = new QBoxLayout(QBoxLayout::LeftToRight, m_top_holder);
  m_top->setContentsMargins(0, 0, 0, 0);
  m_top->setSpacing(TOP_SPACING);
  m_mode_part = new QWidget;
  auto* mode_bar = new QHBoxLayout(m_mode_part);
  mode_bar->setContentsMargins(0, 0, 0, 0);
  mode_bar->addWidget(new QLabel(tr("Mode:")));
  m_modes = new QButtonGroup(this);
  m_modes->setExclusive(true);
  m_any_mode = nullptr;
  for (const QString& mode : {ALL, FRIENDS, CASUAL, RANKED, TOURNAMENT})
  {
    auto* button = new QPushButton(mode == ALL ? tr("Any") : mode);
    button->setCheckable(true);
    button->setChecked(mode == ALL);
    if (mode == ALL)
      m_any_mode = button;
    m_modes->addButton(button);
    mode_bar->addWidget(button);
    connect(button, &QPushButton::clicked, this, [this, mode] {
      m_mode = mode;
      m_page = 0;
      Rebuild();
    });
  }
  mode_bar->addStretch(1);
  m_top->addWidget(m_mode_part);

  m_count_part = new QWidget;
  auto* count_bar = new QHBoxLayout(m_count_part);
  count_bar->setContentsMargins(0, 0, 0, 0);
  count_bar->addWidget(new QLabel(tr("Player count:")));
  for (std::size_t i = 0; i < m_count_buttons.size(); ++i)
  {
    auto* button = new QPushButton(QString::number(static_cast<int>(i) + FEWEST_PLAYERS));
    button->setCheckable(true);
    button->setFixedWidth(COUNT_BUTTON_WIDTH);
    m_count_buttons[i] = button;
    count_bar->addWidget(button);
    connect(button, &QPushButton::clicked, this, [this] {
      m_page = 0;
      Rebuild();
    });
  }
  count_bar->addStretch(1);
  m_top->addWidget(m_count_part, 1);
  layout->addWidget(m_top_holder);

  auto* filter_bar = new QHBoxLayout;
  filter_bar->addWidget(new QLabel(tr("Player name(s):")));
  m_search = new QLineEdit;
  m_search->setPlaceholderText(tr("E.g. Hank, Dusty, etc."));
  m_search->setToolTip(tr("Shows replays that include every player listed. Separate names with "
                          "commas. Put a name in quotes to match it exactly."));
  m_search->setClearButtonEnabled(true);
  filter_bar->addWidget(m_search, 1);
  connect(m_search, &QLineEdit::textChanged, this, [this] {
    m_page = 0;
    Rebuild();
  });
  auto* characters = new QPushButton(tr("Characters"));
  m_character_menu = new QMenu(characters);
  characters->setMenu(m_character_menu);
  filter_bar->addWidget(new QLabel(tr("With:")));
  filter_bar->addWidget(characters);
  connect(m_character_menu, &QMenu::aboutToShow, this, &ReplayBrowser::FillCharacterMenu);
  auto* stages = new QPushButton(tr("Stages"));
  m_stage_menu = new QMenu(stages);
  stages->setMenu(m_stage_menu);
  filter_bar->addWidget(new QLabel(tr("On:")));
  filter_bar->addWidget(stages);
  connect(m_stage_menu, &QMenu::aboutToShow, this, &ReplayBrowser::FillStageMenu);
  m_dates_button = new QToolButton;
  m_dates_button->setIcon(CalendarIcon(palette().color(QPalette::ButtonText)));
  m_dates_button->setIconSize(QSize(20, 20));
  m_dates_button->setPopupMode(QToolButton::InstantPopup);
  m_dates_button->setToolTip(tr("Any date"));
  auto* dates_menu = new QMenu(m_dates_button);
  auto* dates_panel = new QWidget;
  auto* dates_layout = new QVBoxLayout(dates_panel);
  const QString hint_text =
      m_kind == Kind::Clips   ? tr("Select a date or range of dates to filter clips.") :
      m_kind == Kind::Renders ? tr("Select a date or range of dates to filter renders.") :
                                tr("Select a date or range of dates to filter replays.");
  auto* dates_hint = new QLabel(hint_text);
  dates_layout->addWidget(dates_hint);
  auto* typed_dates = new QHBoxLayout;
  typed_dates->addWidget(new QLabel(tr("From:")));
  m_date_from_box = new QLineEdit;
  m_date_from_box->setPlaceholderText(tr("mm/dd/yyyy"));
  m_date_from_box->setClearButtonEnabled(true);
  typed_dates->addWidget(m_date_from_box, 1);
  typed_dates->addWidget(new QLabel(tr("To:")));
  m_date_to_box = new QLineEdit;
  m_date_to_box->setPlaceholderText(tr("mm/dd/yyyy"));
  m_date_to_box->setClearButtonEnabled(true);
  typed_dates->addWidget(m_date_to_box, 1);
  dates_layout->addLayout(typed_dates);
  m_calendar = new QCalendarWidget;
  m_calendar->setGridVisible(true);
  m_calendar->setVerticalHeaderFormat(QCalendarWidget::NoVerticalHeader);
  const QSize calendar_size = m_calendar->sizeHint();
  QFont calendar_font = m_calendar->font();
  calendar_font.setPointSizeF(calendar_font.pointSizeF() * 2);
  m_calendar->setFont(calendar_font);
  m_calendar->setMinimumSize(calendar_size * 2);
  dates_layout->addWidget(m_calendar);
  auto* dates_action = new QWidgetAction(dates_menu);
  dates_action->setDefaultWidget(dates_panel);
  dates_menu->addAction(dates_action);
  m_dates_button->setMenu(dates_menu);
  connect(dates_menu, &QMenu::aboutToShow, this, &ReplayBrowser::PaintCalendar);
  connect(m_calendar, &QCalendarWidget::clicked, this, &ReplayBrowser::PickDate);
  connect(m_date_from_box, &QLineEdit::textChanged, this, &ReplayBrowser::TypedDates);
  connect(m_date_to_box, &QLineEdit::textChanged, this, &ReplayBrowser::TypedDates);
  layout->addLayout(filter_bar);

  auto* folder_bar = new QHBoxLayout;
  folder_bar->addWidget(new QLabel(tr("Current folder:")));
  m_folder_box = new QComboBox;
  m_folder_box->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  m_folder_box->setMinimumContentsLength(18);
  folder_bar->addWidget(m_folder_box);
  connect(m_folder_box, &QComboBox::activated, this, [this](int index) {
    m_folder = m_folder_box->itemData(index).toString();
    m_page = 0;
    Rebuild();
  });
  m_folder_menu = new QPushButton(tr("Folder options"));
  auto* folder_actions = new QMenu(m_folder_menu);
  folder_actions->addAction(tr("New..."), this, [this] { NewFolder({}); });
  folder_actions->addAction(tr("Open"), this, &ReplayBrowser::OpenFolder);
  QAction* rename_folder =
      folder_actions->addAction(tr("Rename"), this, &ReplayBrowser::RenameFolder);
  QAction* delete_folder =
      folder_actions->addAction(tr("Delete"), this, &ReplayBrowser::DeleteFolder);
  connect(folder_actions, &QMenu::aboutToShow, this, [this, rename_folder, delete_folder] {
    rename_folder->setEnabled(!m_folder.isEmpty());
    delete_folder->setEnabled(!m_folder.isEmpty());
  });
  m_folder_menu->setMenu(folder_actions);
  folder_bar->addWidget(m_folder_menu);
  folder_bar->addWidget(new QLabel(tr("File name:")));
  m_file_search = new QLineEdit;
  m_file_search->setPlaceholderText(tr("E.g. Hank(Wario)-Dusty(Mario)-12-17-2026-2229"));
  m_file_search->setToolTip(Videos() ?
                                tr("Shows videos whose file name contains every word typed.") :
                                tr("Shows replays whose file name contains every word typed."));
  m_file_search->setClearButtonEnabled(true);
  m_file_search->setMinimumWidth(FILE_SEARCH_WIDTH);
  folder_bar->addWidget(m_file_search);
  connect(m_file_search, &QLineEdit::textChanged, this, [this] {
    m_page = 0;
    Rebuild();
  });
  folder_bar->addStretch(1);
  folder_bar->addWidget(new QLabel(tr("Date(s):")));
  folder_bar->addWidget(m_dates_button);
  folder_bar->addSpacing(12);
  folder_bar->addWidget(new QLabel(tr("Sort by:")));
  m_sort = new QComboBox;
  m_sort->addItem(tr("Newest"));
  m_sort->addItem(tr("Oldest"));
  folder_bar->addWidget(m_sort);
  connect(m_sort, &QComboBox::activated, this, [this] {
    m_page = 0;
    Rebuild();
  });
  layout->addLayout(folder_bar);

  m_chip_bar = new QWidget;
  m_chips = new QHBoxLayout(m_chip_bar);
  m_chips->setContentsMargins(0, 0, 0, 0);
  layout->addWidget(m_chip_bar);
  m_chip_bar->hide();

  auto* scroll = new QScrollArea;
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  auto* list = new QWidget;
  m_rows = new QVBoxLayout(list);
  m_rows->setContentsMargins(0, 0, 0, 0);
  m_rows->setSpacing(0);
  scroll->setWidget(list);
  layout->addWidget(scroll, 1);

  auto* pager = new QHBoxLayout;
  m_status = new QLabel;
  m_prev = new QPushButton(tr("Previous"));
  m_next = new QPushButton(tr("Next"));
  m_page_label = new QLabel;
  pager->addWidget(m_status, 1);
  pager->addWidget(m_prev);
  pager->addWidget(m_page_label);
  pager->addWidget(m_next);
  layout->addLayout(pager);
  connect(m_prev, &QPushButton::clicked, this, [this] {
    m_page = std::max(0, m_page - 1);
    Rebuild();
  });
  connect(m_next, &QPushButton::clicked, this, [this] {
    ++m_page;
    Rebuild();
  });

  m_watcher = new QFileSystemWatcher(this);
  m_rescan = new QTimer(this);
  m_rescan->setSingleShot(true);
  m_rescan->setInterval(RESCAN_MS);
  connect(m_rescan, &QTimer::timeout, this, [this] {
    if (isVisible())
      Scan();
    else
      m_dirty = true;
  });
  connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_rescan->start(); });
  FillFolderBox();
  FillCharacterMenu();
  FillStageMenu();
}

void ReplayBrowser::resizeEvent(QResizeEvent* event)
{
  QWidget::resizeEvent(event);
  if (m_kind != Kind::Host)
    ArrangeTop();
}

bool ReplayBrowser::eventFilter(QObject* watched, QEvent* event)
{
  if (watched == m_inputs && event->type() == QEvent::Resize)
    ArrangeTop();
  return QWidget::eventFilter(watched, event);
}

void ReplayBrowser::ArrangeTop()
{
  if (m_kind == Kind::Host)
    return;
  m_top_holder->setMinimumWidth(std::max(m_mode_part->minimumSizeHint().width(),
                                         m_count_part->minimumSizeHint().width()));
  const QMargins margins = m_inputs->layout()->contentsMargins();
  const int room = m_inputs->width() - margins.left() - margins.right();
  const int needed =
      m_mode_part->sizeHint().width() + m_count_part->sizeHint().width() + m_top->spacing();
  const QBoxLayout::Direction direction =
      needed > room ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight;
  if (m_top->direction() != direction)
    m_top->setDirection(direction);
}

void ReplayBrowser::SetPlayAllowed(std::function<bool()> allowed)
{
  if (m_kind == Kind::Host)
    m_replays->SetPlayAllowed(allowed);
  m_play_allowed = std::move(allowed);
}

void ReplayBrowser::showEvent(QShowEvent* event)
{
  QWidget::showEvent(event);
  if (m_dirty && m_kind != Kind::Host)
    Scan();
}

void ReplayBrowser::Refresh()
{
  if (m_kind != Kind::Host)
  {
    Scan();
    return;
  }
  m_replays->Refresh();
  m_renders->Refresh();
  m_clips->Refresh();
}

void ReplayBrowser::Scan()
{
  m_dirty = false;
  MakeFolders();
  const int generation = ++m_generation;
  const bool want_art = !m_art_ready;
  m_status->setText(tr("Loading %1...").arg(Many()));
  QPointer<ReplayBrowser> self(this);
  const bool videos = Videos();
  const std::filesystem::path base = Base();
  std::thread([self, generation, want_art, videos, base] {
    bool art = false;
    if (want_art)
    {
      if (const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc())
        art = Art::Load(*disc);
    }
    std::vector<Entry> entries;
    const auto count_players = [](Entry* entry) {
      for (std::size_t port = 0; port < entry->info.players.size(); ++port)
      {
        if (!entry->info.players[port].present)
          continue;
        entry->groups[port] = GroupOf(entry->info.players[port].character);
        ++entry->player_count;
      }
      entry->stage_frame = Info::StageFrame(entry->info.stage);
    };
    const auto file_seconds = [](const std::string& path) {
      const QDateTime modified = QFileInfo(QString::fromStdString(path)).lastModified();
      return static_cast<s64>(QDateTime(QDate(2000, 1, 1), QTime(0, 0)).secsTo(modified));
    };
    if (videos)
    {
      QStringList video_dirs;
      QStringList video_folders;
      std::error_code video_ec;
      std::filesystem::create_directories(base, video_ec);
      video_dirs.push_back(QString::fromStdString(PathToString(base)));
      std::vector<std::pair<std::filesystem::path, QString>> places{{base, QString()}};
      for (auto it = std::filesystem::directory_iterator(base, video_ec);
           !video_ec && it != std::filesystem::directory_iterator(); it.increment(video_ec))
      {
        std::error_code entry_ec;
        if (!it->is_directory(entry_ec))
          continue;
        const QString folder = QString::fromStdString(PathToString(it->path().filename()));
        video_folders.push_back(folder);
        video_dirs.push_back(QString::fromStdString(PathToString(it->path())));
        places.emplace_back(it->path(), folder);
      }
      video_folders.sort(Qt::CaseInsensitive);
      for (const auto& [place, folder] : places)
      {
        std::error_code place_ec;
        for (auto it = std::filesystem::directory_iterator(place, place_ec);
             !place_ec && it != std::filesystem::directory_iterator(); it.increment(place_ec))
        {
          std::error_code entry_ec;
          if (it->is_directory(entry_ec) || it->path().extension() != ".mp4")
            continue;
          Entry entry;
          entry.path = PathToString(it->path());
          entry.video = true;
          entry.folder = folder;
          entry.bytes = static_cast<s64>(it->file_size(entry_ec));
          entry.seconds = file_seconds(entry.path);
          std::optional<Orca::UX::ReplayVideoInfo::VideoInfo> video;
          if (const std::optional<std::string> tag =
                  Orca::UX::ReplayVideoInfo::ReadTag(entry.path))
          {
            video = Orca::UX::ReplayVideoInfo::Parse(*tag);
          }
          if (video)
          {
            entry.info = video->match;
            entry.mode = QString::fromStdString(video->mode);
            entry.render = video->render;
            entry.from_frame = video->from_frame;
            entry.to_frame = video->to_frame;
            entry.height = video->height;
            count_players(&entry);
            if (entry.info.os_time != 0)
              entry.seconds = Info::SecondsSince2000(entry.info.os_time);
          }
          entries.push_back(std::move(entry));
        }
      }
      std::sort(entries.begin(), entries.end(),
                [](const Entry& a, const Entry& b) { return a.seconds > b.seconds; });
      QMetaObject::invokeMethod(
          qApp,
          [self, generation, entries = std::move(entries), video_dirs = std::move(video_dirs),
           video_folders = std::move(video_folders), want_art, art]() mutable {
            if (self)
            {
              self->OnScanned(generation, std::move(entries), std::move(video_dirs),
                              std::move(video_folders), want_art && art);
            }
          },
          Qt::QueuedConnection);
      return;
    }
    std::map<QString, std::map<QString, QString>> indexes;
    QStringList dirs;
    QStringList folders;
    const std::filesystem::path root = Root();
    std::error_code ec;
    dirs.push_back(QString::fromStdString(PathToString(root)));
    for (auto it = std::filesystem::directory_iterator(root / FOLDERS, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
    {
      std::error_code entry_ec;
      if (it->is_directory(entry_ec))
        folders.push_back(QString::fromStdString(PathToString(it->path().filename())));
    }
    folders.sort(Qt::CaseInsensitive);
    ec.clear();
    for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    {
      std::error_code entry_ec;
      if (it->is_directory(entry_ec))
      {
        dirs.push_back(QString::fromStdString(PathToString(it->path())));
        continue;
      }
      if (it->path().extension() != ".sse")
        continue;
      Entry entry;
      entry.path = PathToString(it->path());
      entry.info = Info::Read(entry.path);
      const int code = entry.info.result ? entry.info.result->mode : 0;
      entry.mode_stored = code != 0;
      entry.mode = code != 0 ? ModeName(code) : ModeOf(it->path());
      entry.folder = FolderOf(it->path());
      if (!entry.mode_stored && !entry.folder.isEmpty())
      {
        auto index = indexes.find(entry.folder);
        if (index == indexes.end())
          index = indexes.emplace(entry.folder, ReadModes(FolderPath(entry.folder))).first;
        const auto line =
            index->second.find(QString::fromStdString(PathToString(it->path().filename())));
        if (line != index->second.end() && KnownMode(line->second))
          entry.mode = line->second;
      }
      if (entry.info.readable)
        count_players(&entry);
      if (entry.info.readable && entry.info.os_time != 0)
        entry.seconds = Info::SecondsSince2000(entry.info.os_time);
      else
        entry.seconds = file_seconds(entry.path);
      entries.push_back(std::move(entry));
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.seconds > b.seconds; });
    QMetaObject::invokeMethod(
        qApp,
        [self, generation, entries = std::move(entries), dirs = std::move(dirs),
         folders = std::move(folders), want_art, art]() mutable {
          if (self)
          {
            self->OnScanned(generation, std::move(entries), std::move(dirs), std::move(folders),
                            want_art && art);
          }
        },
        Qt::QueuedConnection);
  }).detach();
}

void ReplayBrowser::OnScanned(int generation, std::vector<Entry> entries, QStringList dirs,
                              QStringList folders, bool art)
{
  if (generation != m_generation)
    return;
  if (art)
  {
    m_art_ready = true;
    m_art.clear();
  }
  m_entries = std::move(entries);
  m_folders = std::move(folders);
  const QStringList watched = m_watcher->directories();
  if (!watched.isEmpty())
    m_watcher->removePaths(watched);
  if (!dirs.isEmpty())
    m_watcher->addPaths(dirs);
  FillFolderBox();
  Rebuild();
}

void ReplayBrowser::FillFolderBox()
{
  if (!m_folder.isEmpty() && !m_folders.contains(m_folder))
    m_folder.clear();
  {
    const QSignalBlocker blocker(m_folder_box);
    m_folder_box->clear();
    m_folder_box->addItem(m_kind == Kind::Renders ? tr("Renders") :
                          m_kind == Kind::Clips   ? tr("Clips") :
                                                    tr("Replays"),
                          QString());
    for (const QString& folder : m_folders)
      m_folder_box->addItem(folder, folder);
    m_folder_box->setCurrentIndex(std::max(0, m_folder_box->findData(m_folder)));
  }
  ArrangeTop();
}

QStringList ReplayBrowser::Terms() const
{
  QStringList terms;
  const QStringList typed = m_search->text().split(QLatin1Char(','), Qt::SkipEmptyParts);
  for (const QString& part : typed)
  {
    const QString term = part.trimmed();
    if (term.isEmpty() || (Quoted(term) && term.mid(1, term.size() - 2).trimmed().isEmpty()))
      continue;
    terms.push_back(term);
  }
  return terms;
}

std::set<int> ReplayBrowser::PlayerCounts() const
{
  std::set<int> counts;
  for (std::size_t i = 0; i < m_count_buttons.size(); ++i)
  {
    if (m_count_buttons[i]->isChecked())
      counts.insert(static_cast<int>(i) + FEWEST_PLAYERS);
  }
  return counts;
}

bool ReplayBrowser::Filtering() const
{
  return m_mode != ALL || !m_characters.empty() || !m_stages.empty() || DatesSet() ||
         !PlayerCounts().empty() || !Terms().isEmpty() ||
         (m_file_search && !m_file_search->text().trimmed().isEmpty());
}

bool ReplayBrowser::Matches(const Entry& entry, const QStringList& terms) const
{
  for (const QString& term : terms)
  {
    const bool found =
        std::any_of(entry.info.players.begin(), entry.info.players.end(),
                    [&term](const Info::Player& player) { return NameMatches(player, term); });
    if (!found)
      return false;
  }
  return true;
}

bool ReplayBrowser::MatchesCharacters(const Entry& entry, const QStringList& terms) const
{
  if (m_characters.empty())
    return true;
  std::map<int, int> picked;
  for (const int group : m_characters)
    ++picked[group];
  const bool line_up = std::any_of(picked.begin(), picked.end(),
                                   [](const auto& pick) { return pick.second > 1; });
  if (line_up)
  {
    const bool fits = entry.player_count >= static_cast<int>(m_characters.size());
    for (const auto& pick : picked)
    {
      if (!fits && pick.second < 2)
        continue;
      if (std::count(entry.groups.begin(), entry.groups.end(), pick.first) < pick.second)
        return false;
    }
  }
  if (terms.isEmpty())
  {
    return line_up || std::any_of(entry.groups.begin(), entry.groups.end(),
                                  [&picked](int group) { return picked.contains(group); });
  }
  int on_pick = 0;
  for (const QString& term : terms)
  {
    for (std::size_t port = 0; port < entry.groups.size(); ++port)
    {
      if (picked.contains(entry.groups[port]) && NameMatches(entry.info.players[port], term))
      {
        ++on_pick;
        break;
      }
    }
  }
  return on_pick >=
         std::min(static_cast<int>(terms.size()), static_cast<int>(m_characters.size()));
}

void ReplayBrowser::Rebuild()
{
  while (QLayoutItem* item = m_rows->takeAt(0))
  {
    if (QWidget* widget = item->widget())
      widget->deleteLater();
    delete item;
  }
  m_row_widgets.clear();
  ShowChips();
  const QStringList terms = Terms();
  const std::set<int> counts = PlayerCounts();
  const bool detail =
      !terms.isEmpty() || !counts.empty() || !m_characters.empty() || !m_stages.empty();
  const QStringList file_words =
      m_file_search ? m_file_search->text().split(QLatin1Char(' '), Qt::SkipEmptyParts) :
                      QStringList();
  std::vector<const Entry*> shown;
  m_shown.clear();
  for (const Entry& entry : m_entries)
  {
    if (m_mode != ALL && entry.mode != m_mode)
      continue;
    if (!m_folder.isEmpty() && entry.folder != m_folder)
      continue;
    if (DatesSet())
    {
      const QDate day = DateOf(entry.seconds);
      QDate low = m_date_from;
      QDate high = m_date_to;
      if (low.isValid() && high.isValid() && high < low)
        std::swap(low, high);
      if ((low.isValid() && day < low) || (high.isValid() && day > high))
        continue;
    }
    if (!file_words.isEmpty())
    {
      const QString file_name = QFileInfo(QString::fromStdString(entry.path)).completeBaseName();
      const bool named = std::all_of(file_words.begin(), file_words.end(),
                                     [&file_name](const QString& word) {
                                       return file_name.contains(word, Qt::CaseInsensitive);
                                     });
      if (!named)
        continue;
    }
    if (detail && !entry.info.readable)
      continue;
    if (!Matches(entry, terms))
      continue;
    if (!counts.empty() && !counts.contains(entry.player_count))
      continue;
    if (!m_stages.empty() && !m_stages.contains(entry.stage_frame))
      continue;
    if (!MatchesCharacters(entry, terms))
      continue;
    shown.push_back(&entry);
    m_shown.push_back(entry.path);
  }
  if (m_sort->currentIndex() == OLDEST)
  {
    std::reverse(shown.begin(), shown.end());
    std::reverse(m_shown.begin(), m_shown.end());
  }
  std::erase_if(m_selected, [this](const std::string& path) {
    return std::find(m_shown.begin(), m_shown.end(), path) == m_shown.end();
  });
  const int pages = std::max(1, (static_cast<int>(shown.size()) + PAGE_SIZE - 1) / PAGE_SIZE);
  m_page = std::clamp(m_page, 0, pages - 1);
  if (shown.empty())
  {
    QString text = tr("No %1 match.").arg(Many());
    if (m_entries.empty())
    {
      text = tr("No %1 yet saved.").arg(Many());
    }
    else if (!m_folder.isEmpty() && !Filtering())
    {
      text = tr("This folder is empty. Right-click replays and choose Move to Folder to add "
                "them.");
    }
    auto* empty = new QLabel(text);
    empty->setAlignment(Qt::AlignCenter);
    empty->setMinimumHeight(120);
    m_rows->addWidget(empty);
  }
  const std::size_t first = static_cast<std::size_t>(m_page) * PAGE_SIZE;
  for (std::size_t i = first; i < shown.size() && i < first + PAGE_SIZE; ++i)
  {
    QWidget* row = MakeRow(*shown[i]);
    row->setProperty(FIRST_ROW, i == first);
    m_rows->addWidget(row);
  }
  m_rows->addStretch(1);
  m_page_label->setText(tr("Page %1 of %2").arg(m_page + 1).arg(pages));
  m_prev->setEnabled(m_page > 0);
  m_next->setEnabled(m_page + 1 < pages);
  ShowSelection();
}

void ReplayBrowser::Click(const std::string& path, Qt::KeyboardModifiers modifiers)
{
  const auto index_of = [this](const std::string& p) {
    return std::find(m_shown.begin(), m_shown.end(), p) - m_shown.begin();
  };
  const auto count = static_cast<std::ptrdiff_t>(m_shown.size());
  if ((modifiers & Qt::ShiftModifier) && !m_anchor.empty() && index_of(m_anchor) < count)
  {
    if (!(modifiers & Qt::ControlModifier))
      m_selected.clear();
    const std::ptrdiff_t a = index_of(m_anchor);
    const std::ptrdiff_t b = index_of(path);
    for (std::ptrdiff_t i = std::min(a, b); i <= std::max(a, b) && i < count; ++i)
      m_selected.insert(m_shown[static_cast<std::size_t>(i)]);
  }
  else if (modifiers & Qt::ControlModifier)
  {
    if (!m_selected.erase(path))
      m_selected.insert(path);
    m_anchor = path;
  }
  else
  {
    m_selected = {path};
    m_anchor = path;
  }
  ShowSelection();
}

void ReplayBrowser::ShowSelection()
{
  for (const auto& [path, row] : m_row_widgets)
  {
    const bool selected = m_selected.contains(path);
    if (row->property(SELECTED).toBool() == selected)
      continue;
    row->setProperty(SELECTED, selected);
    QList<QWidget*> widgets = row->findChildren<QWidget*>();
    widgets.push_front(row);
    for (QWidget* widget : widgets)
    {
      widget->style()->unpolish(widget);
      widget->style()->polish(widget);
    }
  }
  QString text =
      QStringLiteral("%1 %2").arg(m_shown.size()).arg(m_shown.size() == 1 ? One() : Many());
  if (m_selected.size() > 1)
    text += tr(", %n selected", nullptr, static_cast<int>(m_selected.size()));
  m_status->setText(text);
}

const ReplayBrowser::Entry* ReplayBrowser::Find(const std::string& path) const
{
  for (const Entry& entry : m_entries)
  {
    if (entry.path == path)
      return &entry;
  }
  return nullptr;
}

QWidget* ReplayBrowser::MakeSide(const Entry& entry, const std::vector<int>& ports)
{
  auto* side = new QWidget;
  auto* layout = new QHBoxLayout(side);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(PLAYER_GAP);
  const auto& result = entry.info.result;
  for (const int port : ports)
  {
    const Info::Player& player = entry.info.players[port];
    auto* cell = new QVBoxLayout;
    cell->setSpacing(2);
    auto* who = new QHBoxLayout;
    who->setSpacing(6);
    auto* icon = new QLabel;
    icon->setFixedSize(ICON, ICON);
    const QPixmap pixmap = StockPixmap(player.character, player.colour);
    if (!pixmap.isNull())
      icon->setPixmap(pixmap.scaled(ICON, ICON, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    who->addWidget(icon);
    QString name = DisplayName(player);
    if (name.isEmpty())
      name = tr("Player %1").arg(port + 1);
    auto* label = new QLabel(name);
    label->setTextFormat(Qt::PlainText);
    bool won = false;
    for (int mate = 0; mate < 4 && result && result->kind == Info::Result::Kind::Win; ++mate)
    {
      const bool same_side =
          mate == port || (entry.info.teams && entry.info.players[mate].present &&
                           entry.info.players[mate].team == player.team);
      won = won || (same_side && (result->winners >> mate & 1) != 0);
    }
    QFont font = label->font();
    font.setBold(won);
    label->setFont(font);
    who->addWidget(label);
    cell->addLayout(who);
    auto* stocks = new QHBoxLayout;
    stocks->setSpacing(2);
    stocks->addSpacing(ICON + 6);
    const int left = result ? result->stocks[port] : 0;
    const QPixmap stock = PortStockPixmap(player.cpu ? CPU_STOCK_ICON : port);
    const int icons = left > MOST_STOCK_ICONS ? 1 : std::max(left, 0);
    for (int n = 0; n < icons; ++n)
    {
      auto* stock_icon = new QLabel;
      stock_icon->setFixedSize(STOCK_ICON, STOCK_ICON);
      if (!stock.isNull())
      {
        stock_icon->setPixmap(
            stock.scaled(STOCK_ICON, STOCK_ICON, Qt::KeepAspectRatio, Qt::SmoothTransformation));
      }
      stocks->addWidget(stock_icon);
    }
    if (left > MOST_STOCK_ICONS)
      stocks->addWidget(new QLabel(QStringLiteral("x%1").arg(left)));
    stocks->addStretch(1);
    auto* stock_holder = new QWidget;
    stock_holder->setFixedHeight(STOCK_ICON);
    stocks->setContentsMargins(0, 0, 0, 0);
    stock_holder->setLayout(stocks);
    cell->addWidget(stock_holder);
    layout->addLayout(cell);
  }
  return side;
}

QWidget* ReplayBrowser::MakeRow(const Entry& entry)
{
  const std::string path = entry.path;
  auto* row = new Row(
      [this, path](Qt::KeyboardModifiers modifiers) { Click(path, modifiers); },
      [this, path] { Play(path); },
      [this, path](const QPoint& where) { ShowMenu(path, where); }, nullptr);
  m_row_widgets[path] = row;
  row->setFrameShape(QFrame::StyledPanel);
  auto* layout = new QHBoxLayout(row);
  layout->setContentsMargins(8, 6, 8, 6);
  layout->setSpacing(12);
  auto* stage = new QLabel;
  stage->setFixedSize(STAGE_W, STAGE_H);
  layout->addWidget(stage);
  const QString file = QFileInfo(QString::fromStdString(entry.path)).completeBaseName();
  if (!entry.info.readable)
  {
    auto* text = new QLabel(
        (entry.video ? tr("This video has no match info.") :
                       tr("Replay unable to be read; either it is still being written, or the "
                          "data is corrupted.")) +
        QStringLiteral("\n") + file);
    text->setTextFormat(Qt::PlainText);
    text->setWordWrap(true);
    layout->addWidget(text, 1);
    return row;
  }
  const QPixmap picture = StagePixmap(entry.info.stage);
  if (!picture.isNull())
  {
    stage->setPixmap(
        picture.scaled(STAGE_W, STAGE_H, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
  }
  else if (m_art_ready)
  {
    stage->setText(tr("Custom Stage"));
    stage->setAlignment(Qt::AlignCenter);
    stage->setWordWrap(true);
  }
  std::vector<std::vector<int>> sides;
  if (entry.info.teams)
  {
    std::map<int, std::vector<int>> teams;
    for (int port = 0; port < 4; ++port)
    {
      if (entry.info.players[port].present)
        teams[entry.info.players[port].team].push_back(port);
    }
    for (auto& team : teams)
      sides.push_back(std::move(team.second));
  }
  else
  {
    for (int port = 0; port < 4; ++port)
    {
      if (entry.info.players[port].present)
        sides.push_back({port});
    }
  }
  auto* players = new QHBoxLayout;
  players->setSpacing(SIDE_GAP);
  for (std::size_t i = 0; i < sides.size(); ++i)
  {
    if (i > 0)
      players->addWidget(new QLabel(tr("vs")));
    players->addWidget(MakeSide(entry, sides[i]));
  }
  players->addStretch(1);
  layout->addLayout(players, 1);
  const auto& result = entry.info.result;
  const int game_seconds = result && result->game_seconds >= 0 ?
                               result->game_seconds :
                               entry.info.frames / FRAMES_PER_SECOND;
  auto* length = new QWidget;
  length->setFixedWidth(LENGTH_W);
  auto* length_lines = new QVBoxLayout(length);
  length_lines->setContentsMargins(0, 0, 0, 0);
  length_lines->setSpacing(2);
  auto* length_title = new QLabel(tr("Length:"));
  length_title->setAlignment(Qt::AlignHCenter);
  auto* length_value =
      new QLabel(game_seconds > LONGEST_GAME_SECONDS ?
                     QStringLiteral(">") + Length(LONGEST_GAME_SECONDS * FRAMES_PER_SECOND) :
                     Length(game_seconds * FRAMES_PER_SECOND));
  length_value->setAlignment(Qt::AlignHCenter);
  length_lines->addWidget(length_title);
  length_lines->addWidget(length_value);
  layout->addWidget(length);
  auto* details = new QVBoxLayout;
  QStringList tags;
  if (!entry.mode.isEmpty())
    tags.push_back(entry.mode);
  if (!entry.folder.isEmpty() && entry.folder != m_folder)
    tags.push_back(entry.folder);
  auto* mode = new QLabel(tags.join(QStringLiteral(" · ")));
  mode->setTextFormat(Qt::PlainText);
  mode->setAlignment(Qt::AlignRight);
  QStringList facts{When(entry.seconds)};
  if (entry.video)
  {
    facts.push_back(entry.render ? tr("Whole replay") :
                                   QStringLiteral("%1-%2").arg(Length(entry.from_frame),
                                                               Length(entry.to_frame)));
    if (entry.height > 0)
      facts.push_back(QStringLiteral("%1p").arg(entry.height));
    facts.push_back(QLocale().formattedDataSize(entry.bytes, 1, QLocale::DataSizeSIFormat));
  }
  auto* when = new QLabel(facts.join(QStringLiteral(" · ")));
  when->setAlignment(Qt::AlignRight);
  details->addWidget(mode);
  details->addWidget(when);
  layout->addLayout(details);
  return row;
}

QPixmap ReplayBrowser::StagePixmap(int stage)
{
  return FramePixmap(Info::StageFrame(stage));
}

QPixmap ReplayBrowser::FramePixmap(int frame)
{
  if (!m_art_ready)
    return {};
  const QString key = QStringLiteral("stage:%1").arg(frame);
  auto it = m_art.find(key);
  if (it == m_art.end())
    it = m_art.emplace(key, ToPixmap(Art::Stage(frame))).first;
  return it->second;
}

QPixmap ReplayBrowser::StockPixmap(int character, int colour)
{
  return NumberPixmap(Info::IconNumber(character), colour);
}

QPixmap ReplayBrowser::NumberPixmap(int number, int colour)
{
  if (!m_art_ready)
    return {};
  const QString key = QStringLiteral("stock:%1:%2").arg(number).arg(colour);
  auto it = m_art.find(key);
  if (it == m_art.end())
    it = m_art.emplace(key, ToPixmap(Art::Stock(number, colour))).first;
  return it->second;
}

QPixmap ReplayBrowser::PortStockPixmap(int index)
{
  if (!m_art_ready)
    return {};
  const QString key = QStringLiteral("portstock:%1").arg(index);
  auto it = m_art.find(key);
  if (it == m_art.end())
    it = m_art.emplace(key, ToPixmap(Art::PortStock(index))).first;
  return it->second;
}

QPixmap ReplayBrowser::GroupPixmap(int group)
{
  if (group != TRAINER_GROUP)
    return NumberPixmap(group, 0);
  if (!m_art_ready)
    return {};
  const QString key = QStringLiteral("trainer");
  auto it = m_art.find(key);
  if (it == m_art.end())
  {
    QPixmap wide(PICK_ICON * static_cast<int>(TRAINER_ICONS.size()), PICK_ICON);
    wide.fill(Qt::transparent);
    QPainter painter(&wide);
    for (std::size_t i = 0; i < TRAINER_ICONS.size(); ++i)
    {
      const QPixmap icon = NumberPixmap(TRAINER_ICONS[i], 0);
      if (icon.isNull())
        continue;
      painter.drawPixmap(static_cast<int>(i) * PICK_ICON, 0,
                         icon.scaled(PICK_ICON, PICK_ICON, Qt::KeepAspectRatio,
                                     Qt::SmoothTransformation));
    }
    painter.end();
    it = m_art.emplace(key, wide).first;
  }
  return it->second;
}

void ReplayBrowser::Play(const std::string& path)
{
  if (Videos())
  {
    QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(path)));
    return;
  }
  if (m_play_allowed && !m_play_allowed())
  {
    QMessageBox::information(this, tr("Replays"),
                             tr("Replays can't be played while a game or a netplay session is "
                                "running."));
    return;
  }
  const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc();
  std::string error;
  if (!disc)
    error = "Brawl (NTSC-U, revision 1 or 2) wasn't found in your game folders";
  else if (const Entry* entry = Find(path);
           ReplayLaunch::StartEngine(path, *disc, &error,
                                     entry ? entry->mode.toStdString() : std::string()))
  {
    return;
  }
  QMessageBox::warning(this, tr("Replays"),
                       tr("The replay couldn't start: %1.").arg(QString::fromStdString(error)));
}

void ReplayBrowser::ShowMenu(const std::string& path, const QPoint& where)
{
  if (!m_selected.contains(path))
  {
    m_selected = {path};
    m_anchor = path;
    ShowSelection();
  }
  std::vector<std::string> paths;
  for (const std::string& shown : m_shown)
  {
    if (m_selected.contains(shown))
      paths.push_back(shown);
  }
  QMenu menu(this);
  if (paths.size() == 1)
  {
    QAction* play = menu.addAction(tr("Play"), this, [this, path] { Play(path); });
    play->setEnabled(Videos() || !m_play_allowed || m_play_allowed());
    menu.addAction(tr("Show in Folder"), this, [this, path] { ShowInFolder(path); });
    menu.addAction(tr("Rename"), this, [this, path] { Rename(path); });
    menu.addSeparator();
  }
  AddFolderActions(&menu, paths);
  if (const Entry* entry = Find(path))
  {
    std::vector<std::pair<QString, int>> humans;
    for (std::size_t port = 0; port < entry->info.players.size(); ++port)
    {
      const Info::Player& player = entry->info.players[port];
      const QString name = QString::fromStdString(player.name);
      const bool listed =
          std::any_of(humans.begin(), humans.end(), [&name](const auto& human) {
            return human.first.compare(name, Qt::CaseInsensitive) == 0;
          });
      if (player.present && !player.cpu && !name.isEmpty() && !listed)
        humans.emplace_back(name, entry->groups[port]);
    }
    if (!humans.empty())
    {
      QMenu* filter = menu.addMenu(m_kind == Kind::Renders ? tr("Show Renders With") :
                                   m_kind == Kind::Clips   ? tr("Show Clips With") :
                                                             tr("Show Replays With"));
      for (const auto& human : humans)
      {
        const QString name = human.first;
        const int group = human.second;
        filter->addAction(name, this, [this, name] { AddPlayerFilter(name); });
        if (!m_art_ready || group < 0)
          continue;
        filter->addAction(QIcon(GroupPixmap(group)), tr("%1 as this character").arg(name), this,
                          [this, name, group] {
                            AddPlayerFilter(name);
                            if (std::find(m_characters.begin(), m_characters.end(), group) ==
                                m_characters.end())
                            {
                              AddCharacter(group);
                            }
                          });
      }
    }
  }
  menu.addSeparator();
  const QString delete_text =
      paths.size() == 1 ? tr("Delete") : tr("Delete %1 %2").arg(paths.size()).arg(Many());
  menu.addAction(delete_text, this, [this, paths] { Delete(paths); });
  menu.exec(where);
}

void ReplayBrowser::AddFolderActions(QMenu* menu, const std::vector<std::string>& paths)
{
  QMenu* move = menu->addMenu(tr("Move to Folder"));
  for (const QString& folder : m_folders)
  {
    const bool all_there = std::all_of(paths.begin(), paths.end(), [&](const std::string& p) {
      const Entry* entry = Find(p);
      return entry && entry->folder == folder;
    });
    QAction* action = move->addAction(folder, this, [this, paths, folder] {
      MoveToFolder(paths, folder);
    });
    action->setEnabled(!all_there);
  }
  if (!m_folders.isEmpty())
    move->addSeparator();
  move->addAction(tr("New Folder..."), this, [this, paths] { NewFolder(paths); });
  const bool any_in_folder = std::any_of(paths.begin(), paths.end(), [&](const std::string& p) {
    const Entry* entry = Find(p);
    return entry && !entry->folder.isEmpty();
  });
  if (any_in_folder)
  {
    menu->addAction(tr("Remove from Folder"), this, [this, paths] {
      RemoveFromFolder(paths);
      Scan();
    });
  }
}

void ReplayBrowser::AddPlayerFilter(const QString& name)
{
  QStringList terms = Terms();
  const QString quoted = QStringLiteral("\"%1\"").arg(name);
  for (const QString& term : terms)
  {
    if (term.compare(name, Qt::CaseInsensitive) == 0 ||
        term.compare(quoted, Qt::CaseInsensitive) == 0)
    {
      return;
    }
  }
  terms.push_back(name);
  m_search->setText(terms.join(QStringLiteral(", ")));
}

void ReplayBrowser::ShowInFolder(const std::string& path)
{
  const QString native =
      QDir::toNativeSeparators(QFileInfo(QString::fromStdString(path)).absoluteFilePath());
#ifdef _WIN32
  QProcess::startDetached(QStringLiteral("explorer.exe"),
                          {QStringLiteral("/select"), QStringLiteral(","), native});
#else
  QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(native).absolutePath()));
#endif
}

void ReplayBrowser::Rename(const std::string& path)
{
  const QFileInfo info(QString::fromStdString(path));
  bool ok = false;
  const QString title = Videos() ? tr("Rename Video") : tr("Rename Replay");
  const QString suffix = Videos() ? QStringLiteral(".mp4") : QStringLiteral(".sse");
  QString name = QInputDialog::getText(this, title, tr("Name:"), QLineEdit::Normal,
                                       info.completeBaseName(), &ok)
                     .trimmed();
  if (!ok || name.isEmpty() || name == info.completeBaseName())
    return;
  if (name.contains(QRegularExpression(QStringLiteral("[<>:\"/\\\\|?*]"))))
  {
    QMessageBox::warning(this, title,
                         tr("A name can't contain any of these characters: < > : \" / \\ | ? *"));
    return;
  }
  const QString target = info.absoluteDir().filePath(name + suffix);
  if (QFileInfo::exists(target) || !QFile::rename(info.absoluteFilePath(), target))
  {
    QMessageBox::warning(this, title, tr("The %1 couldn't be renamed.").arg(One()));
    return;
  }
  const Entry* entry = Find(path);
  if (entry && !entry->folder.isEmpty() && !Videos())
  {
    const std::filesystem::path dir = FolderPath(entry->folder);
    std::map<QString, QString> modes = ReadModes(dir);
    const auto line = modes.find(info.fileName());
    if (line != modes.end())
    {
      const QString mode = line->second;
      modes.erase(line);
      modes[name + QStringLiteral(".sse")] = mode;
      WriteModes(dir, modes);
    }
  }
  Scan();
}

void ReplayBrowser::Delete(const std::vector<std::string>& paths)
{
  if (paths.empty())
    return;
  if (Config::Get(Config::MAIN_CONFIRM_REPLAY_DELETE))
  {
    const QString question =
        paths.size() == 1 ?
            tr("Move this %1 to the Recycle Bin?").arg(One()) :
            tr("Move these %1 %2 to the Recycle Bin?").arg(paths.size()).arg(Many());
    QMessageBox box(QMessageBox::Question, tr("Delete"), question,
                    QMessageBox::Yes | QMessageBox::No, this);
    box.setDefaultButton(QMessageBox::No);
    auto* again = new QCheckBox(tr("Don't ask again"));
    box.setCheckBox(again);
    if (box.exec() != QMessageBox::Yes)
      return;
    if (again->isChecked())
      Config::SetBase(Config::MAIN_CONFIRM_REPLAY_DELETE, false);
  }
  int failed = 0;
  for (const std::string& path : paths)
  {
    if (!QFile::moveToTrash(QString::fromStdString(path)))
      ++failed;
  }
  if (failed != 0)
  {
    QMessageBox::warning(this, tr("Delete"),
                         tr("%1 of the %2 couldn't be deleted.").arg(failed).arg(Many()));
  }
  Scan();
}

void ReplayBrowser::MoveToFolder(const std::vector<std::string>& paths, const QString& folder)
{
  const std::filesystem::path dir = FolderDir(folder);
  std::map<QString, QString> modes = Videos() ? std::map<QString, QString>{} : ReadModes(dir);
  std::set<QString> left;
  int failed = 0;
  for (const std::string& path : paths)
  {
    const Entry* entry = Find(path);
    if (entry && entry->folder == folder)
      continue;
    const std::optional<std::filesystem::path> moved = MoveInto(path, dir);
    if (!moved)
    {
      ++failed;
      continue;
    }
    if (!entry || Videos())
      continue;
    const QString name = QString::fromStdString(PathToString(moved->filename()));
    if (!entry->mode_stored && !entry->mode.isEmpty())
      modes[name] = entry->mode;
    else
      modes.erase(name);
    if (!entry->folder.isEmpty())
      left.insert(entry->folder);
  }
  if (!Videos())
    WriteModes(dir, modes);
  for (const QString& other : left)
    PruneModes(other);
  if (failed != 0)
  {
    QMessageBox::warning(this, tr("Move to Folder"),
                         tr("%1 of the %2 couldn't be moved.").arg(failed).arg(Many()));
  }
  m_selected.clear();
  Scan();
}

void ReplayBrowser::RemoveFromFolder(const std::vector<std::string>& paths)
{
  std::set<QString> left;
  int failed = 0;
  for (const std::string& path : paths)
  {
    const Entry* entry = Find(path);
    if (!entry || entry->folder.isEmpty())
      continue;
    if (MoveInto(path, Videos() ? Base() : UsualDir(*entry)))
      left.insert(entry->folder);
    else
      ++failed;
  }
  for (const QString& folder : left)
  {
    if (!Videos())
      PruneModes(folder);
  }
  if (failed != 0)
  {
    QMessageBox::warning(this, tr("Remove from Folder"),
                         tr("%1 of the %2 couldn't be moved.").arg(failed).arg(Many()));
  }
  m_selected.clear();
}

QString ReplayBrowser::AskFolderName(const QString& title, const QString& start)
{
  QString name = start;
  while (true)
  {
    bool ok = false;
    name = QInputDialog::getText(this, title, tr("Folder name:"), QLineEdit::Normal, name, &ok)
               .trimmed();
    if (!ok)
      return {};
    QString problem = NameProblem(name);
    if (problem.isEmpty() && name.compare(start, Qt::CaseInsensitive) != 0 &&
        m_folders.contains(name, Qt::CaseInsensitive))
    {
      problem = tr("A folder with that name already exists.");
    }
    if (problem.isEmpty())
      return name;
    QMessageBox::warning(this, title, problem);
  }
}

void ReplayBrowser::NewFolder(const std::vector<std::string>& paths)
{
  const QString name = AskFolderName(tr("New Folder"), {});
  if (name.isEmpty())
    return;
  std::error_code ec;
  std::filesystem::create_directories(FolderDir(name), ec);
  if (ec)
  {
    QMessageBox::warning(this, tr("New Folder"), tr("The folder couldn't be made."));
    return;
  }
  if (!m_folders.contains(name))
    m_folders.push_back(name);
  if (!paths.empty())
  {
    MoveToFolder(paths, name);
    return;
  }
  m_folder = name;
  m_page = 0;
  Scan();
}

void ReplayBrowser::RenameFolder()
{
  if (m_folder.isEmpty())
    return;
  const QString name = AskFolderName(tr("Rename Folder"), m_folder);
  if (name.isEmpty() || name == m_folder)
    return;
  std::error_code ec;
  std::filesystem::rename(FolderDir(m_folder), FolderDir(name), ec);
  if (ec)
  {
    QMessageBox::warning(this, tr("Rename Folder"), tr("The folder couldn't be renamed."));
    return;
  }
  m_folders.removeAll(m_folder);
  m_folders.push_back(name);
  m_folder = name;
  Scan();
}

void ReplayBrowser::DeleteFolder()
{
  if (m_folder.isEmpty())
    return;
  std::vector<std::string> paths;
  for (const Entry& entry : m_entries)
  {
    if (entry.folder == m_folder)
      paths.push_back(entry.path);
  }
  const QString replay_question =
      paths.size() == 1 ?
          tr("Delete the folder \"%1\"? Its replay will go back to its original folder.")
              .arg(m_folder) :
          tr("Delete the folder \"%1\"? Its %2 replays will go back to their original "
             "folder(s).")
              .arg(m_folder)
              .arg(paths.size());
  const QString question =
      Videos() ? tr("Delete the folder \"%1\"? Its %2 will go back to the main list.")
                     .arg(m_folder, Many()) :
                 replay_question;
  if (QMessageBox::question(this, tr("Delete Folder"), question,
                            QMessageBox::Yes | QMessageBox::No,
                            QMessageBox::No) != QMessageBox::Yes)
  {
    return;
  }
  RemoveFromFolder(paths);
  if (!Videos())
    PruneModes(m_folder);
  const std::filesystem::path dir = FolderDir(m_folder);
  std::error_code ec;
  std::vector<std::filesystem::path> subdirs;
  for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
       !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
  {
    std::error_code entry_ec;
    if (it->is_directory(entry_ec))
      subdirs.push_back(it->path());
  }
  std::sort(subdirs.begin(), subdirs.end(),
            [](const auto& a, const auto& b) { return a.native().size() > b.native().size(); });
  for (const std::filesystem::path& subdir : subdirs)
    std::filesystem::remove(subdir, ec);
  ec.clear();
  std::filesystem::remove(dir, ec);
  if (ec || std::filesystem::exists(dir, ec))
  {
    QMessageBox::information(this, tr("Delete Folder"),
                             tr("The folder still has other files in it, so it was left in "
                                "place."));
  }
  else
  {
    m_folders.removeAll(m_folder);
    m_folder.clear();
  }
  Scan();
}

void ReplayBrowser::OpenFolder()
{
  MakeFolders();
  std::filesystem::path dir = Base();
  std::error_code made;
  std::filesystem::create_directories(dir, made);
  if (!m_folder.isEmpty())
    dir = FolderDir(m_folder);
  QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(PathToString(dir))));
}

void ReplayBrowser::AddCharacter(int group)
{
  if (std::count(m_characters.begin(), m_characters.end(), group) >= MAX_SAME_CHARACTER)
    return;
  m_characters.push_back(group);
  m_page = 0;
  Rebuild();
}

void ReplayBrowser::ApplyRowStyle()
{
  const QString outline = OutlineColour(this);
  if (outline == m_row_outline)
    return;
  m_row_outline = outline;
  setStyleSheet(QStringLiteral("QFrame#%1 { background-color: palette(base);"
                               " border: 2px solid %5; border-top-width: 0px; }"
                               " QFrame#%1[%4=\"true\"] { border-top-width: 2px; }"
                               " QFrame#%1:hover { background-color: %3; }"
                               " QFrame#%1[%2=\"true\"] { background-color: palette(highlight); }"
                               " QFrame#%1[%2=\"true\"] QLabel { color: palette(highlighted-text);"
                               " }")
                    .arg(QString::fromLatin1(ROW_NAME), QString::fromLatin1(SELECTED),
                         QString::fromLatin1(HOVER_COLOUR), QString::fromLatin1(FIRST_ROW),
                         outline));
}

void ReplayBrowser::changeEvent(QEvent* event)
{
  QWidget::changeEvent(event);
  if (m_kind == Kind::Host && event->type() == QEvent::PaletteChange)
    ApplyRowStyle();
}

QString ReplayBrowser::PickStyle() const
{
  return QStringLiteral("QToolButton { border: 2px solid transparent; padding: 1px;"
                        " background: transparent; }"
                        " QToolButton:hover { border-color: %1; }"
                        " QToolButton:checked { background-color: palette(highlight); }")
      .arg(OutlineColour(this));
}

void ReplayBrowser::PickDate(const QDate& date)
{
  if (m_date_from.isValid() && m_date_from == m_date_to && date != m_date_from)
    SetDates(std::min(m_date_from, date), std::max(m_date_to, date));
  else
    SetDates(date, date);
}

bool ReplayBrowser::DatesSet() const
{
  return m_date_from.isValid() || m_date_to.isValid();
}

void ReplayBrowser::SetDates(const QDate& from, const QDate& to)
{
  m_date_from = from;
  m_date_to = to;
  const QString shown = QStringLiteral("MM/dd/yyyy");
  if (m_date_from_box)
  {
    const QSignalBlocker blocker(m_date_from_box);
    m_date_from_box->setText(from.isValid() ? from.toString(shown) : QString());
  }
  if (m_date_to_box)
  {
    const QSignalBlocker blocker(m_date_to_box);
    m_date_to_box->setText(to.isValid() ? to.toString(shown) : QString());
  }
  PaintCalendar();
  m_page = 0;
  Rebuild();
}

void ReplayBrowser::TypedDates()
{
  const auto read = [](const QLineEdit* box, QDate* date) {
    const QString text = box->text().trimmed();
    if (text.isEmpty())
    {
      *date = {};
      return true;
    }
    for (const QString& format : {QStringLiteral("MM/dd/yyyy"), QStringLiteral("M/d/yyyy")})
    {
      const QDate parsed = QDate::fromString(text, format);
      if (parsed.isValid())
      {
        *date = parsed;
        return true;
      }
    }
    return false;
  };
  QDate from;
  QDate to;
  if (!read(m_date_from_box, &from) || !read(m_date_to_box, &to))
    return;
  m_date_from = from;
  m_date_to = to;
  PaintCalendar();
  m_page = 0;
  Rebuild();
}

void ReplayBrowser::PaintCalendar()
{
  constexpr qint64 MOST_PAINTED_DAYS = 4000;
  if (!m_calendar)
    return;
  m_calendar->setDateTextFormat(QDate(), QTextCharFormat());
  QTextCharFormat recorded;
  recorded.setFontWeight(QFont::Bold);
  for (const Entry& entry : m_entries)
    m_calendar->setDateTextFormat(DateOf(entry.seconds), recorded);
  if (!DatesSet())
    return;
  QDate low = m_date_from.isValid() ? m_date_from : m_date_to;
  QDate high = m_date_to.isValid() ? m_date_to : m_date_from;
  if (high < low)
    std::swap(low, high);
  const qint64 days = std::min(low.daysTo(high), MOST_PAINTED_DAYS);
  for (qint64 i = 0; i <= days; ++i)
  {
    const QDate day = low.addDays(i);
    QTextCharFormat picked = m_calendar->dateTextFormat(day);
    picked.setBackground(palette().highlight());
    picked.setForeground(palette().highlightedText());
    m_calendar->setDateTextFormat(day, picked);
  }
  m_calendar->setSelectedDate(high);
}

QString ReplayBrowser::DatesText() const
{
  if (!DatesSet())
    return tr("Any date");
  const QLocale locale;
  if (!m_date_to.isValid())
    return tr("From %1").arg(locale.toString(m_date_from, QLocale::ShortFormat));
  if (!m_date_from.isValid())
    return tr("Until %1").arg(locale.toString(m_date_to, QLocale::ShortFormat));
  if (m_date_from == m_date_to)
    return locale.toString(m_date_from, QLocale::ShortFormat);
  return QStringLiteral("%1 \u2013 %2")
      .arg(locale.toString(m_date_from, QLocale::ShortFormat),
           locale.toString(m_date_to, QLocale::ShortFormat));
}

void ReplayBrowser::ClearFilters()
{
  m_characters.clear();
  m_stages.clear();
  m_date_from = {};
  m_date_to = {};
  for (QLineEdit* box : {m_date_from_box, m_date_to_box})
  {
    if (!box)
      continue;
    const QSignalBlocker blocker(box);
    box->clear();
  }
  for (QPushButton* button : m_count_buttons)
    button->setChecked(false);
  {
    const QSignalBlocker blocker(m_search);
    m_search->clear();
  }
  if (m_file_search)
  {
    const QSignalBlocker blocker(m_file_search);
    m_file_search->clear();
  }
  m_mode = ALL;
  m_any_mode->setChecked(true);
  m_page = 0;
  Rebuild();
}

void ReplayBrowser::ShowChips()
{
  if (m_dates_button)
    m_dates_button->setToolTip(DatesText());
  while (QLayoutItem* item = m_chips->takeAt(0))
  {
    if (QWidget* widget = item->widget())
      widget->deleteLater();
    delete item;
  }
  if (!Filtering())
  {
    m_chip_bar->hide();
    return;
  }
  const QString cross = QStringLiteral("\u2715");
  std::map<int, int> picked;
  for (const int group : m_characters)
    ++picked[group];
  for (const auto& pick : picked)
  {
    const int group = pick.first;
    const int width =
        group == TRAINER_GROUP ? CHIP_ICON * static_cast<int>(TRAINER_ICONS.size()) : CHIP_ICON;
    auto* chip = new QToolButton;
    chip->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    chip->setIcon(QIcon(GroupPixmap(group)));
    chip->setIconSize(QSize(width, CHIP_ICON));
    chip->setText(pick.second > 1 ? QStringLiteral("\u00D7%1  %2").arg(pick.second).arg(cross) :
                                    cross);
    chip->setToolTip(tr("Remove"));
    m_chips->addWidget(chip);
    connect(chip, &QToolButton::clicked, this, [this, group] {
      std::erase(m_characters, group);
      m_page = 0;
      Rebuild();
    });
  }
  for (const int frame : m_stages)
  {
    const QPixmap picture = FramePixmap(frame);
    auto* chip = new QToolButton;
    chip->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    if (picture.isNull())
    {
      chip->setText(tr("Custom Stage") + QStringLiteral("  ") + cross);
    }
    else
    {
      chip->setIcon(QIcon(picture));
      chip->setIconSize(QSize(STAGE_W / 2, STAGE_H / 2));
      chip->setText(cross);
    }
    chip->setToolTip(tr("Remove"));
    m_chips->addWidget(chip);
    connect(chip, &QToolButton::clicked, this, [this, frame] {
      m_stages.erase(frame);
      m_page = 0;
      Rebuild();
    });
  }
  if (DatesSet())
  {
    auto* chip = new QToolButton;
    chip->setText(DatesText() + QStringLiteral("  ") + cross);
    chip->setToolTip(tr("Remove"));
    m_chips->addWidget(chip);
    connect(chip, &QToolButton::clicked, this, [this] { SetDates({}, {}); });
  }
  auto* clear = new QPushButton(tr("Clear filters"));
  clear->setFlat(true);
  m_chips->addWidget(clear);
  connect(clear, &QPushButton::clicked, this, &ReplayBrowser::ClearFilters);
  m_chips->addStretch(1);
  m_chip_bar->show();
}

void ReplayBrowser::FillCharacterMenu()
{
  m_character_menu->clear();
  std::map<int, int> counts;
  for (const Entry& entry : m_entries)
  {
    std::set<int> seen;
    for (const int group : entry.groups)
    {
      if (group >= 0 && seen.insert(group).second)
        ++counts[group];
    }
  }
  auto* action = new QWidgetAction(m_character_menu);
  if (!m_art_ready || counts.empty())
  {
    auto* note = new QLabel(m_art_ready ? tr("No replays yet saved.") :
                                          tr("Pictures need Brawl in your game folders."));
    note->setMargin(8);
    action->setDefaultWidget(note);
    m_character_menu->addAction(action);
    return;
  }
  auto* holder = new QWidget;
  holder->setStyleSheet(PickStyle());
  auto* grid = new QGridLayout(holder);
  grid->setContentsMargins(6, 6, 6, 6);
  grid->setSpacing(2);
  int index = 0;
  for (const auto& count : counts)
  {
    const int group = count.first;
    const int span = group == TRAINER_GROUP ? static_cast<int>(TRAINER_ICONS.size()) : 1;
    if (index % CHARACTER_COLUMNS + span > CHARACTER_COLUMNS)
      index += CHARACTER_COLUMNS - index % CHARACTER_COLUMNS;
    auto* button = new QToolButton;
    button->setAutoRaise(true);
    button->setIcon(QIcon(GroupPixmap(group)));
    button->setIconSize(QSize(PICK_ICON * span, PICK_ICON));
    button->setToolTip(tr("%n replay(s)", nullptr, count.second));
    grid->addWidget(button, index / CHARACTER_COLUMNS, index % CHARACTER_COLUMNS, 1, span);
    index += span;
    connect(button, &QToolButton::clicked, this, [this, group] { AddCharacter(group); });
  }
  action->setDefaultWidget(holder);
  m_character_menu->addAction(action);
}

void ReplayBrowser::FillStageMenu()
{
  m_stage_menu->clear();
  std::map<int, int> counts;
  for (const Entry& entry : m_entries)
  {
    if (entry.info.readable)
      ++counts[entry.stage_frame];
  }
  auto* action = new QWidgetAction(m_stage_menu);
  if (!m_art_ready || counts.empty())
  {
    auto* note = new QLabel(m_art_ready ? tr("No replays yet saved.") :
                                          tr("Pictures need Brawl in your game folders."));
    note->setMargin(8);
    action->setDefaultWidget(note);
    m_stage_menu->addAction(action);
    return;
  }
  auto* holder = new QWidget;
  holder->setStyleSheet(PickStyle());
  auto* grid = new QGridLayout(holder);
  grid->setContentsMargins(6, 6, 6, 6);
  grid->setSpacing(2);
  int index = 0;
  for (const auto& count : counts)
  {
    const int frame = count.first;
    const QPixmap picture = FramePixmap(frame);
    auto* button = new QToolButton;
    button->setAutoRaise(true);
    button->setCheckable(true);
    button->setChecked(m_stages.contains(frame));
    if (picture.isNull())
    {
      button->setText(tr("Custom\nStage"));
      button->setFixedSize(STAGE_W + 6, STAGE_H + 6);
    }
    else
    {
      button->setIcon(QIcon(picture));
      button->setIconSize(QSize(STAGE_W, STAGE_H));
    }
    button->setToolTip(tr("%n replay(s)", nullptr, count.second));
    grid->addWidget(button, index / STAGE_COLUMNS, index % STAGE_COLUMNS);
    ++index;
    connect(button, &QToolButton::toggled, this, [this, frame](bool chosen) {
      if (chosen)
        m_stages.insert(frame);
      else
        m_stages.erase(frame);
      m_page = 0;
      Rebuild();
    });
  }
  action->setDefaultWidget(holder);
  m_stage_menu->addAction(action);
}
