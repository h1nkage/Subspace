// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QString>
#include <QStringList>
#include <QWidget>

class QComboBox;
class QFileSystemWatcher;
class QLabel;
class QLineEdit;
class QMenu;
class QPoint;
class QShowEvent;
class QTimer;
class QTreeWidget;

class ReplayVideos final : public QWidget
{
public:
  ReplayVideos(QString folder_name, QString one, QString many, QWidget* parent = nullptr);

  void Refresh();

protected:
  void showEvent(QShowEvent* event) override;

private:
  QString Root() const;
  QString FolderPath(const QString& folder) const;
  void Scan();
  void FillFolderBox();
  void ApplySearch();
  QStringList Selected() const;
  void Play(const QString& path);
  void ShowMenu(const QPoint& where);
  void ShowInFolder(const QString& path);
  void Rename(const QString& path);
  void Delete(const QStringList& paths);
  void AddFolderActions(QMenu* menu, const QStringList& paths);
  void MoveToFolder(const QStringList& paths, const QString& folder);
  QString AskFolderName(const QString& title, const QString& start);
  void NewFolder(const QStringList& paths);
  void RenameFolder();
  void DeleteFolder();
  void OpenFolder();

  QString m_folder_name;
  QString m_one;
  QString m_many;
  QString m_folder;
  QStringList m_folders;
  QLineEdit* m_search;
  QComboBox* m_folder_box;
  QTreeWidget* m_list;
  QLabel* m_status;
  QFileSystemWatcher* m_watcher;
  QTimer* m_rescan;
  bool m_dirty = true;
};
