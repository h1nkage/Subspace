// Copyright 2019 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/QtUtils/FileOpenEventFilter.h"

#include <QFileOpenEvent>

#ifndef _WIN32
#include <QUrl>

#include "DolphinQt/WatchLink.h"
#endif

FileOpenEventFilter::FileOpenEventFilter(QObject* event_source) : QObject(event_source)
{
  event_source->installEventFilter(this);
}

bool FileOpenEventFilter::eventFilter(QObject* object, QEvent* event)
{
  if (event->type() == QEvent::FileOpen)
  {
    auto* openEvent = static_cast<QFileOpenEvent*>(event);
#ifndef _WIN32
    // A clicked subspace:// link is no file: WatchLinkReceiver takes it.
    if (WatchLink::IsLink(openEvent->url().toString().toStdString()))
      return false;
#endif
    emit fileOpened(openEvent->file());
    return true;
  }

  return false;
}
