// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/OrcaEngine.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>

#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Version.h"
#include "Core/Config/GraphicsSettings.h"

namespace OrcaEngine
{
namespace
{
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
  for (const QString& name :
       {QStringLiteral("SubspaceNoGUI.exe"), QStringLiteral("DolphinNoGUI.exe"),
        QStringLiteral("dolphin-emu-nogui"),
        QStringLiteral("DolphinNoGUI"), QStringLiteral("dolphin-nogui")})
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
QString PrepareUserFolder(const std::string& game_id, QString* error)
{
  const QString user = QString::fromStdString(File::GetUserPath(D_USER_IDX));
  const QString root = user + QStringLiteral("Rollback");
  const QString config = root + QStringLiteral("/Config");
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
}
