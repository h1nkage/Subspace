// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/UndoLog.h"

#include <algorithm>
#include <cstring>

namespace Rollback
{
namespace
{
constexpr std::size_t BLOCK_PAGES = 64;
constexpr std::size_t BUFFER_HEADER = 64;

u32& ShareCount(u8* data)
{
  return *reinterpret_cast<u32*>(data - BUFFER_HEADER);
}
}

UndoLog::UndoLog(std::size_t page_size, std::size_t page_count, u64 first_id)
    : m_page_size(page_size), m_page_count(page_count), m_next_id(std::max<u64>(first_id, 1)),
      m_recorded_in(page_count, 0), m_recorded_data(page_count, nullptr), m_scratch(page_count, 0)
{
}

std::deque<UndoLog::Log>::iterator UndoLog::FindLog(u64 id)
{
  return std::find_if(m_logs.begin(), m_logs.end(), [id](const Log& log) { return log.id == id; });
}

std::deque<UndoLog::Log>::const_iterator UndoLog::FindLog(u64 id) const
{
  return std::find_if(m_logs.begin(), m_logs.end(), [id](const Log& log) { return log.id == id; });
}

u32 UndoLog::NextMark() const
{
  if (++m_mark == 0)
  {
    std::fill(m_scratch.begin(), m_scratch.end(), 0);
    m_mark = 1;
  }
  return m_mark;
}

u64 UndoLog::Open()
{
  m_logs.push_back(Log{m_next_id++, {}});
  m_logs.back().entries.reserve(std::clamp<std::size_t>(m_page_count / 8, 1024, 4096));
  return m_logs.back().id;
}

bool UndoLog::Has(u64 id) const
{
  return id != 0 && FindLog(id) != m_logs.end();
}

bool UndoLog::LoggedInNewest(std::size_t page) const
{
  return !m_logs.empty() && m_recorded_in[page] == m_logs.back().id;
}

bool UndoLog::Record(std::size_t page, const u8* contents)
{
  u8* const data = PrepareRecord(page);
  if (!data)
    return false;
  std::memcpy(data, contents, m_page_size);
  return true;
}

u8* UndoLog::PrepareRecord(std::size_t page)
{
  if (m_logs.empty() || LoggedInNewest(page))
    return nullptr;
  u8* const data = TakeBuffer();
  Log& newest = m_logs.back();
  newest.entries.push_back(Entry{static_cast<u32>(page), data});
  m_recorded_in[page] = newest.id;
  m_recorded_data[page] = data;
  ++m_pages_held;
  return data;
}

bool UndoLog::RecordUnchanged(std::size_t page)
{
  if (m_logs.size() < 2 || LoggedInNewest(page) ||
      m_recorded_in[page] != m_logs[m_logs.size() - 2].id)
  {
    return false;
  }
  u8* const data = m_recorded_data[page];
  ++ShareCount(data);
  Log& newest = m_logs.back();
  newest.entries.push_back(Entry{static_cast<u32>(page), data});
  m_recorded_in[page] = newest.id;
  return true;
}

void UndoLog::Hold(const u8* data)
{
  ++ShareCount(const_cast<u8*>(data));
}

bool UndoLog::Adopt(std::size_t page, const u8* data)
{
  if (m_logs.empty() || LoggedInNewest(page))
    return false;
  u8* const held = const_cast<u8*>(data);
  Log& newest = m_logs.back();
  newest.entries.push_back(Entry{static_cast<u32>(page), held});
  m_recorded_in[page] = newest.id;
  m_recorded_data[page] = held;
  return true;
}

void UndoLog::Let(const u8* data)
{
  Release(const_cast<u8*>(data));
}

std::vector<u32> UndoLog::NewestPages() const
{
  std::vector<u32> pages;
  if (m_logs.empty())
    return pages;
  pages.reserve(m_logs.back().entries.size());
  for (const Entry& entry : m_logs.back().entries)
    pages.push_back(entry.page);
  return pages;
}

bool UndoLog::RewindTo(u64 id)
{
  const auto target = FindLog(id);
  if (target == m_logs.end())
    return false;
  while (m_logs.back().id != id)
  {
    FreeEntries(&m_logs.back());
    m_logs.pop_back();
  }
  for (const Entry& entry : target->entries)
    m_recorded_in[entry.page] = 0;
  FreeEntries(&*target);
  return true;
}

void UndoLog::Drop(u64 id)
{
  const auto log = FindLog(id);
  if (log == m_logs.end())
    return;
  if (log == m_logs.begin())
  {
    FreeEntries(&*log);
    m_logs.pop_front();
    return;
  }
  const auto older = std::prev(log);
  const u32 mark = NextMark();
  for (const Entry& entry : older->entries)
    m_scratch[entry.page] = mark;
  for (const Entry& entry : log->entries)
  {
    if (m_scratch[entry.page] == mark)
    {
      Release(entry.data);
    }
    else
    {
      older->entries.push_back(entry);
    }
  }
  log->entries.clear();
  const bool was_newest = std::next(log) == m_logs.end();
  m_logs.erase(log);
  if (was_newest)
  {
    const u64 newest = m_logs.back().id;
    for (const Entry& entry : m_logs.back().entries)
    {
      m_recorded_in[entry.page] = newest;
      m_recorded_data[entry.page] = entry.data;
    }
  }
}

void UndoLog::Clear()
{
  for (Log& log : m_logs)
    FreeEntries(&log);
  m_logs.clear();
  std::fill(m_recorded_in.begin(), m_recorded_in.end(), 0);
}

void UndoLog::Reserve(std::size_t pages)
{
  while (m_free.size() < pages)
  {
    const std::size_t stride = BUFFER_HEADER + m_page_size;
    m_blocks.push_back(std::make_unique<u8[]>(BLOCK_PAGES * stride));
    u8* const block = m_blocks.back().get();
    for (std::size_t i = 0; i < BLOCK_PAGES; ++i)
      m_free.push_back(block + i * stride + BUFFER_HEADER);
  }
}

u8* UndoLog::TakeBuffer()
{
  if (m_free.empty())
    Reserve(1);
  u8* const data = m_free.back();
  m_free.pop_back();
  ShareCount(data) = 1;
  return data;
}

void UndoLog::FreeEntries(Log* log)
{
  for (const Entry& entry : log->entries)
    Release(entry.data);
  log->entries.clear();
}

void UndoLog::Release(u8* data)
{
  if (--ShareCount(data) != 0)
    return;
  m_free.push_back(data);
  --m_pages_held;
}
}
