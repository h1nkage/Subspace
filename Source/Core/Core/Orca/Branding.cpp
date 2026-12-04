// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Branding.h"

#include <array>

#include "Core/ConfigManager.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"

namespace Orca
{
namespace
{
bool IsWordChar(char c)
{
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

bool IsPathChar(char c)
{
  return c == '/' || c == '\\';
}
}

std::string WindowTitle()
{
  return std::string(PRODUCT_NAME);
}

std::string BrandWords(std::string_view text)
{
  static constexpr std::array<std::string_view, 1> WORDS = {"Orca"};
  std::string branded;
  branded.reserve(text.size());
  std::size_t at = 0;
  while (at < text.size())
  {
    std::size_t matched = 0;
    for (const std::string_view word : WORDS)
    {
      if (!text.substr(at).starts_with(word))
        continue;
      const std::size_t end = at + word.size();
      const bool open_before = at == 0 || (!IsWordChar(text[at - 1]) && !IsPathChar(text[at - 1]) &&
                                           text[at - 1] != '.');
      const bool open_after =
          end == text.size() ||
          (!IsWordChar(text[end]) && !IsPathChar(text[end]) &&
           !(text[end] == '.' && end + 1 < text.size() && IsWordChar(text[end + 1])));
      if (open_before && open_after)
        matched = word.size();
      break;
    }
    if (matched != 0)
    {
      branded += PRODUCT_NAME;
      at += matched;
    }
    else
    {
      branded += text[at];
      ++at;
    }
  }
  return branded;
}

std::string BrandText(std::string_view text)
{
  if (!SessionActive())
    return std::string(text);
  return BrandWords(text);
}
}
