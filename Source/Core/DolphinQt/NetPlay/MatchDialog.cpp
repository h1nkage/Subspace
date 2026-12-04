// Copyright 2026 Hinkage
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/MatchDialog.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <vector>

#include <QDialogButtonBox>
#include <QFile>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QModelIndex>
#include <QProcess>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QSpinBox>
#include <QTabBar>
#include <QVBoxLayout>

#include <SFML/Network/IpAddress.hpp>
#include <SFML/Network/UdpSocket.hpp>
#include <picojson.h>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Random.h"
#include "Common/Version.h"
#include "Common/WebSocket.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/Orca/SafeJson.h"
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

std::pair<std::string, u16> SplitServer(const std::string& server)
{
  const size_t colon = server.rfind(':');
  if (colon == std::string::npos)
    return {server, DEFAULT_PORT};
  const int port = std::atoi(server.c_str() + colon + 1);
  return {server.substr(0, colon), static_cast<u16>(port > 0 && port < 65536 ? port : DEFAULT_PORT)};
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

bool SendJson(Common::WebSocket& socket, const picojson::object& message)
{
  return socket.SendText(picojson::value(message).serialize(), 2s);
}
}

MatchDialog::MatchDialog(const GameListModel& game_list_model, QWidget* parent)
    : QDialog(parent), m_game_list_model(game_list_model)
{
  setWindowTitle(tr("Matchmaking"));
  CreateLayout();
  SetBusy(false, false);
}

MatchDialog::~MatchDialog()
{
  StopWorker();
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
  m_tabs->setCurrentIndex(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_MODE), 0, 1));
  m_rating = new QLabel;
  m_rating->setWordWrap(true);
  m_name = new QLineEdit(QString::fromStdString(Config::Get(Config::NETPLAY_NICKNAME)));
  m_name->setMaxLength(24);
  m_server = new QLineEdit(QString::fromStdString(Config::Get(Config::NETPLAY_SUBSPACE_MATCH_SERVER)));
  m_max_ping = new QSpinBox;
  m_max_ping->setRange(20, 500);
  m_max_ping->setSingleStep(10);
  m_max_ping->setSuffix(tr(" ms"));
  m_max_ping->setValue(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_MAX_PING), 20, 500));
  m_max_ping->setToolTip(tr("Only match with opponents whose connection to you is at most this "
                            "slow."));
  m_buffer = new QSpinBox;
  m_buffer->setRange(1, 12);
  m_buffer->setValue(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_BUFFER), 1, 12));
  m_buffer->setToolTip(tr("Your own input delay in frames. 2 suits most connections up to about "
                          "130 ms of ping."));
  m_status = new QLabel;
  m_status->setWordWrap(true);
  m_status->setMinimumWidth(320);

  auto* form = new QFormLayout;
  form->addRow(tr("Name:"), m_name);
  form->addRow(tr("Server:"), m_server);
  form->addRow(tr("Max Ping:"), m_max_ping);
  form->addRow(tr("My Buffer:"), m_buffer);

  auto* buttons = new QDialogButtonBox;
  m_find = buttons->addButton(tr("Find Match"), QDialogButtonBox::AcceptRole);
  m_cancel = buttons->addButton(tr("Cancel Search"), QDialogButtonBox::ActionRole);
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
  if (m_rating->text().isEmpty())
    m_rating->setText(tr("Ranked sets are best of 3. Your rating starts at 1000 and shows here "
                         "once you search."));
  if (!m_worker.joinable() && !m_process)
  {
    m_status->setText(Ranked() ? tr("Press Find Match to look for a ranked opponent.") :
                                 tr("Press Find Match to look for an opponent."));
  }
}

void MatchDialog::ShowRating(int rating, int wins, int losses)
{
  m_rating->setText(tr("Your rating: %1 (%2 wins, %3 losses)").arg(rating).arg(wins).arg(losses));
}

std::string MatchDialog::RankedKey()
{
  std::string key = Config::Get(Config::NETPLAY_SUBSPACE_RANKED_KEY);
  const bool valid = key.size() == 64 && std::all_of(key.begin(), key.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
  if (valid)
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
  m_buffer->setEnabled(idle);
  if (idle && m_status->text().isEmpty())
  {
    m_status->setText(Ranked() ? tr("Press Find Match to look for a ranked opponent.") :
                                 tr("Press Find Match to look for an opponent."));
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
  Config::SetBaseOrCurrent(Config::NETPLAY_NICKNAME, name);
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_SERVER, server);
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MAX_PING, m_max_ping->value());
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_BUFFER, m_buffer->value());
  Config::SetBaseOrCurrent(Config::NETPLAY_SUBSPACE_MATCH_MODE, Ranked() ? 1 : 0);
  Config::Save();
  const bool ranked = Ranked();
  const std::string key = ranked ? RankedKey() : std::string();
  StopWorker();
  m_stop = false;
  SetBusy(true, false);
  SetStatus(tr("Connecting to the match server..."));
  m_worker = std::thread(&MatchDialog::Search, this, server, name, Common::GetScmDescStr(),
                         m_max_ping->value(), ranked, key);
}

void MatchDialog::CancelSearch()
{
  m_stop = true;
  SetStatus(tr("Cancelling..."));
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
                         bool ranked, std::string key)
{
  const auto status = [this](QString text) {
    QueueOnObject(this, [this, text] { SetStatus(text); });
  };
  const auto ended = [this](QString text) {
    QueueOnObject(this, [this, text] { SearchEnded(text); });
  };
  const auto [host, http_port] = SplitServer(server);
  const std::optional<sf::IpAddress> server_ip = sf::IpAddress::resolve(host);
  Common::WebSocket socket;
  std::string error;
  if (!server_ip || !socket.Connect("ws://" + host + ":" + std::to_string(http_port) + "/v1/queue",
                                    5s, &error, [this] { return m_stop.load(); }))
  {
    ended(m_stop ? tr("Search cancelled.") :
                   tr("Couldn't reach the match server %1.").arg(QString::fromStdString(server)));
    return;
  }
  picojson::object queue{{"t", picojson::value("queue")}, {"name", picojson::value(name)},
                         {"version", picojson::value(version)},
                         {"max_ping", picojson::value(static_cast<double>(max_ping))},
                         {"mode", picojson::value(ranked ? "ranked" : "casual")}};
  if (ranked)
    queue["key"] = picojson::value(key);
  if (!SendJson(socket, queue))
  {
    ended(tr("Lost the match server."));
    return;
  }
  std::string player;
  std::unique_ptr<Probe> probe;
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
      status(ranked ? tr("Searching for a ranked opponent near your rating...") :
                      tr("Searching for an opponent..."));
    }
    else if (kind == "probe")
    {
      const std::optional<int> udp = Number(*message, "udp");
      probe = std::make_unique<Probe>(Text(*message, "id"), Text(*message, "secret"), player,
                                      *server_ip, static_cast<u16>(udp.value_or(http_port)));
      status(tr("Found a possible opponent. Checking the connection..."));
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
      status(Text(*message, "reason") == "too_far" && ping ?
                 tr("An opponent's connection was too slow (%1 ms). Still searching...").arg(*ping) :
                 tr("That opponent didn't work out. Still searching..."));
    }
    else if (kind == "match")
    {
      MatchFound match;
      match.server = host + ":" + std::to_string(http_port);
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
    ended(tr("Search cancelled."));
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
    SearchEnded(engine.isEmpty() ? tr("Start failed: SubspaceNoGUI.exe missing.") :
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
  env.insert(QStringLiteral("ORCA_SESSION"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_QUEUED_MATCH"), QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_SITE"), QStringLiteral("http://") + QString::fromStdString(match.server));
  env.insert(QStringLiteral("ORCA_ROOM"), QString::fromStdString(match.room));
  env.insert(QStringLiteral("ORCA_JOIN"), match.host ? QStringLiteral("0") : QStringLiteral("1"));
  env.insert(QStringLiteral("ORCA_TEST_DEV_GAME"), QStringLiteral("subspace"));
  env.insert(QStringLiteral("ORCA_TEST_PLAYER"), QString::fromStdString(match.player));
  env.insert(QStringLiteral("ORCA_NAME"), m_name->text().trimmed().left(32));
  env.insert(QStringLiteral("ORCA_HOST_PORT"), QStringLiteral("0"));
  env.insert(QStringLiteral("ORCA_INPUT_DELAY"),
             QString::number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_BUFFER), 1, 12)));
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

  m_log = std::make_unique<QFile>(
      QString::fromStdString(File::GetUserPath(D_LOGS_IDX) + "orca-engine.log"));
  if (!m_log->open(QIODevice::WriteOnly | QIODevice::Truncate))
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
  send("ping", number(Config::Get(Config::NETPLAY_SUBSPACE_PING_DISPLAY) == 1 ? 1 : 0));
  send("names", number(std::clamp(Config::Get(Config::NETPLAY_SUBSPACE_HUD_NAMES), 0, 4)));
  send("cornersprite", number(Config::Get(Config::NETPLAY_SUBSPACE_CORNER_SPRITE) ? 1 : 0));
  send("cornerfps", number(Config::Get(Config::NETPLAY_SUBSPACE_CORNER_FPS) ? 1 : 0));
  send("framems", number(Config::Get(Config::NETPLAY_SUBSPACE_FRAME_MS) ? 1 : 0));
  send("cornerping", number(Config::Get(Config::NETPLAY_SUBSPACE_CORNER_PING) ? 1 : 0));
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
    SetStatus(tr("Start failed: SubspaceNoGUI.exe failed."));
  else if (code != 0)
    SetStatus(tr("Your game closed (exit code %1). Details: User\\Logs\\orca-engine.log in your "
                 "Subspace folder.")
                  .arg(code));
  else if (m_playing_ranked)
    SetStatus(tr("Ranked set against %1 finished. Press Find Match to queue again.").arg(m_opponent));
  else
    SetStatus(tr("Match against %1 finished. Press Find Match to play again.").arg(m_opponent));
  m_playing_ranked = false;
  SetBusy(false, false);
}
