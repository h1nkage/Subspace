// Copyright 2026 Hinkage
// SPDX-License-Identifier: GPL-2.0-or-later

// The updater program for Linux: a small window around UpdaterCommon, which does the work on its
// own thread. Subspace starts it as "Subspace-Updater" from its folder (UICommon/AutoUpdate.cpp).
// It uses the Qt that sits in that folder (lib/), and may replace that Qt and itself while it
// runs: UpdaterCommon writes every file beside the old one and renames it into place.

#include <cerrno>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

#include <QApplication>
#include <QCloseEvent>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QVBoxLayout>
#include <QWidget>

#include "UpdaterCommon/Platform.h"
#include "UpdaterCommon/UI.h"
#include "UpdaterCommon/UpdaterCommon.h"

namespace
{
// Closing the window would not stop the update thread, so the window stays until it is done.
class Window final : public QWidget
{
public:
  Window()
  {
    setWindowTitle(QStringLiteral("Subspace Updater"));
    auto* layout = new QVBoxLayout(this);
    m_description = new QLabel(QStringLiteral("Preparing..."));
    m_total = new QProgressBar;
    m_current = new QProgressBar;
    layout->addWidget(m_description);
    layout->addWidget(m_total);
    layout->addWidget(m_current);
    setMinimumWidth(480);
  }

  QLabel* m_description;
  QProgressBar* m_total;
  QProgressBar* m_current;

protected:
  void closeEvent(QCloseEvent* event) override { event->ignore(); }
};

Window* s_window = nullptr;

// Everything below is called from the update thread; the window belongs to the main thread.
template <typename F>
void OnMain(F&& f, bool wait = false)
{
  if (!s_window)
    return;
  QMetaObject::invokeMethod(s_window, std::forward<F>(f),
                            wait ? Qt::BlockingQueuedConnection : Qt::QueuedConnection);
}

void SetBar(QProgressBar* Window::* bar, int current, int total)
{
  OnMain([bar, current, total] {
    (s_window->*bar)->setRange(0, total > 0 ? total : 1);
    (s_window->*bar)->setValue(current);
  });
}

void SetMarquee(QProgressBar* Window::* bar, bool marquee)
{
  // A bar with the range 0..0 runs without an end.
  OnMain([bar, marquee] { (s_window->*bar)->setRange(0, marquee ? 0 : 1); });
}
}  // namespace

void UI::Error(const std::string& text)
{
  std::fprintf(stderr, "Subspace Updater: %s\n", text.c_str());
  OnMain(
      [text] {
        QMessageBox::critical(s_window, QStringLiteral("Subspace Updater"),
                              QString::fromStdString(text));
      },
      true);
}

void UI::SetDescription(const std::string& text)
{
  OnMain([text] { s_window->m_description->setText(QString::fromStdString(text)); });
}

void UI::SetTotalMarquee(bool marquee)
{
  SetMarquee(&Window::m_total, marquee);
}

void UI::ResetTotalProgress()
{
  SetBar(&Window::m_total, 0, 1);
}

void UI::SetTotalProgress(int current, int total)
{
  SetBar(&Window::m_total, current, total);
}

void UI::SetCurrentMarquee(bool marquee)
{
  SetMarquee(&Window::m_current, marquee);
}

void UI::ResetCurrentProgress()
{
  SetBar(&Window::m_current, 0, 1);
}

void UI::SetCurrentProgress(int current, int total)
{
  SetBar(&Window::m_current, current, total);
}

void UI::SetVisible(bool visible)
{
  OnMain([visible] {
    s_window->setVisible(visible);
    if (visible)
    {
      s_window->raise();
      s_window->activateWindow();
    }
  });
}

void UI::Stop()
{
  // The window goes; the program itself is ended by main()'s update thread.
  OnMain([] { s_window->hide(); });
}

void UI::Init()
{
}

void UI::Sleep(int seconds)
{
  ::sleep(static_cast<unsigned int>(seconds));
}

void UI::WaitForPID(u32 pid)
{
  // Subspace started this program, so while it is closing it can be a finished child that nobody
  // has collected yet; kill() still finds such a process. Once it is gone the parent is another.
  const pid_t parent = static_cast<pid_t>(pid);
  const bool started_by_it = getppid() == parent;
  while (kill(parent, 0) == 0 || errno == EPERM)
  {
    if (started_by_it && getppid() != parent)
      break;
    UI::Sleep(1);
  }
}

void UI::LaunchApplication(std::string path)
{
  const pid_t child = fork();
  if (child == 0)
  {
    setsid();
    execl(path.c_str(), path.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  if (child < 0)
    LogToFile("Could not start %s again.\n", path.c_str());
}

bool Platform::VersionCheck(const std::vector<TodoList::UpdateOp>&, const std::string&,
                            const std::string&)
{
  return true;
}

int main(int argc, char** argv)
{
  const std::vector<std::string> args(argv, argv + argc);
  if (argc < 2)
  {
    std::fprintf(stderr, "This updater is not meant to be started directly. Use Help > Check for "
                         "Updates in Subspace instead.\n");
    return 1;
  }

  // A finished Subspace that this program restarts must not stay behind as a dead entry.
  signal(SIGCHLD, SIG_IGN);

  QApplication app(argc, argv);
  QApplication::setQuitOnLastWindowClosed(false);
  Window window;
  s_window = &window;

  std::thread worker([args] {
    const bool ok = RunUpdater(args);
    // The work is done and Subspace has been started again, so the program ends here, at once.
    // Not by leaving main(): in the first build test (2026-12-28) the update was complete and the
    // program still never ended that way. Everything written is flushed first.
    std::fflush(nullptr);
    _exit(ok ? 0 : 1);
  });
  worker.detach();
  return QApplication::exec();
}
