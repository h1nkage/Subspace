// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Orca::Net
{
class WifiStreaming
{
public:
  WifiStreaming();
  ~WifiStreaming();
  WifiStreaming(const WifiStreaming&) = delete;
  WifiStreaming& operator=(const WifiStreaming&) = delete;

private:
  bool m_on = false;
};
}
