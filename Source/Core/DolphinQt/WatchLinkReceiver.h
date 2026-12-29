// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>

#include <QObject>

class QSocketNotifier;

// Not on Windows, where the main window gets a clicked link (WatchLink::FromNativeMessage).
//
// Mac: the system hands a clicked subspace:// link to the running app, or starts it and then hands
// the link over, as a QFileOpenEvent; never on the command line. It may come before there is a
// main window: the last id then waits for SetHandler.
// Linux: a launcher started by a click has the link on its command line and gives the id to the
// running launcher of the same program over a socket (WatchLink::GiveToRunningLauncher), which
// is heard here once there is a handler.
class WatchLinkReceiver final : public QObject
{
public:
  using Handler = std::function<void(const std::string& id)>;

  explicit WatchLinkReceiver(QObject* app);
  ~WatchLinkReceiver() override;

  // Called from the event loop for each clicked link, and for one that waited. Empty: none.
  void SetHandler(Handler handler);

private:
  bool eventFilter(QObject* object, QEvent* event) override;
  void Take(const std::string& id);
  void Listen();
  void Answer();

  Handler m_handler;
  std::optional<std::string> m_waiting;
  int m_socket = -1;
  QSocketNotifier* m_notifier = nullptr;
};
