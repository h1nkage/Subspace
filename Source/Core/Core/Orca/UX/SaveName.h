// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Orca::UX::SaveName
{
enum class Answer
{
  Waiting,
  Cancelled,
  Chosen,
};

bool Ask(const std::string& title, const std::string& folder, const std::string& name);
Answer Poll(std::string* path);
void Forget();
}
