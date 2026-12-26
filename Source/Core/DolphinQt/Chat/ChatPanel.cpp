// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Chat/ChatPanel.h"

#include <algorithm>
#include <optional>
#include <utility>

#include <QAction>
#include <QAbstractTextDocumentLayout>
#include <QActionGroup>
#include <QApplication>
#include <QEvent>
#include <QFile>
#include <QFocusEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QResizeEvent>
#include <QScrollBar>
#include <QShowEvent>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextLayout>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Core/Config/MainSettings.h"
#include "DolphinQt/Chat/ChatSettings.h"
#include "DolphinQt/Chat/SaveReplay.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/Settings.h"

namespace
{
QColor LineColor(const ChatLine& line)
{
  if (!line.color.isEmpty())
  {
    if (const QColor color = QColor::fromString(line.color); color.isValid())
      return color;
  }
  switch (line.kind)
  {
  case ChatKind::Saved:
  case ChatKind::SavedCut:
    return QColor(0x2E, 0x9E, 0x4F);
  case ChatKind::SaveFailed:
    return QColor(0xC9, 0x4F, 0x4F);
  default:
    return QColor(0x3D, 0x8F, 0xA8);
  }
}

// In the chat with one friend: what a block of the text is (QTextBlock::userState).
constexpr int BLOCK_OWN = 1;
constexpr int BLOCK_HIS = 2;
constexpr int BLOCK_NOTE = 3;
// The room beside a line's plate, on the side of who did not write it, and around its text.
constexpr double PLATE_ROOM = 44;
constexpr double PLATE_X = 9;
constexpr double PLATE_Y = 4;
constexpr double PLATE_CORNER = 9;

// The red of "(... is offline and cannot receive messages.)", readable in both themes.
QColor NoteRed(const QPalette& colors)
{
  return HomeLook::IsDark(colors) ? QColor(0xFF, 0x7B, 0x72) : QColor(0xB9, 0x1C, 0x1C);
}
}

// ---------------------------------------------------------------------------------------------

ChatView::ChatView(ChatModel* model, QWidget* parent) : QTextBrowser(parent), m_model(model)
{
  setOpenLinks(false);
  setOpenExternalLinks(false);
  setUndoRedoEnabled(false);
  setAcceptDrops(false);
  document()->setMaximumBlockCount(Chat::MAX_LINES);
  connect(this, &QTextBrowser::anchorClicked, this,
          [](const QUrl& url) { Chat::OpenLink(url.toString(QUrl::FullyEncoded)); });
  connect(model, &ChatModel::LineAdded, this, &ChatView::Append);
  connect(model, &ChatModel::Reset, this, &ChatView::Rebuild);
  Rebuild();
}

void ChatView::Rebuild()
{
  clear();
  m_empty = true;
  if (!m_model)
    return;
  for (const ChatLine& line : m_model->Lines())
  {
    if (m_model->Shows(line))
      AddLine(line);
  }
  ScrollToEnd();
}

void ChatView::SetFollow(bool follow)
{
  m_follow = follow;
  if (follow)
    ScrollToEnd();
}

// The bar's end is only right once the new text is laid out, and a hidden view lays nothing out:
// set now, and once more when the waiting events are done.
void ChatView::ScrollToEnd()
{
  QScrollBar* const bar = verticalScrollBar();
  bar->setValue(bar->maximum());
  if (std::exchange(m_scroll_waits, true))
    return;
  QTimer::singleShot(0, this, [this] {
    m_scroll_waits = false;
    QScrollBar* const now = verticalScrollBar();
    now->setValue(now->maximum());
  });
}

void ChatView::showEvent(QShowEvent* event)
{
  QTextBrowser::showEvent(event);
  if (m_follow)
    ScrollToEnd();
}

void ChatView::resizeEvent(QResizeEvent* event)
{
  const QScrollBar* const bar = verticalScrollBar();
  const bool stay = WithFriend() && bar->value() >= bar->maximum() - 4;
  QTextBrowser::resizeEvent(event);
  if (WithFriend())
    PlaceOwn();
  if (m_follow || stay)
    ScrollToEnd();
}

void ChatView::PlaceOwn()
{
  for (QTextBlock block = document()->begin(); block.isValid(); block = block.next())
  {
    if (block.userState() != BLOCK_OWN)
      continue;
    // Laid out first: only then the rows are known.
    document()->documentLayout()->blockBoundingRect(block);
    const Qt::Alignment wanted = block.layout()->lineCount() > 1 ? Qt::AlignLeft : Qt::AlignRight;
    QTextBlockFormat format = block.blockFormat();
    if (format.alignment() == wanted)
      continue;
    format.setAlignment(wanted);
    QTextCursor(block).setBlockFormat(format);
  }
}

bool ChatView::WithFriend() const
{
  return m_model && m_model->GetMode() == ChatModel::Mode::Friend;
}

void ChatView::changeEvent(QEvent* event)
{
  QTextBrowser::changeEvent(event);
  // The lines' own colours are the old theme's. Later: the window's palette is set by then.
  if (event->type() == QEvent::PaletteChange && WithFriend())
    QTimer::singleShot(0, this, &ChatView::Rebuild);
}

void ChatView::paintEvent(QPaintEvent* event)
{
  if (WithFriend())
  {
    const QPalette colors = window()->palette();
    const QColor back = colors.color(QPalette::Active, QPalette::Window);
    const QColor own = HomeLook::Mix(back, colors.color(QPalette::Active, QPalette::Highlight), 0.35);
    // Lighter than the panel in both themes (a light panel is greyer than the window's colour: the
    // dark picture shows through it).
    const QColor his =
        HomeLook::IsDark(colors) ?
            HomeLook::Mix(back, colors.color(QPalette::Active, QPalette::WindowText), 0.12) :
            QColor(255, 255, 255);
    QPainter painter(viewport());
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.translate(-horizontalScrollBar()->value(), -verticalScrollBar()->value());
    const QAbstractTextDocumentLayout* const layout = document()->documentLayout();
    for (QTextBlock block = document()->begin(); block.isValid(); block = block.next())
    {
      if (block.userState() != BLOCK_OWN && block.userState() != BLOCK_HIS)
        continue;
      QRectF text;
      for (int i = 0; i < block.layout()->lineCount(); ++i)
        text = text.united(block.layout()->lineAt(i).naturalTextRect());
      if (block.userState() == BLOCK_OWN && block.layout()->lineCount() > 1)
        text.setRight(block.layout()->lineAt(0).rect().right());
      text.translate(layout->blockBoundingRect(block).topLeft());
      painter.setBrush(block.userState() == BLOCK_OWN ? own : his);
      painter.drawRoundedRect(text.adjusted(-PLATE_X, -PLATE_Y, PLATE_X, PLATE_Y), PLATE_CORNER,
                              PLATE_CORNER);
    }
  }
  QTextBrowser::paintEvent(event);
}

void ChatView::Append(const ChatLine& line)
{
  QScrollBar* const bar = verticalScrollBar();
  const bool at_end = bar->value() >= bar->maximum() - 4;
  AddLine(line);
  // What this player sent, and what became of it, is always shown.
  if (m_follow || at_end || (WithFriend() && line.kind != ChatKind::Player))
    ScrollToEnd();
}

void ChatView::AddLine(const ChatLine& line)
{
  QTextCursor cursor(document());
  cursor.movePosition(QTextCursor::End);
  QTextCharFormat plain;
  QTextCharFormat strong;
  const bool person = line.kind == ChatKind::Player || line.kind == ChatKind::Own;
  if (!person)
  {
    plain.setForeground(LineColor(line));
    strong.setForeground(LineColor(line));
  }
  const bool with_friend = WithFriend();
  if (with_friend)
  {
    const QPalette colors = window()->palette();
    const QColor letters = colors.color(QPalette::Active, QPalette::WindowText);
    plain.setForeground(person ? letters : NoteRed(colors));
    strong.setForeground(
        HomeLook::Mix(letters, colors.color(QPalette::Active, QPalette::Highlight), 0.25));
  }
  strong.setFontWeight(QFont::Bold);
  QTextBlockFormat place;
  if (with_friend)
  {
    const bool own = line.kind != ChatKind::Player;
    place.setAlignment(own ? Qt::AlignRight : Qt::AlignLeft);
    place.setLeftMargin(PLATE_X + 1 + (own ? PLATE_ROOM : 0));
    place.setRightMargin(PLATE_X + 1 + (own ? 0 : PLATE_ROOM));
    // Of two blocks' margins only the larger one counts: this leaves a gap between two plates.
    place.setTopMargin(person ? 2 * PLATE_Y + 4 : PLATE_Y + 3);
    place.setBottomMargin(PLATE_Y + 2);
  }
  if (!m_empty)
    cursor.insertBlock(place, plain);
  else if (with_friend)
    cursor.setBlockFormat(place);
  m_empty = false;
  if (with_friend)
  {
    cursor.block().setUserState(line.kind == ChatKind::Own    ? BLOCK_OWN :
                                line.kind == ChatKind::Player ? BLOCK_HIS :
                                                                BLOCK_NOTE);
  }
  if (person || !with_friend)
  {
    cursor.insertText(person ? QString(line.sender + QStringLiteral(": ")) :
                               QStringLiteral("[Subspace] "),
                      strong);
  }
  // Only the words that are a replay page of the known site become links, and what a click opens is
  // built anew.
  const QStringList words = line.text.split(QLatin1Char(' '));
  for (qsizetype i = 0; i < words.size(); ++i)
  {
    if (i > 0)
      cursor.insertText(QStringLiteral(" "), plain);
    QString word = words[i];
    QString after;
    while (!word.isEmpty() && QStringLiteral(".,;:!?)\"'").contains(word.back()))
    {
      after.prepend(word.back());
      word.chop(1);
    }
    const std::optional<QString> link =
        word.contains(QStringLiteral("://")) ? Chat::KnownReplayLink(word) : std::nullopt;
    if (!link)
    {
      cursor.insertText(words[i], plain);
      continue;
    }
    QTextCharFormat anchor;
    anchor.setAnchor(true);
    anchor.setAnchorHref(*link);
    anchor.setForeground(palette().link());
    anchor.setFontUnderline(true);
    cursor.insertText(word, anchor);
    cursor.insertText(after, plain);
  }
  if (with_friend && line.kind == ChatKind::Own)
    PlaceOwn();
}

// ---------------------------------------------------------------------------------------------

ChatInput::ChatInput(QWidget* parent) : QLineEdit(parent)
{
  setMaxLength(Chat::MAX_CHARACTERS);
}

void ChatInput::keyPressEvent(QKeyEvent* event)
{
  switch (event->key())
  {
  case Qt::Key_Return:
  case Qt::Key_Enter:
    event->accept();
    if (!event->isAutoRepeat())
      emit Submitted();
    return;
  case Qt::Key_Escape:
    event->accept();
    if (!event->isAutoRepeat())
      emit Escaped();
    return;
  default:
    QLineEdit::keyPressEvent(event);
  }
}

void ChatInput::focusInEvent(QFocusEvent* event)
{
  QLineEdit::focusInEvent(event);
  emit FocusChanged(true);
}

void ChatInput::focusOutEvent(QFocusEvent* event)
{
  QLineEdit::focusOutEvent(event);
  // The box's own menu keeps the keyboard with the box.
  if (event->reason() != Qt::PopupFocusReason)
    emit FocusChanged(false);
}

// ---------------------------------------------------------------------------------------------

ChatPanel::ChatPanel(ChatModel* model, QWidget* parent) : QWidget(parent), m_model(model)
{
  // Older builds could fold the chat, move it to a window of its own and show it minimized over
  // the game. Their saved values are set back.
  const int old_over = Config::Get(ChatSettings::OVER_GAME);
  const int old_panel = Config::Get(ChatSettings::PANEL);
  const bool rewritten = ChatSettings::Normalize();
  Settings::GetQSettings().remove(QStringLiteral("chat/window"));
  NOTICE_LOG_FMT(COMMON,
                 "Chat panel: made; over the game: {} (saved value {}); old panel value {}; old "
                 "values rewritten: {}",
                 ChatSettings::OverNow() == ChatSettings::OVER_FULL ? "shown" :
                                                                      "hidden while playing",
                 old_over, old_panel, rewritten);

  m_title = new QLabel;
  m_title->setTextFormat(Qt::PlainText);
  const auto button = [](const QString& text, const QString& tip) {
    auto* made = new QToolButton;
    made->setText(text);
    made->setToolTip(tip);
    made->setAutoRaise(true);
    made->setFocusPolicy(Qt::NoFocus);
    return made;
  };
  m_options = button(tr("Options"), tr("Chat options"));
  m_options->setPopupMode(QToolButton::InstantPopup);
  auto* menu = new QMenu(m_options);
  m_options->setMenu(menu);
  connect(menu, &QMenu::aboutToShow, this, &ChatPanel::FillMenu);
  auto* header = new QHBoxLayout;
  header->addWidget(m_title);
  header->addStretch(1);
  header->addWidget(m_options);

  m_body = new QWidget;
  auto* view = new ChatView(model);
  view->setMinimumHeight(90);
  m_input = new ChatInput;
  m_send = button(tr("Send"), {});
  m_send->setAutoRaise(false);
  m_hint = new QLabel;
  m_hint->setTextFormat(Qt::PlainText);
  m_hint->setWordWrap(true);
  auto* row = new QHBoxLayout;
  row->addWidget(m_input, 1);
  row->addWidget(m_send);
  auto* body = new QVBoxLayout;
  body->setContentsMargins(0, 0, 0, 0);
  body->addWidget(view, 1);
  body->addLayout(row);
  body->addWidget(m_hint);
  m_body->setLayout(body);

  auto* layout = new QVBoxLayout;
  layout->setContentsMargins(0, 0, 0, 0);
  layout->addLayout(header);
  layout->addWidget(m_body, 1);
  setLayout(layout);
  setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);

  m_body->installEventFilter(this);

  connect(m_input, &ChatInput::Submitted, this, &ChatPanel::Submit);
  connect(m_send, &QToolButton::clicked, this, &ChatPanel::Submit);
  connect(m_input, &ChatInput::Escaped, this, [this] { m_input->clearFocus(); });
  connect(m_input, &ChatInput::FocusChanged, this, [this](bool focused) {
    NOTICE_LOG_FMT(COMMON, "Chat panel: the text box {} the keyboard", focused ? "has" : "lost");
    if (m_model)
      m_model->SetTyping(m_input, focused);
    ShowHint(focused ? TypingHint(m_model) : QString());
  });
  connect(model, &ChatModel::UnreadChanged, this, &ChatPanel::UpdateUnread);
  connect(model, &ChatModel::OpenChanged, this, &ChatPanel::UpdateInput);
  ShowHint({});
  UpdateInput();
  UpdateUnread();
  // Kept as it was for the tests' dump file: the panel has this one state now.
  Chat::Dump("panel", {{QStringLiteral("state"), QStringLiteral("shown")},
                       {QStringLiteral("window"), false}});
}

ChatPanel::~ChatPanel()
{
  NOTICE_LOG_FMT(COMMON, "Chat panel: ended");
  if (m_model)
    m_model->SetTyping(m_input, false);
  m_body->removeEventFilter(this);
  m_input->disconnect(this);
}

QString ChatPanel::TypingHint(const ChatModel* model)
{
  if (!model || !model->GameRunning())
    return {};
  return Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT) ?
             tr("Background Input is on: keys you type also reach the game") :
             tr("Game controls are off while you type");
}

void ChatPanel::ShowHint(const QString& text)
{
  m_hint->setText(text);
  m_hint->setVisible(!text.isEmpty());
}

void ChatPanel::Submit()
{
  if (!m_model)
    return;
  QString problem;
  if (m_model->Send(m_input->text(), &problem))
  {
    m_input->clear();
    ShowHint(m_input->hasFocus() ? TypingHint(m_model) : QString());
  }
  else
  {
    NOTICE_LOG_FMT(COMMON, "Chat panel: not sent; {} characters stay in the text box",
                   m_input->text().size());
    ShowHint(problem);
  }
}

void ChatPanel::UpdateInput()
{
  if (!m_model)
    return;
  const bool open = m_model->CanSend();
  NOTICE_LOG_FMT(COMMON, "Chat panel: text box {}", open ? "on" : "read-only");
  m_input->setEnabled(open);
  m_send->setEnabled(open);
  m_input->setPlaceholderText(open ? tr("Write a message") : m_model->ClosedText());
}

void ChatPanel::showEvent(QShowEvent* event)
{
  QWidget::showEvent(event);
  if (event->spontaneous())
    return;
  // Only now somebody can see this chat, and a new lobby has cleared it already.
  if (m_model)
    SaveReplay::GiveWaitingLines(m_model, this);
}

bool ChatPanel::Seen() const
{
  if (!m_body->isVisible() || m_body->window()->isMinimized())
    return false;
  // While a game runs, this window is most likely behind it.
  return m_body->window()->isActiveWindow() || (m_model && !m_model->GameRunning());
}

void ChatPanel::UpdateUnread()
{
  if (!m_model)
    return;
  if (m_model->Unread() != 0 && Seen())
  {
    NOTICE_LOG_FMT(COMMON, "Chat panel: {} new lines were seen", m_model->Unread());
    m_model->MarkRead();
    return;
  }
  const QString chat = tr("Chat");
  m_title->setText(m_model->Unread() == 0 ? chat :
                                            tr("%1 - %2 new").arg(chat).arg(m_model->Unread()));
}

bool ChatPanel::eventFilter(QObject* watched, QEvent* event)
{
  if (event->type() == QEvent::Show || event->type() == QEvent::ActivationChange ||
      event->type() == QEvent::WindowActivate)
  {
    QTimer::singleShot(0, this, &ChatPanel::UpdateUnread);
    // The launcher window came back.
    if (watched == m_body && event->type() == QEvent::Show)
      ShowHint(m_input->hasFocus() ? TypingHint(m_model) : QString());
  }
  return QWidget::eventFilter(watched, event);
}

void ChatPanel::FillMenu()
{
  QMenu* const menu = m_options->menu();
  menu->clear();
  menu->addSection(tr("Over the game"));
  auto* group = new QActionGroup(menu);
  const int over = ChatSettings::OverNow();
  const auto mode = [&](const QString& text, int value) {
    QAction* const action = menu->addAction(text, this, [this, value] {
      NOTICE_LOG_FMT(COMMON, "Chat over the game: setting {}", value);
      Config::SetBaseOrCurrent(ChatSettings::OVER_GAME, value);
      Config::Save();
      // Also when it is the mode that was set already: the window over a running game follows.
      if (m_model)
        emit m_model->OverGameChosen();
    });
    action->setCheckable(true);
    action->setChecked(over == value);
    group->addAction(action);
  };
  mode(tr("Show the chat"), ChatSettings::OVER_FULL);
  mode(tr("Hide it while I play"), ChatSettings::OVER_HIDDEN);
  menu->addSeparator();
  const auto tick = [&](const QString& text, const Config::Info<bool>& setting) {
    QAction* const action = menu->addAction(text, this, [this, &setting](bool on) {
      NOTICE_LOG_FMT(COMMON, "Chat panel: setting {} is {}", setting.GetLocation().key, on);
      Config::SetBaseOrCurrent(setting, on);
      Config::Save();
      if (m_model)
        m_model->Redraw();
    });
    action->setCheckable(true);
    action->setChecked(Config::Get(setting));
  };
  tick(tr("F9 opens and closes the chat in the game"), ChatSettings::CHAT_KEY);
  tick(tr("Hide messages from others"), ChatSettings::HIDE_OTHERS);
  // The dialogs tell a running game (leavechat). Not in the Spectate window: a watched game is
  // not told, so the tick would do nothing there.
  if (!m_model || m_model->GetMode() != ChatModel::Mode::Watch)
    tick(tr("Show \"player left\" messages in the chat only"), ChatSettings::NOTICES_IN_CHAT);
}

// ---------------------------------------------------------------------------------------------

ChatScript::ChatScript(QObject* parent, Actions actions, std::vector<Step> steps)
    : QObject(parent), m_actions(std::move(actions)), m_steps(std::move(steps))
{
  Chat::SetDumpListener(this, [this](const QString& what) {
    if (m_waiting && m_steps[m_at].event == what)
    {
      m_waiting = false;
      QTimer::singleShot(0, this, [this] { Run(); });
    }
  });
  Next();
}

void ChatScript::Start(QObject* parent, Actions actions)
{
  static bool s_started = false;
  const QString path = Chat::TestSwitch("ORCA_TEST_UI_SCRIPT");
  if (path.isEmpty() || std::exchange(s_started, true))
    return;
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
    return;
  std::vector<Step> steps;
  for (const QString& line : QString::fromUtf8(file.readAll()).split(QLatin1Char('\n')))
  {
    const QString row = line.trimmed();
    if (row.isEmpty() || row.startsWith(QLatin1Char('#')))
      continue;
    Step step;
    const QString when = row.section(QLatin1Char(' '), 0, 0);
    if (when.startsWith(QStringLiteral("on:")))
      step.event = when.mid(3);
    else
      step.ms = when.toInt();
    step.action = row.section(QLatin1Char(' '), 1, 1);
    step.text = row.section(QLatin1Char(' '), 2);
    steps.push_back(std::move(step));
  }
  NOTICE_LOG_FMT(COMMON, "Chat: TEST: a script of {} steps", steps.size());
  new ChatScript(parent, std::move(actions), std::move(steps));
}

void ChatScript::Next()
{
  if (m_at >= m_steps.size())
    return;
  if (m_steps[m_at].event.isEmpty())
    QTimer::singleShot(m_steps[m_at].ms, this, [this] { Run(); });
  else
    m_waiting = true;
}

void ChatScript::Run()
{
  const Step& step = m_steps[m_at];
  NOTICE_LOG_FMT(COMMON, "Chat: TEST: step {}: {}", m_at + 1, step.action.toStdString());
  QString problem;
  if (step.action == QStringLiteral("send"))
    m_actions.model->Send(step.text, &problem);
  else if (step.action == QStringLiteral("save"))
    m_actions.save();
  else if (step.action == QStringLiteral("fold") || step.action == QStringLiteral("unfold") ||
           step.action == QStringLiteral("close-panel"))
  {
    NOTICE_LOG_FMT(COMMON, "Chat: TEST: step {}: action removed (the chat is always shown)",
                   m_at + 1);
  }
  else if (step.action == QStringLiteral("mode"))
  {
    // What a pick in the Options menu does. Not saved to the file, as before.
    Config::SetBaseOrCurrent(ChatSettings::OVER_GAME,
                             static_cast<int>(step.text == QStringLiteral("full") ?
                                                  ChatSettings::OVER_FULL :
                                                  ChatSettings::OVER_HIDDEN));
    emit m_actions.model->OverGameChosen();
  }
  else if (step.action == QStringLiteral("open-link"))
  {
    for (auto line = m_actions.model->Lines().rbegin(); line != m_actions.model->Lines().rend();
         ++line)
    {
      if (!line->link.isEmpty())
      {
        Chat::OpenLink(line->link);
        break;
      }
    }
  }
  else if (step.action == QStringLiteral("quit-launcher"))
    QApplication::quit();
  ++m_at;
  Next();
}
