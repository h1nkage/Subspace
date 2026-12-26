// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/NetPlay/FolderUse.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringList>

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "DolphinQt/Chat/ChatModel.h"

#ifdef _WIN32
#include <Windows.h>

#include <TlHelp32.h>
#include <shellapi.h>
#include <winternl.h>
#endif

namespace FolderUse
{
namespace
{
const QString NOTE = QStringLiteral("games-running.txt");

QStringList Notes(const QString& folder)
{
  QFile file(folder + QLatin1Char('/') + NOTE);
  if (!file.open(QIODevice::ReadOnly))
    return {};
  return QString::fromUtf8(file.read(64 * 1024)).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

#ifdef _WIN32
// 0 when it cannot be asked.
ULONGLONG StartOf(HANDLE process)
{
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!process || !GetProcessTimes(process, &created, &exited, &kernel, &user))
    return 0;
  return (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

bool Ended(HANDLE process)
{
  DWORD code = STILL_ACTIVE;
  return GetExitCodeProcess(process, &code) && code != STILL_ACTIVE;
}

// The file name of the program a process runs. "" when Windows does not tell.
QString ProgramOf(HANDLE process)
{
  std::wstring path(32768, L'\0');
  DWORD size = static_cast<DWORD>(path.size());
  if (!QueryFullProcessImageNameW(process, 0, path.data(), &size))
    return {};
  path.resize(size);
  return QFileInfo(QDir::fromNativeSeparators(QString::fromStdWString(path))).fileName();
}

// The command line of another process; nullopt when Windows does not tell.
std::optional<std::wstring> CommandLineOf(HANDLE process)
{
  using Query = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
  static const Query query = reinterpret_cast<Query>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
  constexpr ULONG COMMAND_LINE = 60;  // ProcessCommandLineInformation, Windows 8.1 and later
  if (!query)
    return std::nullopt;
  ULONG size = 0;
  query(process, COMMAND_LINE, nullptr, 0, &size);
  if (size < sizeof(UNICODE_STRING) || size > 256 * 1024)
    return std::nullopt;
  std::vector<ULONGLONG> room(size / sizeof(ULONGLONG) + 1);
  if (query(process, COMMAND_LINE, room.data(), size, &size) < 0)
    return std::nullopt;
  const auto* const text = reinterpret_cast<const UNICODE_STRING*>(room.data());
  return std::wstring(text->Buffer, text->Length / sizeof(wchar_t));
}

// The folder after "-u", as the launcher starts the engine (ReplayLaunch.cpp, MatchDialog.cpp,
// NetPlayDialog.cpp). "" without one.
QString UserFolderIn(const std::wstring& command_line)
{
  int count = 0;
  LPWSTR* const words = CommandLineToArgvW(command_line.c_str(), &count);
  QString folder;
  for (int i = 1; words && i + 1 < count; ++i)
  {
    if (wcscmp(words[i], L"-u") == 0)
    {
      folder = QString::fromWCharArray(words[i + 1]);
      break;
    }
  }
  if (words)
    LocalFree(words);
  return folder;
}

bool SameFolder(const QString& a, const QString& b)
{
  // The whole paths. A relative one is taken from this program's working folder: Windows does not
  // tell another program's. The launcher starts its games with whole paths (OrcaEngine::PlaceFolder).
  const auto plain = [](const QString& path) {
    const QFileInfo file(QDir::cleanPath(QDir::fromNativeSeparators(path)));
    const QString real = file.canonicalFilePath();
    return real.isEmpty() ? QDir::cleanPath(file.absoluteFilePath()) : real;
  };
  return plain(a).compare(plain(b), Qt::CaseInsensitive) == 0;
}

// Every process whose program has one of those file names, by Windows' list: that one also has those
// which may not be opened. nullopt when Windows gives no list.
std::optional<std::vector<DWORD>> ProcessesNamed(const QStringList& programs)
{
  static const bool no_list = Chat::TestSwitch("ORCA_TEST_NO_PROCESS_LIST") == QStringLiteral("1");
  const HANDLE all =
      no_list ? INVALID_HANDLE_VALUE : CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (all == INVALID_HANDLE_VALUE || !Process32FirstW(all, &entry))
  {
    NOTICE_LOG_FMT(COMMON, "Folder: Windows gave no list of the processes (error {}{})",
                   GetLastError(), no_list ? ", test" : "");
    if (all != INVALID_HANDLE_VALUE)
      CloseHandle(all);
    return std::nullopt;
  }
  std::vector<DWORD> found;
  for (BOOL more = TRUE; more; more = Process32NextW(all, &entry))
  {
    if (programs.contains(QString::fromWCharArray(entry.szExeFile), Qt::CaseInsensitive))
      found.push_back(entry.th32ProcessID);
  }
  CloseHandle(all);
  return found;
}

struct Game
{
  DWORD pid = 0;
  // 0 and nullopt: Windows does not tell.
  ULONGLONG start = 0;
  std::optional<QString> folder;
};

// The game programs that run, whoever started them. Without Windows' list of the processes: those of
// the notes whose process is there.
std::vector<Game> RunningGames(const QStringList& notes)
{
  const std::optional<std::vector<DWORD>> listed = ProcessesNamed(GamePrograms());
  std::vector<DWORD> pids = listed.value_or(std::vector<DWORD>());
  if (!listed)
  {
    for (const QString& note : notes)
    {
      const DWORD pid = note.section(QLatin1Char(' '), 1, 1).toUInt();
      if (pid != 0 && std::find(pids.begin(), pids.end(), pid) == pids.end())
        pids.push_back(pid);
    }
  }
  std::vector<Game> games;
  for (const DWORD pid : pids)
  {
    Game game{.pid = pid};
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    // No process has that number.
    if (!process && !listed && GetLastError() == ERROR_INVALID_PARAMETER)
      continue;
    if (process)
    {
      const QString program = listed ? QString() : ProgramOf(process);
      const bool ended = Ended(process) || (!program.isEmpty() &&
                                            !GamePrograms().contains(program, Qt::CaseInsensitive));
      game.start = StartOf(process);
      if (const std::optional<std::wstring> line = CommandLineOf(process))
        game.folder = UserFolderIn(*line);
      CloseHandle(process);
      if (ended)
        continue;
    }
    games.push_back(std::move(game));
  }
  if (!listed)
  {
    NOTICE_LOG_FMT(COMMON, "Folder: went by the notes: {} games noted, {} of them run", notes.size(),
                   games.size());
  }
  return games;
}

// A note: "<word> <process id> <start time>".
bool NoteIsOf(const QString& note, const Game& game)
{
  const QStringList parts = note.trimmed().split(QLatin1Char(' '));
  return parts.size() == 3 && parts[1] == QString::number(game.pid) &&
         (game.start == 0 || parts[2] == QString::number(game.start));
}

QStringList NotesOfRunning(const QStringList& notes, const std::vector<Game>& games)
{
  QStringList running;
  for (const QString& note : notes)
  {
    if (std::any_of(games.begin(), games.end(),
                    [&note](const Game& game) { return NoteIsOf(note, game); }))
    {
      running.append(note);
    }
  }
  return running;
}
#endif

bool WriteNotes(const QString& folder, const QStringList& notes)
{
  const QString path = folder + QLatin1Char('/') + NOTE;
  if (notes.isEmpty())
    return QFile::remove(path);
  QFile file(path);
  return file.open(QIODevice::WriteOnly) &&
         file.write((notes.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8()) >= 0;
}
}  // namespace

const QStringList& GamePrograms()
{
  static const QStringList names{
      QStringLiteral("SubspaceNoGUI.exe"), QStringLiteral("DolphinNoGUI.exe"),
      QStringLiteral("dolphin-emu-nogui"), QStringLiteral("DolphinNoGUI"),
      QStringLiteral("dolphin-nogui")};
  return names;
}

const char* Word(Kind kind)
{
  return kind == Kind::Match ? "match" : kind == Kind::Watch ? "spectated" : "replay";
}

QString Name(qint64 pid)
{
#ifdef _WIN32
  const HANDLE process =
      OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (!process)
    return {};
  const ULONGLONG start = Ended(process) ? 0 : StartOf(process);
  CloseHandle(process);
  return start == 0 ? QString() : QStringLiteral("%1 %2").arg(pid).arg(start);
#else
  return {};
#endif
}

QString OwnName()
{
#ifdef _WIN32
  static const QString name = Name(GetCurrentProcessId());
  return name;
#else
  return {};
#endif
}

bool LauncherRuns(const QString& name)
{
#ifdef _WIN32
  const QStringList parts = name.split(QLatin1Char(' '));
  bool number = false;
  const DWORD pid = parts.size() == 2 ? parts[0].toUInt(&number) : 0;
  if (!number || pid == 0)
    return false;
  const QStringList programs{QStringLiteral("Subspace.exe"),
                             QFileInfo(QCoreApplication::applicationFilePath()).fileName()};
  const auto is_launcher = [&programs](const QString& program) {
    return programs.contains(program, Qt::CaseInsensitive);
  };
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process)
  {
    if (GetLastError() == ERROR_INVALID_PARAMETER)
      return false;
    // It may not be opened: the list of processes has its name. Without a list it may be one.
    const std::optional<std::vector<DWORD>> found = ProcessesNamed(programs);
    return !found || std::find(found->begin(), found->end(), pid) != found->end();
  }
  const bool runs = !Ended(process) && QString::number(StartOf(process)) == parts[1] &&
                    is_launcher(ProgramOf(process));
  CloseHandle(process);
  return runs;
#else
  return false;
#endif
}

std::optional<Kind> GameIn(const QString& folder)
{
#ifdef _WIN32
  const QStringList notes = Notes(folder);
  const std::vector<Game> games = RunningGames(notes);
  std::optional<Kind> found;
  for (const Game& game : games)
  {
    const auto note = std::find_if(notes.begin(), notes.end(),
                                   [&game](const QString& line) { return NoteIsOf(line, game); });
    // Its command line names its folder. Where Windows does not tell that (another Windows user's
    // game), the notes in the folder say whether it is one of its games; also for a relative path,
    // which may be meant from elsewhere.
    const bool noted = note != notes.end();
    const bool here = !game.folder ? noted :
                                     !game.folder->isEmpty() &&
                                         (SameFolder(*game.folder, folder) ||
                                          (noted && QDir::isRelativePath(*game.folder)));
    if (!here)
      continue;
    const QString word =
        noted ? note->section(QLatin1Char(' '), 0, 0) : QString();
    if (word == QLatin1String(Word(Kind::Watch)))
      found = Kind::Watch;
    else if (word == QLatin1String(Word(Kind::Replay)))
      found = Kind::Replay;
    else
      return Kind::Match;
  }
  return found;
#else
  return std::nullopt;
#endif
}

void NoteGame(const QString& folder, Kind kind, qint64 pid)
{
  const QString name = Name(pid);
  if (name.isEmpty())
    return;
#ifdef _WIN32
  QStringList notes = Notes(folder);
  notes = NotesOfRunning(notes, RunningGames(notes));
#else
  QStringList notes;
#endif
  notes.append(QLatin1String(Word(kind)) + QLatin1Char(' ') + name);
  if (!WriteNotes(folder, notes))
    NOTICE_LOG_FMT(COMMON, "Folder: the game {} could not be noted", name.toStdString());
}

void CleanNotes(const QString& folder)
{
#ifdef _WIN32
  const QStringList notes = Notes(folder);
  if (notes.isEmpty())
    return;
  const QStringList running = NotesOfRunning(notes, RunningGames(notes));
  if (running.size() == notes.size())
    return;
  const bool written = WriteNotes(folder, running);
  NOTICE_LOG_FMT(COMMON, "Folder: {} of {} noted games of {} have ended: {}",
                 notes.size() - running.size(), notes.size(),
                 QFileInfo(folder).fileName().toStdString(),
                 written ? "taken off the list" : "the list could not be written");
#endif
}

bool GameInFront()
{
#ifdef _WIN32
  DWORD pid = 0;
  const HWND window = GetForegroundWindow();
  if (!window || !GetWindowThreadProcessId(window, &pid))
    return false;
  const std::optional<std::vector<DWORD>> games = ProcessesNamed(GamePrograms());
  return games && std::find(games->begin(), games->end(), pid) != games->end();
#else
  return false;
#endif
}

Lock::Lock()
{
#ifdef _WIN32
  // Far longer than a start takes: whoever holds the lock lets go of it when its game has the
  // folder. Only a launcher that hangs in its start is not waited for any longer; then nothing is
  // started (OrcaEngine::GameStart).
  constexpr DWORD WAIT_MS = 20000;
  const QString user =
      QDir(QString::fromStdString(File::GetUserPath(D_USER_IDX))).canonicalPath().toLower();
  const QByteArray hash = QCryptographicHash::hash(user.toUtf8(), QCryptographicHash::Sha1).toHex();
  m_mutex = CreateMutexW(nullptr, FALSE,
                         QStringLiteral("Local\\SubspaceGameFolders-%1")
                             .arg(QString::fromLatin1(hash))
                             .toStdWString()
                             .c_str());
  if (!m_mutex)
  {
    NOTICE_LOG_FMT(COMMON, "Folder: no lock: Windows did not open it (error {})", GetLastError());
  }
  else
  {
    const ULONGLONG asked = GetTickCount64();
    const DWORD got = WaitForSingleObject(m_mutex, WAIT_MS);
    m_held = got == WAIT_OBJECT_0 || got == WAIT_ABANDONED;
    const ULONGLONG waited = GetTickCount64() - asked;
    if (m_held && waited > 100)
      NOTICE_LOG_FMT(COMMON, "Folder: waited {} ms for another launcher's start", waited);
    else if (!m_held)
      NOTICE_LOG_FMT(COMMON, "Folder: no lock: another launcher still held it after {} ms", waited);
  }
#else
  m_held = true;
#endif
}

Lock::~Lock()
{
#ifdef _WIN32
  if (m_held)
    ReleaseMutex(m_mutex);
  if (m_mutex)
    CloseHandle(m_mutex);
#endif
}
}  // namespace FolderUse