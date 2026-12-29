// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#include <optional>
#include <cstdio>
#include <string>
#include <vector>

#include <windows.h>
#endif

#ifndef _WIN32
#include <optional>
#include <string>
#include <vector>
#endif

#ifdef __linux__
#include <cstdlib>
#endif

#include <OptionParser.h>
#include <QAbstractEventDispatcher>
#include <QApplication>
#include <QObject>
#include <QPushButton>
#include <QTimer>
#include <QWidget>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"

#include "Core/Boot/Boot.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/DolphinAnalytics.h"
#include "Core/Orca/Games/Brawl/ReplayPlayback.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/System.h"

#include "DolphinQt/SaveNameDialog.h"
#include "DolphinQt/HomeLook.h"
#include "DolphinQt/Host.h"
#include "DolphinQt/MainWindow.h"
#include "DolphinQt/NetPlay/FolderUse.h"
#include "DolphinQt/NetPlay/OrcaEngine.h"
#include "DolphinQt/QtUtils/AnalyticsPrompt.h"
#include "DolphinQt/QtUtils/ModalMessageBox.h"
#include "DolphinQt/QtUtils/RunOnObject.h"
#include "DolphinQt/ReplayLaunch.h"
#ifdef _WIN32
#include "DolphinQt/QtUtils/SetWindowDecorations.h"
#endif
#include "DolphinQt/Resources.h"
#include "DolphinQt/WatchLink.h"
#ifndef _WIN32
#include "DolphinQt/WatchLinkReceiver.h"
#endif
#include "DolphinQt/Settings.h"
#include "DolphinQt/Translation.h"
#include "DolphinQt/Updater.h"

#include "UICommon/CommandLineParse.h"
#include "UICommon/UICommon.h"

// What a replay file opened from Windows is answered with when it does not play. One of Subspace's own
// boxes: with the check mark in front of "OK".
static void ShowReplayFileBox(const QString& text)
{
  ModalMessageBox box(nullptr, Qt::WindowModal);
  box.setIcon(QMessageBox::Critical);
  box.setWindowTitle(QObject::tr("Error"));
  box.setText(text);
  box.setStandardButtons(QMessageBox::Ok);
  HomeLook::MarkOk(&box, nullptr, true);
  // Someone who plays keeps the keyboard: the box then waits behind, in the taskbar.
  if (FolderUse::GameInFront())
    box.setAttribute(Qt::WA_ShowWithoutActivating);
  box.exec();
}

static bool QtMsgAlertHandler(const char* caption, const char* text, bool yes_no,
                              Common::MsgType style)
{
  const bool called_from_cpu_thread = Core::IsCPUThread();
  const bool called_from_gpu_thread = Core::IsGPUThread();

  std::optional<bool> r = RunOnObject(QApplication::instance(), [&] {
    // If we were called from the CPU/GPU thread, set us as the CPU/GPU thread.
    // This information is used in order to avoid deadlocks when calling e.g.
    // Host::SetRenderFocus or Core::CPUThreadGuard. (Host::SetRenderFocus
    // can get called automatically when a dialog steals the focus.)

    Common::ScopeGuard cpu_scope_guard(&Core::UndeclareAsCPUThread);
    Common::ScopeGuard gpu_scope_guard(&Core::UndeclareAsGPUThread);

    if (!called_from_cpu_thread)
      cpu_scope_guard.Dismiss();
    if (!called_from_gpu_thread)
      gpu_scope_guard.Dismiss();

    if (called_from_cpu_thread)
      Core::DeclareAsCPUThread();
    if (called_from_gpu_thread)
      Core::DeclareAsGPUThread();

    ModalMessageBox message_box(QApplication::activeWindow(), Qt::ApplicationModal);
    message_box.setWindowTitle(QString::fromUtf8(caption));
    message_box.setText(QString::fromUtf8(text));

    message_box.setStandardButtons(yes_no ? QMessageBox::Yes | QMessageBox::No : QMessageBox::Ok);
    if (style == Common::MsgType::Warning)
      message_box.addButton(QMessageBox::Ignore)->setText(QObject::tr("Ignore for this session"));

    message_box.setIcon([&] {
      switch (style)
      {
      case Common::MsgType::Information:
        return QMessageBox::Information;
      case Common::MsgType::Question:
        return QMessageBox::Question;
      case Common::MsgType::Warning:
        return QMessageBox::Warning;
      case Common::MsgType::Critical:
        return QMessageBox::Critical;
      }
      // appease MSVC
      return QMessageBox::NoIcon;
    }());

    const int button = message_box.exec();
    if (button == QMessageBox::Yes)
      return true;

    if (button == QMessageBox::Ignore)
    {
      Config::SetCurrent(Config::MAIN_USE_PANIC_HANDLERS, false);
      return true;
    }

    return false;
  });
  if (r.has_value())
    return *r;
  return false;
}

#ifdef _WIN32
#define main app_main
#endif

int main(int argc, char* argv[])
{
#ifdef _WIN32
  const HANDLE stdout_handle = ::GetStdHandle(STD_OUTPUT_HANDLE);
  const HANDLE stderr_handle = ::GetStdHandle(STD_ERROR_HANDLE);

  const bool is_invalid_stdout_handle =
      stdout_handle == nullptr || stdout_handle == INVALID_HANDLE_VALUE;
  const bool is_invalid_stderr_handle =
      stderr_handle == nullptr || stderr_handle == INVALID_HANDLE_VALUE;

  // If we already have a console don't try to use one from our parent. This happens when running
  // Dolphin using `Git Bash`.
  if (is_invalid_stdout_handle && is_invalid_stderr_handle)
  {
    // See if the parent process has a console we can use (which happens when Dolphin is launched
    // via `Command Prompt` or `PowerShell`). If this fails Dolphin was probably launched via the
    // GUI, in which case we don't want a console anyway.
    const bool attached_to_parent_console = AttachConsole(ATTACH_PARENT_PROCESS) != FALSE;
    if (attached_to_parent_console)
    {
      static_cast<void>(freopen("CONOUT$", "w", stdout));
      static_cast<void>(freopen("CONOUT$", "w", stderr));
    }
  }
#endif

#ifdef __APPLE__
  // On macOS, a command line option matching the format "-psn_X_XXXXXX" is passed when
  // the application is launched for the first time. This is to set the "ProcessSerialNumber",
  // something used by the legacy Process Manager from Carbon. optparse will fail if it finds
  // this as it isn't a valid Dolphin command line option, so pretend like it doesn't exist
  // if found.
  if (strncmp(argv[argc - 1], "-psn", 4) == 0)
  {
    argc--;
  }
#endif

#ifdef __linux__
  // Qt 6.3+ has a bug which causes mouse inputs to not be registered in our XInput2 code.
  // If we define QT_XCB_NO_XI2, Qt's xcb platform plugin no longer initializes its XInput
  // code, which makes mouse inputs work again.
  // For more information: https://bugs.dolphin-emu.org/issues/12913
#if (QT_VERSION >= QT_VERSION_CHECK(6, 3, 0))
  setenv("QT_XCB_NO_XI2", "1", true);
#endif
  // Dolphin currently doesn't work on Wayland (Only the UI does, games do not launch.) This makes
  // XCB the default and forces it on if the platform is specified to be wayland, to prevent this
  // from happening.
  // For more information: https://bugs.dolphin-emu.org/issues/11807
  const char* current_qt_platform = getenv("QT_QPA_PLATFORM");
  const bool replace_qt_platform = current_qt_platform != nullptr &&
                                   Common::CaseInsensitiveContains(current_qt_platform, "wayland");
  setenv("QT_QPA_PLATFORM", "xcb", replace_qt_platform);
#endif

  QCoreApplication::setOrganizationName(QStringLiteral("Dolphin Emulator"));
  QCoreApplication::setOrganizationDomain(QStringLiteral("dolphin-emu.org"));
  QCoreApplication::setApplicationName(QStringLiteral("dolphin-emu"));

  // QApplication will parse arguments and remove any it recognizes as targeting Qt
  QApplication app(argc, argv);

  if (const std::optional<int> save_name_result = SaveNameDialog::Run(app.arguments()))
    return *save_name_result;

#ifndef _WIN32
  // From here on: on Mac a clicked link can come before there is a main window.
  WatchLinkReceiver watch_link_receiver(&app);
#endif

  // A clicked subspace:// link (DolphinQt/WatchLink.h). The link came from a web page: it is
  // never read as an option or as a file, and neither is anything behind it on the command line
  // (what stands before it is the registered command's own). A launcher that runs already gets
  // the game; otherwise this one starts as usual and opens its Spectate window with it.
  std::optional<std::string> linked_watch;
  for (int i = 1; i < argc; ++i)
  {
    if (!WatchLink::IsLink(argv[i]))
      continue;
    linked_watch = WatchLink::Parse(argv[i]);
    argc = i;
  }
  if (linked_watch && WatchLink::GiveToRunningLauncher(*linked_watch))
    return 0;

  auto parser = CommandLineParse::CreateParser(CommandLineParse::ParserOptions::IncludeGUIOptions);
  const optparse::Values& options = CommandLineParse::ParseArguments(parser.get(), argc, argv);
  const std::vector<std::string> args = parser->args();

#ifdef _WIN32
  QtUtils::InstallWindowDecorationFilter(&app);

  FreeConsole();
#endif

  UICommon::SetUserDirectory(static_cast<const char*>(options.get("user")));
  UICommon::CreateDirectories();
  // A launcher that opens a replay file from Windows reads and writes the user folder's Wii files and
  // settings only for a moment, at its start and its end. Two at the same instant got in each other's
  // way ("SYSCONF could not be opened!"): the second one waits here until the first one's game runs,
  // and is then refused by the rule.
  const bool opens_replay = !options.is_set("exec") && !options.is_set("nand_title") &&
                            !args.empty() && ReplayLaunch::IsReplayPath(args.front());
  std::optional<FolderUse::Lock> replay_lock;
  if (opens_replay)
    replay_lock.emplace();
  UICommon::Init();
  if (opens_replay)
  {
    NOTICE_LOG_FMT(COMMON, "Replay file from Windows: the folders' lock is {}",
                   replay_lock->Held() ? "held" : "not held");
  }
  if (!opens_replay && !Config::Get(Config::GFX_SUBSPACE_HIRES_TEXTURES_TURNED_ON))
  {
    Config::SetBase(Config::GFX_HIRES_TEXTURES, true);
    Config::SetBase(Config::GFX_SUBSPACE_HIRES_TEXTURES_TURNED_ON, true);
    Config::Save();
    NOTICE_LOG_FMT(COMMON, "Load Custom Textures turned on once for this update");
  }
  ReplayLaunch::LinkReplayFiles();
  ReplayLaunch::LinkWatchLinks(!options.is_set("user"));
  Resources::Init();
  Settings::Instance().SetBatchModeEnabled(options.is_set("batch"));

  // Hook up alerts from core
  Common::RegisterMsgAlertHandler(QtMsgAlertHandler);

  // Hook up translations
  Translation::Initialize();

  // Whenever the event loop is about to go to sleep, dispatch the jobs
  // queued in the Core first.
  QObject::connect(QAbstractEventDispatcher::instance(), &QAbstractEventDispatcher::aboutToBlock,
                   &app, [] { Core::HostDispatchJobs(Core::System::GetInstance()); });

  std::optional<std::string> save_state_path;
  if (options.is_set("save_state"))
  {
    save_state_path = static_cast<const char*>(options.get("save_state"));
  }

  std::unique_ptr<BootParameters> boot;
  bool game_specified = false;
  bool replay_handled = false;
  bool replay_started = false;
  if (options.is_set("exec"))
  {
    const std::list<std::string> paths_list = options.all("exec");
    const std::vector<std::string> paths{std::make_move_iterator(std::begin(paths_list)),
                                         std::make_move_iterator(std::end(paths_list))};
    boot = BootParameters::GenerateFromFile(
        paths, BootSessionData(save_state_path, DeleteSavestateAfterBoot::No));
    game_specified = true;
  }
  else if (options.is_set("nand_title"))
  {
    const std::string hex_string = static_cast<const char*>(options.get("nand_title"));
    if (hex_string.length() == 16)
    {
      const u64 title_id = std::stoull(hex_string, nullptr, 16);
      boot = std::make_unique<BootParameters>(BootParameters::NANDTitle{title_id});
    }
    else
    {
      ModalMessageBox::critical(nullptr, QObject::tr("Error"), QObject::tr("Invalid title ID."));
    }
    game_specified = true;
  }
  else if (opens_replay)
  {
    replay_handled = true;
    // The lock is not kept while a box waits for an answer.
    const auto show_box = [&replay_lock](const QString& text) {
      replay_lock.reset();
      ShowReplayFileBox(text);
    };
    std::string error;
    const std::optional<std::string> disc = ReplayLaunch::FindBrawlDisc();
    if (!Orca::UX::ReplayPlayback::ReadReplay(args.front(), &error))
    {
      show_box(QObject::tr("This replay can't be played: %1").arg(QString::fromStdString(error)));
    }
    else if (const QString refusal = replay_lock->Held() ?
                                         OrcaEngine::Refusal(FolderUse::Kind::Replay) :
                                         OrcaEngine::LockRefusal();
             !refusal.isEmpty())
    {
      // It would make the user folder anew that a running game has.
      show_box(refusal);
    }
    else if (!disc)
    {
      show_box(
          QObject::tr("Brawl (RSBE01) wasn't found in the Games folder, so the replay can't be "
                      "played."));
    }
    else
    {
      const ReplayLaunch::Result result =
          ReplayLaunch::StartEngine(args.front(), *disc, &error);
      if (result == ReplayLaunch::Result::Refused)
      {
        show_box(QString::fromStdString(error));
      }
      else if (result == ReplayLaunch::Result::Failed)
      {
        show_box(
            QObject::tr("The replay couldn't start: %1").arg(QString::fromStdString(error)));
      }
      replay_started = result == ReplayLaunch::Result::Started;
    }
  }
  else if (!args.empty())
  {
    boot = BootParameters::GenerateFromFile(
        args.front(), BootSessionData(save_state_path, DeleteSavestateAfterBoot::No));
    game_specified = true;
  }

  int retval;

  if (replay_handled)
  {
    retval = replay_started ? 0 : 1;
  }
  else if (save_state_path && !game_specified)
  {
    ModalMessageBox::critical(
        nullptr, QObject::tr("Error"),
        QObject::tr("A save state cannot be loaded without specifying a game to launch."));
    retval = 1;
  }
  else if (Settings::Instance().IsBatchModeEnabled() && !game_specified)
  {
    ModalMessageBox::critical(
        nullptr, QObject::tr("Error"),
        QObject::tr("Batch mode cannot be used without specifying a game to launch."));
    retval = 1;
  }
  else if (!boot && (Settings::Instance().IsBatchModeEnabled() || save_state_path))
  {
    // A game to launch was specified, but it was invalid.
    // An error has already been shown by code above, so exit without showing another error.
    retval = 1;
  }
  else
  {
    DolphinAnalytics::Instance().ReportDolphinStart("qt");

    Settings::Instance().InitDefaultPalette();
    Settings::Instance().ApplyStyle();

    Orca::UX::InitHitboxOverlay();
    MainWindow win{Core::System::GetInstance(), std::move(boot),
                   static_cast<const char*>(options.get("movie"))};

#if defined(USE_ANALYTICS) && USE_ANALYTICS
    if (!Config::Get(Config::MAIN_ANALYTICS_PERMISSION_ASKED))
    {
      // To ensure that the analytics prompt appears aligned with the center of the main window,
      // the dialog is only shown after the application is ready, as only then it is guaranteed that
      // the main window has been placed in its final position.
      auto* const connection_context = new QObject(&win);
      QObject::connect(qApp, &QGuiApplication::applicationStateChanged, connection_context,
                       [connection_context, &win](const Qt::ApplicationState state) {
                         if (state != Qt::ApplicationState::ApplicationActive)
                           return;

                         // Severe the connection after the first run.
                         delete connection_context;

                         ShowAnalyticsPrompt(&win);
                       });
    }
#endif

    if (!Settings::Instance().IsBatchModeEnabled())
    {
      auto* updater = new Updater(&win, Config::Get(Config::MAIN_AUTOUPDATE_UPDATE_TRACK),
                                  Config::Get(Config::MAIN_AUTOUPDATE_HASH_OVERRIDE));
      updater->start();
    }

    if (linked_watch)
      QTimer::singleShot(0, &win, [&win, id = *linked_watch] { win.WatchLinked(id); });
#ifndef _WIN32
    watch_link_receiver.SetHandler([&win](const std::string& id) { win.WatchLinked(id); });
#endif

    retval = app.exec();

#ifndef _WIN32
    watch_link_receiver.SetHandler({});
#endif
  }

  // Its end writes the settings: again by one at a time.
  if (opens_replay && !replay_lock)
    replay_lock.emplace();
  Core::Shutdown(Core::System::GetInstance());
  UICommon::Shutdown();
  Host::GetInstance()->deleteLater();

  return retval;
}

#ifdef _WIN32
int WINAPI wWinMain(_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int)
{
  std::vector<std::string> args = Common::CommandLineToUtf8Argv(GetCommandLineW());
  const int argc = static_cast<int>(args.size());
  std::vector<char*> argv(args.size());
  for (size_t i = 0; i < args.size(); ++i)
    argv[i] = args[i].data();

  return main(argc, argv.data());
}

#undef main
#endif
