// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/SaveNameDialog.h"

#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QObject>
#include <QString>

namespace SaveNameDialog
{
namespace
{
const QString SWITCH = QStringLiteral("--save-name");
const QString VIDEO_SUFFIX = QStringLiteral("mp4");

QString Value(const QStringList& arguments, const QString& name)
{
  const qsizetype at = arguments.indexOf(name);
  return at >= 0 && at + 1 < arguments.size() ? arguments[at + 1] : QString();
}

void WriteResult(const QString& result_path, const QString& chosen)
{
  if (result_path.isEmpty())
    return;
  const QString part = result_path + QStringLiteral(".part");
  QFile file(part);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    return;
  const QByteArray text = chosen.isEmpty() ? QByteArray("cancel\n") :
                                             QByteArray("ok\n") + chosen.toUtf8() + "\n";
  file.write(text);
  file.close();
  QFile::remove(result_path);
  QFile::rename(part, result_path);
}
}

std::optional<int> Run(const QStringList& arguments)
{
  if (!arguments.contains(SWITCH))
    return std::nullopt;
  const QString folder = Value(arguments, QStringLiteral("--folder"));
  const QString name = Value(arguments, QStringLiteral("--name"));
  const QString result_path = Value(arguments, QStringLiteral("--result"));
  QString title = Value(arguments, QStringLiteral("--title"));
  if (title.isEmpty())
    title = QObject::tr("Render As");
  if (!folder.isEmpty())
    QDir().mkpath(folder);
  QFileDialog dialog(nullptr, title, QDir(folder).filePath(name),
                     QObject::tr("MP4 video (*.mp4)"));
  dialog.setAcceptMode(QFileDialog::AcceptSave);
  dialog.setFileMode(QFileDialog::AnyFile);
  dialog.setDefaultSuffix(VIDEO_SUFFIX);
  dialog.setWindowFlag(Qt::WindowStaysOnTopHint, true);
  QString chosen;
  if (dialog.exec() == QDialog::Accepted && !dialog.selectedFiles().isEmpty())
  {
    chosen = QDir::toNativeSeparators(QFileInfo(dialog.selectedFiles().first()).absoluteFilePath());
    if (!chosen.endsWith(QStringLiteral(".mp4"), Qt::CaseInsensitive))
      chosen += QStringLiteral(".mp4");
  }
  WriteResult(result_path, chosen);
  return 0;
}
}
