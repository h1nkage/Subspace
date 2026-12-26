// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/Config/Config.h"

// The launcher's settings for the chat. Saved in Dolphin.ini like the other [NetPlay] keys.
namespace ChatSettings
{
// How the small window over the game starts: open or closed. 1 was "minimized" in older builds.
enum Over : int
{
  OVER_FULL = 0,
  OVER_HIDDEN = 2,
};
// Not used any more (the chat of a launcher window is always shown in it). Only read to set an
// older build's value back.
inline const Config::Info<int> PANEL{{Config::System::Main, "NetPlay", "SubspaceChatPanel"}, 0};
inline const Config::Info<int> OVER_GAME{{Config::System::Main, "NetPlay", "SubspaceChatOverGame"},
                                         OVER_HIDDEN};
// F9 in the game window opens and closes the chat over the game.
inline const Config::Info<bool> CHAT_KEY{{Config::System::Main, "NetPlay", "SubspaceChatKey"}, true};
inline const Config::Info<bool> HIDE_OTHERS{
    {Config::System::Main, "NetPlay", "SubspaceChatHideOthers"}, false};
// On: the game's "player left" messages are lines of the chat, not boxes over the game.
inline const Config::Info<bool> NOTICES_IN_CHAT{
    {Config::System::Main, "NetPlay", "SubspaceChatLeaveNotices"}, false};
// The window over the game: its distance from the left and the bottom of the game's picture, in
// physical pixels.
inline const Config::Info<int> OVER_LEFT{{Config::System::Main, "NetPlay", "SubspaceChatOverLeft"},
                                         16};
inline const Config::Info<int> OVER_BOTTOM{
    {Config::System::Main, "NetPlay", "SubspaceChatOverBottom"}, 16};

// The saved mode as one of the two that exist. Any other saved value counts as shown.
inline int OverNow()
{
  return Config::Get(OVER_GAME) == OVER_HIDDEN ? OVER_HIDDEN : OVER_FULL;
}

// Rewrites values that only older builds knew. True: something was changed and saved.
inline bool Normalize()
{
  const int over = Config::Get(OVER_GAME);
  const bool fix_over = over != OVER_FULL && over != OVER_HIDDEN;
  const bool fix_panel = Config::Get(PANEL) != 0;
  if (fix_over)
    Config::SetBaseOrCurrent(OVER_GAME, static_cast<int>(OVER_FULL));
  if (fix_panel)
    Config::SetBaseOrCurrent(PANEL, 0);
  if (fix_over || fix_panel)
    Config::Save();
  return fix_over || fix_panel;
}
}
