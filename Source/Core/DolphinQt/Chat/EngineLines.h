// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

class QFile;
class QProcess;
class QProcessEnvironment;

// Reads what a game engine prints (its log and its messages share one stream) and writes the log
// file. The messages for the launcher are "orca-ui <key> <name> <JSON>"; the key is new for every
// start, so a logged text can't imitate one. Neither the key nor the words of the chat get into the
// file.
class EngineLines final
{
public:
  // Every line that is not a message for the launcher.
  using LineHandler = std::function<void(const QString& line)>;
  using MessageHandler = std::function<void(const QString& name, const QJsonObject& message)>;

  EngineLines(const QString& log_path, LineHandler line, MessageHandler message);
  ~EngineLines();
  EngineLines(const EngineLines&) = delete;
  EngineLines& operator=(const EngineLines&) = delete;

  // Tells the engine that a launcher listens, and with which key.
  void SetVariables(QProcessEnvironment* env) const;
  static void RemoveVariables(QProcessEnvironment* env);

  void Feed(const QByteArray& chunk);
  // The rest of an ended engine's output, its cut off last line included.
  void Drain(QProcess* process);
  // Writes a state line of the launcher into the engine's log file. Never chat text.
  void Note(const QString& text);

  // Tests only (not in releases): ORCA_TEST_FAKE_ENGINE=<file> plays a file of lines in the
  // engine's place.
  static bool FakeEngine(QString* program, QStringList* arguments);

private:
  void Take(const QByteArray& line);
  void Log(const QByteArray& line);

  const QByteArray m_key;
  std::unique_ptr<QFile> m_log;
  LineHandler m_line;
  MessageHandler m_message;
  QByteArray m_buffer;
  bool m_skipping = false;
  int m_messages = 0;
  int m_refused = 0;
};
