// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QDate>
#include <QFont>
#include <QImage>
#include <QPixmap>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "Common/CommonTypes.h"
#include "Core/Orca/Games/Brawl/ReplayInfo.h"
#include "Core/Orca/NameFit.h"
#include "DolphinQt/Chat/SaveReplay.h"

class QAbstractItemModel;
class QAction;
class QBoxLayout;
class QButtonGroup;
class QCalendarWidget;
class QComboBox;
class QEvent;
class QFileSystemWatcher;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QListView;
class QMenu;
class QPaintEvent;
class QPainter;
class QPoint;
class QRect;
class QStackedWidget;
class QStyleOptionViewItem;
class QPushButton;
class QToolButton;
class QResizeEvent;
class QTimer;
class QVBoxLayout;

namespace HomeLook
{
class Note;
struct CellPlayer;
}  // namespace HomeLook

// The Replays page: the lists of replays, renders and clips over the home screen's background,
// each game a panel of its own as in the Spectate window, and under them Play and Close.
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
  // What the Close button does: the page is not a window of its own.
  void SetClose(std::function<void()> close);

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
  void paintEvent(QPaintEvent* event) override;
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
  // The shown page's rows: the entry of one, how it is drawn, its plain line and its tool tip.
  const Entry* RowEntry(int row) const;
  void PaintRow(QPainter* painter, const QStyleOptionViewItem& option, int row);
  QString RowText(int row);
  // `place`: the row's; made the picture's when the tip is the stage's name.
  QString RowTip(int row, const QPoint& at, QRect* place);
  QStringList Facts(const Entry& entry, bool stage_pictured) const;
  std::vector<HomeLook::CellPlayer> Players(const Entry& entry);
  QString PlayersText(const Entry& entry) const;
  QString LengthText(const Entry& entry) const;
  void RowsChanged();
  // The host's buttons.
  void SetIcons();
  void UpdatePlay();
  void PlayChosen();
  void Click(const std::string& path, Qt::KeyboardModifiers modifiers);
  void ShowSelection();
  const Entry* Find(const std::string& path) const;
  void Play(const std::string& path);
  void ShowMenu(const std::string& path, const QPoint& where);
  void AddSaveAction(QMenu* menu, const std::string& path);
  QString SaveText(SaveReplay::State state) const;
  void ShowSave(SaveReplay* save);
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
  QPixmap FacePixmap(int character);
  QPixmap PortStockPixmap(int index);
  // The height of a row's line of stocks: the tallest of their pictures, each drawn at its own
  // size.
  int StockLine();
  // Where the players of the shown page's rows stand, the same in every row `room` wide.
  const Orca::NameFit::Columns& PlayersColumns(const QFont& font, int room);
  QPixmap NumberPixmap(int number, int colour);
  QPixmap GroupPixmap(int group);

  Kind m_kind;
  QWidget* m_inputs = nullptr;
  ReplayBrowser* m_replays = nullptr;
  ReplayBrowser* m_renders = nullptr;
  ReplayBrowser* m_clips = nullptr;
  // The host's: the lists, its two buttons, the app's own background picture and the background
  // at this size.
  QStackedWidget* m_pages = nullptr;
  QAction* m_play = nullptr;
  QAction* m_close = nullptr;
  std::function<void()> m_on_close;
  QImage m_light;
  QPixmap m_back;
  bool m_back_warm = false;
  // A list's: its rows (indexes into m_entries of the shown page), the sentence of an empty list,
  // and whom it tells that another row was chosen.
  QListView* m_list = nullptr;
  QAbstractItemModel* m_model = nullptr;
  HomeLook::Note* m_empty = nullptr;
  std::vector<std::size_t> m_page_rows;
  std::function<void()> m_chosen_changed;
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

  std::string m_anchor;
  std::map<QString, QPixmap> m_art;
  std::function<bool()> m_play_allowed;
  QString m_mode;
  QString m_folder;
  std::vector<int> m_characters;
  std::set<int> m_stages;

  QDate m_date_from;
  QDate m_date_to;
  int m_page = 0;
  int m_generation = 0;
  bool m_art_ready = false;
  int m_stock_line = 0;  // 0: not measured yet
  // PlayersColumns for the page's rows as they are; empty: not measured yet.
  std::optional<Orca::NameFit::Columns> m_columns;
  QFont m_columns_font;
  int m_columns_room = 0;
  bool m_dirty = true;
};
