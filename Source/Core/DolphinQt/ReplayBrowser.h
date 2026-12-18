// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <QDate>
#include <QPixmap>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "Common/CommonTypes.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"

class QBoxLayout;
class QButtonGroup;
class QCalendarWidget;
class QComboBox;
class QEvent;
class QFileSystemWatcher;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QToolButton;
class QResizeEvent;
class QTimer;
class QVBoxLayout;

class ReplayBrowser final : public QWidget
{
public:
  enum class Kind
  {
    Host,
    Replays,
    Renders,
    Clips,
  };

  explicit ReplayBrowser(QWidget* parent = nullptr, Kind kind = Kind::Host);

  void Refresh();
  void SetPlayAllowed(std::function<bool()> allowed);

  struct Entry
  {
    std::string path;
    QString mode;
    QString folder;
    s64 seconds = 0;
    bool mode_stored = false;
    std::array<int, 4> groups{-1, -1, -1, -1};
    int stage_frame = 0;
    int player_count = 0;
    bool video = false;
    bool render = false;
    int from_frame = 0;
    int to_frame = 0;
    int height = 0;
    s64 bytes = 0;
    Orca::UX::ReplayInfo::Info info;
  };

protected:
  void showEvent(QShowEvent* event) override;
  void changeEvent(QEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  bool Videos() const;
  QString One() const;
  QString Many() const;
  std::filesystem::path Base() const;
  std::filesystem::path FolderDir(const QString& folder) const;
  void BuildList();
  void Scan();
  void OnScanned(int generation, std::vector<Entry> entries, QStringList dirs, QStringList folders,
                 bool art);
  void Rebuild();
  void FillFolderBox();
  void ArrangeTop();
  QStringList Terms() const;
  std::set<int> PlayerCounts() const;
  bool Filtering() const;
  bool Matches(const Entry& entry, const QStringList& terms) const;
  bool MatchesCharacters(const Entry& entry, const QStringList& terms) const;
  void ShowChips();
  void ClearFilters();
  void ApplyRowStyle();
  QString PickStyle() const;
  void PickDate(const QDate& date);
  void SetDates(const QDate& from, const QDate& to);
  void TypedDates();
  bool DatesSet() const;
  void PaintCalendar();
  QString DatesText() const;
  void AddCharacter(int group);
  void FillCharacterMenu();
  void FillStageMenu();
  QWidget* MakeRow(const Entry& entry);
  QWidget* MakeSide(const Entry& entry, const std::vector<int>& ports);
  void Click(const std::string& path, Qt::KeyboardModifiers modifiers);
  void ShowSelection();
  const Entry* Find(const std::string& path) const;
  void Play(const std::string& path);
  void ShowMenu(const std::string& path, const QPoint& where);
  void AddFolderActions(QMenu* menu, const std::vector<std::string>& paths);
  void AddPlayerFilter(const QString& name);
  void ShowInFolder(const std::string& path);
  void Rename(const std::string& path);
  void Delete(const std::vector<std::string>& paths);
  void MoveToFolder(const std::vector<std::string>& paths, const QString& folder);
  void RemoveFromFolder(const std::vector<std::string>& paths);
  QString AskFolderName(const QString& title, const QString& start);
  void NewFolder(const std::vector<std::string>& paths);
  void RenameFolder();
  void DeleteFolder();
  void OpenFolder();
  QPixmap StagePixmap(int stage);
  QPixmap FramePixmap(int frame);
  QPixmap StockPixmap(int character, int colour);
  QPixmap PortStockPixmap(int index);
  QPixmap NumberPixmap(int number, int colour);
  QPixmap GroupPixmap(int group);

  Kind m_kind;
  QWidget* m_inputs = nullptr;
  ReplayBrowser* m_replays = nullptr;
  ReplayBrowser* m_renders = nullptr;
  ReplayBrowser* m_clips = nullptr;
  QWidget* m_top_holder;
  QBoxLayout* m_top;
  QWidget* m_mode_part;
  QWidget* m_count_part;
  QButtonGroup* m_modes;
  QPushButton* m_any_mode;
  QLineEdit* m_search;
  QLineEdit* m_file_search = nullptr;
  QMenu* m_character_menu;
  QMenu* m_stage_menu;
  QToolButton* m_dates_button = nullptr;
  QCalendarWidget* m_calendar = nullptr;
  QLineEdit* m_date_from_box = nullptr;
  QLineEdit* m_date_to_box = nullptr;
  std::array<QPushButton*, 3> m_count_buttons{};
  QComboBox* m_sort;
  QWidget* m_chip_bar;
  QHBoxLayout* m_chips;
  QComboBox* m_folder_box;
  QPushButton* m_folder_menu;
  QVBoxLayout* m_rows;
  QLabel* m_page_label;
  QPushButton* m_prev;
  QPushButton* m_next;
  QLabel* m_status;
  QFileSystemWatcher* m_watcher;
  QTimer* m_rescan;
  std::vector<Entry> m_entries;
  QStringList m_folders;
  std::vector<std::string> m_shown;
  std::set<std::string> m_selected;
  std::map<std::string, QWidget*> m_row_widgets;
  std::string m_anchor;
  std::map<QString, QPixmap> m_art;
  std::function<bool()> m_play_allowed;
  QString m_mode;
  QString m_folder;
  std::vector<int> m_characters;
  std::set<int> m_stages;
  QString m_row_outline;
  QDate m_date_from;
  QDate m_date_to;
  int m_page = 0;
  int m_generation = 0;
  bool m_art_ready = false;
  bool m_dirty = true;
};
