// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/OrcaEngine.h"

#include <filesystem>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QObject>

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Version.h"
#include "Core/Config/GraphicsSettings.h"
#include "DolphinQt/NetPlay/FolderUse.h"
#include "DolphinQt/ReplayLaunch.h"

namespace OrcaEngine
{
namespace
{
// In a folder that was made for a watched game, and only there: the app may remove it. Its second
// line names the launcher that made it or took it over: "launcher <process id> <start time>".
const QString WATCH_MARK = QStringLiteral("made-for-spectating.txt");
const QString LAUNCHER = QStringLiteral("launcher ");

void WriteMark(const QString& root)
{
  QFile mark(root + QLatin1Char('/') + WATCH_MARK);
  if (mark.open(QIODevice::WriteOnly))
  {
    mark.write(QStringLiteral("Subspace made this folder for a spectated game and removes it "
                              "afterwards.\n%1%2\n")
                   .arg(LAUNCHER, FolderUse::OwnName())
                   .toUtf8());
  }
}

// The launcher the folder's mark names. "" without a mark, or with one of an older build.
QString MarkedBy(const QString& root)
{
  QFile mark(root + QLatin1Char('/') + WATCH_MARK);
  if (!mark.open(QIODevice::ReadOnly))
    return {};
  for (const QString& line : QString::fromUtf8(mark.read(4096)).split(QLatin1Char('\n')))
  {
    if (line.startsWith(LAUNCHER))
      return line.mid(LAUNCHER.size()).trimmed();
  }
  return {};
}

// Copies a folder's files and subfolders into `to`. False on any failure.
bool CopyFolder(const QString& from, const QString& to)
{
  const QDir source(from);
  if (!source.exists() || !QDir().mkpath(to))
    return false;
  QDirIterator it(from, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden,
                  QDirIterator::Subdirectories);
  while (it.hasNext())
  {
    const QString path = it.next();
    const QString target = to + QLatin1Char('/') + source.relativeFilePath(path);
    if (it.fileInfo().isDir())
    {
      if (!QDir().mkpath(target))
        return false;
    }
    else
    {
      QFile::remove(target);
      if (!QFile::copy(path, target))
        return false;
    }
  }
  return true;
}

// What a further place's folder takes from the usual one. The compiled shaders and what else is
// kept from game to game, once: without them its first game would stutter as a new install's
// does. The engine's own notes (the shapes and names shown, the clip's settings, the help that
// was seen), at every start: they are set in the usual folder's games. What cannot be read just
// now, because the game in the usual folder has it, is left out.
void FillFromUsualFolder(const QString& usual, const QString& root)
{
  const QString cache = root + QStringLiteral("/Cache");
  if (!QDir(cache).exists())
  {
    const QDir source(usual + QStringLiteral("/Cache"));
    QDirIterator it(source.path(), QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
      const QString path = it.next();
      const QString target = cache + QLatin1Char('/') + source.relativeFilePath(path);
      if (QDir().mkpath(QFileInfo(target).path()))
        QFile::copy(path, target);
    }
  }
  const QDir notes(usual + QStringLiteral("/Config"));
  // Not ClipPart.txt: it names the clip that a game in the usual folder is saving just now.
  for (const QString& name :
       notes.entryList({QStringLiteral("ReplayOverlays.txt"), QStringLiteral("ReplayClip.txt"),
                        QStringLiteral("OrcaSeen.txt"), QStringLiteral("OrcaControls-*.txt"),
                        QStringLiteral("Switches.txt")},
                       QDir::Files))
  {
    const QString target = root + QStringLiteral("/Config/") + name;
    QFile::remove(target);
    QFile::copy(notes.filePath(name), target);
  }
}
}

QString PlaceFolder(int place)
{
  // The whole path, also when the launcher was given a relative one: it stands on the game's command
  // line, where other launchers read it (FolderUse::GameIn).
  const QString user = QString::fromStdString(File::GetUserPath(D_USER_IDX));
  QString usual = QStringLiteral("Rollback");
  if (QDir::isRelativePath(user))
    usual.prepend(QDir::cleanPath(QFileInfo(user).absoluteFilePath()) + QLatin1Char('/'));
  else
    usual.prepend(user);
  return place <= 1 ? usual : QStringLiteral("%1-%2").arg(usual).arg(place);
}

bool PlaceTaken(int place)
{
  const QString folder = PlaceFolder(place);
  if (FolderUse::GameIn(folder))
  {
    NOTICE_LOG_FMT(COMMON, "Watch: place {} is taken: a running game has its folder", place);
    return true;
  }
  const QString maker = place > 1 ? MarkedBy(folder) : QString();
  if (maker.isEmpty() || maker == FolderUse::OwnName() || !FolderUse::LauncherRuns(maker))
    return false;
  NOTICE_LOG_FMT(COMMON, "Watch: place {} is taken: launcher {} runs and made its folder", place,
                 maker.toStdString());
  return true;
}

QString NextLogPath(const QString& name)
{
  constexpr int OLD_NUMBERED_LOGS = 5;
  constexpr qint64 MAX_LOG_BYTES = 20 * 1024 * 1024;
  const QString logs = QString::fromStdString(File::GetUserPath(D_LOGS_IDX));
  for (int n = 1; n <= OLD_NUMBERED_LOGS; ++n)
    QFile::remove(logs + QStringLiteral("%1.%2.log").arg(name).arg(n));
  const QString path = logs + name + QStringLiteral(".log");
  if (QFileInfo(path).size() > MAX_LOG_BYTES)
    QFile::remove(path);
  QFile log(path);
  if (log.open(QIODevice::WriteOnly | QIODevice::Append))
  {
    const QString started = QDateTime::currentDateTime().toString(Qt::ISODate);
    log.write(QStringLiteral("\n==== %1 game started %2 ====\n")
                  .arg(QString::fromStdString(Common::GetScmDescStr()), started)
                  .toUtf8());
  }
  return path;
}

// The YG engine is built next to Dolphin (Binary/<arch>/ on Windows, the build's Binaries/ folder
// elsewhere).
QString Find()
{
  const QString dir = QCoreApplication::applicationDirPath();
  for (const QString& name : FolderUse::GamePrograms())
  {
    const QString path = dir + QLatin1Char('/') + name;
    if (QFileInfo(path).isExecutable())
      return path;
  }
  return {};
}
// The user folder the engine plays rollback games in (<user folder>/Rollback), made fresh for
// every game. Every player's must hold the same things the engine's compatibility key reads, or
// their games refuse each other (Orca/Session/Online.cpp CompatibilityKeyParts): so it gets the
// build's standard save for the game (Sys/Subspace/Saves/<game ID>, laid out as the save's title
// folder; no save when the build has none) and no per-game settings, never the player's own save
// or INIs. The player's settings that don't change the game (controllers, hotkeys, video) are
// copied in. Returns the folder, or "" with *error.
// Two engines cannot share it: each start makes it anew, and each engine puts the Wii session it
// finds there away. So further games watched at the same time have one each (`place`).
static QString PrepareFolder(const std::string& game_id, QString* error, int place)
{
  const QString user = QString::fromStdString(File::GetUserPath(D_USER_IDX));
  const QString usual = PlaceFolder(1);
  const QString root = PlaceFolder(place);
  const QString config = root + QStringLiteral("/Config");
  // A marked folder that a launcher left is this launcher's from now on (PlaceTaken was asked). One
  // without a mark was not made by the app: it gets none.
  if (place > 1 && (QFileInfo::exists(root) ? QFileInfo::exists(root + QLatin1Char('/') + WATCH_MARK) :
                                              QDir().mkpath(root)))
  {
    WriteMark(root);
  }
  if (!QDir().mkpath(config))
  {
    *error = QStringLiteral("can't create %1").arg(QDir::toNativeSeparators(config));
    return {};
  }
  for (const char* name : {"Dolphin.ini", "GFX.ini", "GCPadNew.ini", "GCKeyNew.ini", "Hotkeys.ini"})
  {
    const QString target = config + QLatin1Char('/') + QLatin1String(name);
    QFile::remove(target);
    const QString source = user + QStringLiteral("Config/") + QLatin1String(name);
    if (QFile::exists(source) && !QFile::copy(source, target))
    {
      *error = QStringLiteral("can't copy %1").arg(QLatin1String(name));
      return {};
    }
  }
  if (place > 1)
    FillFromUsualFolder(usual, root);
  QDir(root + QStringLiteral("/GameSettings")).removeRecursively();
  qputenv("ORCA_PLAYER_TEXTURES", Config::Get(Config::GFX_HIRES_TEXTURES) ? "on" : "off");

  // A disc's save lives under title 00010000/<the game ID's first four characters, in hex>.
  if (game_id.size() >= 4)
  {
    const QString title =
        root + QStringLiteral("/Wii/title/00010000/") +
        QString::fromLatin1(QByteArray::fromStdString(game_id.substr(0, 4)).toHex());
    QDir(title).removeRecursively();
    const QString standard = QString::fromStdString(File::GetSysDirectory()) +
                             QStringLiteral("Subspace/Saves/") + QString::fromStdString(game_id);
    if (QDir(standard).exists() && !CopyFolder(standard, title))
    {
      *error = QStringLiteral("can't copy the standard save");
      return {};
    }
  }
  return root;
}

// What a game that is about to start would take the folder of; nullopt when nothing is in its way.
static std::optional<FolderUse::Kind> InTheWay(FolderUse::Kind wanted, int place)
{
  using FolderUse::Kind;
  const std::optional<Kind> usual = FolderUse::GameIn(PlaceFolder(1));
  if (usual && (wanted != Kind::Watch || *usual != Kind::Watch || place == 1))
    return usual;
  if (wanted == Kind::Watch)
    return place > 1 && FolderUse::GameIn(PlaceFolder(place)) ? std::optional(Kind::Watch) :
                                                               std::nullopt;
  if (wanted == Kind::Match)
    return ReplayLaunch::WatchCount() > 0 ? std::optional(Kind::Watch) : std::nullopt;
  for (int further = 2; further <= PLACES_MOST; ++further)
  {
    if (QFileInfo::exists(PlaceFolder(further)) && FolderUse::GameIn(PlaceFolder(further)))
      return Kind::Watch;
  }
  return std::nullopt;
}

QString Refusal(FolderUse::Kind wanted, int place)
{
  using FolderUse::Kind;
  const std::optional<Kind> runs = InTheWay(wanted, place);
  if (!runs)
    return {};
  NOTICE_LOG_FMT(COMMON, "Folder: a start is refused: {} wanted (place {}), {} runs",
                 FolderUse::Word(wanted), place, FolderUse::Word(*runs));
  if (wanted == Kind::Replay && *runs == Kind::Watch)
    return QObject::tr("Replays can't be played while you are spectating.");
  if (wanted == Kind::Replay && *runs == Kind::Match)
    return QObject::tr("Replays can't be played during a match.");
  if (wanted == Kind::Watch && *runs == Kind::Replay)
    return QObject::tr("You can't spectate while a replay is playing.");
  if (wanted == Kind::Watch && *runs == Kind::Match)
  {
    return QObject::tr("You can't spectate while you are playing, searching for a match, or in a "
                       "With Friends room.");
  }
  if (*runs == Kind::Watch)
    return ReplayLaunch::CloseWatchersFirst();
  if (*runs == Kind::Replay)
    return QObject::tr("A replay is playing. Close its window first.");
  return QObject::tr("Close your game window first.");
}

QString LockRefusal()
{
  return QObject::tr("Close your game window first.");
}

GameStart::GameStart(FolderUse::Kind wanted, int place)
    : m_lock(std::in_place), m_kind(wanted), m_place(place)
{
  if (!m_lock->Held())
  {
    NOTICE_LOG_FMT(COMMON, "Folder: a start is refused: {} wanted (place {}), no lock",
                   FolderUse::Word(wanted), place);
    m_refusal = LockRefusal();
    m_lock.reset();
    return;
  }
  for (int each = 1; each <= PLACES_MOST; ++each)
    FolderUse::CleanNotes(PlaceFolder(each));
  m_refusal = OrcaEngine::Refusal(wanted, place);
  if (!m_refusal.isEmpty())
    m_lock.reset();
}

QString GameStart::PrepareUserFolder(const std::string& game_id, QString* error)
{
  if (!m_refusal.isEmpty())
  {
    *error = m_refusal;
    return {};
  }
  return PrepareFolder(game_id, error, m_place);
}

void GameStart::Started(qint64 pid)
{
  if (pid != 0 && m_refusal.isEmpty())
    FolderUse::NoteGame(PlaceFolder(m_place), m_kind, pid);
  m_lock.reset();
}

void RemoveWatchFolder(int place)
{
  namespace fs = std::filesystem;
  if (place < 2 || place > PLACES_MOST)
    return;
  const QString folder = PlaceFolder(place);
  const FolderUse::Lock lock;
  if (!lock.Held())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: folder of place {} stays: no lock", place);
    return;
  }
  const fs::path root = StringToPath(folder.toStdString());
  const fs::path mark = root / WATCH_MARK.toStdString();
  std::error_code ec;
  if (!fs::is_regular_file(mark, ec) || fs::is_symlink(root, ec))
    return;
  if (MarkedBy(folder) != FolderUse::OwnName())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: folder of place {} stays: another launcher's mark is in it", place);
    return;
  }
  if (FolderUse::GameIn(folder))
  {
    NOTICE_LOG_FMT(COMMON, "Watch: folder of place {} stays: a running game has it", place);
    return;
  }
  const auto holds_files = [](const fs::path& path) {
    std::error_code error;
    for (auto it = fs::recursive_directory_iterator(path, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error))
    {
      if (!it->is_directory(error))
        return true;
    }
    // Not known: it stays.
    return static_cast<bool>(error);
  };
  std::vector<fs::path> parts;
  for (auto it = fs::directory_iterator(root, ec); !ec && it != fs::directory_iterator();
       it.increment(ec))
  {
    parts.push_back(it->path());
  }
  int kept = 0;
  int failed = 0;
  for (const fs::path& part : parts)
  {
    if (part == mark)
      continue;
    const fs::path name = part.filename();
    if ((name == "ScreenShots" || name == "Dump" || name == "StateSaves") && holds_files(part))
    {
      ++kept;
      continue;
    }
    // Links are removed, not followed.
    std::error_code error;
    fs::remove_all(part, error);
    if (error)
      ++failed;
  }
  // With something left the mark stays too, so that the rest goes the next time.
  if (kept == 0 && failed == 0)
  {
    fs::remove(mark, ec);
    fs::remove(root, ec);
  }
  NOTICE_LOG_FMT(COMMON, "Watch: folder of place {}: {} ({} parts; {} with the player's own files "
                         "kept, {} could not be removed)",
                 place, fs::exists(root, ec) ? "still there" : "removed", parts.size(), kept,
                 failed);
}
}
