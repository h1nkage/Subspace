// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Chat/EngineLines.h"

#include <array>
#include <utility>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QList>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTime>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/Random.h"
#include "DolphinQt/Chat/ChatModel.h"

namespace
{
constexpr qsizetype MAX_LINE = 64 * 1024;
constexpr qsizetype MAX_MESSAGE = 8 * 1024;
const QByteArray START = QByteArrayLiteral("orca-ui ");
constexpr std::array NAMES{"window",   "chat",   "chat-state", "chat-sent", "chat-key",
                           "replay",   "watch",  "save-key",   "peer-left", "notice"};

QByteArray NewKey()
{
  std::array<u8, 16> bytes;
  Common::Random::Generate(bytes.data(), bytes.size());
  return QByteArray(reinterpret_cast<const char*>(bytes.data()), bytes.size()).toHex();
}
}

EngineLines::EngineLines(const QString& log_path, LineHandler line, MessageHandler message)
    : m_key(NewKey()), m_log(std::make_unique<QFile>(log_path)), m_line(std::move(line)),
      m_message(std::move(message))
{
  if (!m_log->open(QIODevice::WriteOnly | QIODevice::Append))
  {
    NOTICE_LOG_FMT(COMMON, "Engine: its log file couldn't be opened");
    m_log.reset();
  }
}

EngineLines::~EngineLines()
{
  NOTICE_LOG_FMT(COMMON, "Engine: {} messages read, {} not used", m_messages, m_refused);
}

void EngineLines::SetVariables(QProcessEnvironment* env) const
{
  env->insert(QStringLiteral("ORCA_UI_KEY"), QString::fromLatin1(m_key));
  env->insert(QStringLiteral("ORCA_LAUNCHER_PID"),
              QString::number(QCoreApplication::applicationPid()));
}

void EngineLines::RemoveVariables(QProcessEnvironment* env)
{
  env->remove(QStringLiteral("ORCA_UI_KEY"));
  env->remove(QStringLiteral("ORCA_LAUNCHER_PID"));
}

void EngineLines::Feed(const QByteArray& chunk)
{
  m_buffer += chunk;
  QList<QByteArray> lines;
  qsizetype from = 0;
  for (qsizetype end; (end = m_buffer.indexOf('\n', from)) >= 0; from = end + 1)
    lines.push_back(m_buffer.mid(from, end - from));
  m_buffer.remove(0, from);
  for (const QByteArray& line : lines)
  {
    if (std::exchange(m_skipping, false))
      Log(QByteArrayLiteral("(the end of a line that is too long)"));
    else
      Take(line);
  }
  // A line that never ends is not kept for ever, and its end is not taken for a line.
  if (m_buffer.size() > MAX_LINE)
  {
    Log(QByteArrayLiteral("(a line that is too long, not kept)"));
    m_buffer.clear();
    m_skipping = true;
  }
  if (m_log)
    m_log->flush();
}

void EngineLines::Drain(QProcess* process)
{
  const QByteArray rest = process->readAllStandardOutput();
  NOTICE_LOG_FMT(COMMON, "Engine: ended; {} bytes of its output were still waiting", rest.size());
  Feed(rest);
  if (m_buffer.isEmpty() || m_skipping)
    return;
  const QByteArray line = std::exchange(m_buffer, {});
  Take(line);
  if (m_log)
    m_log->flush();
}

void EngineLines::Note(const QString& text)
{
  if (!m_log)
    return;
  QByteArray line = QByteArrayLiteral("launcher ") +
                    QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")).toLatin1() + ' ' +
                    text.toUtf8();
  line.replace('\n', ' ').replace('\r', ' ');
  Log(line);
  m_log->flush();
}

void EngineLines::Log(const QByteArray& line)
{
  if (m_log)
  {
    m_log->write(line);
    m_log->write("\n");
  }
}

void EngineLines::Take(const QByteArray& line)
{
  const QByteArray text = line.trimmed();
  const qsizetype key_at = line.indexOf(m_key);
  if (!text.startsWith(START) && key_at < 0)
  {
    Log(line);
    m_line(QString::fromUtf8(line).trimmed());
    return;
  }

  // From here on the line may hold another player's words: only what is known to be harmless is
  // written down.
  const QByteArray prefix = START + m_key + ' ';
  const auto refuse = [&](const char* why) {
    ++m_refused;
    NOTICE_LOG_FMT(COMMON, "Engine: message not used: {} ({} bytes)", why, line.size());
    Log(QByteArrayLiteral("orca-ui (not used: ") + why + ", " + QByteArray::number(line.size()) +
        " bytes)");
  };
  if (!text.startsWith(prefix))
    return refuse(key_at < 0 ? "wrong key" : "not at the start of a line");
  const qsizetype name_end = text.indexOf(' ', prefix.size());
  const QByteArray name =
      name_end < 0 ? text.mid(prefix.size()) : text.mid(prefix.size(), name_end - prefix.size());
  bool known = false;
  for (const char* candidate : NAMES)
    known = known || name == candidate;
  if (!known)
    return refuse("unknown name");
  if (text.size() > MAX_MESSAGE)
    return refuse("too long");
  QJsonParseError error;
  const QJsonDocument document =
      QJsonDocument::fromJson(name_end < 0 ? QByteArray() : text.mid(name_end + 1), &error);
  if (error.error != QJsonParseError::NoError || !document.isObject())
    return refuse("not a JSON object");

  ++m_messages;
  const QJsonObject message = document.object();
  QJsonObject logged = message;
  // Other players' names and the sentences made with them: only their length is logged.
  if (name == "chat" || name == "peer-left" || name == "notice")
  {
    for (const QString& key : {QStringLiteral("m"), QStringLiteral("name"), QStringLiteral("text")})
    {
      if (message.contains(key))
        logged[key] = static_cast<int>(message.value(key).toString().size());
    }
  }
  Log(START + "<key> " + name + ' ' + QJsonDocument(logged).toJson(QJsonDocument::Compact));
  m_message(QString::fromLatin1(name), message);
}

bool EngineLines::FakeEngine(QString* program, QStringList* arguments)
{
  const QString file = Chat::TestSwitch("ORCA_TEST_FAKE_ENGINE");
  if (file.isEmpty())
    return false;
  NOTICE_LOG_FMT(COMMON, "Engine: TEST: a file of lines is played in the engine's place");
  *program = QStringLiteral("python");
  *arguments = {QFileInfo(file).absoluteDir().filePath(QStringLiteral("fake-engine.py")), file};
  return true;
}
