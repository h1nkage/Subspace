// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/MatchDialog.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QModelIndex>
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
#include "Common/Random.h"
#include "Common/Version.h"
#include "Common/WebSocket.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/UX/Probe.h"
#include "DolphinQt/GameList/GameListModel.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"
#include "InputCommon/GCAdapter.h"
#include "UICommon/GameFile.h"

namespace
{
using namespace std::chrono_literals;

constexpr u16 DEFAULT_PORT = 8765;
constexpr int PINGS = 10;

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
}

std::string MatchServerSite(const std::string& server)
{
  return SplitServer(server).Site();
}

MatchDialog::MatchDialog(const GameListModel& game_list_model, QWidget* parent)
    : QDialog(parent), m_game_list_model(game_list_model)
{
  setWindowTitle(tr("With Anyone"));
  CreateLayout();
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
      m_process->kill();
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
  const std::string match_name = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_NAME);
  m_name = new QLineEdit(QString::fromStdString(
      match_name.empty() ? Config::Get(Config::NETPLAY_NICKNAME) : match_name));
  m_name->setMaxLength(24);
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
      tr("Off: Rollback Frames starts at 7, and your buffer is calculated from your ping when the "
         "game starts.\nOn: The numbers below are used."));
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
  });
  connect(m_auto_mode_box, &QComboBox::currentIndexChanged, this, [](int index) {
    Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_AUTO_MODE, std::clamp(index, 0, 2));
    Config::Save();
  });
  connect(m_rollback_box, &QSpinBox::valueChanged, this, [](int value) {
    if (Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES))
    {
      Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_ROLLBACK, value);
      Config::Save();
    }
  });
  connect(m_buffer, &QSpinBox::valueChanged, this, [](int value) {
    if (Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES) && value >= 1)
    {
      Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_BUFFER, value);
      Config::Save();
    }
  });
  UpdateOverrideWidgets();
  m_status = new QLabel;
  m_status->setWordWrap(true);
  m_status->setMinimumWidth(320);

  auto* form = new QFormLayout;
  form->addRow(tr("Name:"), m_name);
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
  layout->addLayout(form);
  layout->addWidget(m_status);
  layout->addWidget(buttons);
  setLayout(layout);
  TabChanged();
}

bool MatchDialog::Ranked() const
{
  return m_tabs->currentIndex() == 1;
}

void MatchDialog::TabChanged()
{
  m_rating->setVisible(Ranked());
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
  if (!m_worker.joinable() && !m_process)
  {
    m_status->setText(Ranked() ? tr("Press Find Match to look for a ranked opponent.") :
                                 tr("Press Find Match to look for an opponent."));
  }
}

void MatchDialog::ShowRating(int rating, int wins, int losses)
{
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
}

void MatchDialog::showEvent(QShowEvent* event)
{
  QDialog::showEvent(event);
  if (!event->spontaneous() && Ranked())
    FetchRecord();
}

void MatchDialog::FetchRecord()
{
  const std::string key = Config::Get(Config::NETPLAY_SUBSPACE_RANKED_KEY);
  if (!ValidKey(key))
  {
    ShowRating(1000, 0, 0);
    return;
  }
  if (m_record_busy)
    return;
  if (m_record_worker.joinable())
    m_record_worker.join();
  m_record_busy = true;
  const std::string site = MatchServerSite(m_server->text().trimmed().toStdString());
  m_record_worker = std::thread([this, site, key] {
    Common::HttpRequest http(std::chrono::seconds(8));
    const picojson::object request{{"key", picojson::value(key)}};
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
          QueueOnObject(this, [this, r = *rating, wins, losses] { ShowRating(r, wins, losses); });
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
  m_name->setEnabled(idle);
  m_server->setEnabled(idle);
  m_max_ping->setEnabled(idle);
  m_players->setEnabled(idle && !Ranked());
  m_overrides_button->setEnabled(idle);
  if (!idle)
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
  const std::string name = m_name->text().trimmed().toStdString();
  const std::string server = m_server->text().trimmed().toStdString();
  if (name.empty() || server.empty())
  {
    SetStatus(tr("Enter a name and a server first."));
    return;
  }
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_NAME, name);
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
  const std::string key = ranked ? RankedKey() : std::string();
  StopWorker();
  m_stop = false;
  SetBusy(true, false);
  SetStatus(tr("Connecting to the match server..."));
  m_worker = std::thread(&MatchDialog::Search, this, server, name, Common::GetScmDescStr(),
                         m_max_ping->value(), ranked, key, players);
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
  SetStatus(text);
  SetBusy(false, m_process != nullptr);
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
  if (ranked)
    queue["key"] = picojson::value(key);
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
      if (!probe->reported && probe->Ready())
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
        QueueOnObject(this, [this, r = *rating, wins, losses] { ShowRating(r, wins, losses); });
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
  if (!game)
  {
    SearchEnded(tr("Matched with %1, but Brawl (NTSC-U Rev 1 or 2) isn't in your game list.")
                    .arg(opponent));
    return;
  }
  const QString engine = OrcaEngine::Find();
  QString folder_error;
  const QString user = engine.isEmpty() ? QString() :
                                          OrcaEngine::PrepareUserFolder(game->GetGameID(), &folder_error);
  if (engine.isEmpty() || user.isEmpty())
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
  env.insert(QStringLiteral("ORCA_NAME"), m_name->text().trimmed().left(32));
  env.insert(QStringLiteral("ORCA_HOST_PORT"), QStringLiteral("0"));
  const bool overrides = Config::Get(Config::NETPLAY_SUBSPACE_MATCH_OVERRIDES);
  env.insert(QStringLiteral("ORCA_INPUT_DELAY"),
             overrides ?
                 QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_BUFFER), 1, 12)) :
                 QStringLiteral("auto"));
  env.insert(QStringLiteral("ORCA_AUTO_DELAY_REDUCTION"),
             QString::number(
                 2 + std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_AUTO_MODE), 0, 2)));
  env.insert(QStringLiteral("ORCA_ROLLBACK_FRAMES"),
             QString::number(overrides ?
                                 std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_ROLLBACK), 1, 10) :
                                 7));
  env.insert(QStringLiteral("ORCA_ROLLBACK_CHOSEN"),
             overrides ? QStringLiteral("1") : QStringLiteral("0"));
  env.remove(QStringLiteral("ORCA_AUTO_DELAY_MIN"));
  env.remove(QStringLiteral("ORCA_START_PING"));
  if (match.ping > 0)
    env.insert(QStringLiteral("ORCA_START_PING"), QString::number(match.ping));
  env.insert(QStringLiteral("ORCA_REPLAY_KIND"),
             match.ranked ? QStringLiteral("ranked") : QStringLiteral("casual"));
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

  m_log = std::make_unique<QFile>(OrcaEngine::NextLogPath());
  if (!m_log->open(QIODevice::WriteOnly | QIODevice::Append))
    m_log.reset();
  m_output.clear();
  m_error.clear();
  m_opponent = opponent;

  m_process = new QProcess(this);
  m_process->setProcessEnvironment(env);
  m_process->setProcessChannelMode(QProcess::MergedChannels);
  QProcess* process = m_process;
  connect(process, &QProcess::readyReadStandardOutput, this, [this, process] {
    if (process != m_process)
      return;
    const QByteArray chunk = process->readAllStandardOutput();
    if (m_log)
    {
      m_log->write(chunk);
      m_log->flush();
    }
    m_output += chunk;
    qsizetype end;
    while ((end = m_output.indexOf('\n')) >= 0)
    {
      const QString line = QString::fromUtf8(m_output.left(end)).trimmed();
      m_output.remove(0, end + 1);
      if (line == QStringLiteral("orca state set-over") && m_playing_ranked && !m_closing_set)
      {
        m_closing_set = true;
        QTimer::singleShot(2000, this, [this, process] {
          if (process != m_process)
            return;
          process->terminate();
          QTimer::singleShot(4000, this, [this, process] {
            if (process == m_process && process->state() != QProcess::NotRunning)
              process->kill();
          });
        });
      }
      if (Orca::Online::SaveTrainingLine(line.toStdString()))
        continue;
      if (line.startsWith(QStringLiteral("orca error ")))
      {
        const qsizetype sentence = line.indexOf(QLatin1Char(' '), 11);
        m_error = sentence > 0 ? line.mid(sentence + 1) : line.mid(11);
      }
    }
    if (m_output.size() > 64 * 1024)
      m_output.clear();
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
                  .arg(opponent)
                  .arg(match.opponent_rating)
                  .arg(match.rating)
                  .arg(match.ping));
  }
  else if (match.ping >= 0)
  {
    SetStatus(tr("Playing against %1 (ping %2 ms). Close the game window to finish.")
                  .arg(opponent)
                  .arg(match.ping));
  }
  else
  {
    SetStatus(tr("Playing against %1. Close the game window to finish.").arg(opponent));
  }
  process->start(engine, {QStringLiteral("-u"), user, QStringLiteral("-e"),
                          QString::fromStdString(game->GetFilePath())});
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
}

void MatchDialog::EngineFinished(int code)
{
  QProcess* const process = m_process;
  m_process = nullptr;
  m_log.reset();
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
