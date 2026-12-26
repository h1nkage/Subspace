// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace Core
{
class CPUThreadGuard;
}

namespace Orca::UX::ReplayPlayback
{
constexpr const char* GAME_ID = "RSBE01";
constexpr std::string_view NAMES_MAGIC = "SSEN";
constexpr u8 NAMES_VERSION = 1;
constexpr std::string_view RESULT_MAGIC = "SSER";
constexpr u8 RESULT_VERSION = 1;
constexpr std::size_t RESULT_BYTES = 8;
constexpr std::string_view CHECKS_MAGIC = "SSEC";
constexpr u8 CHECKS_VERSION = 1;
// After the checks: the record the seeds were read at (u32) and the game's three random-number
// words there (3 x u32), big-endian. Playback writes them back at that record.
constexpr std::string_view SEEDS_MAGIC = "SSES";
constexpr u8 SEEDS_VERSION = 1;
constexpr std::size_t SEEDS_BYTES = 16;
// Last in the file: each port's percent at game set and edge grabs (4 x 2 x u16), big-endian,
// 0xFFFF: not known. Left out when nothing is known; playback doesn't read it.
constexpr std::string_view STATS_MAGIC = "SSEX";
constexpr u8 STATS_VERSION = 1;
constexpr std::size_t STATS_BYTES = 16;
constexpr std::size_t CHECK_BYTES = 12;
constexpr int CHECK_EVERY = 300;

std::optional<std::vector<u8>> ReadReplay(const std::string& path, std::string* error);
std::array<std::string, 4> ReadNames(const std::string& path);
bool SetPending(const std::string& path, std::string* error);
bool Pending();
// At the gameplay loop top, before the pass: Rollback::Region::RunReplayIoWait for the record
// about to be played. True while it waits. ORCA_REPLAY_IO_WAIT=0 turns it off.
bool LoopTopIoWait(const Core::CPUThreadGuard& guard);
bool Covering();
void Frame(const Core::CPUThreadGuard& guard, int frame);
std::optional<GCPadStatus> PadOverride(int port);
std::array<std::string, 4> PortNames();

enum class Control
{
  PlayPause,
  Forward,
  Back,
  FastOn,
  FastOff,
  Back10,
  Ahead10,
};

enum class BarItem
{
  None,
  Scrubber,
  Back10,
  StepBack,
  Play,
  StepForward,
  Ahead10,
  Hitboxes,
  Hurtboxes,
  Ecb,
  Clip,
  Clip10,
  Clip20,
  Clip30,
  ClipSmall,
  Overlays,
  Names,
  Angles,
  ClipQ360,
  ClipQ480,
  ClipQ720,
  ClipQ1080,
  ClipRenderAs,
  Render,
  RenderQ360,
  RenderQ480,
  RenderQ720,
  RenderQ1080,
  RenderAs,
  Count,
};

struct BarRect
{
  float x0 = 0;
  float y0 = 0;
  float x1 = 0;
  float y1 = 0;
  bool Has(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

struct BarLayout
{
  float scale = 1;
  bool two_rows = false;
  bool short_labels = false;
  BarRect panel;
  BarRect track;
  BarRect menu;
  BarRect overlay_menu;
  BarRect render_menu;
  std::array<BarRect, static_cast<std::size_t>(BarItem::Count)> items;
};

struct BarView
{
  bool on = false;
  float alpha = 0;
  int position = 0;
  int total = 0;
  bool paused = false;
  bool ended = false;
  bool seeking = false;
  int seek_percent = 0;
  BarItem hover = BarItem::None;
  BarItem pressed = BarItem::None;
  bool dragging = false;
  float drag = 0;
  float pointer_x = -1;
  float pointer_y = -1;
  double hover_ms = 0;
  bool clip_shown = false;
  bool clip_menu = false;
  bool overlay_menu = false;
  bool render_menu = false;
  bool clip_render = false;
  // Spectating and the game is not over yet: the whole replay can't be rendered.
  bool render_locked = false;
  int render_resolution = 720;
  bool clip_small = false;
  bool clip_naming = false;
  int clip_length = 10;
  int clip_resolution = 720;
  bool clip_busy = false;
  int clip_percent = 0;
  std::string clip_note;
};

BarLayout LayoutBar(float width, float height);
BarView Bar();
void PointerAt(float x, float y, float width, float height, bool over, bool down);
BarItem PointerDown(float x, float y, float width, float height);
void PointerUp(float x, float width, float height);

bool Press(Control control);
int SkipDrawTest();
bool Requested();
void PrepareStop();
enum class AfterEnd
{
  Boundary,
  LogicStep,
  DrawCall,
  Count,
};
void TraceAfterEnd(AfterEnd kind);
bool DrawSkipped();
void LogicStep(const Core::CPUThreadGuard& guard);
int Clock();
void Hold(const Core::CPUThreadGuard& guard);

// Watching a room (socket sources): every game this process heard of, oldest first. `outcome`
// is "waiting", "playing", "played", "skipped" or "failed"; `ended_unix` is 0 until the game's
// end is known. For the Save replay button (not built yet).
struct WatchLogEntry
{
  int game = 0;
  std::string id;
  std::string link;
  u32 reason = 0;
  u32 total = 0;
  s64 ended_unix = 0;
  std::string outcome;
  // The server says the players' games did not match.
  bool disputed = false;
};
std::vector<WatchLogEntry> WatchLog();
}
