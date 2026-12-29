// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ReplayBrowser.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include <QAbstractItemView>
#include <QAbstractListModel>
#include <QAction>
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
#include <QHelpEvent>
#include <QIcon>
#include <QImage>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTextCharFormat>
#include <QTime>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QUrl>
#include <QVBoxLayout>
#include <QWidgetAction>

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/Games/Brawl/ReplayArt.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"
#include "Core/Orca/WatchList.h"
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/Chat/SaveReplay.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "DolphinQt/ReplayLaunch.h"
#include "DolphinQt/Resources.h"

namespace
{
namespace Info = Orca::UX::ReplayInfo;
namespace Art = Orca::UX::ReplayArt;

constexpr int PAGE_SIZE = 20;
constexpr int STAGE_W = 64;
constexpr int STAGE_H = 50;

constexpr int FILE_SEARCH_WIDTH = 320;

constexpr int CPU_STOCK_ICON = 4;
constexpr int LONGEST_GAME_SECONDS = 600;

constexpr int RESCAN_MS = 1500;
constexpr int FRAMES_PER_SECOND = 60;
const QString ALL = QStringLiteral("All");
const QString FRIENDS = QStringLiteral("Friends");
const QString CASUAL = QStringLiteral("Casual");
const QString RANKED = QStringLiteral("Ranked");
const QString TOURNAMENT = QStringLiteral("Tournament");
constexpr const char* FOLDERS = "My Folders";
constexpr const char* OLD_FOLDERS = "Folders";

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
// The Pokemon Trainer's own portrait; no character id leads to it.
constexpr int TRAINER_FACE = 27;
constexpr int NO_FACE = -1;
// Around what stands on a panel, and between the page's parts.
constexpr int PANEL_PAD = 10;
constexpr int PAGE_SPACING = 8;

// The shown page's rows, each one plain line (for a screen reader and the tool tip). The list
// that owns it keeps the rows.
class RowModel final : public QAbstractListModel
{
public:
  RowModel(std::function<int()> count, std::function<QString(int)> text, QObject* parent)
      : QAbstractListModel(parent), m_count(std::move(count)), m_text(std::move(text))
  {
  }

  int rowCount(const QModelIndex& parent = QModelIndex()) const override
  {
    return parent.isValid() ? 0 : m_count();
  }
  QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override
  {
    if (!index.isValid() || role != Qt::DisplayRole)
      return {};
    return m_text(index.row());
  }
  // The rows were made anew.
  void Reset()
  {
    beginResetModel();
    endResetModel();
  }

private:
  std::function<int()> m_count;
  std::function<QString(int)> m_text;
};

// A row as a panel of its own, as a game of the Spectate window is. Only the rows in view are
// drawn; there is no widget for a row.
class RowDelegate final : public QStyledItemDelegate
{
public:
  using Paint = std::function<void(QPainter*, const QStyleOptionViewItem&, int)>;
  using Tip = std::function<QString(int, const QPoint&, QRect*)>;

  RowDelegate(Paint paint, Tip tip, std::function<int()> stock_line, QObject* parent)
      : QStyledItemDelegate(parent), m_paint(std::move(paint)), m_tip(std::move(tip)),
        m_stock_line(std::move(stock_line))
  {
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override
  {
    if (index.isValid())
      m_paint(painter, option, index.row());
  }
  QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex&) const override
  {
    // The portrait, the name and the stocks left (at their pictures' own size); or three lines
    // of facts.
    return {200, HomeLook::CellRowHeight(option.fontMetrics, 3, true, m_stock_line())};
  }
  // The whole row as a tool tip (in the row itself long names and facts are cut), or the stage's
  // name over its picture. Escaped: a tool tip takes what looks like markup for markup.
  bool helpEvent(QHelpEvent* event, QAbstractItemView* view, const QStyleOptionViewItem& option,
                 const QModelIndex& index) override
  {
    if (!event || !view || event->type() != QEvent::ToolTip || !index.isValid())
      return QStyledItemDelegate::helpEvent(event, view, option, index);
    QRect place = view->visualRect(index);
    const QString line = m_tip(index.row(), event->pos(), &place);
    if (line.isEmpty())
    {
      QToolTip::hideText();
      return true;
    }
    const QString shown = QStringLiteral("<qt>") + line.toHtmlEscaped() + QStringLiteral("</qt>");
    QToolTip::showText(event->globalPos(), shown, view->viewport(), place);
    return true;
  }

private:
  Paint m_paint;
  Tip m_tip;
  std::function<int()> m_stock_line;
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

// "<replay>.server", which the engine writes beside a replay it uploaded. It goes wherever the
// replay goes: without it the replay can't be saved online any more.
std::filesystem::path ServerFile(const std::filesystem::path& replay)
{
  std::filesystem::path path = replay;
  path += ".server";
  return path;
}

// Whether a replay can have this name: a .server file left there would name another game.
bool NameTaken(const std::filesystem::path& path)
{
  std::error_code ec;
  return std::filesystem::exists(path, ec) || std::filesystem::exists(ServerFile(path), ec);
}

void MoveServerFile(const std::filesystem::path& from, const std::filesystem::path& to)
{
  std::error_code ec;
  if (!std::filesystem::exists(ServerFile(from), ec))
  {
    NOTICE_LOG_FMT(COMMON, "Replays: moved or renamed; it has no .server file");
    return;
  }
  std::filesystem::rename(ServerFile(from), ServerFile(to), ec);
  NOTICE_LOG_FMT(COMMON, "Replays: moved or renamed; its .server file {}",
                 ec ? "couldn't follow" : "went along");
  SaveReplay::FileMoved(QString::fromStdString(PathToString(from)),
                        QString::fromStdString(PathToString(to)));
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
  if (NameTaken(target))
    NOTICE_LOG_FMT(COMMON, "Replays: the name is taken there; a number is added");
  for (int n = 2; NameTaken(target) && n < 1000; ++n)
  {
    target = dir / StringToPath(PathToString(stem) + "-" + std::to_string(n) +
                                PathToString(extension));
  }
  if (NameTaken(target))
    return std::nullopt;
  std::filesystem::rename(source, target, ec);
  if (ec)
    return std::nullopt;
  MoveServerFile(source, target);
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

// The ports of each side: the teams, or every player alone.
std::vector<std::vector<int>> SidesOf(const ReplayBrowser::Entry& entry)
{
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
  return sides;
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
  // The home screen's background, which comes with the app.
  m_light = QImage(QString::fromStdString(File::GetSysDirectory() + "Resources/home_light.png"))
                .convertToFormat(QImage::Format_RGB32);
  auto* outer = new QVBoxLayout(this);
  outer->setContentsMargins(14, 10, 14, 10);
  outer->setSpacing(PAGE_SPACING);
  // The three lists; one of them is shown at a time.
  auto* lists = new HomeLook::Panel;
  auto* lists_layout = new QHBoxLayout(lists);
  lists_layout->setContentsMargins(PANEL_PAD, 8, PANEL_PAD, 8);
  lists_layout->setSpacing(6);
  m_pages = new QStackedWidget;
  HomeLook::SeeThrough(m_pages, QStringLiteral("replay_pages"));
  m_replays = new ReplayBrowser(nullptr, Kind::Replays);
  m_renders = new ReplayBrowser(nullptr, Kind::Renders);
  m_clips = new ReplayBrowser(nullptr, Kind::Clips);
  const auto add = [this, lists_layout](ReplayBrowser* page, const QString& name) {
    m_pages->addWidget(page);
    page->m_chosen_changed = [this] { UpdatePlay(); };
    auto* button = new HomeLook::ModeButton(name);
    button->setChecked(page == m_replays);
    connect(button, &QAbstractButton::toggled, this, [this, page](bool on) {
      if (!on)
        return;
      m_pages->setCurrentWidget(page);
      UpdatePlay();
    });
    lists_layout->addWidget(button);
  };
  add(m_replays, tr("Replays"));
  add(m_renders, tr("Renders"));
  add(m_clips, tr("Clips"));
  lists_layout->addStretch(1);
  outer->addWidget(lists);
  outer->addWidget(m_pages, 1);

  // As in the Spectate window: Play does what a double click on the chosen row does.
  m_play = new QAction(tr("Play"), this);
  m_close = new QAction(tr("Close"), this);
  SetIcons();
  connect(m_play, &QAction::triggered, this, [this] { PlayChosen(); });
  connect(m_close, &QAction::triggered, this, [this] {
    if (m_on_close)
      m_on_close();
  });
  auto* buttons = new QHBoxLayout;
  buttons->addStretch();
  buttons->addWidget(new RaisedButton(m_play, true));
  buttons->addWidget(new RaisedButton(m_close, true));
  outer->addLayout(buttons);
  UpdatePlay();
}

void ReplayBrowser::SetClose(std::function<void()> close)
{
  m_on_close = std::move(close);
}

void ReplayBrowser::SetIcons()
{
  // Before the buttons are made there is nothing to give them to.
  if (!m_play || !m_close)
    return;
  m_play->setIcon(Resources::GetThemeIcon("play"));
  m_close->setIcon(style()->standardIcon(QStyle::SP_DialogCloseButton));
}

void ReplayBrowser::UpdatePlay()
{
  if (!m_play || !m_pages)
    return;
  const auto* const page = static_cast<const ReplayBrowser*>(m_pages->currentWidget());
  m_play->setEnabled(page && page->m_selected.size() == 1);
}

void ReplayBrowser::PlayChosen()
{
  auto* const page = m_pages ? static_cast<ReplayBrowser*>(m_pages->currentWidget()) : nullptr;
  if (!page || page->m_selected.size() != 1)
    return;
  // A copy: the list may be made anew while a message is shown.
  const std::string path = *page->m_selected.begin();
  page->Play(path);
}

void ReplayBrowser::paintEvent(QPaintEvent* event)
{
  if (m_kind != Kind::Host)
  {
    QWidget::paintEvent(event);
    return;
  }
  const double dpr = devicePixelRatioF();
  const QSize pixels = (QSizeF(size()) * dpr).toSize();
  const bool warm = HomeLook::Warm();
  if (m_back.size() != pixels || m_back_warm != warm)
  {
    m_back_warm = warm;
    m_back = QPixmap(pixels);
    m_back.setDevicePixelRatio(dpr);
    QPainter painter(&m_back);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const QRectF place(rect());
    HomeLook::PaintBack(&painter, place, m_light, warm,
                        QPointF(place.center().x(), place.height() * HomeLook::BACK_MIDDLE));
  }
  QPainter(this).drawPixmap(0, 0, m_back);
}
void ReplayBrowser::BuildList()
{
  m_inputs = this;
  // The page stands on the host's background picture.
  HomeLook::SeeThrough(this, QStringLiteral("replay_list"));
  auto* layout = new QVBoxLayout(m_inputs);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(PAGE_SPACING);
  // What narrows the list, on a panel as the Spectate window's search and modes are.
  auto* top = new HomeLook::Panel(true);
  auto* top_layout = new QVBoxLayout(top);
  top_layout->setContentsMargins(PANEL_PAD, 8, PANEL_PAD, 8);
  m_top_holder = new QWidget;
  m_top_holder->setObjectName(QString::fromLatin1(HomeLook::CLEAR_NAME));
  m_top = new QBoxLayout(QBoxLayout::LeftToRight, m_top_holder);
  m_top->setContentsMargins(0, 0, 0, 0);
  m_top->setSpacing(TOP_SPACING);
  m_mode_part = new QWidget;
  m_mode_part->setObjectName(QString::fromLatin1(HomeLook::CLEAR_NAME));
  auto* mode_bar = new QHBoxLayout(m_mode_part);
  mode_bar->setContentsMargins(0, 0, 0, 0);
  mode_bar->addWidget(new QLabel(tr("Mode:")));
  m_modes = new QButtonGroup(this);
  m_modes->setExclusive(true);
  m_any_mode = nullptr;
  for (const QString& mode : {ALL, FRIENDS, RANKED, TOURNAMENT, CASUAL})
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
  m_count_part->setObjectName(QString::fromLatin1(HomeLook::CLEAR_NAME));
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
  top_layout->addWidget(m_top_holder);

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
  top_layout->addLayout(filter_bar);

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
  top_layout->addLayout(folder_bar);

  m_chip_bar = new QWidget;
  m_chip_bar->setObjectName(QString::fromLatin1(HomeLook::CLEAR_NAME));
  m_chips = new QHBoxLayout(m_chip_bar);
  m_chips->setContentsMargins(0, 0, 0, 0);
  top_layout->addWidget(m_chip_bar);
  m_chip_bar->hide();
  layout->addWidget(top);

  // The rows draw their own panels; between them the background shows. Which rows are chosen is
  // kept here (m_selected), as it was, and not by the view.
  auto* model = new RowModel([this] { return static_cast<int>(m_page_rows.size()); },
                             [this](int row) { return RowText(row); }, this);
  m_model = model;
  m_list = new QListView;
  m_list->setModel(model);
  m_list->setItemDelegate(new RowDelegate(
      [this](QPainter* painter, const QStyleOptionViewItem& option, int row) {
        PaintRow(painter, option, row);
      },
      [this](int row, const QPoint& at, QRect* place) { return RowTip(row, at, place); },
      [this] { return StockLine(); }, m_list));
  m_list->setSelectionMode(QAbstractItemView::NoSelection);
  m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_list->setUniformItemSizes(true);
  m_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  m_list->setFrameShape(QFrame::NoFrame);
  m_list->setMouseTracking(true);
  m_list->viewport()->setAttribute(Qt::WA_Hover);
  m_list->viewport()->setAutoFillBackground(false);
  {
    QPalette clear = m_list->palette();
    clear.setColor(QPalette::Base, Qt::transparent);
    m_list->setPalette(clear);
  }
  HomeLook::SeeThrough(m_list, QStringLiteral("replay_rows"));
  m_list->setAccessibleName(Videos() ? tr("Videos") : tr("Replays"));
  m_list->setMinimumHeight(72);
  m_list->installEventFilter(this);
  m_list->viewport()->installEventFilter(this);
  m_empty = new HomeLook::Note(m_list);
  layout->addWidget(m_list, 1);

  auto* foot = new HomeLook::Panel(true);
  auto* pager = new QHBoxLayout(foot);
  pager->setContentsMargins(PANEL_PAD, 6, PANEL_PAD, 6);
  m_status = new QLabel;
  m_prev = new QPushButton(tr("Previous"));
  m_next = new QPushButton(tr("Next"));
  m_page_label = new QLabel;
  pager->addWidget(m_status, 1);
  pager->addWidget(m_prev);
  pager->addWidget(m_page_label);
  pager->addWidget(m_next);
  layout->addWidget(foot);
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
  if (m_list && watched == m_list->viewport())
  {
    // What a row does: a click chooses it (with Ctrl and Shift as before), a double click plays
    // it, the right button opens its menu.
    const auto path_at = [this](const QPoint& at) {
      const Entry* const entry = RowEntry(m_list->indexAt(at).row());
      return entry ? entry->path : std::string();
    };
    if (event->type() == QEvent::MouseButtonPress)
    {
      const auto* const mouse = static_cast<QMouseEvent*>(event);
      const std::string path = path_at(mouse->pos());
      if (mouse->button() == Qt::LeftButton && !path.empty())
        Click(path, mouse->modifiers());
    }
    else if (event->type() == QEvent::MouseButtonDblClick)
    {
      const auto* const mouse = static_cast<QMouseEvent*>(event);
      const std::string path = path_at(mouse->pos());
      if (mouse->button() == Qt::LeftButton && !path.empty())
      {
        Play(path);
        return true;
      }
    }
    else if (event->type() == QEvent::ContextMenu)
    {
      const auto* const menu = static_cast<QContextMenuEvent*>(event);
      const std::string path = path_at(menu->pos());
      if (!path.empty())
      {
        ShowMenu(path, menu->globalPos());
        return true;
      }
    }
  }
  if (m_list && watched == m_list && event->type() == QEvent::KeyPress)
  {
    // The arrows choose the row above or below; Enter plays the chosen one.
    const auto* const key = static_cast<QKeyEvent*>(event);
    const int rows = static_cast<int>(m_page_rows.size());
    if ((key->key() == Qt::Key_Up || key->key() == Qt::Key_Down) && rows > 0)
    {
      int row = -1;
      for (int i = 0; i < rows; ++i)
      {
        const Entry* const entry = RowEntry(i);
        if (entry && entry->path == m_anchor)
          row = i;
      }
      row = row < 0 ? 0 : std::clamp(row + (key->key() == Qt::Key_Down ? 1 : -1), 0, rows - 1);
      if (const Entry* const entry = RowEntry(row))
      {
        const std::string path = entry->path;
        Click(path, Qt::NoModifier);
        m_list->scrollTo(m_model->index(row, 0));
      }
      return true;
    }
    if ((key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) && m_selected.size() == 1)
    {
      if (!key->isAutoRepeat())
      {
        const std::string path = *m_selected.begin();
        Play(path);
      }
      return true;
    }
  }
  return QWidget::eventFilter(watched, event);
}

void ReplayBrowser::ArrangeTop()
{
  if (m_kind == Kind::Host)
    return;
  m_top_holder->setMinimumWidth(std::max(m_mode_part->minimumSizeHint().width(),
                                         m_count_part->minimumSizeHint().width()));
  // The page's width, less the panel's own edges.
  const QMargins margins = m_inputs->layout()->contentsMargins();
  const int room = m_inputs->width() - margins.left() - margins.right() - 2 * PANEL_PAD;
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
  // For the test of a page without pictures, as the Spectate window has it.
  const bool want_art = !m_art_ready && Chat::TestSwitch("ORCA_TEST_WATCH_NO_ART").isEmpty();
  m_status->setText(tr("Loading %1...").arg(Many()));
  QPointer<ReplayBrowser> self(this);
  const bool videos = Videos();
  const std::filesystem::path base = Base();
  std::thread([self, generation, want_art, videos, base] {
    bool art = false;
    if (want_art)
    {
      if (const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc())
      {
        art = Art::Load(*disc);
      }
      else
      {
        // Every scan looks again, in each list; said once.
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true))
          NOTICE_LOG_FMT(COMMON, "Replays: no portraits: no Brawl disc in the game folders");
      }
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
    m_stock_line = 0;
    m_columns.reset();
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
  // What an empty list says, in its middle.
  QString none;
  if (shown.empty())
  {
    none = tr("No %1 match.").arg(Many());
    if (m_entries.empty())
    {
      none = tr("No %1 yet saved.").arg(Many());
    }
    else if (!m_folder.isEmpty() && !Filtering())
    {
      none = tr("This folder is empty. Right-click replays and choose Move to Folder to add "
                "them.");
    }
  }
  m_page_rows.clear();
  const std::size_t first = static_cast<std::size_t>(m_page) * PAGE_SIZE;
  for (std::size_t i = first; i < shown.size() && i < first + PAGE_SIZE; ++i)
    m_page_rows.push_back(static_cast<std::size_t>(shown[i] - m_entries.data()));
  RowsChanged();
  m_empty->Say(none);  m_page_label->setText(tr("Page %1 of %2").arg(m_page + 1).arg(pages));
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
  if (m_list)
    m_list->viewport()->update();
  if (m_chosen_changed)
    m_chosen_changed();  QString text =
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

const ReplayBrowser::Entry* ReplayBrowser::RowEntry(int row) const
{
  if (row < 0 || static_cast<std::size_t>(row) >= m_page_rows.size())
    return nullptr;
  const std::size_t index = m_page_rows[static_cast<std::size_t>(row)];
  return index < m_entries.size() ? &m_entries[index] : nullptr;
}

void ReplayBrowser::RowsChanged()
{
  // The rows are made anew: the list stays where the user left it.
  m_columns.reset();
  const int scrolled = m_list->verticalScrollBar()->value();
  static_cast<RowModel*>(m_model)->Reset();
  m_list->doItemsLayout();
  m_list->verticalScrollBar()->setValue(scrolled);
  m_list->viewport()->update();
}

QString ReplayBrowser::PlayersText(const Entry& entry) const
{
  QStringList sides;
  for (const std::vector<int>& side : SidesOf(entry))
  {
    QStringList names;
    for (const int port : side)
    {
      const QString name = DisplayName(entry.info.players[port]);
      names.push_back(name.isEmpty() ? tr("Player %1").arg(port + 1) : name);
    }
    sides.push_back(names.join(QStringLiteral(" & ")));
  }
  return sides.join(tr(" vs. "));
}

// The match clock runs from "GO!", so it is a few seconds under the recording's own length. Without
// a stored clock (older replays, clips) the recording's length is shown and named so. Empty for a
// clip made while spectating: the game was not over, so its length is not known.
QString ReplayBrowser::LengthText(const Entry& entry) const
{
  const auto& result = entry.info.result;
  const bool has_clock = result && result->game_seconds >= 0;
  if (entry.video && !has_clock && entry.info.frames <= 0)
    return {};
  const int game_seconds =
      has_clock ? result->game_seconds : entry.info.frames / FRAMES_PER_SECOND;
  const QString value = game_seconds > LONGEST_GAME_SECONDS ?
                            QStringLiteral(">") + Length(LONGEST_GAME_SECONDS * FRAMES_PER_SECOND) :
                            Length(game_seconds * FRAMES_PER_SECOND);
  return (has_clock ? tr("Match time:") : tr("Length:")) + QStringLiteral(" ") + value;
}

// The three lines at a row's right: when, where it belongs, how long. The stage's name is written
// only where no picture says it.
QStringList ReplayBrowser::Facts(const Entry& entry, bool stage_pictured) const
{
  const QString between = QStringLiteral(" \u00B7 ");
  QStringList tags;
  if (!entry.mode.isEmpty())
    tags.push_back(entry.mode);
  if (!entry.folder.isEmpty() && entry.folder != m_folder)
    tags.push_back(entry.folder);
  if (const std::string stage = Orca::WatchList::StageName(entry.info.stage);
      !stage_pictured && !stage.empty())
  {
    tags.push_back(QString::fromStdString(stage));
  }
  QStringList last;
  if (const QString length = LengthText(entry); !length.isEmpty())
    last.push_back(length);
  if (entry.video)
  {
    last.push_back(entry.render ? tr("Whole replay") :
                                  QStringLiteral("%1-%2").arg(Length(entry.from_frame),
                                                              Length(entry.to_frame)));
    if (entry.height > 0)
      last.push_back(QStringLiteral("%1p").arg(entry.height));
    last.push_back(QLocale().formattedDataSize(entry.bytes, 1, QLocale::DataSizeSIFormat));
  }
  return {When(entry.seconds), tags.join(between), last.join(between)};
}

// Whether this port won, or a team mate of it.
static bool Won(const Info::Info& info, int port)
{
  if (!info.result || info.result->kind != Info::Result::Kind::Win)
    return false;
  bool won = false;
  for (int mate = 0; mate < 4; ++mate)
  {
    const bool same_side = mate == port || (info.teams && info.players[mate].present &&
                                            info.players[mate].team == info.players[port].team);
    won = won || (same_side && (info.result->winners >> mate & 1) != 0);
  }
  return won;
}

// A winner's percent on the last stock and the player's ledge grabs, each only where the replay
// has it (older ones have neither). In a team game a winner who is out has no percent; without
// teams a winner may have no stock left (sudden death). `words`: "3 ledge grabs", otherwise "3".
static const QString STATS_BETWEEN = QStringLiteral(" \u00B7 ");

static QString GrabsText(int grabs, bool words)
{
  return !words     ? QString::number(grabs) :
         grabs == 1 ? QObject::tr("1 ledge grab") :
                      QObject::tr("%1 ledge grabs").arg(grabs);
}

static QStringList StatsOf(const Info::Info& info, int port, bool words)
{
  QStringList parts;
  if (!info.result)
    return parts;
  const int percent = info.result->stats.percent[port];
  const int grabs = info.result->stats.edge_grabs[port];
  if (percent >= 0 && (!info.teams || info.result->stocks[port] > 0) && Won(info, port))
    parts.push_back(QStringLiteral("%1%").arg(percent));
  if (grabs >= 0)
    parts.push_back(GrabsText(grabs, words));
  return parts;
}

std::vector<HomeLook::CellPlayer> ReplayBrowser::Players(const Entry& entry)
{
  std::vector<HomeLook::CellPlayer> players;
  const auto& result = entry.info.result;
  for (const std::vector<int>& side : SidesOf(entry))
  {
    bool first = true;
    for (const int port : side)
    {
      const Info::Player& player = entry.info.players[port];
      HomeLook::CellPlayer shown;
      shown.name = DisplayName(player);
      if (shown.name.isEmpty())
        shown.name = tr("Player %1").arg(port + 1);
      shown.bold = Won(entry.info, port);
      // The disc's wide portrait over the name. Without one (no disc, or a disc with no
      // portraits) it is the small stock icon beside the name, as it was before portraits.
      shown.face = FacePixmap(player.character);
      if (shown.face.isNull())
        shown.icon = StockPixmap(player.character, player.colour);
      shown.stock = PortStockPixmap(player.cpu ? CPU_STOCK_ICON : port);
      shown.stocks = result ? result->stocks[port] : 0;
      shown.note = StatsOf(entry.info, port, true).join(STATS_BETWEEN);
      shown.note_short = StatsOf(entry.info, port, false).join(STATS_BETWEEN);
      // "vs." stands between the sides; team mates stand side by side.
      shown.versus = first;
      first = false;
      players.push_back(std::move(shown));
    }
  }
  return players;
}

QString ReplayBrowser::RowText(int row)
{
  const Entry* const entry = RowEntry(row);
  if (!entry)
    return {};
  if (!entry->info.readable)
  {
    const QString file = QFileInfo(QString::fromStdString(entry->path)).completeBaseName();
    return (entry->video ? tr("This video has no match info.") :
                           tr("Replay unable to be read; either it is still being written, or the "
                              "data is corrupted.")) +
           QStringLiteral("\n") + file;
  }
  QStringList parts{PlayersText(*entry)};
  for (const QString& fact : Facts(*entry, !StagePixmap(entry->info.stage).isNull()))
  {
    if (!fact.isEmpty())
      parts.push_back(fact);
  }
  // Last, in words: the row may have had room for the short form only.
  for (const std::vector<int>& side : SidesOf(*entry))
  {
    for (const int port : side)
    {
      const QStringList stats = StatsOf(entry->info, port, true);
      if (stats.isEmpty())
        continue;
      const QString name = DisplayName(entry->info.players[port]);
      parts.push_back(QStringLiteral("%1: %2").arg(
          name.isEmpty() ? tr("Player %1").arg(port + 1) : name, stats.join(QStringLiteral(", "))));
    }
  }
  return parts.join(QStringLiteral(", "));
}

QString ReplayBrowser::RowTip(int row, const QPoint& at, QRect* place)
{
  const Entry* const entry = RowEntry(row);
  if (!entry)
    return {};
  // The stage's picture says its name here: the row does not write it beside the picture.
  if (entry->info.readable && !StagePixmap(entry->info.stage).isNull())
  {
    const QRect picture = HomeLook::CellStagePlace(QRectF(*place)).toAlignedRect();
    // A custom stage has a picture of its own and no name.
    const std::string name = Orca::WatchList::StageName(entry->info.stage);
    const QString said = !name.empty()                            ? QString::fromStdString(name) :
                         entry->info.stage == Info::CUSTOM_STAGE ? tr("Custom Stage") :
                                                                   QString();
    if (picture.contains(at) && !said.isEmpty())
    {
      *place = picture;
      return said;
    }
  }
  return RowText(row);
}

void ReplayBrowser::PaintRow(QPainter* painter, const QStyleOptionViewItem& option, int row)
{
  const Entry* const entry = RowEntry(row);
  if (!entry)
    return;

  painter->save();
  painter->setClipRect(option.rect);
  painter->setRenderHint(QPainter::Antialiasing);
  painter->setRenderHint(QPainter::SmoothPixmapTransform);

  // The window's colours, not the list's own: the rule that makes the list see-through also turns
  // its own Window colour into "nothing".
  const QPalette colors = option.widget ? option.widget->window()->palette() : option.palette;
  const HomeLook::Cell cell =
      HomeLook::PaintCell(painter, QRectF(option.rect), colors, m_selected.contains(entry->path),
                          option.state.testFlag(QStyle::State_MouseOver), entry->info.readable);
  double left = cell.panel.left() + HomeLook::CELL_PAD;
  double right = cell.panel.right() - HomeLook::CELL_PAD;
  if (!entry->info.readable)
  {
    // Where the stage's picture would be stays empty, as it was.
    left += HomeLook::STAGE_W + HomeLook::CELL_COLUMN_GAP;
    painter->setFont(option.font);
    painter->setPen(cell.letters);
    painter->drawText(QRectF(left, cell.panel.top(), right - left, cell.panel.height()),
                      Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, RowText(row));
    painter->restore();
    return;
  }

  // The stage's picture; a stage the disc has no picture of is named so in its place.
  const QPixmap stage = StagePixmap(entry->info.stage);
  left = HomeLook::PaintCellStage(painter, cell, option.font, left, stage,
                                  stage.isNull() && m_art_ready ? tr("Custom Stage") : QString());
  // The facts at the cell's right edge, in a column as wide as the longest line of the page's
  // rows (PAGE_SIZE at most), so that the facts of every row begin at the same place.
  int column = 0;
  for (int other = 0; other < static_cast<int>(m_page_rows.size()); ++other)
  {
    const Entry* const shown = RowEntry(other);
    if (shown && shown->info.readable)
    {
      column = std::max(column,
                        HomeLook::CellFactsWidth(
                            option.font, Facts(*shown, !StagePixmap(shown->info.stage).isNull())));
    }
  }
  right = HomeLook::PaintCellFacts(painter, cell, option.font, left, right,
                                   Facts(*entry, !stage.isNull()),
                                   HomeLook::CellPlayersLeast(option.font, tr("vs.")), column);
  // Each player's portrait over the name, the stocks left under it, "vs." between the sides.
  // The same columns in every row of the page.
  HomeLook::PaintCellPlayers(
      painter, cell, option.font, left, right, Players(*entry), tr("vs."), true, StockLine(),
      &PlayersColumns(option.font, static_cast<int>(std::floor(right - left))));
  painter->restore();
}

const Orca::NameFit::Columns& ReplayBrowser::PlayersColumns(const QFont& font, int room)
{
  if (m_columns && m_columns_room == room && m_columns_font == font)
    return *m_columns;
  std::vector<std::vector<HomeLook::CellPlayer>> rows;
  for (int row = 0; row < static_cast<int>(m_page_rows.size()); ++row)
  {
    const Entry* const shown = RowEntry(row);
    if (shown && shown->info.readable)
      rows.push_back(Players(*shown));
  }
  // Room for three stocks, a percent and ledge grabs under every name, whoever has them.
  HomeLook::CellReserve reserve;
  for (int index = 0; index <= CPU_STOCK_ICON; ++index)
  {
    reserve.stock_width =
        std::max(reserve.stock_width, static_cast<int>(std::ceil(
                                          HomeLook::StockSize(PortStockPixmap(index)).width())));
  }
  reserve.note = QStringLiteral("999%") + STATS_BETWEEN + GrabsText(99, true);
  reserve.note_short = QStringLiteral("999%") + STATS_BETWEEN + GrabsText(99, false);
  m_columns = HomeLook::CellPlayersColumns(font, rows, tr("vs."), reserve, room);
  m_columns_font = font;
  m_columns_room = room;
  return *m_columns;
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

QPixmap ReplayBrowser::FacePixmap(int character)
{
  if (!m_art_ready)
    return {};
  // An id with no name is not a fighter (or is one a mod added): the disc's "no entry" plate.
  int number = Info::CharacterName(character).empty() ? NO_FACE : Info::IconNumber(character);
  // The trainer's three Pokemon share the trainer's portrait, as in Brawl's own list.
  if (std::find(TRAINER_ICONS.begin(), TRAINER_ICONS.end(), number) != TRAINER_ICONS.end())
    number = TRAINER_FACE;
  const QString key = QStringLiteral("face:%1").arg(number);
  auto it = m_art.find(key);
  if (it == m_art.end())
    it = m_art.emplace(key, ToPixmap(Art::Face(number))).first;
  return it->second;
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

int ReplayBrowser::StockLine()
{
  // Until the disc's pictures are there the rows keep the room they always had.
  if (!m_art_ready)
    return HomeLook::CELL_STOCK;
  if (m_stock_line == 0)
  {
    // The four ports' and the CPU's. Each is drawn at its own size; the row is as high as the
    // tallest of them.
    double tallest = 0;
    std::string sizes;
    for (int index = 0; index <= CPU_STOCK_ICON; ++index)
    {
      const QPixmap stock = PortStockPixmap(index);
      tallest = std::max(tallest, HomeLook::StockSize(stock).height());
      sizes += fmt::format("{}{}x{}", index > 0 ? ", " : "", stock.width(), stock.height());
    }
    m_stock_line = std::max(HomeLook::CELL_STOCK, static_cast<int>(std::ceil(tallest)));
    NOTICE_LOG_FMT(COMMON, "Replays: the stock icons' own sizes are {}; their row is {} px high",
                   sizes, m_stock_line);
  }
  return m_stock_line;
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
  // A replay's start makes the user folder anew that a running game may be using.
  if (const QString refusal = OrcaEngine::Refusal(FolderUse::Kind::Replay); !refusal.isEmpty())
  {
    NOTICE_LOG_FMT(COMMON, "Replays: not opened: another game runs");
    m_status->setText(refusal);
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
  {
    error = "Brawl (NTSC-U, revision 1 or 2) wasn't found in your game folders";
  }
  else
  {
    const Entry* const entry = Find(path);
    const ReplayLaunch::Result result = ReplayLaunch::StartEngine(
        path, *disc, &error, entry ? entry->mode.toStdString() : std::string());
    if (result == ReplayLaunch::Result::Refused)
      m_status->setText(QString::fromStdString(error));
    if (result != ReplayLaunch::Result::Failed)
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
    if (!Videos())
      AddSaveAction(&menu, path);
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

// Only for a replay this PC uploaded to the match server it still uses. After this time the server
// has removed it, unless somebody saved it; the server has the last word.
void ReplayBrowser::AddSaveAction(QMenu* menu, const std::string& path)
{
  constexpr qint64 OFFER_SECONDS = 20 * 60;
  const QString replay = QString::fromStdString(path);
  const QFileInfo server(replay + QStringLiteral(".server"));
  if (!server.exists())
  {
    NOTICE_LOG_FMT(COMMON, "Replays: menu: no .server file");
    return;
  }
  SaveReplay* const save = SaveReplay::ForFile(replay);
  if (!save)
  {
    NOTICE_LOG_FMT(COMMON, "Replays: menu: the .server file can't be used, or is another server's");
    return;
  }
  const SaveReplay::State state = save->GetState();
  const qint64 age = server.lastModified().secsTo(QDateTime::currentDateTime());
  NOTICE_LOG_FMT(COMMON, "Replays: menu: .server file {} s old, state {}", age,
                 SaveReplay::StateName(state));
  if (state == SaveReplay::State::Saved)
  {
    menu->addAction(tr("View Online"), this, [save] {
      NOTICE_LOG_FMT(COMMON, "Replays: view chosen");
      Chat::OpenLink(save->Link());
    });
    return;
  }
  if (state == SaveReplay::State::Idle)
  {
    if (age > OFFER_SECONDS)
      return;
    menu->addAction(tr("Save Replay Online"), this, [this, save] {
      NOTICE_LOG_FMT(COMMON, "Replays: save chosen");
      disconnect(save, nullptr, this, nullptr);
      connect(save, &SaveReplay::Changed, this, [this, save] { ShowSave(save); });
      save->Ask("the replay browser");
    });
    return;
  }
  menu->addAction(SaveText(state))->setEnabled(false);
}

QString ReplayBrowser::SaveText(SaveReplay::State state) const
{
  switch (state)
  {
  case SaveReplay::State::Saved:
    return tr("Replay saved online");
  case SaveReplay::State::Retrying:
    return tr("Saving, trying again");
  case SaveReplay::State::Refused:
    return tr("Couldn't be saved online");
  case SaveReplay::State::Gone:
    return tr("No longer on the server");
  default:
    return tr("Saving...");
  }
}

void ReplayBrowser::ShowSave(SaveReplay* save)
{
  const SaveReplay::State state = save->GetState();
  NOTICE_LOG_FMT(COMMON, "Replays: save shown as {}", SaveReplay::StateName(state));
  m_status->setText(SaveText(state));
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
  if (NameTaken(StringToPath(target.toStdString())) ||
      !QFile::rename(info.absoluteFilePath(), target))
  {
    QMessageBox::warning(this, title, tr("The %1 couldn't be renamed.").arg(One()));
    return;
  }
  MoveServerFile(StringToPath(path), StringToPath(target.toStdString()));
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
    {
      ++failed;
      continue;
    }
    const QString server =
        QString::fromStdString(PathToString(ServerFile(StringToPath(path))));
    if (QFileInfo::exists(server))
    {
      const bool moved = QFile::moveToTrash(server);
      NOTICE_LOG_FMT(COMMON, "Replays: moved to the Recycle Bin; its .server file {}",
                     moved ? "too" : "couldn't be moved");
    }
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

void ReplayBrowser::changeEvent(QEvent* event)
{
  QWidget::changeEvent(event);
  if (m_kind == Kind::Host &&
      (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange))
  {
    m_back = {};
    SetIcons();
    update();
  }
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
