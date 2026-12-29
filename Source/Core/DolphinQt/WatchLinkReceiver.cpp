// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/WatchLinkReceiver.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <utility>

#ifdef __linux__
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <QByteArray>
#include <QCryptographicHash>
#include <QFileOpenEvent>
#include <QSocketNotifier>
#include <QTimer>
#include <QUrl>

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "DolphinQt/WatchLink.h"

#ifdef __linux__
namespace
{
constexpr char ANSWER = '1';
constexpr int ANSWER_MS = 2000;

// The socket has a name and no file (Linux's abstract sockets): nothing is left behind by a
// launcher that crashed. The name tells the user and the program.
socklen_t Address(sockaddr_un* address)
{
  const std::string exe = File::GetExePath();
  if (exe.empty())
    return 0;
  const QByteArray hash =
      QCryptographicHash::hash(QByteArray::fromStdString(exe), QCryptographicHash::Sha1).toHex();
  const std::string name =
      "subspace-watch-" + std::to_string(getuid()) + "-" + hash.toStdString();
  *address = {};
  address->sun_family = AF_UNIX;
  if (name.size() + 1 > sizeof(address->sun_path))
    return 0;
  std::memcpy(address->sun_path + 1, name.data(), name.size());
  return static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
}

// Anyone on the computer can reach such a socket: only this user's programs are listened to.
bool SameUser(int connection)
{
  ucred peer{};
  socklen_t size = sizeof(peer);
  return getsockopt(connection, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
         peer.uid == getuid();
}

void SetTimeout(int connection, int ms)
{
  const timeval time{ms / 1000, (ms % 1000) * 1000};
  setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, &time, sizeof(time));
  setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &time, sizeof(time));
}
}  // namespace

bool WatchLink::GiveToRunningLauncher(const std::string& id)
{
  sockaddr_un address;
  const socklen_t size = Address(&address);
  if (!IsId(id) || size == 0)
    return false;
  const int connection = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (connection < 0)
    return false;
  SetTimeout(connection, ANSWER_MS);
  char answer = 0;
  const bool given =
      connect(connection, reinterpret_cast<const sockaddr*>(&address), size) == 0 &&
      SameUser(connection) &&
      send(connection, id.data(), id.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(id.size()) &&
      recv(connection, &answer, 1, 0) == 1 && answer == ANSWER;
  close(connection);
  return given;
}
#endif

WatchLinkReceiver::WatchLinkReceiver(QObject* app)
{
  app->installEventFilter(this);
}

WatchLinkReceiver::~WatchLinkReceiver()
{
#ifdef __linux__
  // Before its socket is closed.
  delete m_notifier;
  if (m_socket >= 0)
    close(m_socket);
#endif
}

void WatchLinkReceiver::SetHandler(Handler handler)
{
  m_handler = std::move(handler);
  if (!m_handler)
    return;
  Listen();
  if (m_waiting)
    Take(*std::exchange(m_waiting, std::nullopt));
}

void WatchLinkReceiver::Take(const std::string& id)
{
  if (!m_handler)
  {
    m_waiting = id;
    return;
  }
  // From the event loop: a box that waits for the user must not hold up the sender.
  QTimer::singleShot(0, this, [this, id] {
    if (m_handler)
      m_handler(id);
  });
}

bool WatchLinkReceiver::eventFilter(QObject* object, QEvent* event)
{
  if (event->type() != QEvent::FileOpen)
    return QObject::eventFilter(object, event);
  const std::string link = static_cast<QFileOpenEvent*>(event)->url().toString().toStdString();
  if (!WatchLink::IsLink(link))
    return false;
  // A link that is not well made is dropped here: it is no file either.
  if (const std::optional<std::string> id = WatchLink::Parse(link))
    Take(*id);
  return true;
}

void WatchLinkReceiver::Listen()
{
#ifdef __linux__
  if (m_socket >= 0)
    return;
  sockaddr_un address;
  const socklen_t size = Address(&address);
  if (size == 0)
    return;
  m_socket = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (m_socket < 0)
    return;
  // Refused when another launcher of this program runs: that one gets the links.
  if (bind(m_socket, reinterpret_cast<const sockaddr*>(&address), size) != 0 ||
      listen(m_socket, 4) != 0)
  {
    NOTICE_LOG_FMT(COMMON, "Watch links: not listened for here ({})", std::strerror(errno));
    close(m_socket);
    m_socket = -1;
    return;
  }
  m_notifier = new QSocketNotifier(m_socket, QSocketNotifier::Read);
  QObject::connect(m_notifier, &QSocketNotifier::activated, this, [this] { Answer(); });
#endif
}

void WatchLinkReceiver::Answer()
{
#ifdef __linux__
  const int connection = accept4(m_socket, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
  if (connection < 0)
    return;
  // One more than the longest id, so that a longer one is seen to be too long.
  char text[WatchLink::ID_LENGTH_MOST + 1];
  // The sender writes right after it connected.
  pollfd wait{connection, POLLIN, 0};
  if (SameUser(connection) && poll(&wait, 1, 200) == 1)
  {
    const ssize_t size = recv(connection, text, sizeof(text), 0);
    const std::string id(text, size > 0 ? static_cast<size_t>(size) : 0);
    if (WatchLink::IsId(id) && send(connection, &ANSWER, 1, MSG_NOSIGNAL) == 1)
      Take(id);
  }
  close(connection);
#endif
}
