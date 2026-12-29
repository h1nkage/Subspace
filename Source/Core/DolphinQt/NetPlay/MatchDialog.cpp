// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/MatchDialog.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QJsonObject>
#include <QLabel>
#include <QDateTime>  // [accounts W3]
#include <QLineEdit>
#include <QModelIndex>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QTimer>
#include <QVBoxLayout>

#include <SFML/Network/IpAddress.hpp>
#include <SFML/Network/UdpSocket.hpp>
#include <picojson.h>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Core/Orca/Session/Online.h"
#include "Common/FileUtil.h"
#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"
#include "Common/Random.h"
#include "Common/Version.h"
#include "Common/WebSocket.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/Account/RegisterHint.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/UX/Probe.h"
#include "DolphinQt/Chat/ChatModel.h"
#include "DolphinQt/Chat/ChatPanel.h"
#include "DolphinQt/Chat/ChatSettings.h"
#include "DolphinQt/Chat/EngineLines.h"
#include "DolphinQt/Chat/GameChatWindow.h"
#include "DolphinQt/Chat/SaveReplay.h"
#include "DolphinQt/Account/AccountHooks.h"     // [accounts W3]
#include "DolphinQt/Account/AccountSettings.h"  // [accounts W3]
#include "DolphinQt/GameList/GameListModel.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "DolphinQt/NetPlay/WatchSettings.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"
#include "DolphinQt/ReplayLaunch.h"
#include "DolphinQt/Settings.h"
#include "InputCommon/GCAdapter.h"
#include "UICommon/GameFile.h"

namespace
{
using namespace std::chrono_literals;

constexpr u16 DEFAULT_PORT = 8765;
constexpr int PINGS = 10;
// After the end of a ranked set the game window closes; an upload that is still on its way gets
// more time.
constexpr int SET_OVER_MS = 2000;
constexpr int SET_OVER_MOST_MS = 10000;

int Ms(Clock::duration duration)
{
  return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
}

std::string Text(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<std::string>() ? it->second.get<std::string>() : "";
}

std::optional<int> Number(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  if (it == object.end() || !it->second.is<double>())
    return std::nullopt;
  const double value = it->second.get<double>();
  if (!(value >= -2147483648.0 && value <= 2147483647.0))
    return std::nullopt;
  return static_cast<int>(value);
}

std::optional<picojson::object> Parse(const std::string& text)
{
  picojson::value value;
  if (!Orca::Json::ParseJson(text, &value) || !value.is<picojson::object>())
    return std::nullopt;
  return value.get<picojson::object>();
}

// Whether `name` has a password at this match server, in the server's own word: asked the way a
// guest enters under a name (POST /v1/account/enter without a password). For a name without a
// password the server answers "registered": false; for one that has a password it refuses with
// the code "password". Either way it starts no session and changes nothing, here or there.
// Nothing when the server gave neither answer.
std::optional<bool> NameHasPassword(Common::HttpRequest* http, const std::string& site,
                                    const std::string& name)
{
  const picojson::object request{{"name", picojson::value(name)}};
  const Common::HttpRequest::Response response =
      http->Post(site + "/v1/account/enter", picojson::value(request).serialize(),
                 {{"Content-Type", "application/json"}},
                 Common::HttpRequest::AllowedReturnCodes::All);
  if (!response)
    return std::nullopt;
  const std::optional<picojson::object> reply =
      Parse(std::string(response->begin(), response->end()));
  if (!reply)
    return std::nullopt;
  if (Text(*reply, "code") == "password")
    return true;
  const auto it = reply->find("registered");
  if (it != reply->end() && it->second.is<bool>() && !it->second.get<bool>())
    return false;
  return std::nullopt;
}

struct ServerAddress
{
  std::string host;
  u16 port = DEFAULT_PORT;
  bool secure = true;

  std::string Site() const
  {
    const bool default_port = port == (secure ? 443 : 80);
    return std::string(secure ? "https://" : "http://") + host +
           (default_port ? "" : ":" + std::to_string(port));
  }

  std::string QueueUrl() const
  {
    return std::string(secure ? "wss://" : "ws://") + host + ":" + std::to_string(port) +
           "/v1/queue";
  }
};

ServerAddress SplitServer(std::string server)
{
  ServerAddress address;
  std::optional<bool> scheme_secure;
  if (server.starts_with("https://"))
  {
    scheme_secure = true;
    server.erase(0, 8);
  }
  else if (server.starts_with("http://"))
  {
    scheme_secure = false;
    server.erase(0, 7);
  }
  while (!server.empty() && server.back() == '/')
    server.pop_back();
  const size_t colon = server.rfind(':');
  if (colon == std::string::npos)
  {
    address.host = server;
    address.secure = scheme_secure.value_or(true);
    address.port = address.secure ? 443 : 80;
    return address;
  }
  const int port = std::atoi(server.c_str() + colon + 1);
  address.host = server.substr(0, colon);
  address.port = static_cast<u16>(port > 0 && port < 65536 ? port : DEFAULT_PORT);
  address.secure = scheme_secure.value_or(false);
  return address;
}

class Probe
{
public:
  Probe(std::string id, std::string secret, std::string player, sf::IpAddress server, u16 port)
      : m_id(std::move(id)), m_secret(std::move(secret)), m_player(std::move(player)),
        m_server(server), m_server_port(port), m_start(Clock::now())
  {
    m_socket.setBlocking(false);
    m_open = m_socket.bind(sf::Socket::AnyPort) == sf::Socket::Status::Done;
  }

  const std::string& Id() const { return m_id; }

  void SetPeer(sf::IpAddress host, u16 port)
  {
    m_peer = host;
    m_peer_port = port;
  }

  void Pump()
  {
    if (!m_open)
      return;
    const auto now = Clock::now();
    if (!m_server_ms && m_hellos < 30 && now >= m_next_hello)
    {
      m_hello_sent[m_hellos] = now;
      Send({{"kind", picojson::value("hello")}, {"probe", picojson::value(m_id)},
            {"secret", picojson::value(m_secret)}, {"player", picojson::value(m_player)},
            {"seq", picojson::value(static_cast<double>(m_hellos))}},
           m_server, m_server_port);
      ++m_hellos;
      m_next_hello = now + 100ms;
    }
    if (m_peer && m_pings < PINGS && now >= m_next_ping)
    {
      if (!m_first_ping)
        m_first_ping = now;
      m_ping_sent[m_pings] = now;
      Send({{"kind", picojson::value("ping")}, {"probe", picojson::value(m_id)},
            {"secret", picojson::value(m_secret)}, {"seq", picojson::value(static_cast<double>(m_pings))}},
           *m_peer, m_peer_port);
      ++m_pings;
      m_next_ping = now + 120ms;
    }
    char buffer[1024];
    std::size_t received = 0;
    std::optional<sf::IpAddress> from;
    unsigned short from_port = 0;
    while (m_socket.receive(buffer, sizeof(buffer), received, from, from_port) ==
           sf::Socket::Status::Done)
    {
      const auto message = Parse(std::string(buffer, received));
      if (!message || Text(*message, "probe") != m_id || !from)
        continue;
      const std::string kind = Text(*message, "kind");
      const std::optional<int> seq = Number(*message, "seq");
      if (kind == "hello-ack" && seq)
      {
        if (const auto sent = m_hello_sent.find(*seq); sent != m_hello_sent.end() && !m_server_ms)
          m_server_ms = Ms(Clock::now() - sent->second);
      }
      else if (kind == "ping" && Text(*message, "secret") == m_secret && seq)
      {
        Send({{"kind", picojson::value("pong")}, {"probe", picojson::value(m_id)},
              {"secret", picojson::value(m_secret)}, {"seq", picojson::value(static_cast<double>(*seq))}},
             *from, from_port);
      }
      else if (kind == "pong" && Text(*message, "secret") == m_secret && seq)
      {
        if (const auto sent = m_ping_sent.find(*seq); sent != m_ping_sent.end())
        {
          m_rtts.push_back(Ms(Clock::now() - sent->second));
          m_ping_sent.erase(sent);
        }
      }
    }
  }

  bool Ready() const
  {
    const auto now = Clock::now();
    if (static_cast<int>(m_rtts.size()) >= PINGS)
      return true;
    if (m_first_ping && now - *m_first_ping > 3s)
      return true;
    return !m_peer && now - m_start > 7s;
  }

  std::optional<int> Ping() const
  {
    if (m_rtts.size() < 3)
      return std::nullopt;
    std::vector<int> sorted = m_rtts;
    std::sort(sorted.begin(), sorted.end());
    return sorted[sorted.size() / 2];
  }

  std::optional<int> ServerMs() const { return m_server_ms; }

  bool reported = false;
  // Set once the dialog was asked (MatchDialog::MayTakeMatch), true when it said yes.
  std::shared_ptr<std::atomic<bool>> may_report;

private:
  void Send(const picojson::object& message, sf::IpAddress to, u16 port)
  {
    const std::string text = picojson::value(message).serialize();
    (void)m_socket.send(text.data(), text.size(), to, port);
  }

  std::string m_id;
  std::string m_secret;
  std::string m_player;
  sf::IpAddress m_server;
  u16 m_server_port;
  sf::UdpSocket m_socket;
  bool m_open = false;
  Clock::time_point m_start;
  int m_hellos = 0;
  Clock::time_point m_next_hello{};
  std::map<int, Clock::time_point> m_hello_sent;
  std::optional<int> m_server_ms;
  std::optional<sf::IpAddress> m_peer;
  u16 m_peer_port = 0;
  int m_pings = 0;
  Clock::time_point m_next_ping{};
  std::optional<Clock::time_point> m_first_ping;
  std::map<int, Clock::time_point> m_ping_sent;
  std::vector<int> m_rtts;
};

bool ValidKey(const std::string& key)
{
  return key.size() == 64 && std::all_of(key.begin(), key.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

bool SendJson(Common::WebSocket& socket, const picojson::object& message)
{
  return socket.SendText(picojson::value(message).serialize(), 2s);
}

// The overrides as the game's stdin commands. They say what the game's environment says at its
// start (ORCA_INPUT_DELAY, ORCA_AUTO_DELAY_REDUCTION, ORCA_ROLLBACK_FRAMES, ORCA_ROLLBACK_CHOSEN).
int SavedBuffer()
{
  return std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_BUFFER), 1, 12);
}

int SavedAutoReduction()
{
  return 2 + std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_AUTO_MODE), 0, 2);
}

int SavedRollback()
{
  return Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES) ?
             std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_ROLLBACK), 1, 10) :
             7;
}

QString BufferCommand()
{
  return Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES) ?
             QStringLiteral("delay %1").arg(SavedBuffer()) :
             QStringLiteral("autodelay 1 %1").arg(SavedAutoReduction());
}

QString RollbackCommand()
{
  return QStringLiteral("rollback %1%2")
      .arg(SavedRollback())
      .arg(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES) ? QStringLiteral(" chosen") :
                                                                   QString());
}
}

std::string MatchServerSite(const std::string& server)
{
  return SplitServer(server).Site();
}

MatchDialog::MatchDialog(const GameListModel& game_list_model, QWidget* parent)
    : QDialog(parent), m_game_list_model(game_list_model)
{
  setWindowTitle(tr("With Anyone"));
  // One of Subspace's own windows: a message box it opens has the check mark in front of "OK".
  HomeLook::MarkOwnWindow(this);
  m_chat = new ChatModel(ChatModel::Mode::Anyone, this);
  m_chat->SetSender([this](quint32 counter, const QString& text) {
    if (!m_process || m_process->state() != QProcess::Running)
      return false;
    m_process->write("chat " + QByteArray::number(counter) + ' ' + text.toUtf8().toBase64() + '\n');
    return true;
  });
  connect(m_chat, &ChatModel::TypingChanged, this, [this](bool typing) {
    if (m_process && m_process->state() == QProcess::Running)
      m_process->write(typing ? "chat-typing 1\n" : "chat-typing 0\n");
  });
  // State lines of the chat's windows go into the engine's log.
  connect(m_chat, &ChatModel::Note, this, [this](const QString& text) {
    if (m_lines)
      m_lines->Note(text);
  });
  // The chat's Options menu saves its ticks; a running game is told the one it uses.
  connect(&Settings::Instance(), &Settings::ConfigChanged, this, [this] { SendLeaveChat(false); });
  m_games = new PlayedGames(m_chat, this);
  CreateLayout();
  // The register line goes when the player registers, and a running game is told. A rating that
  // was shown for another name (or asked by key before the server was known) is asked anew.
  connect(AccountHooks::Instance(), &AccountHooks::Changed, this, [this] {
    // What the server said of the name before (no password) may be old after a Register or a
    // sign-out: it is forgotten and asked anew, and no line is shown until the answer is in.
    if (!AccountHooks::Instance()->SignedIn())
    {
      m_name_registered.reset();
      m_registered_name.clear();
    }
    UpdateRegisterHint();
    SendRegistered(false);
    // Also asked anew after a sign-out at 1100 or more: whether the name has a password is then
    // the server's to say (a registered name never shows the line).
    if (isVisible() && Ranked() && AccountHooks::Instance()->Available() &&
        (m_rating_name != AccountHooks::Instance()->PlayName() || RegisteredWordMissing()))
    {
      FetchRecord();
    }
  });
  connect(m_games, &PlayedGames::CurrentChanged, this,
          [this] { m_save->SetReplay(m_games->Current(), m_games->CurrentNumber()); });
  SetBusy(false, false);
}

MatchDialog::~MatchDialog()
{
  StopWorker();
  if (m_record_worker.joinable())
    m_record_worker.join();
  if (m_process)
  {
    m_process->disconnect(this);
    m_process->terminate();
    if (!m_process->waitForFinished(3000))
    {
      m_process->kill();
      m_process->waitForFinished(1000);
    }
    ReadLastOutput(m_process);
    if (!m_fake_engine)
      GCAdapter::Init();
  }
}

void MatchDialog::CreateLayout()
{
  m_tabs = new QTabBar;
  m_tabs->addTab(tr("Casual"));
  m_tabs->addTab(tr("Ranked"));
  m_tabs->setExpanding(true);
  m_tabs->setCurrentIndex(0);
  m_rating = new QLabel;
  m_rating->setWordWrap(true);
  // The owner's line for a guest at 1100 or more, on a line of its own under the rating: a link
  // (mouse, or Tab and Enter) to the Register step. Its text is set in UpdateRegisterHint.
  m_register_hint = new QLabel;
  m_register_hint->setObjectName(QStringLiteral("match_register_hint"));
  m_register_hint->setTextFormat(Qt::RichText);
  m_register_hint->setWordWrap(true);
  m_register_hint->setTextInteractionFlags(Qt::LinksAccessibleByMouse |
                                           Qt::LinksAccessibleByKeyboard);
  m_register_hint->setFocusPolicy(Qt::StrongFocus);
  m_register_hint->setAccessibleName(tr(Orca::Account::REGISTER_HINT_TEXT));
  m_register_hint->hide();
  connect(m_register_hint, &QLabel::linkActivated, this, [this](const QString&) {
    // The line is not shown for a name that is known to have a password. Should it be clicked
    // for one all the same, the sign-in step opens (Register would only be refused).
    const bool to_register = !NameRegistered().value_or(false);
    NOTICE_LOG_FMT(COMMON, "Match: the register line was clicked: the {} step opens",
                   to_register ? "Register" : "sign-in");
    AccountHooks::Instance()->ShowSignIn(this, to_register);
  });
  // [accounts W3] No name box here (owner's rule, review F6): the name is the one of the home
  // screen's name button (AccountHooks::PlayName). MatchDialog.h's m_name is not used any more.
  m_server = new QLineEdit(QString::fromStdString(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER)));
  m_max_ping = new QSpinBox;
  m_max_ping->setRange(20, 500);
  m_max_ping->setSingleStep(10);
  m_max_ping->setSuffix(tr(" ms"));
  m_max_ping->setValue(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MAX_PING), 20, 500));
  m_max_ping->setToolTip(tr("Only match with opponents whose connection to you is at most this "
                            "slow."));
  m_players = new QComboBox;
  m_players->addItem(tr("2"), 2);
  m_players->addItem(tr("3"), 3);
  m_players->addItem(tr("4"), 4);
  m_players->setCurrentIndex(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_PLAYERS), 2, 4) - 2);
  connect(m_players, &QComboBox::currentIndexChanged, this, [this](int index) {
    if (!Ranked() && index >= 0)
    {
      Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_PLAYERS, index + 2);
      Config::Save();
    }
  });
  m_overrides_check = new QCheckBox(tr("Override automatic settings"));
  m_overrides_check->setChecked(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES));
  m_overrides_check->setToolTip(
      tr("Off: Rollback Frames is 7, and your buffer is set from your ping.\nOn: The numbers "
         "below are used.\nChanges also apply during a match, about a second after you set them."));
  m_auto_mode_label = new QLabel(tr("Auto Buffer Frames:"));
  m_auto_mode_box = new QComboBox;
  m_auto_mode_box->addItem(tr("High"));
  m_auto_mode_box->addItem(tr("Average"));
  m_auto_mode_box->addItem(tr("Low"));
  m_auto_mode_box->setCurrentIndex(
      std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_AUTO_MODE), 0, 2));
  m_auto_mode_box->setToolTip(
      tr("Buffer frames by ping (round trip):\nHigh: <34ms, 2 / 34-73ms, 3 / 74-123ms, 4 / "
         "124-173ms, 5 / 174-233ms, 6. The fewest rollbacks; best for weaker PCs.\nAverage: "
         "<74ms, 2 / 74-123ms, 3 / 124-173ms, 4 / 174-233ms, 5.\nLow: <134ms, 2 / 134-166ms, "
         "3 / 167-200ms, 4 / 201-233ms, 5. The least delay and the most rollbacks; strong PC "
         "recommended.\n234ms+: Add 1 frame per 33ms."));
  m_auto_mode_label->setToolTip(m_auto_mode_box->toolTip());
  m_rollback_label = new QLabel(tr("Rollback Frames:"));
  m_rollback_box = new QSpinBox;
  m_rollback_box->setRange(1, 10);
  m_rollback_box->setToolTip(
      tr("How many frames the game may guess ahead of the other players' inputs before it pauses "
         "to wait for them.\nLower: The game pauses during ping spikes to ensure "
         "synchronization.\nHigher: The game continues through ping spikes, with bigger "
         "corrections (characters may appear to \"teleport\")."));
  m_rollback_label->setToolTip(m_rollback_box->toolTip());
  m_buffer_label = new QLabel(tr("My Buffer Frames:"));
  m_buffer = new QSpinBox;
  m_buffer->setToolTip(
      tr("Your own input delay. A higher buffer means fewer rollbacks, but more delay."));
  m_buffer_label->setToolTip(m_buffer->toolTip());
  m_overrides_dialog = new QDialog(this);
  m_overrides_dialog->setWindowTitle(tr("Overrides"));
  {
    auto* overrides_form = new QFormLayout;
    overrides_form->addRow(m_overrides_check);
    overrides_form->addRow(m_auto_mode_label, m_auto_mode_box);
    overrides_form->addRow(m_rollback_label, m_rollback_box);
    overrides_form->addRow(m_buffer_label, m_buffer);
    auto* close = new QDialogButtonBox(QDialogButtonBox::Close);
    connect(close, &QDialogButtonBox::rejected, m_overrides_dialog, &QDialog::reject);
    overrides_form->addRow(close);
    m_overrides_dialog->setLayout(overrides_form);
  }
  connect(m_overrides_check, &QCheckBox::toggled, this, [this](bool on) {
    Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES, on);
    Config::Save();
    UpdateOverrideWidgets();
    SendBuffer();
    SendRollback();
  });
  connect(m_auto_mode_box, &QComboBox::currentIndexChanged, this, [this](int index) {
    Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_AUTO_MODE, std::clamp(index, 0, 2));
    Config::Save();
    SendBuffer();
  });
  connect(m_rollback_box, &QSpinBox::valueChanged, this, [this](int value) {
    if (Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES))
    {
      Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_ROLLBACK, value);
      Config::Save();
      SendOverridesSoon();
    }
  });
  connect(m_buffer, &QSpinBox::valueChanged, this, [this](int value) {
    if (Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES) && value >= 1)
    {
      Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_BUFFER, value);
      Config::Save();
      SendOverridesSoon();
    }
  });
  UpdateOverrideWidgets();
  m_status = new QLabel;
  m_status->setTextFormat(Qt::PlainText);  // it has the opponent's name in it
  m_status->setWordWrap(true);
  m_status->setMinimumWidth(320);

  // [accounts W3] The one "Disallow Spectators" box, the same setting as With Friends'. Checked
  // means the opposite of the box it replaces (the member keeps its name); it saves itself.
  m_allow_watch = AccountHooks::Instance()->NewDisallowBox(false);

  auto* form = new QFormLayout;

  form->addRow(tr("Server:"), m_server);
  form->addRow(tr("Players:"), m_players);
  form->addRow(tr("Max Ping:"), m_max_ping);

  auto* buttons = new QDialogButtonBox;
  m_find = buttons->addButton(tr("Find Match"), QDialogButtonBox::AcceptRole);
  m_cancel = buttons->addButton(tr("Cancel Search"), QDialogButtonBox::ActionRole);
  m_overrides_button = buttons->addButton(tr("Overrides"), QDialogButtonBox::ActionRole);
  connect(m_overrides_button, &QPushButton::clicked, this, [this] {
    m_overrides_dialog->show();
    m_overrides_dialog->raise();
    m_overrides_dialog->activateWindow();
  });
  buttons->addButton(QDialogButtonBox::Close);
  connect(m_find, &QPushButton::clicked, this, &MatchDialog::StartSearch);
  connect(m_cancel, &QPushButton::clicked, this, &MatchDialog::CancelSearch);
  connect(buttons, &QDialogButtonBox::rejected, this, &MatchDialog::reject);

  connect(m_tabs, &QTabBar::currentChanged, this, &MatchDialog::TabChanged);

  auto* layout = new QVBoxLayout;
  layout->addWidget(m_tabs);
  layout->addWidget(m_rating);
  layout->addWidget(m_register_hint);
  layout->addLayout(form);
  layout->addWidget(m_allow_watch);
  layout->addWidget(m_status);
  m_chat_panel = new ChatPanel(m_chat);
  layout->addWidget(m_chat_panel, 1);
  // The room a folded chat leaves.
  layout->addStretch(0);
  m_save = new SaveReplayButton;
  layout->addWidget(m_save);
  layout->addWidget(new SpectateLinkButton(m_games));
  layout->addWidget(buttons);
  setLayout(layout);
  TabChanged();
}

bool MatchDialog::Busy() const
{
  return m_worker.joinable() || m_process;
}

bool MatchDialog::Ranked() const
{
  return m_tabs->currentIndex() == 1;
}

void MatchDialog::TabChanged()
{
  m_rating->setVisible(Ranked());
  m_allow_watch->setVisible(!Ranked());
  {
    const QSignalBlocker blocker(m_players);
    m_players->setCurrentIndex(
        Ranked() ? 0 : std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_PLAYERS), 2, 4) - 2);
  }
  m_players->setEnabled(!Ranked() && !m_worker.joinable() && !m_process);
  m_players->setToolTip(Ranked() ? tr("Requires the Doubles Ladder DLC") :
                                   tr("How many players the match is for, including you."));
  if (Ranked())
    FetchRecord();
  if (m_rating->text().isEmpty())
    ShowRating(1000, 0, 0);
  UpdateRegisterHint();
  if (!m_worker.joinable() && !m_process)
  {
    m_status->setText(Ranked() ? tr("Press Find Match to look for a ranked opponent.") :
                                 tr("Press Find Match to look for an opponent."));
  }
}

void MatchDialog::UpdateRegisterHint()
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  // Known: the server has accounts (so Register works and "signed in" means something), and
  // the rating shown is that server's for the name played under now.
  const bool rating_known = hooks->Available() && m_rating_known && !m_rating_name.isEmpty() &&
                            m_rating_name == hooks->PlayName();
  // Registered: signed in, or (signed out) playing under a name that has a password. A player
  // who is not signed in is "known" only once the server said whether the name has one: a
  // signed-out owner of a registered name must not be told to register it (check of 2026-12-25).
  const std::optional<bool> name_registered = NameRegistered();
  const bool registered = hooks->SignedIn() || name_registered.value_or(false);
  const bool known = rating_known && (hooks->SignedIn() || name_registered.has_value());
  const bool show =
      Ranked() && Orca::Account::ShowRegisterHint(m_rating_known.value_or(0), registered, known);
  if (show)
  {
    // A link colour that reads on this window's own background, dark or light.
    const bool dark = palette().color(QPalette::Window).lightness() < 128;
    m_register_hint->setText(
        QStringLiteral("<a href=\"register\" style=\"color:%1;\">%2</a>")
            .arg(dark ? QStringLiteral("#7cc0ff") : QStringLiteral("#0b57d0"),
                 tr(Orca::Account::REGISTER_HINT_TEXT).toHtmlEscaped()));
  }
  if (show == !m_register_hint->isHidden())
    return;
  m_register_hint->setVisible(show);
  NOTICE_LOG_FMT(COMMON,
                 "Match: the register line is {} (rating {}, {}, signed in {}, the name has a "
                 "password {}, accounts {})",
                 show ? "shown" : "hidden",
                 m_rating_known ? std::to_string(*m_rating_known) : std::string("not known"),
                 Ranked() ? "Ranked tab" : "Casual tab", hooks->SignedIn() ? "yes" : "no",
                 !name_registered ? "not known" : *name_registered ? "yes" : "no",
                 hooks->Available() ? "yes" : "no");
}

std::optional<bool> MatchDialog::NameRegistered() const
{
  return m_registered_name == AccountHooks::Instance()->PlayName() ? m_name_registered :
                                                                     std::nullopt;
}

bool MatchDialog::RegisteredWordMissing() const
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  return hooks->Available() && !hooks->SignedIn() && m_rating_known &&
         *m_rating_known >= Orca::Account::REGISTER_HINT_RATING &&
         m_rating_name == hooks->PlayName() && !NameRegistered().has_value();
}

QString MatchDialog::RegisteredWord() const
{
  const AccountHooks* const hooks = AccountHooks::Instance();
  // A name that is known to have a password counts as registered for the game's panel too.
  return !hooks->Available()                                      ? QStringLiteral("-") :
         hooks->SignedIn() || NameRegistered().value_or(false)   ? QStringLiteral("1") :
                                                                    QStringLiteral("0");
}

// The game's end-of-set panel draws the same line (Core/Orca/UX/SetEnd.h): it is told whether
// this player is registered at its start (ORCA_ACCOUNT_REGISTERED) and here when that changes.
void MatchDialog::SendRegistered(bool force)
{
  if (!m_process || m_process->state() != QProcess::Running)
    return;
  const QString word = RegisteredWord();
  if (!force && word == m_registered_sent)
    return;
  m_registered_sent = word;
  NOTICE_LOG_FMT(COMMON, "Match: registered {} sent to the game", word.toStdString());
  m_process->write(QStringLiteral("registered %1\n").arg(word).toUtf8());
}

void MatchDialog::ShowRating(int rating, int wins, int losses, const QString& of_name)
{
  m_rating_known = of_name.isEmpty() ? std::nullopt : std::optional<int>(rating);
  m_rating_name = of_name;
  if (m_await_delta && m_rating_before)
  {
    m_rating_delta = rating - *m_rating_before;
    m_await_delta = false;
  }
  QString text = tr("Ranked sets are best of 3.\nYour rating: %1 (%2 wins, %3 losses)")
                     .arg(rating)
                     .arg(wins)
                     .arg(losses);
  if (m_rating_delta)
  {
    text += QStringLiteral(" %1%2")
                .arg(*m_rating_delta < 0 ? QStringLiteral("-") : QStringLiteral("+"))
                .arg(std::abs(*m_rating_delta));
  }
  m_rating->setText(text);
  UpdateRegisterHint();
}

void MatchDialog::showEvent(QShowEvent* event)
{
  QDialog::showEvent(event);
  if (!event->spontaneous() && Ranked())
    FetchRecord();
}

void MatchDialog::FetchRecord()
{
  // [accounts W3] A server with accounts is asked by name (public, as the ladder is); one
  // without is asked by the ranked key, as before. `key` holds whichever is sent.
  const std::string site = MatchServerSite(m_server->text().trimmed().toStdString());
  const bool by_name = !AccountHooks::SendKey(site);
  const std::string key = by_name ? AccountHooks::Instance()->PlayName().toStdString() :
                                    Config::Get(Config::NETPLAY_SUBSPACE_RANKED_KEY);
  if (by_name ? key.empty() : !ValidKey(key))
  {
    ShowRating(1000, 0, 0);
    return;
  }
  if (m_record_busy)
    return;
  if (m_record_worker.joinable())
    m_record_worker.join();
  m_record_busy = true;
  // For a player who is not signed in and has 1100 or more, the server is also asked whether the
  // name has a password (the register line is not for a registered name).
  const bool ask_registered = by_name && !AccountHooks::Instance()->SignedIn();
  m_record_worker = std::thread([this, site, key, by_name, ask_registered] {
    Common::HttpRequest http(std::chrono::seconds(8));
    const picojson::object request{{by_name ? "name" : "key", picojson::value(key)}};
    const Common::HttpRequest::Response response =
        http.Post(site + "/v1/profile", picojson::value(request).serialize(),
                  {{"Content-Type", "application/json"}});
    if (response)
    {
      if (const std::optional<picojson::object> record =
              Parse(std::string(response->begin(), response->end())))
      {
        const std::optional<int> rating = Number(*record, "rating");
        if (rating)
        {
          const int wins = Number(*record, "wins").value_or(0);
          const int losses = Number(*record, "losses").value_or(0);
          // Asked by name: the server's word for that name. Asked by key: not for a name.
          const QString of_name = by_name ? QString::fromStdString(key) : QString();
          std::optional<bool> registered;
          if (ask_registered && *rating >= Orca::Account::REGISTER_HINT_RATING)
            registered = NameHasPassword(&http, site, key);
          QueueOnObject(this, [this, r = *rating, wins, losses, of_name, registered] {
            if (!of_name.isEmpty())
            {
              if (registered && (m_registered_name != of_name || m_name_registered != registered))
              {
                NOTICE_LOG_FMT(COMMON, "Match: the server says the name played under has {} password",
                               *registered ? "a" : "no");
              }
              // An answer that did not come keeps what was known of the same name.
              if (registered || m_registered_name != of_name)
                m_name_registered = registered;
              m_registered_name = of_name;
            }
            ShowRating(r, wins, losses, of_name);
          });
        }
      }
    }
    m_record_busy = false;
  });
}

std::string MatchDialog::RankedKey()
{
  std::string key = Config::Get(Config::NETPLAY_SUBSPACE_RANKED_KEY);
  if (ValidKey(key))
    return key;
  u8 bytes[32];
  Common::Random::Generate(bytes, sizeof(bytes));
  key.clear();
  for (const u8 b : bytes)
  {
    key += "0123456789abcdef"[b >> 4];
    key += "0123456789abcdef"[b & 15];
  }
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_RANKED_KEY, key);
  Config::Save();
  return key;
}

void MatchDialog::SetBusy(bool searching, bool playing)
{
  const bool idle = !searching && !playing;
  m_find->setEnabled(idle);
  m_cancel->setEnabled(searching);
  m_tabs->setEnabled(idle);

  m_server->setEnabled(idle);
  m_max_ping->setEnabled(idle);
  m_players->setEnabled(idle && !Ranked());
  // The overrides stay open to a running match: their changes reach the game (SendBuffer,
  // SendRollback). Only a search locks them.
  m_overrides_button->setEnabled(!searching);
  m_allow_watch->setEnabled(idle);
  if (searching)
    m_overrides_dialog->hide();
  if (idle && m_status->text().isEmpty())
  {
    m_status->setText(Ranked() ? tr("Press Find Match to look for a ranked opponent.") :
                                 tr("Press Find Match to look for an opponent."));
  }
}

void MatchDialog::UpdateOverrideWidgets()
{
  const bool overrides = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES);
  m_auto_mode_box->setEnabled(!overrides);
  m_auto_mode_label->setEnabled(!overrides);
  m_rollback_box->setEnabled(overrides);
  m_rollback_label->setEnabled(overrides);
  m_buffer->setEnabled(overrides);
  m_buffer_label->setEnabled(overrides);
  const QSignalBlocker rollback_blocker(m_rollback_box);
  const QSignalBlocker buffer_blocker(m_buffer);
  if (overrides)
  {
    m_rollback_box->setValue(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_ROLLBACK), 1, 10));
    m_buffer->setSpecialValueText(QString());
    m_buffer->setRange(1, 12);
    m_buffer->setValue(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_BUFFER), 1, 12));
  }
  else
  {
    m_rollback_box->setValue(7);
    m_buffer->setRange(0, 12);
    m_buffer->setSpecialValueText(tr("Auto"));
    m_buffer->setValue(0);
  }
}

void MatchDialog::SetStatus(const QString& text)
{
  m_status->setText(text);
}

void MatchDialog::StartSearch()
{
  // A match makes the user folder anew that another game may be using: said before the search, asked
  // again before a match is made (MayTakeMatch) and when it starts (Launch).
  if (const QString refusal = OrcaEngine::Refusal(FolderUse::Kind::Match); !refusal.isEmpty())
  {
    NOTICE_LOG_FMT(COMMON, "Match: search not started: another game runs");
    SetStatus(refusal);
    return;
  }
  if (!Chat::TestSwitch("ORCA_TEST_FAKE_ENGINE").isEmpty())
  {
    m_search_name = AccountHooks::Instance()->PlayName();
    MatchFound match;
    match.server = MatchServerSite(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER));
    match.room = "test";
    match.opponent = "Test";
    match.ranked = Ranked();
    Launch(match);
    return;
  }
  const std::string server = m_server->text().trimmed().toStdString();
  if (server.empty())
  {
    SetStatus(tr("Enter a server first."));
    return;
  }
  // [accounts W3] Signed out while this window was open: the name is asked for first.
  if (!AccountHooks::HasName())
  {
    AccountHooks::Instance()->AskName(this, [this] {
      if (isVisible() && !Busy())
        StartSearch();
    });
    return;
  }
  m_search_name = AccountHooks::Instance()->PlayName();
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_SERVER, server);
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MAX_PING, m_max_ping->value());
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_MODE, Ranked() ? 1 : 0);
  Config::Save();
  const bool ranked = Ranked();
  const int players = ranked ? 2 : m_players->currentData().toInt();
  if (ranked)
  {
    m_rating_delta.reset();
    m_await_delta = false;
  }
  StopWorker();
  m_stop = false;
  SetBusy(true, false);
  SetStatus(tr("Connecting to the match server..."));
  const std::string site = MatchServerSite(server);
  const int max_ping = m_max_ping->value();
  const auto begin = [this, server, site, ranked, players, max_ping] {
    // [accounts W3] The name is the home screen's (never empty). The ranked key goes only to a
    // server that is not known to have accounts.
    // Read again: the wait below may have loaded a kept sign-in. After a sign-out in that wait
    // there is no name, and the one of the search's start stays.
    if (AccountHooks::HasName())
      m_search_name = AccountHooks::Instance()->PlayName();
    const std::string name = m_search_name.toStdString();
    const std::string key = ranked && AccountHooks::SendKey(site) ? RankedKey() : std::string();
    m_worker = std::thread(&MatchDialog::Search, this, server, name, Common::GetScmDescStr(),
                           max_ping, ranked, key, players);
  };
  // [accounts W3] Until the server has said whether it has accounts, a kept sign-in is not
  // loaded, and a search would go out under a registered name without it (review C6). So the
  // search waits for that answer, 5 seconds at most; then it goes out as before accounts.
  if (AccountHooks::ServerKnown(site))
  {
    begin();
    return;
  }
  AccountHooks::Instance()->CheckSoon();
  auto* const wait = new QTimer(this);
  wait->setInterval(200);
  connect(wait, &QTimer::timeout, this, [this, wait, site, begin, tries = 0]() mutable {
    const bool canceled = m_stop || !isVisible();
    if (!canceled && !AccountHooks::ServerKnown(site) && ++tries < 25)
      return;
    wait->stop();
    wait->deleteLater();
    if (canceled)
    {
      SearchEnded(tr("Search canceled."));
      return;
    }
    NOTICE_LOG_FMT(COMMON, "Match: search begins after {} ms of waiting for the server's word on "
                           "accounts ({})",
                   tries * 200, AccountHooks::ServerKnown(site) ? "it came" : "none came");
    begin();
  });
  wait->start();
}

void MatchDialog::CancelSearch()
{
  m_stop = true;
  SetStatus(tr("Canceling..."));
}

void MatchDialog::StopWorker()
{
  m_stop = true;
  if (m_worker.joinable())
    m_worker.join();
}

void MatchDialog::reject()
{
  if (m_worker.joinable())
    CancelSearch();
  QDialog::reject();
}

void MatchDialog::SearchEnded(const QString& text)
{
  if (m_worker.joinable())
    m_worker.join();
  SetStatus(m_search_refusal.isEmpty() ? text : m_search_refusal);
  m_search_refusal.clear();
  SetBusy(false, m_process != nullptr);
}

bool MatchDialog::MayTakeMatch()
{
  const QString refusal = OrcaEngine::Refusal(FolderUse::Kind::Match);
  if (refusal.isEmpty())
    return true;
  if (!m_stop && m_worker.joinable())
  {
    NOTICE_LOG_FMT(COMMON, "Match: search canceled before a match was made: another game runs");
    m_search_refusal = refusal;
    m_stop = true;
  }
  return false;
}

void MatchDialog::Search(std::string server, std::string name, std::string version, int max_ping,
                         bool ranked, std::string key, int players)
{
  const auto status = [this](QString text) {
    QueueOnObject(this, [this, text] { SetStatus(text); });
  };
  const auto ended = [this](QString text) {
    QueueOnObject(this, [this, text] { SearchEnded(text); });
  };
  const ServerAddress address = SplitServer(server);
  const std::optional<sf::IpAddress> server_ip = sf::IpAddress::resolve(address.host);
  Common::WebSocket socket;
  std::string error;
  if (!server_ip || !socket.Connect(address.QueueUrl(),
                                    5s, &error, [this] { return m_stop.load(); }))
  {
    ended(m_stop ? tr("Search canceled.") :
                   tr("Couldn't reach the match server %1.").arg(QString::fromStdString(server)));
    return;
  }
  picojson::object queue{{"t", picojson::value("queue")}, {"name", picojson::value(name)},
                         {"version", picojson::value(version)},
                         {"max_ping", picojson::value(static_cast<double>(max_ping))},
                         {"mode", picojson::value(ranked ? "ranked" : "casual")},
                         {"players", picojson::value(static_cast<double>(players))}};
  // [accounts W3] The key as before, where it is still sent; signed in, the token in this first
  // message (never in the address). TokenFor gives one only for the server it was made for.
  if (ranked && !key.empty())
    queue["key"] = picojson::value(key);
  if (const std::string token = AccountHooks::TokenFor(MatchServerSite(server)); !token.empty())
    queue["token"] = picojson::value(token);
  if (!SendJson(socket, queue))
  {
    ended(tr("Lost the match server."));
    return;
  }
  std::string player;
  std::unique_ptr<Probe> probe;
  QString headline;
  int found = -1;
  const auto show = [&] {
    status(players > 2 && found >= 0 ? tr("%1\nFound: %2").arg(headline).arg(found) : headline);
  };
  while (!m_stop && socket.IsOpen())
  {
    if (probe)
    {
      probe->Pump();
      if (!probe->may_report && probe->Ready())
      {
        // The last moment to leave without the other player waiting in a room: once this result is
        // sent, the server makes the match, and from then on only a game could leave it.
        probe->may_report = std::make_shared<std::atomic<bool>>(false);
        QueueOnObject(this, [this, may_report = probe->may_report] {
          if (MayTakeMatch())
            *may_report = true;
        });
      }
      if (!probe->reported && probe->may_report && *probe->may_report)
      {
        probe->reported = true;
        picojson::object result{{"t", picojson::value("probe-result")},
                                {"id", picojson::value(probe->Id())}};
        result["ping"] = probe->Ping() ? picojson::value(static_cast<double>(*probe->Ping())) :
                                         picojson::value();
        result["server"] = probe->ServerMs() ?
                               picojson::value(static_cast<double>(*probe->ServerMs())) :
                               picojson::value();
        SendJson(socket, result);
      }
    }
    const std::optional<std::string> text = socket.ReceiveText(probe ? 10ms : 200ms);
    if (!text)
      continue;
    const std::optional<picojson::object> message = Parse(*text);
    if (!message)
      continue;
    const std::string kind = Text(*message, "t");
    if (kind == "queued")
    {
      player = Text(*message, "player");
      if (const std::optional<int> rating = Number(*message, "rating"))
      {
        const int wins = Number(*message, "wins").value_or(0);
        const int losses = Number(*message, "losses").value_or(0);
        // A ranked search without the key went out under the name: the rating is that name's.
        const QString of_name = ranked && key.empty() ? QString::fromStdString(name) : QString();
        QueueOnObject(this, [this, r = *rating, wins, losses, of_name] {
          ShowRating(r, wins, losses, of_name);
          // At 1100 or more and not signed in: whether the name has a password is asked too.
          if (RegisteredWordMissing())
            FetchRecord();
        });
      }
    }
    else if (kind == "searching")
    {
      headline = ranked      ? tr("Searching for a ranked opponent near your rating...") :
                 players > 2 ? tr("Searching for %1 opponents...").arg(players - 1) :
                               tr("Searching for an opponent...");
      if (players > 2 && found < 0)
        found = 0;
      show();
    }
    else if (kind == "found")
    {
      found = std::max(0, Number(*message, "count").value_or(0));
      if (headline.isEmpty())
        headline = tr("Searching for %1 opponents...").arg(players - 1);
      show();
    }
    else if (kind == "probe")
    {
      const std::optional<int> udp = Number(*message, "udp");
      probe = std::make_unique<Probe>(Text(*message, "id"), Text(*message, "secret"), player,
                                      *server_ip, static_cast<u16>(udp.value_or(address.secure ? DEFAULT_PORT : address.port)));
      headline = players > 2 ? tr("Found possible opponents. Checking the connections...") :
                               tr("Found a possible opponent. Checking the connection...");
      found = -1;
      show();
    }
    else if (kind == "peer" && probe && Text(*message, "id") == probe->Id())
    {
      if (const std::optional<sf::IpAddress> peer = sf::IpAddress::resolve(Text(*message, "host")))
        probe->SetPeer(*peer, static_cast<u16>(Number(*message, "port").value_or(0)));
    }
    else if (kind == "declined")
    {
      probe.reset();
      const std::optional<int> ping = Number(*message, "ping");
      headline = Text(*message, "reason") == "too_far" && ping ?
                     tr("An opponent's connection was too slow (%1 ms). Still searching...").arg(*ping) :
                 players > 2 ? tr("That group didn't work out. Still searching...") :
                               tr("That opponent didn't work out. Still searching...");
      show();
    }
    else if (kind == "match")
    {
      MatchFound match;
      match.server = address.Site();
      match.room = Text(*message, "room");
      match.player = Text(*message, "player");
      match.opponent = Text(*message, "opponent");
      const auto it = message->find("host");
      match.host = it != message->end() && it->second.is<bool>() && it->second.get<bool>();
      match.ping = Number(*message, "ping").value_or(-1);
      match.ranked = Text(*message, "mode") == "ranked";
      match.rating = Number(*message, "rating").value_or(-1);
      match.opponent_rating = Number(*message, "opponent_rating").value_or(-1);
      socket.Close();
      QueueOnObject(this, [this, match] { Launch(match); });
      return;
    }
    else if (kind == "error")
    {
      socket.Close();
      // [accounts W3] begin (review C3, C6)
      const std::string site = MatchServerSite(server);
      const std::string code = Text(*message, "code");
      static std::atomic<qint64> s_key_retry_ms{0};
      const qint64 now = QDateTime::currentMSecsSinceEpoch();
      if (ranked && key.empty() && code.empty() && Text(*message, "error") == "Bad queue request." &&
          now - s_key_retry_ms.load() > 60000)
      {
        // A ranked search without the ranked key, refused: this server has no accounts after all
        // (it was put back to the server of before). The key is sent from now on; once more.
        s_key_retry_ms = now;
        NOTICE_LOG_FMT(COMMON, "Match: ranked search refused without the key; trying again with it");
        AccountHooks::ServerDoubted(site);
        QueueOnObject(this, [this] {
          SearchEnded(QString());
          if (isVisible())
            StartSearch();
        });
        return;
      }
      if (code == "guarded")
      {
        // The name has a password and this search came without its sign-in.
        ended(AccountHooks::ServerKnown(site) ?
                  // The owner's words (2026-12-25).
                  tr("The name you chose is registered. If this is your account, log in using "
                     "your password. If this is someone else's account, choose another name.") :
                  tr("Could not sign in yet. Try again."));
        return;
      }
      if (code == "signin")
      {
        ended(tr("Your sign-in ended. Click your name at the bottom left of the home screen to "
                 "sign in again."));
        return;
      }
      // [accounts W3] end
      ended(tr("The match server refused the search: %1")
                .arg(QString::fromStdString(Text(*message, "error"))));
      return;
    }
  }
  if (m_stop)
  {
    SendJson(socket, {{"t", picojson::value("cancel")}});
    socket.Close();
    ended(tr("Search canceled."));
    return;
  }
  ended(tr("Lost the match server."));
}

void MatchDialog::Launch(const MatchFound& match)
{
  if (m_worker.joinable())
    m_worker.join();
  QString program;
  QStringList arguments;
  m_fake_engine = EngineLines::FakeEngine(&program, &arguments);
  std::shared_ptr<const UICommon::GameFile> game;
  for (int i = 0; i < m_game_list_model.rowCount(QModelIndex()); ++i)
  {
    const auto candidate = m_game_list_model.GetGameFile(i);
    if (candidate && candidate->GetGameID() == "RSBE01" && candidate->GetRevision() >= 1 &&
        (!game || candidate->GetRevision() > game->GetRevision()))
    {
      game = candidate;
    }
  }
  const QString opponent = QString::fromStdString(match.opponent);
  if (!game && !m_fake_engine)
  {
    SearchEnded(tr("Matched with %1, but Brawl (NTSC-U Rev 1 or 2) isn't in your game list.")
                    .arg(opponent));
    return;
  }
  std::optional<OrcaEngine::GameStart> start;
  if (!m_fake_engine)
  {
    start.emplace(FolderUse::Kind::Match);
    if (!start->Refusal().isEmpty())
    {
      NOTICE_LOG_FMT(COMMON, "Match: found, not started: another game runs");
      SearchEnded(start->Refusal());
      return;
    }
  }
  const QString engine = m_fake_engine ? program : OrcaEngine::Find();
  QString folder_error;
  const QString user = engine.isEmpty() || m_fake_engine ?
                           QString() :
                           start->PrepareUserFolder(game->GetGameID(), &folder_error);
  if (!m_fake_engine && (engine.isEmpty() || user.isEmpty()))
  {
    SearchEnded(engine.isEmpty() ? tr("Start failed: the match engine (SubspaceNoGUI) is missing.") :
                                   tr("Game can't start; %1.").arg(folder_error));
    return;
  }

  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  for (const char* name : {"YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_TOKEN", "YOUGAME_GAME",
                           "ORCA_TEST_ROOM", "ORCA_LOCAL_ROOM", "ORCA_FRIENDS_HOST",
                           "ORCA_REPLAY_PLAY"})
  {
    env.remove(QString::fromLatin1(name));
  }
  if (Orca::UX::ReleaseBuild())
  {
    for (const QString& key : env.keys())
    {
      if (key.startsWith(QStringLiteral("ORCA_TEST_"), Qt::CaseInsensitive) ||
          key.compare(QStringLiteral("ORCA_INPUT"), Qt::CaseInsensitive) == 0 ||
          key.compare(QStringLiteral("ORCA_FIGHT_SNAP"), Qt::CaseInsensitive) == 0 ||
          key.compare(QStringLiteral("ORCA_LATE_INPUT"), Qt::CaseInsensitive) == 0)
      {
        env.remove(key);
      }
    }
  }
  env.insert(QStringLiteral("ORCA_SESSION"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_QUEUED_MATCH"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SITE"), QString::fromStdString(match.server));
  env.insert(QStringLiteral("ORCA_ROOM"), QString::fromStdString(match.room));
  env.insert(QStringLiteral("ORCA_JOIN"), match.host ? QStringLiteral("0") : QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_TEST_DEV_GAME"), QStringLiteral("subspace"));
  env.insert(QStringLiteral("ORCA_TEST_PLAYER"), QString::fromStdString(match.player));
  // The name the search was made with, also after a sign-out meanwhile.
  env.insert(QStringLiteral("ORCA_NAME"), m_search_name);
  env.insert(QStringLiteral("ORCA_HOST_PORT"), QStringLiteral("0"));
  const bool overrides = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES);
  env.insert(QStringLiteral("ORCA_INPUT_DELAY"),
             overrides ? QString::number(SavedBuffer()) : QStringLiteral("auto"));
  env.insert(QStringLiteral("ORCA_AUTO_DELAY_REDUCTION"), QString::number(SavedAutoReduction()));
  env.insert(QStringLiteral("ORCA_ROLLBACK_FRAMES"), QString::number(SavedRollback()));
  env.insert(QStringLiteral("ORCA_ROLLBACK_CHOSEN"),
             overrides ? QStringLiteral("1") : QStringLiteral("0"));
  // The game starts with these values: only a later change is sent to it.
  m_buffer_sent = BufferCommand();
  m_rollback_sent = RollbackCommand();
  m_leavechat_sent = -1;
  // Whether this player is registered, for the line under the new rating of the game's
  // end-of-set panel (drawing only). Not known: the variable is not set, and no line is drawn.
  m_registered_sent = RegisteredWord();
  env.remove(QStringLiteral("ORCA_ACCOUNT_REGISTERED"));
  if (m_registered_sent != QStringLiteral("-"))
    env.insert(QStringLiteral("ORCA_ACCOUNT_REGISTERED"), m_registered_sent);
  NOTICE_LOG_FMT(COMMON, "Match: overrides at the game's start: '{}', '{}' (not sent)",
                 m_buffer_sent.toStdString(), m_rollback_sent.toStdString());
  env.remove(QStringLiteral("ORCA_AUTO_DELAY_MIN"));
  env.remove(QStringLiteral("ORCA_START_PING"));
  if (match.ping > 0)
    env.insert(QStringLiteral("ORCA_START_PING"), QString::number(match.ping));
  env.insert(QStringLiteral("ORCA_REPLAY_KIND"),
             match.ranked ? QStringLiteral("ranked") : QStringLiteral("casual"));
  env.insert(QStringLiteral("ORCA_WATCH_ALLOW"),
             // [accounts W3] "0" when "Disallow Spectators" is checked. What the engine then
             // says to the server ("unlisted", or "off" to an old one) is W2's (RelayRoom.cpp).
             match.ranked || !AccountSettings::DisallowSpectators() ? QStringLiteral("1") :
                                                                      QStringLiteral("0"));
  // [accounts W3] Friends see "in a match"; an invitation to this player is refused meanwhile.
  AccountHooks::Instance()->SetPlaying(true, match.room);
  env.insert(QStringLiteral("ORCA_SUBSPACE_COMMANDS"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SUBSPACE_HUD_NAMES"),
             QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4)));
  env.insert(QStringLiteral("ORCA_MUSIC"), Config::Get(Config::MAIN_DISABLE_MUSIC) ?
                                                QStringLiteral("off") :
                                                QStringLiteral("on"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES"), Config::Get(Config::MAIN_JP_VOICES) ?
                                                        QStringLiteral("on") :
                                                        QStringLiteral("off"));
  env.insert(QStringLiteral("SUBSPACE_JP_VOICES_FILE"),
             QString::fromStdString(File::GetUserPath(D_USER_IDX) + "jp-voices.brsar"));

  m_lines = std::make_unique<EngineLines>(
      OrcaEngine::NextLogPath(), [this](const QString& line) { EngineLine(line); },
      [this](const QString& name, const QJsonObject& message) { EngineMessage(name, message); });
  m_lines->SetVariables(&env);
  m_games->Start();
  m_chat->SetOwnName(m_search_name);
  m_chat->SetGameRunning(true);
  m_error.clear();
  m_opponent = opponent;

  m_process = new QProcess(this);
  m_process->setProcessEnvironment(env);
  m_process->setProcessChannelMode(QProcess::MergedChannels);
  QProcess* process = m_process;
  connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
    if (process != m_process)
      return;
    m_lines->Feed(process->readAllStandardOutput());
  });
  connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus) {
    if (process == m_process)
      EngineFinished(code);
  });
  connect(process, &QProcess::errorOccurred, this, [this, process](QProcess::ProcessError error) {
    if (process == m_process && error == QProcess::FailedToStart)
      EngineFinished(-1);
  });
  connect(process, &QProcess::started, this, &MatchDialog::SendSettings);

  if (!m_fake_engine)
    GCAdapter::Shutdown();
  m_playing_ranked = match.ranked;
  m_closing_set = false;
  if (match.ranked)
  {
    m_rating_before = match.rating >= 0 ? std::optional<int>(match.rating) : std::nullopt;
    m_rating_delta.reset();
  }
  SetBusy(false, true);
  if (match.ranked)
  {
    SetStatus(tr("Ranked set (best of 3) against %1 (rating %2, yours %3), ping %4 ms. Close the "
                 "game window when the set is over.")
                  .arg(opponent, QString::number(match.opponent_rating),
                       QString::number(match.rating), QString::number(match.ping)));
  }
  else if (match.ping >= 0)
  {
    SetStatus(tr("Playing against %1 (ping %2 ms). Close the game window to finish.")
                  .arg(opponent, QString::number(match.ping)));
  }
  else
  {
    SetStatus(tr("Playing against %1. Close the game window to finish.").arg(opponent));
  }
  if (!m_fake_engine)
  {
    arguments = {QStringLiteral("-u"), user, QStringLiteral("-e"),
                 QString::fromStdString(game->GetFilePath())};
  }
  process->start(engine, arguments);
  if (start)
    start->Started(process->processId());
  ChatScript::Start(this, {m_chat_panel, m_chat, [this] { m_save->Press(); }});
}

void MatchDialog::SendSettings()
{
  if (!m_process)
    return;
  const auto send = [this](const char* command, const QString& value) {
    m_process->write(QStringLiteral("%1 %2\n").arg(QLatin1String(command), value).toUtf8());
  };
  const auto number = [](int value) { return QString::number(value); };
  send("volume", number(Config::Get(Config::MAIN_AUDIO_MUTED) ? 0 :
                                                                Config::Get(Config::MAIN_AUDIO_VOLUME)));
  send("music", Config::Get(Config::MAIN_DISABLE_MUSIC) ? QStringLiteral("off") : QStringLiteral("on"));
  send("voices", Config::Get(Config::MAIN_JP_VOICES) ? QStringLiteral("on") : QStringLiteral("off"));
  send("ping", number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_PING_DISPLAY), 0, 2)));
  send("names", number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4)));
  send("cornersprite", number(Config::Get(Config::NETPLAY_SUBSPACE_CORNER_SPRITE) ? 1 : 0));
  send("cornerfps", number(Config::Get(Config::NETPLAY_SUBSPACE_CORNER_FPS) ? 1 : 0));
  send("framems", number(Config::Get(Config::NETPLAY_SUBSPACE_FRAME_MS) ? 1 : 0));
  send("cornerping", number(Config::Get(Config::NETPLAY_SUBSPACE_CORNER_PING) ? 1 : 0));
  send("stallraise", number(Config::Get(Config::NETPLAY_SUBSPACE_STALL_RAISE) ? 1 : 0));
  send("hitboxes", number(Config::Get(Config::NETPLAY_SUBSPACE_SHOW_HITBOXES) ? 1 : 0));
  send("hurtboxes", number(Config::Get(Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES) ? 1 : 0));
  send("ecb", number(Config::Get(Config::NETPLAY_SUBSPACE_SHOW_ECB) ? 1 : 0));
  send("angles", number(Config::Get(Config::NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES) ? 1 : 0));
  send("hitboxopacity",
       number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HITBOX_OPACITY), 0, 100)));
  send("hurtboxopacity",
       number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HURTBOX_OPACITY), 0, 100)));
  send("ecbopacity",
       number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_ECB_OPACITY), 0, 100)));
  SendLeaveChat(true);
  // Only if the player registered while the game was starting.
  SendRegistered(false);
  // Nothing to send unless an override was changed while the game was starting.
  SendBuffer();
  SendRollback();
}

void MatchDialog::SendOverridesSoon()
{
  // A spin box reports every step and every typed digit: the running game is told once, after the
  // value has rested, so it does not switch buffer three times on the way from 5 to 2.
  const int turn = ++m_override_turn;
  QTimer::singleShot(700, this, [this, turn] {
    if (turn != m_override_turn)
      return;
    SendBuffer();
    SendRollback();
  });
}

void MatchDialog::SendBuffer()
{
  const QString command = BufferCommand();
  if (!m_process || m_process->state() != QProcess::Running || command == m_buffer_sent)
    return;
  m_buffer_sent = command;
  NOTICE_LOG_FMT(COMMON, "Match: overrides: '{}' sent to the running game",
                 command.toStdString());
  m_process->write((command + QStringLiteral("\n")).toUtf8());
}

void MatchDialog::SendRollback()
{
  const QString command = RollbackCommand();
  if (!m_process || m_process->state() != QProcess::Running || command == m_rollback_sent)
    return;
  m_rollback_sent = command;
  NOTICE_LOG_FMT(COMMON, "Match: overrides: '{}' sent to the running game",
                 command.toStdString());
  m_process->write((command + QStringLiteral("\n")).toUtf8());
}

void MatchDialog::SendLeaveChat(bool force)
{
  if (!m_process || m_process->state() != QProcess::Running)
    return;
  const int on = Config::Get(ChatSettings::NOTICES_IN_CHAT) ? 1 : 0;
  if (!force && on == m_leavechat_sent)
    return;
  m_leavechat_sent = on;
  NOTICE_LOG_FMT(COMMON, "Match: leave messages in the chat: {} sent to the game", on);
  m_process->write(QStringLiteral("leavechat %1\n").arg(on).toUtf8());
}

void MatchDialog::EngineLine(const QString& line)
{
  if (line == QStringLiteral("orca state set-over") && m_playing_ranked && !m_closing_set)
  {
    m_closing_set = true;
    m_set_over.start();
    QTimer::singleShot(SET_OVER_MS, this, &MatchDialog::CloseSet);
  }
  if (Orca::Online::SaveTrainingLine(line.toStdString()))
    return;
  if (line.startsWith(QStringLiteral("orca error ")))
  {
    const qsizetype sentence = line.indexOf(QLatin1Char(' '), 11);
    m_error = sentence > 0 ? line.mid(sentence + 1) : line.mid(11);
  }
}

// The set is over: the game window closes once the last game's replay has reached the server.
void MatchDialog::CloseSet()
{
  if (!m_process || !m_closing_set)
    return;
  if (m_games->UploadPending() && m_set_over.elapsed() < SET_OVER_MOST_MS)
  {
    QTimer::singleShot(250, this, &MatchDialog::CloseSet);
    return;
  }
  NOTICE_LOG_FMT(COMMON, "Match: the set is over: closing the game after {} ms, upload {}",
                 m_set_over.elapsed(), m_games->UploadPending() ? "without an answer" : "answered");
  m_process->terminate();
  QTimer::singleShot(4000, this, [this, process = QPointer<QProcess>(m_process)] {
    if (process && process == m_process && process->state() != QProcess::NotRunning)
      process->kill();
  });
}

void MatchDialog::EngineMessage(const QString& name, const QJsonObject& message)
{
  const auto text = [&message](const QString& key) { return message.value(key).toString(); };
  if (name == QStringLiteral("window"))
  {
    if (!m_process)
      return;
    if (!m_game_chat)
      m_game_chat = std::make_unique<GameChatWindow>(m_chat);
    m_game_chat->SetGame(static_cast<quint64>(message.value(QStringLiteral("hwnd")).toInteger()),
                         message.value(QStringLiteral("pid")).toInteger(), m_process->processId());
  }
  else if (name == QStringLiteral("chat"))
  {
    const int slot = message.value(QStringLiteral("slot")).toInt(-1);
    const QString player = text(QStringLiteral("name"));
    m_chat->AddPlayer(QString::number(slot),
                      player.trimmed().isEmpty() ? tr("Player %1").arg(slot + 1) : player,
                      text(QStringLiteral("m")));
  }
  else if (name == QStringLiteral("chat-state"))
  {
    m_chat->SetOpen(message.value(QStringLiteral("open")).toBool(), text(QStringLiteral("why")));
  }
  else if (name == QStringLiteral("chat-sent"))
  {
    m_chat->Sent(static_cast<quint32>(message.value(QStringLiteral("c")).toInteger()),
                 message.value(QStringLiteral("ok")).toBool(), text(QStringLiteral("why")));
  }
  else if (name == QStringLiteral("peer-left"))
  {
    // A player left by their own choice. The engine sends it once per leave.
    const int slot = message.value(QStringLiteral("slot")).toInt(-1);
    const QString player = text(QStringLiteral("name"));
    NOTICE_LOG_FMT(COMMON, "Match: seat {} left: a line for the chat", slot + 1);
    m_chat->AddLocal(ChatKind::System,
                     tr("%1 left.").arg(player.trimmed().isEmpty() ? tr("Player %1").arg(slot + 1) :
                                                                     Chat::CleanName(player)));
  }
  else if (name == QStringLiteral("notice"))
  {
    // A leave message of the game, sent while "player left messages in the chat only" is on.
    const QString line = Chat::CleanText(text(QStringLiteral("text")), 1000);
    NOTICE_LOG_FMT(COMMON, "Match: leave message from the game, {} characters: {}", line.size(),
                   line.isEmpty() ? "empty, not shown" : "added to the chat");
    if (!line.isEmpty())
      m_chat->AddLocal(ChatKind::System, line);
  }
  else if (name == QStringLiteral("chat-key"))
  {
    if (m_game_chat)
      m_game_chat->ChatKey(message.value(QStringLiteral("granted")).toBool());
  }
  else if (name == QStringLiteral("replay"))
  {
    m_games->Message(message);
  }
  else if (name == QStringLiteral("save-key"))
  {
    m_games->SaveKey(message);
  }
}

// What the ended engine still said, and what that means for its games.
void MatchDialog::ReadLastOutput(QProcess* process)
{
  if (!m_lines)
    return;
  m_lines->Drain(process);
  // Before the reset: the chat window's last state lines go into the engine's log (ChatModel::Note).
  if (m_game_chat)
    m_game_chat->GameGone("the game ended");
  m_lines.reset();
  m_games->EngineEnded();
  m_chat->SetGameRunning(false);
  m_chat->SetOpen(false, QStringLiteral("the game ended"));
}

void MatchDialog::EngineFinished(int code)
{
  QProcess* const process = m_process;
  if (process)
    ReadLastOutput(process);
  m_process = nullptr;
  AccountHooks::Instance()->SetPlaying(false);  // [accounts W3]
  if (!m_fake_engine)
    GCAdapter::Init();
  if (process)
    process->deleteLater();
  if (!m_error.isEmpty())
    SetStatus(tr("Your game against %1 closed: %2").arg(m_opponent, m_error));
  else if (code < 0)
    SetStatus(tr("Start failed: the match engine (SubspaceNoGUI) did not start."));
  else if (code != 0)
    SetStatus(tr("Your game closed (exit code %1). Details: User\\Logs\\orca-engine.log in your "
                 "Subspace folder.")
                  .arg(code));
  else if (m_playing_ranked)
    SetStatus(tr("Ranked set against %1 finished. Press Find Match to queue again.").arg(m_opponent));
  else
    SetStatus(tr("Match against %1 finished. Press Find Match to play again.").arg(m_opponent));
  const bool was_ranked = m_playing_ranked;
  m_playing_ranked = false;
  SetBusy(false, false);
  if (was_ranked)
  {
    m_await_delta = m_rating_before.has_value();
    FetchRecord();
  }
}
