// Copyright 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>

#include "Common/CommonTypes.h"

struct GCPadStatus;

namespace GCAdapter
{
void Init();
bool IsInitialized();
void ResetRumble();
void Shutdown();
void SetAdapterCallback(std::function<void(void)> func);
void SetWantedOverride(bool wanted);

// Buttons have PAD_GET_ORIGIN set on new connection
// Netplay and CSIDevice_GCAdapter make use of this.
GCPadStatus Input(int chan);
// One port's 9 payload bytes (a connected controller's) as a pad: the decoding Input() uses.
GCPadStatus DecodeChannel(const u8* channel_data);

void Output(int chan, u8 rumble_command);
bool IsDetected(const char** error_message);
bool DeviceConnected(int chan);
void ResetDeviceType(int chan);

// Callable from any thread. Returns 0 when the adapter is not detected.
double GetCurrentPollRate();

// Press watch (Orca's input check, log only): what the adapter's read thread saw of one port's
// buttons, counted at that thread's own rate, whether or not anything asked for the pad. It
// changes nothing Input() returns. Button bits are GCPadStatus's (PAD_BUTTON_*, PAD_TRIGGER_*);
// times are steady_clock nanoseconds, 0 for "never".
struct PressWatch
{
  u64 updates = 0;          // reports the read thread took in for this port
  s64 last_update_ns = 0;   // when the newest one arrived
  u64 reads = 0;            // Input() calls for this port
  u16 source_buttons = 0;   // buttons in the newest report
  u16 read_buttons = 0;     // buttons the newest Input() call returned
  std::array<u32, 16> presses{};        // up-to-down changes per button bit
  std::array<s64, 16> last_press_ns{};
  std::array<s64, 16> last_release_ns{};
  std::array<s64, 16> last_held_ns{};   // how long the press that last ended was down

  // Step 5 measurement logging (Core/Rollback/Step5Log.h; log only). Everything below stays at
  // its default when ORCA_S5_LOG is "0". Read by Step5Log.cpp (CopyWatch) and nowhere else.
  //
  // As of the newest Input() call for this port:
  std::array<u32, 16> read_presses{};  // `presses` as it stood then
  u8 read_stick_x = 128;               // the raw main stick X that call returned
  u32 read_trace_serial = 0;           // `trace_serial` as it stood then
  bool read_origin = false;            // that call returned the pad a new connection starts with
  // Presses that ended, newest last. Ring rule (this ring and the trace): the entry with number k
  // (1-based; k = the ring's serial just after it was written) sits at index (k - 1) % ring size.
  struct Finished
  {
    s64 down_ns = 0;
    s64 up_ns = 0;
    u32 serial = 0;  // presses[bit] while this press was down (the press's number)
    u8 bit = 0;      // button bit index 0..15
  };
  std::array<Finished, 32> finished{};
  u32 finished_serial = 0;
  // The last 64 CHANGES of the raw main stick X in the reports (when, and the value after).
  std::array<s64, 64> trace_ns{};
  std::array<u8, 64> trace_x{};
  u32 trace_serial = 0;
  u8 trace_last_x = 0;
  // The longest time between two reports that arrived since the GetPressWatch call before this
  // one for the port (GetPressWatch starts it over; 0: fewer than two reports since).
  s64 longest_report_gap_ns = 0;
};
// Callable from any thread; holds the adapter's read lock for one copy. (It also starts
// longest_report_gap_ns over for the port; nothing else is changed.)
PressWatch GetPressWatch(int chan);

// For the unit tests only: the press watch's own bookkeeping, fed by hand. Each takes the
// adapter's read lock; none touches a port's state or anything Input() returns.
// `step5`: 1 on, 0 off, -1 back to what ORCA_S5_LOG says.
void SetPressWatchStep5ForTests(int step5);
void ResetPressWatchForTests(int chan);
// One report of the read thread for one port.
void NotePressWatchReportForTests(int chan, u16 buttons, u8 stick_x, s64 now_ns);
// One Input() call for one port that returned `pad`.
void NotePressWatchReadForTests(int chan, const GCPadStatus& pad);

}  // namespace GCAdapter
