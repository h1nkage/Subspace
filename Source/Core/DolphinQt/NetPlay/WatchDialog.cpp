// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/WatchDialog.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <iterator>
#include <optional>
#include <utility>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QItemSelection>
#include <QItemSelectionModel>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMessageBox>
#include <QModelIndex>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScreen>
#include <QScrollBar>
#include <QShowEvent>
#include <QStringList>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/WatchList.h"
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/Chat/ChatPanel.h"
#include "DolphinQt/Chat/EngineLines.h"
#include "DolphinQt/Chat/GameChatWindow.h"
#include "DolphinQt/Chat/SaveReplay.h"
#include "DolphinQt/Account/AccountHooks.h"
#include "DolphinQt/Account/AccountSettings.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/NetPlay/FolderUse.h"
#include "DolphinQt/NetPlay/MatchDialog.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "DolphinQt/NetPlay/WatchListModel.h"
#include "DolphinQt/NetPlay/WatchRowDelegate.h"
#include "DolphinQt/NetPlay/WatchSettings.h"
#include "DolphinQt/QtUtils/OneByOne.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"
#include "DolphinQt/ReplayLaunch.h"
#include "DolphinQt/Resources.h"
#include "DolphinQt/Settings.h"

namespace
{
using Orca::WatchList::Game;
using Orca::WatchList::Kind;
using Orca::WatchList::Playable;
using Orca::WatchList::Sort;

constexpr int REFRESH_MS = 10000;
// With the window's own refreshes the account's friends are asked at most this often.
constexpr int FRIENDS_WITH_TIMER_MS = 20000;
// The button comes back this long after an answer (the server allows 60 requests a minute).
constexpr int REFRESH_BUTTON_MS = 2000;
// The running games' clocks are drawn again this often. Nothing is asked from the server for it.
constexpr int TICK_MS = 1000;
// The shown rows are noted in the log this long after the last change of the search.
constexpr int NOTE_MS = 400;
// The game's engine gives its window the plain title once, at some point of its start.
constexpr int NAMES_MS = 1000;
// A sentence about the watched games stays at least this long.
constexpr int HOLD_MS = 8000;
constexpr int FAILURES_BEFORE_CLEARING = 3;
constexpr s64 MAX_BODY = 1024 * 1024;
constexpr int MAX_SEARCH = 64;
constexpr int TITLE_PIXELS = 26;
// The window as it opens, and the least it can be made; both give way to a small screen. A row is
// as high as the stage's picture and what is around it (HomeLook::CELL_ROW_H, 108): it opens with
// room for about four rows. At the least width four players' portraits and "vs." still stand in
// one line beside the picture and the facts; their names are cut with dots. (768: at 720 the
// facts had 150 pixels left beside four players, too little for "Ranked - 1 - 0 (best of 3)".)
constexpr QSize OPENS_AT(960, 672);
constexpr QSize LEAST(768, 480);
// What a screen's usable part loses to the window's own frame and title.
constexpr QSize FRAME(16, 48);
using HomeLook::BACK_MIDDLE;
using HomeLook::CORNER;
using HomeLook::Mix;
using HomeLook::PANEL_ALPHA;
// In the order of Orca::WatchList::Sort.
constexpr std::array<const char*, 4> SORT_WORDS{"newest", "mode", "spectators", "time"};

using HomeLook::ModeButton;
using HomeLook::NoStrip;
using HomeLook::Panel;
using HomeLook::SeeThrough;

// A check box gets that rule only under the app's own dark style, where the strip is: in the other
// themes (Fusion) the rule would also take the face out of its box, and nothing fills behind it.
void NoStripOnBox(QCheckBox* box)
{
  if (!box)
    return;
  // Told by the chosen theme, not by the style's name: with a style sheet on the app, as there
  // always is here, the app's style is the style sheet's own and has another name.
  const Settings::StyleType type = Settings::Instance().GetStyleType();
  const bool fusion = type == Settings::StyleType::FusionLight ||
                      type == Settings::StyleType::FusionDarkGray ||
                      type == Settings::StyleType::FusionDark;
  const QString rule =
      fusion ? QString() : QStringLiteral("#watch_catchup { background: transparent; }");
  box->setObjectName(QStringLiteral("watch_catchup"));
  if (box->styleSheet() != rule)
    box->setStyleSheet(rule);
  // The box takes the app's colours, every one of them named, and none from the panel it sits on:
  // the panel's see-through rule makes the panel's own Window colour "nothing", and the box's
  // outline, drawn from that colour, was not to be seen.
  const QPalette app = QApplication::palette();
  QPalette own;
  for (const QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled})
  {
    for (int role = 0; role < QPalette::NColorRoles; ++role)
    {
      const auto r = static_cast<QPalette::ColorRole>(role);
      if (r != QPalette::NoRole)
        own.setBrush(group, r, app.brush(group, r));
    }
  }
  // In a dark theme the empty box's outline, a darker shade of Window, was hardly to be seen.
  if (HomeLook::IsDark(app))
    own.setColor(QPalette::Window, Mix(app.color(QPalette::Window), app.color(QPalette::WindowText), 0.5));
  if (box->palette() != own)
    box->setPalette(own);
}

// The screen's usable part, less a window's frame.
QSize RoomOnScreen(const QWidget* widget)
{
  const QScreen* const screen = widget ? widget->screen() : nullptr;
  return screen ? screen->availableGeometry().size() - FRAME : QSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
}

// How many games are watched at once. A test's switch makes it smaller, never larger.
size_t WatchMost()
{
  const int asked = Chat::TestSwitch("ORCA_TEST_WATCH_MOST").toInt();
  return asked > 0 ? std::min<size_t>(asked, Orca::WatchList::WATCHED_AT_ONCE_MOST) :
                     Orca::WatchList::WATCHED_AT_ONCE_MOST;
}

std::string KeyOf(const std::string& site, const std::string& id)
{
  return site + '\n' + id;
}

// The window's name, in the letters of the home screen's buttons. The background picture is dark
// in every theme: the letters have the colour of those on the home screen's buttons. As the home
// screen's largest names, it stays as the font draws it.
class Title final : public QWidget
{
public:
  explicit Title(const QString& text) : m_text(text)
  {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    SeeThrough(this, QStringLiteral("watch_title"));
  }

  QSize sizeHint() const override { return {200, TITLE_PIXELS + 12}; }

protected:
  void paintEvent(QPaintEvent*) override
  {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setFont(HomeLook::NameFont(TITLE_PIXELS));
    painter.setPen(HomeLook::Tint(HomeLook::Warm(), 244, 240, 255));
    painter.drawText(rect(), Qt::AlignCenter, m_text);
  }

private:
  const QString m_text;
};
}  // namespace

WatchDialog::WatchDialog(std::function<bool()> allowed, QWidget* parent)
    : QDialog(parent), m_allowed(std::move(allowed))
{
  setWindowTitle(tr("Spectate"));
  // The home screen's background, which comes with the app.
  m_light = QImage(QString::fromStdString(File::GetSysDirectory() + "Resources/home_light.png"))
                .convertToFormat(QImage::Format_RGB32);

  m_model = new WatchListModel(this);
  m_art = new WatchArt(this);
  m_model->SetStagePictured([this](int stage) { return !m_art->Stage(stage).isNull(); });

  // Above the list: the search, the modes, the order.
  m_search = new QLineEdit;
  m_search->setPlaceholderText(tr("Search by player name"));
  m_search->setAccessibleName(tr("Search by player name"));
  m_search->setClearButtonEnabled(true);
  m_search->setMaxLength(MAX_SEARCH);
  // Room for its hint and its clear button.
  m_search->setMinimumWidth(
      m_search->fontMetrics().horizontalAdvance(m_search->placeholderText()) + 48);
  m_search->installEventFilter(this);
  connect(m_search, &QLineEdit::textChanged, this, [this](const QString& text) {
    m_model->SetSearch(text);
    Narrowed();
  });

  auto* const narrow = new Panel;
  auto* const narrow_layout = new QHBoxLayout(narrow);
  narrow_layout->setContentsMargins(10, 8, 10, 8);
  narrow_layout->setSpacing(6);
  narrow_layout->addWidget(m_search, 1);
  narrow_layout->addSpacing(6);
  const auto add_mode = [this, narrow_layout](const QString& name, const char* word,
                                              std::optional<Kind> kind) {
    auto* const button = new ModeButton(name);
    // The first one is on: every mode.
    button->setChecked(!kind.has_value());
    connect(button, &QAbstractButton::toggled, this, [this, word, kind](bool on) {
      if (!on)
        return;
      m_mode_word = word;
      m_model->SetFriendsOnly(false);
      m_model->SetKind(kind);
      Narrowed();
    });
    narrow_layout->addWidget(button);
    return button;
  };
  // The owner's order: All, Friends, Ranked, Tournament, Casual.
  ModeButton* const all = add_mode(tr("All"), "all", std::nullopt);
  // [accounts] Friends: the games at least one friend is in. The same button as the others.
  auto* const friends = new ModeButton(tr("Friends"));
  connect(friends, &QAbstractButton::toggled, this, [this](bool on) {
    if (!on)
      return;
    m_mode_word = "friends";
    m_model->SetKind(std::nullopt);
    m_model->SetFriendsOnly(true);
    Narrowed();
    // Which games friends are in is asked now, not only when the Friends List window opens.
    AccountHooks::Instance()->RefreshQuietly();
  });
  narrow_layout->addWidget(friends);
  {
    AccountHooks* const account = AccountHooks::Instance();
    m_model->SetFriendWatchIds(account->FriendWatchIds());
    connect(account, &AccountHooks::FriendWatchIdsChanged, m_model,
            &WatchListModel::SetFriendWatchIds);
    // After the model took them: with Friends on, the rows changed. The sentence in the list's
    // middle ("No games match...") goes when there are rows now, and comes when there are none.
    connect(account, &AccountHooks::FriendWatchIdsChanged, this, [this] { Narrowed(); });
    const auto friends_state = [friends, all, account] {
      const QString why = account->WhyNoFriends();
      // For a guest: greyed with a tool tip (the owner's accepted recommendation), or not shown.
      friends->setVisible(why.isEmpty() || AccountSettings::FRIENDS_FILTER_GREYED_FOR_GUEST);
      friends->setEnabled(why.isEmpty());
      friends->setToolTip(why);
      // Signed out while Friends was on: back to All.
      if (!why.isEmpty() && friends->isChecked())
        all->setChecked(true);
    };
    connect(account, &AccountHooks::Changed, this, friends_state);
    friends_state();
  }
  add_mode(tr("Ranked"), "ranked", Kind::Ranked);
  add_mode(tr("Tournament"), "tournament", Kind::Tournament);
  add_mode(tr("Casual"), "casual", Kind::Casual);
  narrow_layout->addSpacing(6);
  auto* const sort_label = new QLabel(tr("Sort by"));
  NoStrip(sort_label, QStringLiteral("watch_sort_label"));
  narrow_layout->addWidget(sort_label);
  m_sort = new QComboBox;
  m_sort->setAccessibleName(tr("Sort by"));
  m_sort->addItem(tr("Newest"), static_cast<int>(Sort::Server));
  m_sort->addItem(tr("Mode"), static_cast<int>(Sort::Mode));
  m_sort->addItem(tr("Spectators"), static_cast<int>(Sort::Spectators));
  m_sort->addItem(tr("Time"), static_cast<int>(Sort::Time));
  connect(m_sort, &QComboBox::currentIndexChanged, this, [this](int) {
    m_model->SetSort(static_cast<Sort>(m_sort->currentData().toInt()));
    Narrowed();
  });
  narrow_layout->addWidget(m_sort);

  // The owner's words (2026-12-25), two lines, above the list as in With Friends' Online Now.
  auto* const hint = new QLabel(
      tr("Double-click to quickly watch a game.\n"
         "Ctrl+Left Click to select/deselect multiple games, then click \"Spectate\" to open them "
         "(max %1).")
          .arg(Orca::WatchList::WATCHED_AT_ONCE_MOST));
  hint->setTextFormat(Qt::PlainText);
  NoStrip(hint, QStringLiteral("watch_hint"));
  auto* const hint_panel = new Panel;
  auto* const hint_layout = new QHBoxLayout(hint_panel);
  hint_layout->setContentsMargins(10, 6, 10, 6);
  hint_layout->addWidget(hint);

  // The games. The rows draw their own panels; between them the background shows. A click selects
  // one; Ctrl and a click adds or takes away one; nothing else selects several (the owner's rule).
  m_list = new OneByOne<QListView>;
  m_list->setModel(m_model);
  m_list->setItemDelegate(new WatchRowDelegate(m_model, m_art, m_list));
  m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_list->setSelectionBehavior(QAbstractItemView::SelectRows);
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
  SeeThrough(m_list, QStringLiteral("watch_games"));
  m_list->setAccessibleName(tr("Games"));
  m_list->setMinimumHeight(72);
  m_list->installEventFilter(this);
  // The shortcut is for that one game, whatever else is selected. Two quick clicks with Ctrl held
  // are not it.
  connect(m_list, &QListView::doubleClicked, this, [this](const QModelIndex& index) {
    const Game* const game = m_model->GameAt(index);
    if (game && !QApplication::keyboardModifiers().testFlag(Qt::ControlModifier))
      Watch(std::vector<Game>{*game});
  });
  connect(m_list->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this] {
    if (m_selecting)
      return;
    // Those that stay selected keep their order; a new one goes to the end.
    std::vector<std::string> now;
    for (const QModelIndex& row : m_list->selectionModel()->selectedIndexes())
    {
      if (const Game* const game = m_model->GameAt(row))
        now.push_back(game->id);
    }
    const auto in = [](const std::vector<std::string>& ids, const std::string& id) {
      return std::find(ids.begin(), ids.end(), id) != ids.end();
    };
    std::erase_if(m_chosen, [&](const std::string& id) { return !in(now, id); });
    for (const std::string& id : now)
    {
      if (!in(m_chosen, id))
        m_chosen.push_back(id);
    }
    UpdateButtons();
  });
  connect(m_list->selectionModel(), &QItemSelectionModel::currentChanged, this,
          [this](const QModelIndex& index) {
            const Game* const game = m_selecting ? nullptr : m_model->GameAt(index);
            if (game)
              m_current = game->id;
          });
  // After the view's and its selection's own handling of it, which were connected first.
  connect(m_model, &QAbstractItemModel::modelReset, this, &WatchDialog::Reselect);
  connect(m_art, &WatchArt::Loaded, this, [this] { m_list->viewport()->update(); });

  // What the window has to say. With no rows it stands in the list's middle; with rows it is a
  // line of its own under the list, which takes no room while there is nothing to say.
  m_empty = new HomeLook::Note(m_list);
  m_status = new QLabel;
  m_status->setTextFormat(Qt::PlainText);
  m_status->setWordWrap(true);
  m_status->setAlignment(Qt::AlignCenter);
  NoStrip(m_status, QStringLiteral("watch_status"));
  m_status_panel = new Panel;
  auto* const status_layout = new QHBoxLayout(m_status_panel);
  status_layout->setContentsMargins(10, 6, 10, 6);
  status_layout->addWidget(m_status);
  m_status_panel->hide();

  m_catchup = new QCheckBox(tr("Catch up to live when spectating"));
  m_catchup->setChecked(Config::Get(WatchSettings::CATCHUP));
  NoStripOnBox(m_catchup);
  m_catchup->setToolTip(tr("Off: A game you join late plays from its start at normal speed.\nOn: "
                           "It is fast-forwarded without sound until you see what is happening "
                           "now."));
  connect(m_catchup, &QCheckBox::toggled, this, [](bool on) {
    Config::SetBaseOrCurrent(WatchSettings::CATCHUP, on);
    Config::Save();
  });

  m_watch = new QAction(tr("Spectate"), this);
  m_refresh = new QAction(tr("Refresh"), this);
  m_close = new QAction(tr("Close"), this);
  SetIcons();
  connect(m_watch, &QAction::triggered, this, &WatchDialog::WatchChosen);
  connect(m_refresh, &QAction::triggered, this, &WatchDialog::Refresh);
  connect(m_close, &QAction::triggered, this, &QDialog::reject);
  // The catch-up choice on a panel as small as it is, left of the buttons.
  auto* const catchup_panel = new Panel;
  catchup_panel->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
  auto* const catchup_layout = new QHBoxLayout(catchup_panel);
  catchup_layout->setContentsMargins(10, 6, 10, 6);
  catchup_layout->addWidget(m_catchup);
  auto* const buttons = new QHBoxLayout;
  buttons->addWidget(catchup_panel, 0, Qt::AlignVCenter);
  buttons->addStretch();
  buttons->addWidget(new RaisedButton(m_watch, true));
  buttons->addWidget(new RaisedButton(m_refresh, true));
  buttons->addWidget(new RaisedButton(m_close, true));

  m_timer = new QTimer(this);
  m_timer->setInterval(REFRESH_MS);
  connect(m_timer, &QTimer::timeout, this, &WatchDialog::Refresh);
  m_tick = new QTimer(this);
  m_tick->setInterval(TICK_MS);
  connect(m_tick, &QTimer::timeout, this, [this] { m_model->Tick(); });
  m_note = new QTimer(this);
  m_note->setSingleShot(true);
  m_note->setInterval(NOTE_MS);
  connect(m_note, &QTimer::timeout, this, [this] {
    const std::string line =
        fmt::format("{} of {} games shown: mode {}, sorted by {}, search of {} letters",
                    m_model->rowCount(), m_model->Total(), m_mode_word,
                    SORT_WORDS[static_cast<size_t>(std::clamp(m_sort->currentIndex(), 0, 3))],
                    m_search->text().trimmed().size());
    if (line == m_noted)
      return;
    m_noted = line;
    NOTICE_LOG_FMT(COMMON, "Watch: {}", line);
  });

  m_names = new QTimer(this);
  m_names->setInterval(NAMES_MS);
  connect(m_names, &QTimer::timeout, this, &WatchDialog::NameGameWindows);
  m_hold = new QTimer(this);
  m_hold->setSingleShot(true);
  m_hold->setInterval(HOLD_MS);

  // Below the list: the watched games' chats, one shown at a time (FreeWatcher makes them). It
  // comes with the first watched game; until then the panel takes no room.
  m_lower = new Panel;
  m_lower_layout = new QVBoxLayout(m_lower);
  m_lower_layout->setContentsMargins(10, 8, 10, 8);
  m_which_row = new QWidget;
  SeeThrough(m_which_row, QStringLiteral("watch_which_row"));
  auto* const which_layout = new QHBoxLayout(m_which_row);
  which_layout->setContentsMargins(0, 0, 0, 0);
  auto* const which_label = new QLabel(tr("Game"));
  NoStrip(which_label, QStringLiteral("watch_which_label"));
  which_layout->addWidget(which_label);
  m_which = new QComboBox;
  m_which->setAccessibleName(tr("Game"));
  m_which->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
  m_which->setMinimumContentsLength(20);
  which_layout->addWidget(m_which, 1);
  connect(m_which, &QComboBox::activated, this, [this](int at) {
    if (at >= 0 && static_cast<size_t>(at) < m_watchers.size())
      ShowWatcher(m_watchers[at].get());
  });
  m_lower_layout->addWidget(m_which_row);
  m_which_row->hide();
  m_lower->hide();

  m_layout = new QVBoxLayout;
  m_layout->setContentsMargins(14, 10, 14, 10);
  m_layout->setSpacing(8);
  m_layout->addWidget(new Title(tr("Spectate")));
  m_layout->addWidget(narrow);
  m_layout->addWidget(hint_panel);
  m_layout->addWidget(m_list, 3);
  m_layout->addWidget(m_status_panel);
  m_layout->addWidget(m_lower);
  m_layout->addLayout(buttons);
  setLayout(m_layout);
  // Never narrower than the row above the list needs, and never larger than the screen has room
  // for: on a small screen with large letters the buttons below would be off it.
  const QSize room = RoomOnScreen(parent ? parent : this);
  const QSize least =
      QSize(std::max(LEAST.width(), m_layout->minimumSize().width()), LEAST.height()).boundedTo(room);
  setMinimumSize(least);
  resize(OPENS_AT.boundedTo(room).expandedTo(least));
  UpdateButtons();
}

WatchDialog::~WatchDialog()
{
  m_closing = true;
  if (m_worker.joinable())
    m_worker.join();
  // All are asked to close first. One takes about three seconds for it; several at once, longer.
  int open = 0;
  for (const auto& watcher : m_watchers)
  {
    if (!watcher->process)
      continue;
    ++open;
    watcher->process->disconnect(this);
    watcher->process->terminate();
  }
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(4 + open);
  for (const auto& watcher : m_watchers)
  {
    if (!watcher->process)
      continue;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        end - std::chrono::steady_clock::now());
    const bool closed =
        watcher->process->waitForFinished(std::max(static_cast<int>(left.count()), 1)) ||
        watcher->process->state() == QProcess::NotRunning;
    if (!closed)
    {
      watcher->process->kill();
      watcher->process->waitForFinished(1000);
    }
    NOTICE_LOG_FMT(COMMON, "Watch: the launcher closes, and the watch window with it (place {}{})",
                   watcher->place, closed ? "" : ", it had to be stopped");
    ReadLastOutput(watcher.get());
    if (watcher->process->state() == QProcess::NotRunning)
      OrcaEngine::RemoveWatchFolder(watcher->place);
  }
}

void WatchDialog::showEvent(QShowEvent* event)
{
  QDialog::showEvent(event);
  if (event->spontaneous())
    return;
  NOTICE_LOG_FMT(COMMON, "Watch: opened");
  m_logged.clear();
  m_noted.clear();
  m_timer->start();
  m_tick->start();
  // Each opening looks for the disc's pictures until they are there.
  m_art->Load();
  Refresh();
}

void WatchDialog::hideEvent(QHideEvent* event)
{
  QDialog::hideEvent(event);
  if (event->spontaneous())
    return;
  m_timer->stop();
  m_tick->stop();
}

void WatchDialog::paintEvent(QPaintEvent*)
{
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
                        QPointF(place.center().x(), place.height() * BACK_MIDDLE));
  }
  QPainter(this).drawPixmap(0, 0, m_back);
}

void WatchDialog::changeEvent(QEvent* event)
{
  QDialog::changeEvent(event);
  if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange)
  {
    m_back = {};
    SetIcons();
    NoStripOnBox(m_catchup);
    update();
  }
}

void WatchDialog::SetIcons()
{
  // Before the buttons are made there is nothing to give them to.
  if (!m_watch || !m_refresh || !m_close)
    return;
  m_watch->setIcon(Resources::GetThemeIcon("play"));
  m_refresh->setIcon(Resources::GetThemeIcon("refresh"));
  m_close->setIcon(style()->standardIcon(QStyle::SP_DialogCloseButton));
}

void WatchDialog::keyPressEvent(QKeyEvent* event)
{
  switch (event->key())
  {
  case Qt::Key_Escape:
    // First the search goes, then the window.
    if (!m_search->text().isEmpty())
    {
      m_search->clear();
      event->accept();
      return;
    }
    break;
  case Qt::Key_Return:
  case Qt::Key_Enter:
    // Not QDialog's own handling: it would press whichever push button it finds. On a button that
    // has the focus (Close, Refresh, a mode) Enter presses that button, as it did in the window
    // before this one; the home screen's kind of button does not take Enter itself. On the
    // catch-up box it spectates, as before.
    if (auto* const button = qobject_cast<QAbstractButton*>(focusWidget());
        button && !qobject_cast<QCheckBox*>(button))
    {
      if (!event->isAutoRepeat())
        button->click();
      event->accept();
      return;
    }
    if (!event->isAutoRepeat() && m_watch->isEnabled())
      WatchChosen();
    event->accept();
    return;
  default:
    if (TypeIntoSearch(event))
      return;
    break;
  }
  QDialog::keyPressEvent(event);
}

bool WatchDialog::eventFilter(QObject* watched, QEvent* event)
{
  if (event->type() == QEvent::KeyPress)
  {
    auto* const key = static_cast<QKeyEvent*>(event);
    // The list would take letters for its own search by the rows' first letters.
    if (watched == m_list && TypeIntoSearch(key))
      return true;
    // From the search box the arrows still move through the games.
    if (watched == m_search &&
        (key->key() == Qt::Key_Up || key->key() == Qt::Key_Down || key->key() == Qt::Key_PageUp ||
         key->key() == Qt::Key_PageDown))
    {
      QCoreApplication::sendEvent(m_list, event);
      return true;
    }
  }
  return QDialog::eventFilter(watched, event);
}

bool WatchDialog::TypeIntoSearch(QKeyEvent* event)
{
  if (event->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))
    return false;
  const bool erase = event->key() == Qt::Key_Backspace;
  const QString text = event->text();
  if (erase ? m_search->text().isEmpty() : text.isEmpty() || !text.front().isPrint())
    return false;
  // A space is not the start of a name.
  if (!erase && m_search->text().isEmpty() && text.trimmed().isEmpty())
    return false;
  // Not with a reason that selects what is there: the key goes behind it.
  m_search->setFocus(Qt::OtherFocusReason);
  m_search->end(false);
  if (erase)
    m_search->backspace();
  else
    m_search->insert(text);
  event->accept();
  return true;
}

void WatchDialog::Refresh()
{
  if (m_loading)
    return;
  if (m_worker.joinable())
    m_worker.join();
  m_loading = true;
  m_refresh->setEnabled(false);
  const std::string site = MatchServerSite(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER));
  if (site != m_site)
  {
    m_site = site;
    m_listed = false;
    m_model->Clear();
  }
  if (m_model->Total() == 0 && m_failures == 0 && m_status->text().isEmpty())
    Say(tr("Loading..."));
  if (m_logged.empty())
    NOTICE_LOG_FMT(COMMON, "Watch: list asked from {}", site);
  // [accounts] With the list, the games friends are in (for the Friends button): when the window
  // opens and at each press of Refresh (at most once in ten seconds), and with the window's own
  // refreshes (at most once in twenty). Nothing is asked for a guest.
  AccountHooks::Instance()->RefreshQuietly(sender() == m_timer ? FRIENDS_WITH_TIMER_MS : 0);
  m_worker = std::thread(&WatchDialog::Fetch, this, site);
}

void WatchDialog::Fetch(std::string site)
{
  const auto start = std::chrono::steady_clock::now();
  Common::HttpRequest http(std::chrono::seconds(8), [this](s64, s64 received, s64, s64) {
    return !m_closing && received <= MAX_BODY;
  });
  const Common::HttpRequest::Response response =
      http.Get(site + "/v1/watch", {}, Common::HttpRequest::AllowedReturnCodes::All);
  if (m_closing)
    return;
  const int status = response ? http.GetLastResponseCode() : 0;
  std::string body = response ? std::string(response->begin(), response->end()) : std::string();
  const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - start)
                                      .count());
  QueueOnObject(this, [this, site = std::move(site), status, body = std::move(body), ms] {
    Done(site, status, body, ms);
  });
}

void WatchDialog::Done(const std::string& site, int status, const std::string& body, int ms)
{
  m_loading = false;
  QTimer::singleShot(REFRESH_BUTTON_MS, this, [this] {
    if (!m_loading)
      m_refresh->setEnabled(true);
  });
  if (status != 200)
  {
    Failed(status, status == 0 ? "no answer" : "refused");
    return;
  }
  Orca::WatchList::List list;
  if (!Orca::WatchList::Parse(body, static_cast<int>(Orca::UX::ReplayCapture::PLAYBACK_COMPAT),
                              static_cast<int>(Orca::UX::ReplayCapture::PLAYBACK_COMPAT_MIN),
                              &list))
  {
    Failed(status, "not a list");
    return;
  }
  m_failures = 0;
  m_site = site;
  m_listed = true;
  // An older server says nothing of fighters, stages or scores: those rows show less.
  const auto count = [&list](const auto& has) {
    return std::count_if(list.games.begin(), list.games.end(), has);
  };
  const std::string line =
      fmt::format("{} games, full {}, fighters in {}, stage in {}, score in {}", list.games.size(),
                  list.full, count([](const Game& game) { return !game.fighters.empty(); }),
                  count([](const Game& game) { return game.stage >= 0; }),
                  count([](const Game& game) { return game.score[0] >= 0; }));
  if (line != m_logged)
  {
    m_logged = line;
    NOTICE_LOG_FMT(COMMON, "Watch: list: {}, {} ms", line, ms);
  }
  // The rows are made anew and the chosen one is selected again, which would bring it into view:
  // the list stays where the user left it.
  const int scrolled = m_list->verticalScrollBar()->value();
  // The game of a clicked link, whatever the search and the mode show of the list.
  std::optional<Game> linked;
  if (!m_linked.empty())
  {
    const auto found = std::find_if(list.games.begin(), list.games.end(),
                                    [this](const Game& game) { return game.id == m_linked; });
    if (found != list.games.end())
      linked = *found;
  }
  m_model->SetList(std::move(list));
  m_list->doItemsLayout();
  m_list->verticalScrollBar()->setValue(scrolled);
  m_sentence = ListSentence();
  if (!m_hold->isActive())
    Say(m_sentence);
  m_note->start();
  if (m_linked.empty())
    return;
  if (linked)
  {
    NOTICE_LOG_FMT(COMMON, "Watch: link: {} is in the list", m_linked);
    m_linked.clear();
    m_linked_ask_again = false;
    Watch({*linked});
  }
  else if (m_linked_ask_again)
  {
    m_linked_ask_again = false;
    Refresh();
  }
  else
  {
    NOTICE_LOG_FMT(COMMON, "Watch: link: {} is not in the list", m_linked);
    m_linked.clear();
    SayForAWhile(tr("The match of your link is over or can't be spectated."));
  }
}

void WatchDialog::WatchLinked(const std::string& id)
{
  NOTICE_LOG_FMT(COMMON, "Watch: link: {} clicked, a list is {}", id,
                 m_loading ? "on its way" : "asked for");
  m_linked = id;
  m_linked_ask_again = m_loading;
  SayForAWhile(tr("Looking for the match of your link..."));
  Refresh();
}

void WatchDialog::Failed(int status, const std::string& why)
{
  ++m_failures;
  if (!m_linked.empty())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: link: {} given up, no list", m_linked);
    m_linked.clear();
    m_linked_ask_again = false;
    m_hold->stop();
  }
  const std::string line = fmt::format("{} ({})", status, why);
  if (line != m_logged)
  {
    m_logged = line;
    NOTICE_LOG_FMT(COMMON, "Watch: list failed: {}", line);
  }
  // One missed answer keeps the rows; an old list is not kept for long.
  if (status == 404 || m_failures >= FAILURES_BEFORE_CLEARING)
  {
    m_listed = false;
    m_model->Clear();
  }
  Say(status == 404 ? tr("This server doesn't have a list of games yet.") :
      status == 0   ? tr("Couldn't reach the server.") :
                      tr("The server couldn't send the list of games. Trying again in a moment."));
}

void WatchDialog::Say(const QString& text)
{
  m_status->setText(text);
  PlaceSentence();
}

void WatchDialog::PlaceSentence()
{
  const QString text = m_status->text();
  const bool rows = m_model->rowCount() > 0;
  m_empty->Say(rows ? QString() : text);
  m_status_panel->setVisible(rows && !text.isEmpty());
}

QString WatchDialog::ListSentence() const
{
  if (m_model->Full())
    return tr("Too many people are spectating right now. Try again in a few minutes.");
  if (m_model->Total() == 0)
    return tr("Nobody is playing right now.");
  if (m_model->rowCount() == 0)
    return tr("No games match your search or the chosen mode.");
  return QString();
}

void WatchDialog::Narrowed()
{
  // Only the list's own sentence is replaced: not an error's, and not what a watched game said.
  if (m_listed && m_failures == 0 && m_status->text() == m_sentence)
  {
    m_sentence = ListSentence();
    m_status->setText(m_sentence);
  }
  // With or without a new sentence: it stands in the list's middle only while there are no rows.
  PlaceSentence();
  m_note->start();
}

void WatchDialog::Reselect()
{
  m_selecting = true;
  QItemSelection rows;
  std::erase_if(m_chosen, [&](const std::string& id) {
    const QModelIndex index = m_model->IndexOf(id);
    if (index.isValid())
      rows.select(index, index);
    return !index.isValid();
  });
  QItemSelectionModel* const selection = m_list->selectionModel();
  selection->select(rows, QItemSelectionModel::ClearAndSelect);
  if (const QModelIndex current = m_model->IndexOf(m_current); current.isValid())
    selection->setCurrentIndex(current, QItemSelectionModel::NoUpdate);
  m_selecting = false;
  UpdateButtons();
  PlaceSentence();
}

std::vector<const Orca::WatchList::Game*> WatchDialog::Chosen() const
{
  std::vector<const Game*> games;
  for (const std::string& id : m_chosen)
  {
    if (const Game* const game = m_model->GameAt(m_model->IndexOf(id)))
      games.push_back(game);
  }
  return games;
}

void WatchDialog::UpdateButtons()
{
  const std::vector<const Game*> games = Chosen();
  m_watch->setEnabled(!m_model->Full() &&
                      std::any_of(games.begin(), games.end(), [](const Game* game) {
                        return game->playable == Playable::Yes;
                      }));
}

void WatchDialog::WatchChosen()
{
  std::vector<Game> games;
  for (const Game* const game : Chosen())
    games.push_back(*game);
  Watch(std::move(games));
}

// `games` are copies: the list may be made anew while a message is shown.
void WatchDialog::Watch(std::vector<Orca::WatchList::Game> games)
{
  if (games.empty())
    return;
  for (const Game& game : games)
  {
    NOTICE_LOG_FMT(COMMON, "Watch: chosen: {}, {}, {}, compat {}", game.id, game.mode, game.state,
                   game.compat);
    if (game.playable != Playable::Yes)
    {
      NOTICE_LOG_FMT(COMMON, "Watch: refused: {}, game {}, here {} (from {})",
                     game.playable == Playable::NeedsUpdate ? "update needed" : "older version",
                     game.compat, Orca::UX::ReplayCapture::PLAYBACK_COMPAT,
                     Orca::UX::ReplayCapture::PLAYBACK_COMPAT_MIN);
    }
  }
  if (games.size() == 1 && games.front().playable != Playable::Yes)
  {
    SayForAWhile(games.front().playable == Playable::NeedsUpdate ?
                     tr("Update to spectate this game.") :
                     tr("This game was played on an older version and can't be shown."));
    return;
  }
  if (m_model->Full())
    return;
  // Of several, those that this version can't show are left out; their rows say why.
  const size_t cannot =
      std::erase_if(games, [](const Game& game) { return game.playable != Playable::Yes; });
  if (m_allowed && !m_allowed())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: not started: a game or an online session is running");
    QMessageBox::information(
        this, tr("Spectate"),
        tr("You can't spectate while you are playing, searching for a match, or in a With Friends "
           "room."));
    return;
  }
  // Asked again when each game starts (ReplayLaunch::StartWatching).
  if (const QString refusal = OrcaEngine::Refusal(FolderUse::Kind::Watch, 0); !refusal.isEmpty())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: not started: another game runs");
    SayForAWhile(refusal);
    return;
  }

  // One that ended a moment ago is noticed here (its finished signal comes from this call).
  std::vector<std::string> running;
  for (const auto& watcher : m_watchers)
  {
    if (watcher->process)
      watcher->process->waitForFinished(0);
    if (watcher->process)
      running.push_back(watcher->key);
  }
  std::vector<std::string> wanted;
  for (const Game& game : games)
    wanted.push_back(KeyOf(m_site, game.id));
  const size_t most = WatchMost();
  const Orca::WatchList::StartPlan plan = Orca::WatchList::PlanStart(wanted, running, most);
  NOTICE_LOG_FMT(COMMON,
                 "Watch: {} asked: {} to start, {} watched already, {} over the most ({}), {} can't "
                 "be shown; {} are watched now",
                 games.size() + cannot, plan.start.size(), plan.already, plan.too_many, most, cannot,
                 running.size());

  QStringList notes;
  // Not beside "Starting the game...": the two would contradict each other.
  if (plan.already > 0 && plan.start.empty())
  {
    notes.append(wanted.size() == 1 ? tr("You are already spectating that game.") :
                 plan.already == wanted.size() ?
                                      tr("You are already spectating those games.") :
                                      tr("You are already spectating %1 of those games.")
                                          .arg(plan.already));
  }
  if (plan.too_many > 0)
  {
    notes.append(plan.start.empty() ? tr("You can spectate up to %1 games at once.").arg(most) :
                                      tr("%1 not started: you can spectate up to %2 games at once.")
                                          .arg(plan.too_many)
                                          .arg(most));
  }
  if (cannot > 0)
    notes.append(tr("%1 can't be shown by this version.").arg(cannot));
  if (plan.start.empty())
  {
    SayForAWhile(notes.join(QLatin1Char(' ')));
    return;
  }

  const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc();
  if (!disc && Chat::TestSwitch("ORCA_TEST_FAKE_ENGINE").isEmpty())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: disc not found");
    QMessageBox::warning(this, tr("Spectate"),
                         tr("Brawl (NTSC-U, revision 1 or 2) wasn't found in your game folders."));
    return;
  }
  m_starting = plan.start.size() == 1 ?
                   tr("Starting the game. It opens in its own window.") :
                   tr("Starting %1 games. Each opens in its own window.").arg(plan.start.size());
  notes.prepend(m_starting);
  SayForAWhile(notes.join(QLatin1Char(' ')));
  for (const size_t at : plan.start)
  {
    QString error;
    bool refused = false;
    if (!StartOne(games[at], disc.value_or(""), &error, &refused))
    {
      if (refused)
      {
        SayForAWhile(error);
        return;
      }
      // What stopped this one would stop the next ones too.
      SayForAWhile(QString());
      QMessageBox::warning(this, tr("Spectate"), tr("The game couldn't start: %1.").arg(error));
      return;
    }
  }
}

WatchDialog::Watcher* WatchDialog::FreeWatcher()
{
  auto oldest = m_watchers.end();
  for (auto it = m_watchers.begin(); it != m_watchers.end(); ++it)
  {
    if (!(*it)->process && (oldest == m_watchers.end() || (*it)->ended < (*oldest)->ended))
      oldest = it;
  }
  if (oldest != m_watchers.end())
  {
    // The names below the list stand in the order in which the games were started.
    std::rotate(oldest, std::next(oldest), m_watchers.end());
    return m_watchers.back().get();
  }
  auto made = std::make_unique<Watcher>();
  Watcher* const watcher = made.get();
  watcher->chat = new ChatModel(ChatModel::Mode::Watch, this);
  // State lines of the chat's windows go into that engine's log.
  connect(watcher->chat, &ChatModel::Note, this, [watcher](const QString& text) {
    if (watcher->lines)
      watcher->lines->Note(text);
  });
  watcher->chat_panel = new ChatPanel(watcher->chat);
  watcher->save = new SaveReplayButton;
  watcher->chat_panel->hide();
  watcher->save->hide();
  m_lower_layout->addWidget(watcher->chat_panel, 1);
  m_lower_layout->addWidget(watcher->save);
  m_watchers.push_back(std::move(made));
  return watcher;
}

void WatchDialog::ShowWatcher(Watcher* watcher)
{
  m_shown_watcher = watcher;
  for (const auto& other : m_watchers)
  {
    if (other.get() == watcher)
      continue;
    other->chat_panel->hide();
    other->save->hide();
  }
  watcher->chat_panel->show();
  watcher->save->show();
  UpdateWatcherNames();
}

void WatchDialog::UpdateWatcherNames()
{
  m_which->clear();
  for (const auto& watcher : m_watchers)
  {
    m_which->addItem(watcher->process ? watcher->title : tr("%1 (closed)").arg(watcher->title));
    if (watcher.get() == m_shown_watcher)
      m_which->setCurrentIndex(m_which->count() - 1);
  }
  m_which_row->setVisible(m_watchers.size() > 1);
}

void WatchDialog::GrowForChat()
{
  const bool chat_is_new = m_lower->isHidden();
  m_lower->show();
  // The chat takes its part of the window's height from the list.
  m_layout->setStretchFactor(m_lower, 2);
  // With the chat, the least height at which nothing is squeezed is larger.
  setMinimumHeight(std::max(
      minimumHeight(), std::min(m_layout->minimumSize().height(), RoomOnScreen(this).height())));
  // The first time the chat comes, the window grows by what the chat needs, as far as the screen
  // has room: otherwise the list of games would be left with a single row.
  if (!chat_is_new || isMaximized() || isFullScreen())
    return;
  const int more = m_shown_watcher->chat_panel->sizeHint().height() +
                   m_shown_watcher->save->sizeHint().height() + 36;
  resize(width(), std::max(height(), std::min(height() + more, RoomOnScreen(this).height())));
  if (const QScreen* const here = screen())
  {
    const QRect room = here->availableGeometry();
    const int over = frameGeometry().bottom() - room.bottom();
    if (over > 0)
      move(x(), std::max(room.top(), y() - over));
  }
}

bool WatchDialog::StartOne(const Orca::WatchList::Game& game, const std::string& disc, QString* error,
                           bool* refused)
{
  // The lowest place that no running engine has, of this launcher or of another one: the first game
  // is in the usual folder.
  const FolderUse::Lock lock;
  if (!lock.Held())
  {
    NOTICE_LOG_FMT(COMMON, "Watch: not started: no lock");
    *error = OrcaEngine::LockRefusal();
    *refused = true;
    return false;
  }
  int place = 1;
  while (place <= OrcaEngine::PLACES_MOST &&
         (std::any_of(m_watchers.begin(), m_watchers.end(),
                      [place](const auto& other) {
                        return other->process && other->place == place;
                      }) ||
          OrcaEngine::PlaceTaken(place)))
  {
    ++place;
  }
  // The rule, with the lock held and before anything of this window is changed.
  if (const QString refusal = OrcaEngine::Refusal(FolderUse::Kind::Watch, 0); !refusal.isEmpty())
  {
    *error = refusal;
    *refused = true;
    return false;
  }
  if (place > OrcaEngine::PLACES_MOST)
  {
    NOTICE_LOG_FMT(COMMON, "Watch: not started: all {} places are taken", OrcaEngine::PLACES_MOST);
    *error = tr("every game folder is in use");
    return false;
  }
  Watcher* const watcher = FreeWatcher();
  watcher->key = KeyOf(m_site, game.id);
  watcher->title = WatchListModel::PlayersText(game);
  watcher->place = place;
  watcher->window = 0;
  watcher->begun = false;
  watcher->error.clear();
  watcher->lines = std::make_unique<EngineLines>(
      OrcaEngine::NextLogPath(OrcaEngine::WatchLog(place)),
      [this, watcher](const QString& line) { EngineLine(watcher, line); },
      [this, watcher](const QString& name, const QJsonObject& message) {
        EngineMessage(watcher, name, message);
      });
  if (watcher->watched)
    watcher->watched->deleteLater();
  watcher->watched = new WatchedGames(QString::fromStdString(game.id), QString::fromStdString(m_site),
                                      watcher->chat, this);
  connect(watcher->watched, &WatchedGames::CurrentChanged, this, [watcher] {
    watcher->save->SetReplay(watcher->watched->Current(), watcher->watched->CurrentNumber());
  });
  watcher->save->SetReplay(nullptr, 0);
  watcher->chat->SetGameRunning(true);
  // The chat that is read stays while its game runs.
  if (!m_shown_watcher || !m_shown_watcher->process)
    ShowWatcher(watcher);
  else
    UpdateWatcherNames();
  GrowForChat();

  auto* const process = new QProcess(this);
  connect(process, &QProcess::readyReadStandardOutput, this, [watcher, process] {
    if (process == watcher->process)
      watcher->lines->Feed(process->readAllStandardOutput());
  });
  connect(process, &QProcess::finished, this,
          [this, watcher, process](int code, QProcess::ExitStatus) {
            if (process == watcher->process)
              EngineFinished(watcher, code);
          });
  std::string why;
  const ReplayLaunch::Result result = ReplayLaunch::StartWatching(
      game.id, m_site, Config::Get(WatchSettings::CATCHUP), disc, &why,
      Orca::WatchList::Folder(game.kind), process,
      [watcher](QProcessEnvironment* env) { watcher->lines->SetVariables(env); }, place);
  if (result != ReplayLaunch::Result::Started)
  {
    *refused = result == ReplayLaunch::Result::Refused;
    NOTICE_LOG_FMT(COMMON, "Watch: not started: {}", why);
    if (process->state() == QProcess::NotRunning)
      OrcaEngine::RemoveWatchFolder(place);
    process->deleteLater();
    watcher->lines.reset();
    watcher->chat->SetGameRunning(false);
    watcher->ended = ++m_ended;
    UpdateWatcherNames();
    *error = QString::fromStdString(why);
    return false;
  }
  watcher->process = process;
  m_names->start();
  NOTICE_LOG_FMT(COMMON, "Watch: engine started: {}, catch-up {}, process {}, place {}", game.id,
                 Config::Get(WatchSettings::CATCHUP), process->processId(), place);
  UpdateWatcherNames();
  ChatScript::Start(this,
                    {watcher->chat_panel, watcher->chat, [watcher] { watcher->save->Press(); }});
  // What it said, or that it ended, while its start was waited for.
  watcher->lines->Feed(process->readAllStandardOutput());
  if (process->state() == QProcess::NotRunning && watcher->process == process)
    EngineFinished(watcher, process->exitCode());
  return true;
}

void WatchDialog::NameGameWindows()
{
  bool any = false;
  for (const auto& watcher : m_watchers)
  {
    if (!watcher->process)
      continue;
    any = true;
#ifdef _WIN32
    const HWND window = reinterpret_cast<HWND>(static_cast<quintptr>(watcher->window));
    DWORD pid = 0;
    if (!window || !GetWindowThreadProcessId(window, &pid) ||
        pid != static_cast<DWORD>(watcher->process->processId()))
    {
      continue;
    }
    const std::wstring name =
        tr("Subspace - Spectating: %1").arg(watcher->title).toStdWString();
    // Windows keeps the title itself: reading it does not wait for the game.
    std::wstring now(name.size() + 2, L'\0');
    now.resize(std::max(GetWindowTextW(window, now.data(), static_cast<int>(now.size())), 0));
    if (now == name)
      continue;
    DWORD_PTR answer = 0;
    if (SendMessageTimeoutW(window, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(name.c_str()),
                            SMTO_ABORTIFHUNG, 100, &answer))
    {
      NOTICE_LOG_FMT(COMMON, "Watch: the game window of place {} has its players' names",
                     watcher->place);
    }
#endif
  }
  if (!any)
    m_names->stop();
}

void WatchDialog::SayForAWhile(const QString& text)
{
  Say(text);
  if (text.isEmpty())
    m_hold->stop();
  else
    m_hold->start();
}

void WatchDialog::EngineLine(Watcher* watcher, const QString& line)
{
  if (!line.startsWith(QStringLiteral("orca error ")))
    return;
  const qsizetype sentence = line.indexOf(QLatin1Char(' '), 11);
  watcher->error = sentence > 0 ? line.mid(sentence + 1) : line.mid(11);
}

void WatchDialog::EngineMessage(Watcher* watcher, const QString& name, const QJsonObject& message)
{
  if (name == QStringLiteral("watch"))
  {
    watcher->watched->Event(message);
    if (message.value(QStringLiteral("e")).toString() != QStringLiteral("begin"))
      return;
    watcher->begun = true;
    // "Starting..." goes when all that were started are there. Anything else that is said stays
    // for its time.
    if (m_status->text() == m_starting &&
        std::all_of(m_watchers.begin(), m_watchers.end(),
                    [](const auto& other) { return !other->process || other->begun; }))
    {
      SayForAWhile(QString());
    }
  }
  else if (name == QStringLiteral("window"))
  {
    if (!watcher->process)
      return;
    watcher->window = static_cast<quint64>(message.value(QStringLiteral("hwnd")).toInteger());
    if (!watcher->game_chat)
      watcher->game_chat = std::make_unique<GameChatWindow>(watcher->chat);
    watcher->game_chat->SetGame(
        static_cast<quint64>(message.value(QStringLiteral("hwnd")).toInteger()),
        message.value(QStringLiteral("pid")).toInteger(), watcher->process->processId());
  }
  else if (name == QStringLiteral("chat-key") && watcher->game_chat)
  {
    watcher->game_chat->ChatKey(message.value(QStringLiteral("granted")).toBool());
  }
}

void WatchDialog::ReadLastOutput(Watcher* watcher)
{
  watcher->lines->Drain(watcher->process);
  // Before the reset: the chat window's last state lines go into the engine's log (ChatModel::Note).
  if (watcher->game_chat)
    watcher->game_chat->GameGone("the watch window closed");
  watcher->lines.reset();
  watcher->watched->EngineEnded();
  watcher->chat->SetGameRunning(false);
}

void WatchDialog::EngineFinished(Watcher* watcher, int code)
{
  NOTICE_LOG_FMT(COMMON, "Watch: engine ended, place {}, exit code {}{}", watcher->place, code,
                 watcher->error.isEmpty() ? "" : ", with an error");
  ReadLastOutput(watcher);
  watcher->process->deleteLater();
  watcher->process = nullptr;
  watcher->window = 0;
  watcher->ended = ++m_ended;
  OrcaEngine::RemoveWatchFolder(watcher->place);
  // Lets go of the engines that ended.
  ReplayLaunch::WatchCount();
  const QString text =
      !watcher->error.isEmpty() ? tr("The spectator window closed: %1").arg(watcher->error) :
      code != 0                 ? tr("The spectator window closed (exit code %1). Details: "
                                     "User\\Logs\\%2.log in your Subspace folder.")
                                      .arg(code)
                                      .arg(OrcaEngine::WatchLog(watcher->place)) :
                                  tr("The spectator window closed.");
  // The chat keeps it; the list's next answers replace the status line. With several games it says
  // which one.
  watcher->chat->AddLocal(ChatKind::System, text);
  SayForAWhile(m_watchers.size() > 1 ? QStringLiteral("%1: %2").arg(watcher->title, text) : text);
  UpdateWatcherNames();
}
