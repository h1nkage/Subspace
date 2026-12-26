// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/ReplayVideos.h"

#include <algorithm>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"

namespace
{
constexpr int VIDEO_RESCAN_MS = 1500;
constexpr int NAME_COLUMN = 0;
constexpr int PLAYERS_COLUMN = 1;
constexpr int MODE_COLUMN = 2;
constexpr int PART_COLUMN = 3;
constexpr int LENGTH_COLUMN = 4;
constexpr int PLAYED_COLUMN = 5;
constexpr int FOLDER_COLUMN = 6;
constexpr int DATE_COLUMN = 7;
constexpr int SIZE_COLUMN = 8;
constexpr int COLUMNS = 9;
constexpr int VIDEO_FRAMES_PER_SECOND = 60;
constexpr int SORT_ROLE = Qt::UserRole;
constexpr int PATH_ROLE = Qt::UserRole + 1;
const QString VIDEO_SUFFIX = QStringLiteral(".mp4");
const QString FORBIDDEN = QStringLiteral("\\/:*?\"<>|");

QString FolderNameProblem(const QString& name)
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

QString FreeTarget(const QString& dir, const QString& file_name)
{
  const QFileInfo wanted(QDir(dir).filePath(file_name));
  QString target = wanted.absoluteFilePath();
  for (int n = 2; QFileInfo::exists(target) && n < 1000; ++n)
  {
    target = QDir(dir).filePath(
        QStringLiteral("%1 (%2).%3").arg(wanted.completeBaseName()).arg(n).arg(wanted.suffix()));
  }
  return target;
}

using VideoInfo = Orca::UX::ReplayVideoInfo::VideoInfo;

struct CachedTag
{
  qint64 changed = 0;
  qint64 size = 0;
  std::optional<VideoInfo> info;
};

std::optional<VideoInfo> TagOf(const QFileInfo& file)
{
  static std::map<QString, CachedTag> s_tags;
  const QString path = file.absoluteFilePath();
  const qint64 changed = file.lastModified().toMSecsSinceEpoch();
  CachedTag& cached = s_tags[path];
  if (cached.changed == changed && cached.size == file.size())
    return cached.info;
  cached.changed = changed;
  cached.size = file.size();
  cached.info.reset();
  if (const std::optional<std::string> text =
          Orca::UX::ReplayVideoInfo::ReadTag(path.toStdString()))
  {
    cached.info = Orca::UX::ReplayVideoInfo::Parse(*text);
  }
  return cached.info;
}

QString PlayerText(const Orca::UX::ReplayInfo::Player& player)
{
  const QString character =
      QString::fromStdString(Orca::UX::ReplayInfo::CharacterName(player.character));
  const QString name = QString::fromStdString(player.name);
  if (name.isEmpty())
    return player.cpu ? QObject::tr("CPU (%1)").arg(character) : character;
  return QStringLiteral("%1 (%2)").arg(name, character);
}

QString PlayersText(const Orca::UX::ReplayInfo::Info& match)
{
  std::vector<std::pair<int, QStringList>> sides;
  for (const Orca::UX::ReplayInfo::Player& player : match.players)
  {
    if (!player.present)
      continue;
    auto side = sides.end();
    if (match.teams)
    {
      side = std::find_if(sides.begin(), sides.end(),
                          [&player](const auto& known) { return known.first == player.team; });
    }
    if (side == sides.end())
      side = sides.insert(sides.end(), {player.team, {}});
    side->second.push_back(PlayerText(player));
  }
  QStringList parts;
  for (const auto& side : sides)
    parts.push_back(side.second.join(QStringLiteral(" + ")));
  return parts.join(QObject::tr(" vs "));
}

QString ClockText(int frames)
{
  const int seconds = std::max(frames, 0) / VIDEO_FRAMES_PER_SECOND;
  return QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

class VideoItem final : public QTreeWidgetItem
{
public:
  using QTreeWidgetItem::QTreeWidgetItem;

  bool operator<(const QTreeWidgetItem& other) const override
  {
    const int column = treeWidget() ? treeWidget()->sortColumn() : NAME_COLUMN;
    if (column == NAME_COLUMN || column == FOLDER_COLUMN || column == PLAYERS_COLUMN ||
        column == MODE_COLUMN)
    {
      return text(column).compare(other.text(column), Qt::CaseInsensitive) < 0;
    }
    return data(column, SORT_ROLE).toLongLong() < other.data(column, SORT_ROLE).toLongLong();
  }
};
}

ReplayVideos::ReplayVideos(QString folder_name, QString one, QString many, QWidget* parent)
    : QWidget(parent), m_folder_name(std::move(folder_name)), m_one(std::move(one)),
      m_many(std::move(many))
{
  auto* layout = new QVBoxLayout(this);
  auto* top = new QHBoxLayout;
  m_search = new QLineEdit;
  m_search->setPlaceholderText(tr("Search"));
  m_search->setClearButtonEnabled(true);
  top->addWidget(m_search, 1);
  layout->addLayout(top);

  auto* folder_bar = new QHBoxLayout;
  folder_bar->addWidget(new QLabel(tr("Current folder:")));
  m_folder_box = new QComboBox;
  m_folder_box->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  m_folder_box->setMinimumContentsLength(18);
  folder_bar->addWidget(m_folder_box);
  connect(m_folder_box, &QComboBox::activated, this, [this](int index) {
    m_folder = m_folder_box->itemData(index).toString();
    ApplySearch();
  });
  auto* folder_menu = new QPushButton(tr("Folder"));
  auto* folder_actions = new QMenu(folder_menu);
  folder_actions->addAction(tr("New..."), this, [this] { NewFolder({}); });
  folder_actions->addAction(tr("Open"), this, [this] { OpenFolder(); });
  QAction* rename_folder =
      folder_actions->addAction(tr("Rename"), this, [this] { RenameFolder(); });
  QAction* delete_folder =
      folder_actions->addAction(tr("Delete"), this, [this] { DeleteFolder(); });
  connect(folder_actions, &QMenu::aboutToShow, this, [this, rename_folder, delete_folder] {
    rename_folder->setEnabled(!m_folder.isEmpty());
    delete_folder->setEnabled(!m_folder.isEmpty());
  });
  folder_menu->setMenu(folder_actions);
  folder_bar->addWidget(folder_menu);
  folder_bar->addStretch(1);
  layout->addLayout(folder_bar);

  m_list = new QTreeWidget;
  m_list->setColumnCount(COLUMNS);
  m_list->setHeaderLabels({tr("Name"), tr("Players"), tr("Mode"), tr("Part"), tr("Length"),
                           tr("Match date"), tr("Folder"), tr("Created"), tr("Size")});
  m_list->setRootIsDecorated(false);
  m_list->setUniformRowHeights(true);
  m_list->setAlternatingRowColors(true);
  m_list->setMouseTracking(true);
  m_list->viewport()->setAttribute(Qt::WA_Hover);
  m_list->setStyleSheet(QStringLiteral(
      "QTreeWidget::item:hover { background-color: rgba(51, 153, 255, 56); }"
      " QTreeWidget::item:selected { background-color: palette(highlight);"
      " color: palette(highlighted-text); }"));
  m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_list->setContextMenuPolicy(Qt::CustomContextMenu);
  m_list->setSortingEnabled(true);
  m_list->sortByColumn(DATE_COLUMN, Qt::DescendingOrder);
  m_list->header()->setSectionResizeMode(NAME_COLUMN, QHeaderView::Stretch);
  for (const int column :
       {PLAYERS_COLUMN, MODE_COLUMN, PART_COLUMN, LENGTH_COLUMN, PLAYED_COLUMN})
    m_list->header()->setSectionResizeMode(column, QHeaderView::ResizeToContents);
  m_list->header()->setSectionResizeMode(FOLDER_COLUMN, QHeaderView::ResizeToContents);
  m_list->header()->setSectionResizeMode(DATE_COLUMN, QHeaderView::ResizeToContents);
  m_list->header()->setSectionResizeMode(SIZE_COLUMN, QHeaderView::ResizeToContents);
  m_list->header()->setStretchLastSection(false);
  layout->addWidget(m_list, 1);

  m_status = new QLabel;
  layout->addWidget(m_status);

  connect(m_search, &QLineEdit::textChanged, this, [this] { ApplySearch(); });
  connect(m_list, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
    if (item)
      Play(item->data(NAME_COLUMN, PATH_ROLE).toString());
  });
  connect(m_list, &QTreeWidget::customContextMenuRequested, this,
          [this](const QPoint& where) { ShowMenu(where); });

  m_watcher = new QFileSystemWatcher(this);
  m_rescan = new QTimer(this);
  m_rescan->setSingleShot(true);
  m_rescan->setInterval(VIDEO_RESCAN_MS);
  connect(m_rescan, &QTimer::timeout, this, [this] {
    if (isVisible())
      Scan();
    else
      m_dirty = true;
  });
  connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_rescan->start(); });
  FillFolderBox();
}

QString ReplayVideos::Root() const
{
  const QString root = QString::fromStdString(Orca::UX::ReplayCapture::ReplayFolder());
  return QDir(root).filePath(m_folder_name);
}

QString ReplayVideos::FolderPath(const QString& folder) const
{
  return folder.isEmpty() ? Root() : QDir(Root()).filePath(folder);
}

void ReplayVideos::FillFolderBox()
{
  if (!m_folder.isEmpty() && !m_folders.contains(m_folder))
    m_folder.clear();
  const QSignalBlocker blocker(m_folder_box);
  m_folder_box->clear();
  m_folder_box->addItem(m_folder_name, QString());
  for (const QString& folder : m_folders)
    m_folder_box->addItem(folder, folder);
  m_folder_box->setCurrentIndex(std::max(0, m_folder_box->findData(m_folder)));
}

void ReplayVideos::Refresh()
{
  Scan();
}

void ReplayVideos::showEvent(QShowEvent* event)
{
  QWidget::showEvent(event);
  if (m_dirty)
    Scan();
}

void ReplayVideos::Scan()
{
  m_dirty = false;
  const QString root = Root();
  QDir().mkpath(root);
  m_folders = QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
  QStringList watched{root};
  for (const QString& folder : m_folders)
    watched.push_back(FolderPath(folder));
  if (const QStringList old = m_watcher->directories(); !old.isEmpty())
    m_watcher->removePaths(old);
  m_watcher->addPaths(watched);
  FillFolderBox();
  const QStringList kept = Selected();
  const QLocale locale;
  m_list->setSortingEnabled(false);
  m_list->clear();
  QStringList places{QString()};
  places.append(m_folders);
  for (const QString& place : places)
  {
    const QFileInfoList files = QDir(FolderPath(place))
                                    .entryInfoList({QStringLiteral("*") + VIDEO_SUFFIX},
                                                   QDir::Files);
    for (const QFileInfo& file : files)
    {
      auto* item = new VideoItem(m_list);
      const QDateTime when = file.lastModified();
      item->setText(NAME_COLUMN, file.completeBaseName());
      item->setData(NAME_COLUMN, PATH_ROLE, file.absoluteFilePath());
      item->setText(FOLDER_COLUMN, place);
      item->setText(DATE_COLUMN, locale.toString(when, QLocale::ShortFormat));
      item->setData(DATE_COLUMN, SORT_ROLE, when.toSecsSinceEpoch());
      item->setText(SIZE_COLUMN,
                    locale.formattedDataSize(file.size(), 1, QLocale::DataSizeSIFormat));
      item->setData(SIZE_COLUMN, SORT_ROLE, file.size());
      item->setTextAlignment(SIZE_COLUMN, Qt::AlignRight | Qt::AlignVCenter);
      if (const std::optional<VideoInfo> info = TagOf(file))
      {
        const QDateTime played =
            QDateTime(QDate(2000, 1, 1), QTime(0, 0))
                .addSecs(Orca::UX::ReplayInfo::SecondsSince2000(info->match.os_time));
        item->setText(PLAYERS_COLUMN, PlayersText(info->match));
        item->setText(MODE_COLUMN, QString::fromStdString(info->mode));
        item->setText(PART_COLUMN,
                      info->render ? tr("Whole replay") :
                                     QStringLiteral("%1-%2").arg(ClockText(info->from_frame),
                                                                 ClockText(info->to_frame)));
        item->setData(PART_COLUMN, SORT_ROLE, info->render ? -1 : info->from_frame);
        const int video_frames =
            info->render ? info->match.frames : info->to_frame - info->from_frame;
        item->setText(LENGTH_COLUMN, ClockText(video_frames));
        item->setData(LENGTH_COLUMN, SORT_ROLE, video_frames);
        // 0: a clip made while spectating holds no play date.
        if (info->match.os_time != 0)
        {
          item->setText(PLAYED_COLUMN, locale.toString(played, QLocale::ShortFormat));
          item->setData(PLAYED_COLUMN, SORT_ROLE, played.toSecsSinceEpoch());
        }
      }
      if (kept.contains(file.absoluteFilePath()))
        item->setSelected(true);
    }
  }
  m_list->setSortingEnabled(true);
  ApplySearch();
}

void ReplayVideos::ApplySearch()
{
  const QStringList terms = m_search->text().split(QLatin1Char(' '), Qt::SkipEmptyParts);
  int shown = 0;
  for (int i = 0; i < m_list->topLevelItemCount(); ++i)
  {
    QTreeWidgetItem* item = m_list->topLevelItem(i);
    bool matches = m_folder.isEmpty() || item->text(FOLDER_COLUMN) == m_folder;
    for (const QString& term : terms)
    {
      matches = matches && (item->text(NAME_COLUMN).contains(term, Qt::CaseInsensitive) ||
                            item->text(PLAYERS_COLUMN).contains(term, Qt::CaseInsensitive) ||
                            item->text(MODE_COLUMN).contains(term, Qt::CaseInsensitive));
    }
    item->setHidden(!matches);
    if (matches)
      ++shown;
  }
  m_status->setText(QStringLiteral("%1 %2").arg(shown).arg(shown == 1 ? m_one : m_many));
}

QStringList ReplayVideos::Selected() const
{
  QStringList paths;
  for (const QTreeWidgetItem* item : m_list->selectedItems())
    paths.push_back(item->data(NAME_COLUMN, PATH_ROLE).toString());
  return paths;
}

void ReplayVideos::Play(const QString& path)
{
  if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
    QMessageBox::warning(this, tr("Play Video"), tr("The video couldn't be opened."));
}

void ReplayVideos::ShowMenu(const QPoint& where)
{
  const QTreeWidgetItem* under = m_list->itemAt(where);
  if (!under)
    return;
  const QString path = under->data(NAME_COLUMN, PATH_ROLE).toString();
  const QStringList paths = Selected();
  QMenu menu(this);
  if (paths.size() <= 1)
  {
    menu.addAction(tr("Play"), this, [this, path] { Play(path); });
    menu.addAction(tr("Show in Folder"), this, [this, path] { ShowInFolder(path); });
    menu.addAction(tr("Rename..."), this, [this, path] { Rename(path); });
  }
  const QStringList targets = paths.isEmpty() ? QStringList{path} : paths;
  AddFolderActions(&menu, targets);
  menu.addSeparator();
  menu.addAction(tr("Delete"), this, [this, targets] { Delete(targets); });
  menu.exec(m_list->viewport()->mapToGlobal(where));
}

void ReplayVideos::ShowInFolder(const QString& path)
{
  const QString native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
#ifdef _WIN32
  QProcess::startDetached(QStringLiteral("explorer.exe"),
                          {QStringLiteral("/select"), QStringLiteral(","), native});
#else
  QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(native).absolutePath()));
#endif
}

void ReplayVideos::Rename(const QString& path)
{
  const QFileInfo file(path);
  bool accepted = false;
  const QString name = QInputDialog::getText(this, tr("Rename"), tr("Name:"), QLineEdit::Normal,
                                             file.completeBaseName(), &accepted)
                           .trimmed();
  if (!accepted || name.isEmpty() || name == file.completeBaseName())
    return;
  for (const QChar c : name)
  {
    if (FORBIDDEN.contains(c))
    {
      QMessageBox::warning(this, tr("Rename"),
                           tr("A name can't contain any of these: %1").arg(FORBIDDEN));
      return;
    }
  }
  const QString target = file.dir().filePath(name + VIDEO_SUFFIX);
  if (QFileInfo::exists(target))
  {
    QMessageBox::warning(this, tr("Rename"), tr("There is already a video with that name."));
    return;
  }
  if (!QFile::rename(path, target))
    QMessageBox::warning(this, tr("Rename"), tr("The video couldn't be renamed."));
  Scan();
}

void ReplayVideos::Delete(const QStringList& paths)
{
  if (paths.isEmpty())
    return;
  const QString question =
      paths.size() == 1 ? tr("Move this video to the Recycle Bin?") :
                          tr("Move these %1 videos to the Recycle Bin?").arg(paths.size());
  QMessageBox box(QMessageBox::Question, tr("Delete Video"), question,
                  QMessageBox::Yes | QMessageBox::No, this);
  box.setDefaultButton(QMessageBox::No);
  if (box.exec() != QMessageBox::Yes)
    return;
  int failed = 0;
  for (const QString& path : paths)
  {
    if (!QFile::moveToTrash(path))
      ++failed;
  }
  if (failed != 0)
  {
    QMessageBox::warning(this, tr("Delete Video"),
                         tr("%1 video(s) couldn't be deleted.").arg(failed));
  }
  Scan();
}

void ReplayVideos::AddFolderActions(QMenu* menu, const QStringList& paths)
{
  const auto folder_of = [this](const QString& path) {
    const QString dir = QFileInfo(path).absolutePath();
    return QDir(dir) == QDir(Root()) ? QString() : QDir(dir).dirName();
  };
  QMenu* move = menu->addMenu(tr("Move to Folder"));
  for (const QString& folder : m_folders)
  {
    const bool all_there = std::all_of(paths.begin(), paths.end(), [&](const QString& p) {
      return folder_of(p) == folder;
    });
    QAction* action =
        move->addAction(folder, this, [this, paths, folder] { MoveToFolder(paths, folder); });
    action->setEnabled(!all_there);
  }
  if (!m_folders.isEmpty())
    move->addSeparator();
  move->addAction(tr("New Folder..."), this, [this, paths] { NewFolder(paths); });
  const bool any_in_folder = std::any_of(paths.begin(), paths.end(), [&](const QString& p) {
    return !folder_of(p).isEmpty();
  });
  if (any_in_folder)
  {
    menu->addAction(tr("Remove from Folder"), this,
                    [this, paths] { MoveToFolder(paths, QString()); });
  }
}

void ReplayVideos::MoveToFolder(const QStringList& paths, const QString& folder)
{
  const QString dir = FolderPath(folder);
  QDir().mkpath(dir);
  int failed = 0;
  for (const QString& path : paths)
  {
    const QFileInfo file(path);
    if (QDir(file.absolutePath()) == QDir(dir))
      continue;
    if (!QFile::rename(path, FreeTarget(dir, file.fileName())))
      ++failed;
  }
  if (failed != 0)
  {
    QMessageBox::warning(this, tr("Move to Folder"),
                         tr("%1 video(s) couldn't be moved.").arg(failed));
  }
  Scan();
}

QString ReplayVideos::AskFolderName(const QString& title, const QString& start)
{
  QString name = start;
  while (true)
  {
    bool accepted = false;
    name = QInputDialog::getText(this, title, tr("Folder name:"), QLineEdit::Normal, name,
                                 &accepted)
               .trimmed();
    if (!accepted)
      return {};
    QString problem = FolderNameProblem(name);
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

void ReplayVideos::NewFolder(const QStringList& paths)
{
  const QString name = AskFolderName(tr("New Folder"), {});
  if (name.isEmpty())
    return;
  if (!QDir().mkpath(FolderPath(name)))
  {
    QMessageBox::warning(this, tr("New Folder"), tr("The folder couldn't be made."));
    return;
  }
  if (!paths.isEmpty())
  {
    MoveToFolder(paths, name);
    return;
  }
  m_folder = name;
  m_folders.push_back(name);
  Scan();
}

void ReplayVideos::RenameFolder()
{
  if (m_folder.isEmpty())
    return;
  const QString name = AskFolderName(tr("Rename Folder"), m_folder);
  if (name.isEmpty() || name == m_folder)
    return;
  if (!QDir().rename(FolderPath(m_folder), FolderPath(name)))
  {
    QMessageBox::warning(this, tr("Rename Folder"), tr("The folder couldn't be renamed."));
    return;
  }
  m_folders.removeAll(m_folder);
  m_folders.push_back(name);
  m_folder = name;
  Scan();
}

void ReplayVideos::DeleteFolder()
{
  if (m_folder.isEmpty())
    return;
  const QString dir = FolderPath(m_folder);
  const QFileInfoList files =
      QDir(dir).entryInfoList({QStringLiteral("*") + VIDEO_SUFFIX}, QDir::Files);
  const QString question =
      files.size() == 1 ?
          tr("Delete the folder \"%1\"? Its %2 will go back to the main list.")
              .arg(m_folder, m_one) :
          tr("Delete the folder \"%1\"? Its %2 %3 will go back to the main list.")
              .arg(m_folder)
              .arg(files.size())
              .arg(m_many);
  if (QMessageBox::question(this, tr("Delete Folder"), question,
                            QMessageBox::Yes | QMessageBox::No,
                            QMessageBox::No) != QMessageBox::Yes)
  {
    return;
  }
  for (const QFileInfo& file : files)
    QFile::rename(file.absoluteFilePath(), FreeTarget(Root(), file.fileName()));
  if (m_watcher->directories().contains(dir))
    m_watcher->removePath(dir);
  if (!QDir().rmdir(dir))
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

void ReplayVideos::OpenFolder()
{
  const QString folder = FolderPath(m_folder);
  QDir().mkpath(folder);
  QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
}
