// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Session/RelayRoom.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

#include <curl/curl.h>
#include <fmt/format.h>
#include <picojson.h>

#include "Common/HttpRequest.h"
#include "Common/Logging/Log.h"
#include "Common/Network.h"
#include "Common/WebSocket.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Engine/MatchTypes.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/Session/DirectLink.h"
#include "Core/Orca/Session/Keyframe.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/Session/Replay.h"
#include "Core/Orca/Session/RoomResilience.h"
#include "Core/Orca/Session/WifiStreaming.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/Probe.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/Games/Brawl/RankedSet.h"
#include "Core/Orca/Games/Brawl/ReplayCapture.h"
#include "Core/Orca/UX/SetEnd.h"

namespace Orca::Net
{
namespace
{
constexpr const char* CODE_ALPHABET = "abcdefghjkmnpqrstuvwxyz23456789";
constexpr auto SEND_GAP = std::chrono::milliseconds(10);
constexpr auto PING_EVERY = std::chrono::seconds(1);
constexpr auto HELLO_EVERY = std::chrono::seconds(1);
constexpr auto CO_SEAT_WAIT = std::chrono::seconds(10);
constexpr size_t MAX_INBOX = 1024;
constexpr auto SERVER_SILENCE_LIMIT = std::chrono::seconds(8);
constexpr auto REJOIN_REFUSAL_GRACE = std::chrono::seconds(10);
constexpr auto INITIAL_SEAT_GRACE = std::chrono::seconds(12);
constexpr auto HOST_WAIT = std::chrono::seconds(8);
constexpr auto TICKET_TIMEOUT = std::chrono::seconds(30);
constexpr int TICKET_TRIES = 2;
constexpr auto REPORT_HOLD = std::chrono::seconds(60);
constexpr int FINISH_RETRIES = 30;
constexpr int BEGIN_TRIES = 5;
constexpr auto BEGIN_ANSWER = std::chrono::seconds(5);
constexpr auto BEGIN_RETRY_AFTER = std::chrono::seconds(10);
constexpr int CLOSE_MATCH_OVER = 4004;
constexpr auto MIRROR_END_TIMEOUT = std::chrono::seconds(1);
constexpr auto DIRECT_STALL_GAP = std::chrono::milliseconds(4);
constexpr auto DIRECT_SUMMARY_EVERY = std::chrono::milliseconds(250);

using Clock = std::chrono::steady_clock;

std::atomic<u64> s_room_generation{0};
std::mutex s_mirror_mutex;
u64 s_mirror_newest = 0;

u64 NowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string Env(const char* name)
{
  return Orca::GetEnv(name);
}

bool ValidCode(const std::string& code)
{
  return code.size() >= 6 && code.size() <= 12 &&
         std::all_of(code.begin(), code.end(),
                     [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); });
}

std::string CleanName(const std::string& raw)
{
  std::string out;
  for (size_t i = 0; i < raw.size();)
  {
    const auto c = static_cast<unsigned char>(raw[i]);
    size_t length = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
    bool ok = length != 0 && i + length <= raw.size() && (length > 1 || (c >= 0x20 && c != 0x7F));
    for (size_t k = 1; ok && k < length; ++k)
      ok = (static_cast<unsigned char>(raw[i + k]) & 0xC0) == 0x80;
    if (!ok)
    {
      ++i;
      continue;
    }
    if (out.size() + length > 96)  // 24 characters of up to 4 bytes
      break;
    out.append(raw, i, length);
    i += length;
  }
  return out;
}

std::string ToHex(const u8* data, size_t size);
bool FromHex(const std::string& hex, std::vector<u8>* out);

std::vector<u8> ControlsFromHex(const picojson::value& v, size_t max = MAX_CONTROLS)
{
  std::vector<u8> bytes;
  if (!v.is<std::string>() || v.get<std::string>().size() > max * 2 ||
      !FromHex(v.get<std::string>(), &bytes))
  {
    return {};
  }
  return bytes;
}

}

picojson::value NamesToJson(const std::vector<KeyframeInfo::Name>& names)
{
  picojson::array out;
  for (const KeyframeInfo::Name& n : names)
  {
    picojson::array entry{picojson::value(static_cast<double>(n.seat)),
                          picojson::value(static_cast<double>(n.from)), picojson::value(n.name)};
    if (!n.controls.empty() || !n.queue.empty())
      entry.push_back(picojson::value(ToHex(n.controls.data(), n.controls.size())));
    if (!n.queue.empty())
      entry.push_back(picojson::value(ToHex(n.queue.data(), n.queue.size())));
    out.push_back(picojson::value(std::move(entry)));
  }
  return picojson::value(out);
}

std::vector<KeyframeInfo::Name> NamesFromJson(const picojson::object& d)
{
  std::vector<KeyframeInfo::Name> names;
  const auto nm = d.find("nm");
  if (nm == d.end() || !nm->second.is<picojson::array>())
    return names;
  for (const auto& entry : nm->second.get<picojson::array>())
  {
    if (!entry.is<picojson::array>() || names.size() >= 16)
      continue;
    const auto& a = entry.get<picojson::array>();
    if (a.size() < 3 || a.size() > 5 || !a[0].is<double>() || !a[1].is<double>() ||
        !a[2].is<std::string>())
    {
      continue;
    }
    const double seat = a[0].get<double>(), from = a[1].get<double>();
    if (seat < 0 || seat >= MAX_SEATS || from < 0 || from > (1 << 30))
      continue;
    names.push_back({static_cast<int>(seat), static_cast<int>(from),
                     CleanName(a[2].get<std::string>()),
                     a.size() >= 4 ? ControlsFromHex(a[3]) : std::vector<u8>{},
                     a.size() == 5 ? ControlsFromHex(a[4], MAX_QUEUE) : std::vector<u8>{}});
  }
  return names;
}

namespace
{

std::string RandomString(const char* alphabet, size_t length)
{
  std::random_device random;
  const size_t n = std::char_traits<char>::length(alphabet);
  std::string out;
  for (size_t i = 0; i < length; ++i)
    out += alphabet[random() % n];
  return out;
}

std::string ToHex(const u8* data, size_t size)
{
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (size_t i = 0; i < size; ++i)
  {
    out += digits[data[i] >> 4];
    out += digits[data[i] & 15];
  }
  return out;
}

int HexDigit(char c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  return -1;
}

bool FromHex(const std::string& hex, std::vector<u8>* out)
{
  if (hex.size() % 2)
    return false;
  out->clear();
  for (size_t i = 0; i < hex.size(); i += 2)
  {
    const int high = HexDigit(hex[i]), low = HexDigit(hex[i + 1]);
    if (high < 0 || low < 0)
      return false;
    out->push_back(static_cast<u8>(high << 4 | low));
  }
  return true;
}

std::optional<int> Int(const picojson::object& o, const std::string& key, int lo, int hi)
{
  const auto it = o.find(key);
  if (it == o.end() || !it->second.is<double>())
    return std::nullopt;
  const double v = it->second.get<double>();
  if (!(v >= lo && v <= hi) || v != static_cast<double>(static_cast<int>(v)))
    return std::nullopt;
  return static_cast<int>(v);
}

std::optional<int> ClampedInt(const picojson::object& o, const std::string& key, int lo, int hi)
{
  const auto it = o.find(key);
  if (it == o.end() || !it->second.is<double>())
    return std::nullopt;
  const double v = it->second.get<double>();
  if (std::isnan(v))
    return std::nullopt;
  return static_cast<int>(std::clamp(v, static_cast<double>(lo), static_cast<double>(hi)));
}

std::string Str(const picojson::object& o, const std::string& key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<std::string>() ? it->second.get<std::string>() : "";
}

constexpr int MAX_FRAME = 1 << 30;

// A match-sync message's tag (SyncMessage::type).
bool SyncTypeValid(const std::string& type)
{
  return !type.empty() && type.size() <= 16 && std::ranges::all_of(type, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
  });
}
constexpr int MAX_RESIMULATED = 1 << 20;
constexpr int MAX_STALLS = 1 << 20;
constexpr int MAX_ADVANTAGE = 1 << 20;
constexpr int MAX_RTT = 1 << 20;
constexpr size_t MAX_HISTORY_RUNS_IN_PACKET = 128;
constexpr size_t MAX_HISTORY_FRAMES_IN_PACKET = MAX_HISTORY_IN_PACKET;

std::string JsonString(const std::string& text)
{
  return picojson::value(text).serialize();
}

std::string CleanLabel(const std::string& raw, size_t max)
{
  std::string out;
  for (const char c : raw)
  {
    if (out.size() >= max)
      break;
    if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\')
      out += c;
  }
  return out;
}

picojson::object PacketToJson(const Packet& packet)
{
  picojson::object d;
  d["k"] = picojson::value("p");
  d["s"] = picojson::value(static_cast<double>(packet.seat));
  d["f"] = picojson::value(static_cast<double>(packet.first_frame));
  std::string pads;
  for (const Pad& pad : packet.pads)
    pads += ToHex(pad.data(), pad.size());
  d["p"] = picojson::value(pads);
  if (!packet.co.empty())
  {
    picojson::array co;
    for (const auto& [seat, inputs] : packet.co)
    {
      std::string hex;
      for (const Pad& pad : inputs)
        hex += ToHex(pad.data(), pad.size());
      co.emplace_back(picojson::array{picojson::value(static_cast<double>(seat)),
                                     picojson::value(hex)});
    }
    d["co"] = picojson::value(co);
  }
  picojson::array ack;
  for (int a : packet.ack)
    ack.emplace_back(static_cast<double>(a));
  d["a"] = picojson::value(ack);
  d["c"] = picojson::value(static_cast<double>(packet.current_frame));
  if (packet.sequence > 0)
    d["q"] = picojson::value(static_cast<double>(packet.sequence));
  if (packet.resimulated >= 0)
    d["r"] = picojson::value(static_cast<double>(packet.resimulated));
  if (packet.advantage)
    d["v"] = picojson::value(static_cast<double>(*packet.advantage));
  if (packet.rtt)
    d["l"] = picojson::value(static_cast<double>(*packet.rtt));
  if (packet.player_ping)
    d["pp"] = picojson::value(static_cast<double>(*packet.player_ping));
  if (packet.stalls >= 0)
    d["n"] = picojson::value(static_cast<double>(packet.stalls));
  if (packet.hitches >= 0)
    d["j"] = picojson::value(static_cast<double>(packet.hitches));
  if (packet.spared)
  {
    picojson::array spared;
    for (const int n : *packet.spared)
      spared.emplace_back(static_cast<double>(n));
    d["sp"] = picojson::value(spared);
  }
  if (packet.stalls_by_seat && packet.spared_by_seat)
  {
    picojson::array stalls;
    picojson::array spared;
    for (int seat = 0; seat < MAX_SEATS; ++seat)
    {
      stalls.emplace_back(static_cast<double>((*packet.stalls_by_seat)[seat]));
      spared.emplace_back(static_cast<double>((*packet.spared_by_seat)[seat]));
    }
    d["sb"] = picojson::value(stalls);
    d["sb1"] = picojson::value(spared);
  }
  if (packet.checksum_frame)
  {
    d["x"] = picojson::value(static_cast<double>(*packet.checksum_frame));
    u8 bytes[8];
    for (int i = 0; i < 8; ++i)
      bytes[i] = static_cast<u8>(packet.checksum >> (56 - 8 * i));
    d["h"] = picojson::value(ToHex(bytes, 8));
  }
  if (packet.roster)
  {
    picojson::array roster;
    for (const SeatPlan& plan : *packet.roster)
    {
      picojson::array entry;
      for (int v : {plan.plug_from, plan.unplug_from, plan.live_from})
        entry.emplace_back(static_cast<double>(v == NEVER ? -1 : v));
      roster.emplace_back(entry);
    }
    d["ro"] = picojson::value(roster);
    if (packet.groups)
    {
      bool grouped = false;
      picojson::array groups;
      for (int s = 0; s < MAX_SEATS; ++s)
      {
        const int lead = (*packet.groups)[s];
        grouped = grouped || (lead >= 0 && lead != s);
        groups.emplace_back(static_cast<double>(lead));
      }
      if (grouped)
        d["rg"] = picojson::value(groups);
    }
  }
  if (packet.history_ack >= 0)
    d["ha"] = picojson::value(static_cast<double>(packet.history_ack));
  if (packet.start_gate)
  {
    d["sg"] = picojson::value(picojson::array{
        picojson::value(static_cast<double>(packet.start_gate->first)),
        picojson::value(static_cast<double>(packet.start_gate->second))});
  }
  if (!packet.departed.empty())
  {
    picojson::array stays;
    for (const auto& [seat, stay] : packet.departed)
    {
      std::string hex;
      for (const Pad& pad : stay.pads)
        hex += ToHex(pad.data(), pad.size());
      stays.emplace_back(picojson::array{picojson::value(static_cast<double>(seat)),
          picojson::value(static_cast<double>(stay.from)),
          picojson::value(static_cast<double>(stay.until)),
          picojson::value(static_cast<double>(stay.first_frame)), picojson::value(hex)});
    }
    d["ds"] = picojson::value(stays);
  }
  if (packet.values_ack >= 0)
    d["va"] = picojson::value(static_cast<double>(packet.values_ack));
  if (packet.history_seat >= 0 && !packet.history.empty())
  {
    d["ht"] = picojson::value(static_cast<double>(packet.history_seat));
    d["hf"] = picojson::value(static_cast<double>(packet.history_first));
    picojson::array runs;
    for (size_t i = 0; i < packet.history.size();)
    {
      size_t n = 1;
      while (i + n < packet.history.size() && packet.history[i + n] == packet.history[i])
        ++n;
      std::string hex;
      for (const Pad& pad : packet.history[i])
        hex += ToHex(pad.data(), pad.size());
      picojson::array run;
      run.emplace_back(static_cast<double>(n));
      run.emplace_back(hex);
      runs.emplace_back(run);
      i += n;
    }
    d["hp"] = picojson::value(runs);
  }
  if (packet.leaving)
    d["lv"] = picojson::value(true);
  return d;
}

bool PacketFromJson(const picojson::object& d, Packet* packet)
{
  if (Str(d, "k") != "p")
    return false;
  const auto seat = Int(d, "s", 0, MAX_SEATS - 1);
  const auto first = Int(d, "f", 0, MAX_FRAME);
  const auto current = Int(d, "c", 0, MAX_FRAME);
  if (!seat || !first || !current)
    return false;
  std::vector<u8> bytes;
  const std::string pads = Str(d, "p");
  if (pads.size() > MAX_PADS_IN_PACKET * sizeof(Pad) * 2 || !FromHex(pads, &bytes) ||
      bytes.size() % sizeof(Pad))
  {
    return false;
  }
  const auto ack = d.find("a");
  if (ack == d.end() || !ack->second.is<picojson::array>() ||
      ack->second.get<picojson::array>().size() != MAX_SEATS)
  {
    return false;
  }
  Packet out;
  out.seat = *seat;
  out.first_frame = *first;
  out.current_frame = *current;
  if (d.count("q"))
  {
    const auto sequence = Int(d, "q", 1, MAX_FRAME - 1);
    if (!sequence)
      return false;
    out.sequence = *sequence;
  }
  for (size_t i = 0; i < bytes.size(); i += sizeof(Pad))
  {
    Pad pad;
    std::copy_n(bytes.begin() + i, pad.size(), pad.begin());
    out.pads.push_back(pad);
  }
  if (const auto co = d.find("co"); co != d.end())
  {
    if (!co->second.is<picojson::array>() ||
        co->second.get<picojson::array>().size() > MAX_SEATS - 1)
      return false;
    std::array<bool, MAX_SEATS> seen{};
    seen[out.seat] = true;
    for (const auto& value : co->second.get<picojson::array>())
    {
      if (!value.is<picojson::array>() || value.get<picojson::array>().size() != 2)
        return false;
      const auto& entry = value.get<picojson::array>();
      if (!entry[0].is<double>() || !std::isfinite(entry[0].get<double>()) ||
          entry[0].get<double>() < 0 || entry[0].get<double>() >= MAX_SEATS ||
          std::floor(entry[0].get<double>()) != entry[0].get<double>() ||
          !entry[1].is<std::string>() || entry[1].get<std::string>().size() != pads.size())
        return false;
      const int co_seat = static_cast<int>(entry[0].get<double>());
      std::vector<u8> input;
      if (seen[co_seat] || !FromHex(entry[1].get<std::string>(), &input))
        return false;
      seen[co_seat] = true;
      std::vector<Pad> inputs(input.size() / sizeof(Pad));
      for (size_t i = 0; i < inputs.size(); ++i)
        std::copy_n(input.begin() + i * sizeof(Pad), sizeof(Pad), inputs[i].begin());
      out.co.emplace_back(co_seat, std::move(inputs));
    }
  }
  const auto& acks = ack->second.get<picojson::array>();
  for (int s = 0; s < MAX_SEATS; ++s)
  {
    const picojson::value& v = acks[s];
    if (!v.is<double>() || v.get<double>() < -1 || v.get<double>() > MAX_FRAME ||
        v.get<double>() != static_cast<double>(static_cast<int>(v.get<double>())))
    {
      return false;
    }
    out.ack[s] = static_cast<int>(v.get<double>());
  }
  if (const auto resimulated = ClampedInt(d, "r", 0, MAX_RESIMULATED))
    out.resimulated = *resimulated;
  out.advantage = ClampedInt(d, "v", -MAX_ADVANTAGE, MAX_ADVANTAGE);
  out.rtt = ClampedInt(d, "l", 0, MAX_RTT);
  out.player_ping = ClampedInt(d, "pp", 0, MAX_RTT);
  if (const auto stalls = ClampedInt(d, "n", 0, MAX_STALLS))
    out.stalls = *stalls;
  if (const auto hitches = ClampedInt(d, "j", 0, MAX_STALLS))
    out.hitches = *hitches;
  const auto seat_counts = [&d](const char* key) -> std::optional<std::array<int, MAX_SEATS>> {
    const auto it = d.find(key);
    if (it == d.end() || !it->second.is<picojson::array>() ||
        it->second.get<picojson::array>().size() != MAX_SEATS)
      return std::nullopt;
    std::array<int, MAX_SEATS> counts{};
    for (int seat = 0; seat < MAX_SEATS; ++seat)
    {
      const picojson::value& v = it->second.get<picojson::array>()[seat];
      if (!v.is<double>() || std::isnan(v.get<double>()))
        return std::nullopt;
      counts[seat] =
          static_cast<int>(std::clamp(v.get<double>(), 0.0, static_cast<double>(MAX_STALLS)));
    }
    return counts;
  };
  out.stalls_by_seat = seat_counts("sb");
  out.spared_by_seat = seat_counts("sb1");
  if (!out.stalls_by_seat || !out.spared_by_seat)
  {
    out.stalls_by_seat.reset();
    out.spared_by_seat.reset();
  }
  if (const auto sp = d.find("sp"); sp != d.end() && sp->second.is<picojson::array>() &&
                                    sp->second.get<picojson::array>().size() == SPARED_FRAMES)
  {
    std::array<int, SPARED_FRAMES> spared{};
    bool numbers = true;
    for (int k = 0; k < SPARED_FRAMES && numbers; ++k)
    {
      const picojson::value& v = sp->second.get<picojson::array>()[k];
      numbers = v.is<double>() && !std::isnan(v.get<double>());
      if (numbers)
      {
        spared[k] =
            static_cast<int>(std::clamp(v.get<double>(), 0.0, static_cast<double>(MAX_STALLS)));
      }
    }
    if (numbers)
      out.spared = spared;
  }
  if (d.count("x"))
  {
    const auto frame = Int(d, "x", 0, MAX_FRAME);
    std::vector<u8> hash;
    if (!frame || !FromHex(Str(d, "h"), &hash) || hash.size() != 8)
      return false;
    out.checksum_frame = *frame;
    out.checksum = 0;
    for (u8 b : hash)
      out.checksum = out.checksum << 8 | b;
  }
  if (d.count("ro"))
  {
    const auto& ro = d.at("ro");
    if (!ro.is<picojson::array>() || ro.get<picojson::array>().size() != MAX_SEATS)
      return false;
    std::array<SeatPlan, MAX_SEATS> roster;
    for (int s = 0; s < MAX_SEATS; ++s)
    {
      const auto& entry = ro.get<picojson::array>()[s];
      if (!entry.is<picojson::array>() || entry.get<picojson::array>().size() != 3)
        return false;
      int values[3];
      for (int k = 0; k < 3; ++k)
      {
        const picojson::value& v = entry.get<picojson::array>()[k];
        if (!v.is<double>() || v.get<double>() < -1 || v.get<double>() > MAX_FRAME ||
            v.get<double>() != static_cast<double>(static_cast<int>(v.get<double>())))
        {
          return false;
        }
        values[k] = v.get<double>() < 0 ? NEVER : static_cast<int>(v.get<double>());
      }
      roster[s] = {values[0], values[1], values[2]};
    }
    out.roster = roster;
  }
  if (const auto rg = d.find("rg"); rg != d.end())
  {
    if (!out.roster || !rg->second.is<picojson::array>() ||
        rg->second.get<picojson::array>().size() != MAX_SEATS)
      return false;
    std::array<int, MAX_SEATS> groups{};
    for (int s = 0; s < MAX_SEATS; ++s)
    {
      const auto& lead = rg->second.get<picojson::array>()[s];
      if (!lead.is<double>() || !std::isfinite(lead.get<double>()) ||
          lead.get<double>() < -1 || lead.get<double>() >= MAX_SEATS ||
          std::floor(lead.get<double>()) != lead.get<double>())
        return false;
      groups[s] = static_cast<int>(lead.get<double>());
    }
    out.groups = groups;
  }
  if (d.count("sg"))
  {
    const auto& gate = d.at("sg");
    if (!gate.is<picojson::array>() || gate.get<picojson::array>().size() != 2)
      return false;
    const auto& values = gate.get<picojson::array>();
    if (!values[0].is<double>() || !values[1].is<double>())
      return false;
    const double from = values[0].get<double>(), until = values[1].get<double>();
    if (from < 0 || until < from || until > NEVER || std::floor(from) != from ||
        std::floor(until) != until)
      return false;
    out.start_gate = {static_cast<int>(from), static_cast<int>(until)};
  }
  if (d.count("ds"))
  {
    const auto& stays = d.at("ds");
    if (!stays.is<picojson::array>() || stays.get<picojson::array>().size() >= MAX_SEATS)
      return false;
    for (const auto& value : stays.get<picojson::array>())
    {
      if (!value.is<picojson::array>() || value.get<picojson::array>().size() != 5)
        return false;
      const auto& entry = value.get<picojson::array>();
      int numbers[4];
      for (int i = 0; i < 4; ++i)
      {
        if (!entry[i].is<double>() || entry[i].get<double>() < 0 ||
            entry[i].get<double>() > MAX_FRAME ||
            std::floor(entry[i].get<double>()) != entry[i].get<double>())
          return false;
        numbers[i] = static_cast<int>(entry[i].get<double>());
      }
      std::vector<u8> input;
      if (numbers[0] >= MAX_SEATS || out.departed.contains(numbers[0]) ||
          numbers[2] < numbers[1] || numbers[3] < numbers[1] ||
          !entry[4].is<std::string>() ||
          entry[4].get<std::string>().size() > MAX_PADS_IN_PACKET * sizeof(Pad) * 2 ||
          !FromHex(entry[4].get<std::string>(), &input) || input.size() % sizeof(Pad) ||
          numbers[3] + input.size() / sizeof(Pad) > static_cast<size_t>(numbers[2]))
        return false;
      DepartedInputs stay{numbers[1], numbers[2], numbers[3], {}};
      for (size_t offset = 0; offset < input.size(); offset += sizeof(Pad))
      {
        Pad pad;
        std::copy_n(input.begin() + offset, sizeof(Pad), pad.begin());
        stay.pads.push_back(pad);
      }
      out.departed.emplace(numbers[0], std::move(stay));
    }
  }
  if (d.count("ha"))
  {
    const auto ha = Int(d, "ha", 0, MAX_FRAME);
    if (!ha)
      return false;
    out.history_ack = *ha;
  }
  if (d.count("va"))
  {
    const auto va = Int(d, "va", 0, MAX_FRAME);
    if (!va)
      return false;
    out.values_ack = *va;
  }
  if (d.count("hp"))
  {
    const auto seat_h = Int(d, "ht", 0, MAX_SEATS - 1);
    const auto first_h = Int(d, "hf", 0, MAX_FRAME);
    const auto& hp = d.at("hp");
    if (!seat_h || !first_h || !hp.is<picojson::array>() ||
        hp.get<picojson::array>().size() > MAX_HISTORY_RUNS_IN_PACKET)
    {
      return false;
    }
    out.history_seat = *seat_h;
    out.history_first = *first_h;
    for (const picojson::value& run : hp.get<picojson::array>())
    {
      if (!run.is<picojson::array>() || run.get<picojson::array>().size() != 2)
        return false;
      const auto& r = run.get<picojson::array>();
      std::vector<u8> run_bytes;
      if (!r[0].is<double>() || !r[1].is<std::string>() || r[0].get<double>() < 1 ||
          r[0].get<double>() > MAX_HISTORY_FRAMES_IN_PACKET ||
          !FromHex(r[1].get<std::string>(), &run_bytes) || run_bytes.size() != sizeof(Pads))
      {
        return false;
      }
      const int n = static_cast<int>(r[0].get<double>());
      if (out.history.size() + n > MAX_HISTORY_FRAMES_IN_PACKET)
        return false;
      Pads run_pads;
      for (int k = 0; k < MAX_SEATS; ++k)
        std::copy_n(run_bytes.begin() + k * sizeof(Pad), sizeof(Pad), run_pads[k].begin());
      out.history.insert(out.history.end(), n, run_pads);
    }
  }
  out.leaving = d.count("lv") && d.at("lv").evaluate_as_boolean();
  *packet = std::move(out);
  return true;
}

bool LoopbackBridge(std::string bridge)
{
  if (bridge.ends_with("/"))
    bridge.pop_back();
  constexpr std::string_view prefix = "http://127.0.0.1:";
  if (!bridge.starts_with(prefix))
    return false;
  const std::string_view port = std::string_view(bridge).substr(prefix.size());
  return !port.empty() && port.size() <= 5 &&
         std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool LocalRoom()
{
  return Orca::GetEnv("ORCA_LOCAL_ROOM") == "1";
}

bool AcceptableRoomUrl(const std::string& url)
{
  return url.starts_with("https://") || url.starts_with("wss://") ||
         url.starts_with("http://127.0.0.1:") || url.starts_with("http://localhost:") ||
         url.starts_with("ws://127.0.0.1:") || url.starts_with("ws://localhost:");
}

std::string WebSocketUrl(std::string url)
{
  if (url.starts_with("https://"))
    url.replace(0, 8, "wss://");
  else if (url.starts_with("http://"))
    url.replace(0, 7, "ws://");
  return url;
}
}

std::string RefusalCode(const std::string& connect_error)
{
  if (connect_error.find(" host_gone") != std::string::npos)
    return "host_gone";
  if (connect_error.find(" room_unstable") != std::string::npos)
    return "room-unstable";
  if (connect_error.find("(HTTP 403)") != std::string::npos)
    return "room_mismatch";
  if (connect_error.find("match complete") != std::string::npos)
    return "match-over";
  if (connect_error.find("(HTTP 409)") != std::string::npos)
    return "room_full";
  return "network";
}

std::string RefusalReason(const std::string& connect_error)
{
  if (RefusalCode(connect_error) == "host_gone")
    return "Host closed game window.";
  if (RefusalCode(connect_error) == "room-unstable")
    return "The room keeps disconnecting.";
  if (connect_error.find("(HTTP 403)") != std::string::npos)
  {
    if (connect_error.find(" host_older") != std::string::npos)
    {
      const std::string marker = " host_version=";
      const auto version = connect_error.find(marker);
      return "Your friend is on an older Subspace" +
             (version == std::string::npos ? std::string() :
                                            " (" + connect_error.substr(version + marker.size()) + ")") +
             ". Ask them to press Play to update it and send you a new invite.";
    }
    if (connect_error.find(" host_newer") != std::string::npos)
      return "Your friend is on a newer Subspace. Press Play to update, then join again.";
    if (connect_error.find(" lobby_mismatch") != std::string::npos)
      return "That room is set up for a different game or mode, so your game opened its own room.";
    return "The room didn't let you in: your friend's Subspace, disc or save differs from yours "
           "(both of you: update Subspace and press Play again), or the host removed you";
  }
  if (connect_error.find("match complete") != std::string::npos)
    return "The match is over";
  if (connect_error.find("(HTTP 409)") != std::string::npos)
    return "That room is full";
  if (connect_error.find("(HTTP 401)") != std::string::npos)
    return "The invite expired; press Play again";
  if (connect_error.find("(HTTP 4") != std::string::npos)
    return "The room refused to let you in";
  return "Could not reach the room service";
}

std::string EncodePacket(const Packet& packet)
{
  return picojson::value(PacketToJson(packet)).serialize();
}

std::string EncodeDirectPacket(const Packet& packet)
{
  Packet copy = packet;
  copy.history_seat = -1;
  copy.history_first = 0;
  copy.history.clear();
  std::string payload = EncodePacket(copy);
  while (payload.size() > DirectLink::MAX_PAYLOAD && copy.pads.size() > 1)
  {
    const size_t bytes_per_frame = 16 * (1 + copy.co.size());
    const size_t over =
        (payload.size() - DirectLink::MAX_PAYLOAD + bytes_per_frame - 1) / bytes_per_frame;
    const size_t count = copy.pads.size() > over ? copy.pads.size() - over : 1;
    copy.pads.resize(count);
    for (auto& [co_seat, inputs] : copy.co)
      inputs.resize(count);
    payload = EncodePacket(copy);
  }
  return payload;
}

bool DecodePacket(const std::string& json, Packet* packet)
{
  picojson::value value;
  if (!Json::ParseJson(json, &value) || !value.is<picojson::object>())
    return false;
  return PacketFromJson(value.get<picojson::object>(), packet);
}

bool InlineKeyframe(u64 size)
{
  static const bool off = Orca::GetEnv("ORCA_TEST_INLINE") == "off" && Orca::UX::TestKnobsAllowed();
  return !off && size > 0 && size <= INLINE_KEYFRAME_MAX;
}

namespace
{
constexpr char BASE64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int Base64Value(char c)
{
  if (c >= 'A' && c <= 'Z')
    return c - 'A';
  if (c >= 'a' && c <= 'z')
    return c - 'a' + 26;
  if (c >= '0' && c <= '9')
    return c - '0' + 52;
  if (c == '+')
    return 62;
  if (c == '/')
    return 63;
  return -1;
}
}

std::string EncodeInlineKeyframe(const std::vector<u8>& blob)
{
  std::string out;
  out.reserve((blob.size() + 2) / 3 * 4);
  for (size_t i = 0; i < blob.size(); i += 3)
  {
    const u32 a = blob[i];
    const u32 b = i + 1 < blob.size() ? blob[i + 1] : 0;
    const u32 c = i + 2 < blob.size() ? blob[i + 2] : 0;
    const u32 n = (a << 16) | (b << 8) | c;
    out.push_back(BASE64[(n >> 18) & 63]);
    out.push_back(BASE64[(n >> 12) & 63]);
    out.push_back(i + 1 < blob.size() ? BASE64[(n >> 6) & 63] : '=');
    out.push_back(i + 2 < blob.size() ? BASE64[n & 63] : '=');
  }
  return out;
}

ChatText CleanChatText(std::string_view raw)
{
  ChatText out;
  std::vector<char32_t> kept;
  for (size_t i = 0; i < raw.size();)
  {
    const u8 lead = static_cast<u8>(raw[i]);
    const int size = lead < 0x80 ? 1 :
                     lead >= 0xC2 && lead < 0xE0 ? 2 :
                     lead >= 0xE0 && lead < 0xF0 ? 3 :
                     lead >= 0xF0 && lead < 0xF5 ? 4 :
                                                   0;
    if (size == 0 || i + size > raw.size())
      return {};
    char32_t code = size == 1 ? lead : lead & (0x7F >> size);
    for (int k = 1; k < size; ++k)
    {
      const u8 next = static_cast<u8>(raw[i + k]);
      if ((next & 0xC0) != 0x80)
        return {};
      code = code << 6 | (next & 0x3F);
    }
    if ((size == 3 && code < 0x800) || (size == 4 && code < 0x10000) || code > 0x10FFFF ||
        (code >= 0xD800 && code <= 0xDFFF))
    {
      return {};
    }
    i += size;
    if (code < 0x20 || (code >= 0x7F && code < 0xA0) || code == 0x2028 || code == 0x2029)
      code = ' ';
    const bool removed = code == 0x061C || code == 0x180E || (code >= 0x200B && code <= 0x200F) ||
                         (code >= 0x202A && code <= 0x202E) ||
                         (code >= 0x2060 && code <= 0x206F) || code == 0xFEFF ||
                         (code >= 0xE0000 && code <= 0xE007F) || code == 0xFFFC ||
                         // Not characters; Qt's text document starts a new line at two of them.
                         (code >= 0xFDD0 && code <= 0xFDEF) || (code & 0xFFFE) == 0xFFFE;
    if (removed || (code == ' ' && kept.empty()))
      continue;
    kept.push_back(code);
  }
  while (!kept.empty() && kept.back() == ' ')
    kept.pop_back();
  for (const char32_t code : kept)
  {
    if (code < 0x80)
    {
      out.text += static_cast<char>(code);
    }
    else if (code < 0x800)
    {
      out.text += static_cast<char>(0xC0 | code >> 6);
      out.text += static_cast<char>(0x80 | (code & 0x3F));
    }
    else if (code < 0x10000)
    {
      out.text += static_cast<char>(0xE0 | code >> 12);
      out.text += static_cast<char>(0x80 | (code >> 6 & 0x3F));
      out.text += static_cast<char>(0x80 | (code & 0x3F));
    }
    else
    {
      out.text += static_cast<char>(0xF0 | code >> 18);
      out.text += static_cast<char>(0x80 | (code >> 12 & 0x3F));
      out.text += static_cast<char>(0x80 | (code >> 6 & 0x3F));
      out.text += static_cast<char>(0x80 | (code & 0x3F));
    }
  }
  out.chars = static_cast<int>(kept.size());
  out.valid = true;
  return out;
}

bool ChatRate::Allow(std::chrono::steady_clock::time_point now, std::chrono::milliseconds window)
{
  while (!m_times.empty() && now - m_times.front() >= window)
    m_times.pop_front();
  if (m_times.size() >= static_cast<size_t>(CHAT_RATE_LINES))
    return false;
  m_times.push_back(now);
  return true;
}

std::optional<std::vector<u8>> DecodeInlineKeyframe(std::string_view text, u64 size)
{
  if (size == 0 || size > INLINE_KEYFRAME_MAX || text.size() > INLINE_KEYFRAME_MAX_TEXT ||
      text.size() != (size + 2) / 3 * 4)
  {
    return std::nullopt;
  }
  std::vector<u8> out;
  out.reserve(static_cast<size_t>(size));
  for (size_t i = 0; i < text.size(); i += 4)
  {
    const bool last = i + 4 == text.size();
    int v[4];
    for (int k = 0; k < 4; ++k)
    {
      if (text[i + k] == '=' && last && k >= 2 && (k == 3 || text[i + 3] == '='))
        v[k] = -2;
      else
        v[k] = Base64Value(text[i + k]);
      if (v[k] == -1)
        return std::nullopt;
    }
    if (v[0] < 0 || v[1] < 0)
      return std::nullopt;
    const u32 n = (static_cast<u32>(v[0]) << 18) | (static_cast<u32>(v[1]) << 12) |
                  (static_cast<u32>(std::max(v[2], 0)) << 6) | static_cast<u32>(std::max(v[3], 0));
    out.push_back(static_cast<u8>(n >> 16));
    if (v[2] >= 0)
      out.push_back(static_cast<u8>(n >> 8));
    else if ((n & 0xFFFF) != 0)
      return std::nullopt;
    if (v[3] >= 0)
      out.push_back(static_cast<u8>(n));
    else if ((n & 0xFF) != 0)
      return std::nullopt;
  }
  if (out.size() != size)
    return std::nullopt;
  return out;
}

picojson::object KeyframeOfferToJson(const KeyframeInfo& info)
{
  picojson::object d;
  d["k"] = picojson::value("kf");
  d["f"] = picojson::value(static_cast<double>(info.frame));
  d["id"] = picojson::value(info.id);
  d["n"] = picojson::value(static_cast<double>(info.size));
  d["x"] = picojson::value(info.hash);
  d["key"] = picojson::value(info.key);
  d["nm"] = NamesToJson(info.names);
  d["nv"] = picojson::value(static_cast<double>(info.names_version));
  if (info.shared)
    d["shared"] = picojson::value(true);
  if (!info.inline_blob.empty())
    d["b"] = picojson::value(EncodeInlineKeyframe(info.inline_blob));
  return d;
}

std::optional<KeyframeInfo> KeyframeOfferFromJson(const picojson::object& d)
{
  KeyframeInfo info;
  const auto frame = Int(d, "f", 0, MAX_FRAME);
  const auto size = Int(d, "n", 1, 128 << 20);
  info.id = Str(d, "id");
  info.hash = Str(d, "x");
  info.key = Str(d, "key");
  if (!frame || *frame > static_cast<int>(MAX_REPLAY_FRAMES) || !size || !ValidReplayId(info.id) ||
      info.hash.size() != 16 || info.key.size() != 64 ||
      info.id != fmt::format("replay-{}-{}", *frame, info.hash.substr(0, 8)))
  {
    return std::nullopt;
  }
  info.frame = *frame;
  info.size = static_cast<u64>(*size);
  if (const auto b = d.find("b"); b != d.end())
  {
    if (!b->second.is<std::string>() ||
        b->second.get<std::string>().size() > INLINE_KEYFRAME_MAX_TEXT)
      return std::nullopt;
    auto blob = DecodeInlineKeyframe(b->second.get<std::string>(), info.size);
    if (!blob)
      return std::nullopt;
    info.inline_blob = std::move(*blob);
  }
  info.names = NamesFromJson(d);
  info.shared = d.count("shared") && d.at("shared").is<bool>() && d.at("shared").get<bool>();
  if (const auto version = Int(d, "nv", 0, MAX_FRAME))
    info.names_version = *version;
  return info;
}

bool TicketAllowsDirect(const picojson::object& reply)
{
  const auto it = reply.find("direct");
  return it == reply.end() || !it->second.is<bool>() || it->second.get<bool>();
}

std::string GameStartMessage(const std::string& queue, const std::string& match, bool decided,
                             int start)
{
  if (queue != "ranked" || match.empty() || decided || start < 0)
    return "";
  return fmt::format("{{\"t\":\"game-start\",\"matchId\":{},\"id\":\"g{}\"}}", JsonString(match),
                     start);
}

bool ParseRoomJson(const std::string& text, picojson::value* value)
{
  return Json::ParseJson(text, value);
}

bool DropKeepsRoom(const std::string& queue, bool match_live, bool set_over)
{
  return queue == "ranked" && match_live && !set_over;
}

bool KeepAliveDue(Clock::time_point now, std::optional<Clock::time_point> wanted,
                  std::optional<Clock::time_point> sent)
{
  if (!wanted || (sent && *wanted <= *sent))
    return false;
  return !sent || now - *sent >= KEEP_ALIVE_EVERY;
}

namespace
{
std::mutex s_known_mutex;
std::vector<std::pair<std::string, int>> s_known_by_match;
constexpr size_t KNOWN_MATCHES = 8;
}

int RememberKnownSetGames(const std::string& match, int known)
{
  if (match.empty())
    return known;
  std::lock_guard lock(s_known_mutex);
  auto it = std::ranges::find(s_known_by_match, match, &std::pair<std::string, int>::first);
  if (it != s_known_by_match.end())
  {
    known = std::max(known, it->second);
    s_known_by_match.erase(it);
  }
  s_known_by_match.emplace_back(match, known);
  if (s_known_by_match.size() > KNOWN_MATCHES)
    s_known_by_match.erase(s_known_by_match.begin());
  return known;
}

GameReport FromGameResult(const Engine::GameResult& r,
                          const std::optional<std::map<int, int>>& doubles_teams)
{
  GameReport report;
  report.kind = r.kind == Engine::GameResult::Kind::Win ? GameReport::Kind::Win :
                r.kind == Engine::GameResult::Kind::Draw ? GameReport::Kind::Draw :
                                                         GameReport::Kind::Void;
  report.winner_seat = r.winner_port;
  report.why = r.why;
  report.start = r.start;
  report.number = r.number;
  report.from_set_block = !doubles_teams && r.from_set_block;
  report.early = r.early;
  // What an early game does to its set is only known when the set record is written: ReportSetEnd.
  const bool set_known = !doubles_teams && !r.early;
  report.set_done = set_known ? r.set_done : 0;
  report.set_winner_seat = set_known ? r.set_winner : -1;
  if (report.kind == GameReport::Kind::Void)
    return report;
  report.detail = r.DetailJson();
  if (!doubles_teams)
  {
    if (r.players != 2)
    {
      report.kind = GameReport::Kind::Void;
      report.why = "ports";
      report.detail.clear();
    }
    return report;
  }
  const auto& teams = *doubles_teams;
  std::array<int, 2> counts{};
  bool valid = teams.size() == 4;
  for (const auto& [seat, team] : teams)
  {
    if (seat < 0 || seat >= 4 || team < 0 || team > 1)
      valid = false;
    else
      ++counts[team];
  }
  valid &= counts[0] == 2 && counts[1] == 2;
  const auto winning = teams.find(r.winner_port);
  unsigned expected = 0;
  if (winning != teams.end())
    for (const auto& [seat, team] : teams)
      if (valid && team == winning->second)
        expected |= 1u << seat;
  if (r.players != 4 || !valid ||
      (report.kind == GameReport::Kind::Win &&
       (winning == teams.end() || r.winning_ports != expected)))
  {
    report.kind = GameReport::Kind::Void;
    report.why = r.players != 4 ? "ports" : "teams";
    report.detail.clear();
  }
  else if (report.kind == GameReport::Kind::Win)
  {
    report.detail.pop_back();
    report.detail += fmt::format(",\"tw\":{}}}", winning->second);
  }
  return report;
}

std::string FinishMessage(const std::string& match, const std::string& winner)
{
  return winner.empty() ?
             fmt::format("{{\"t\":\"finish\",\"matchId\":{},\"void\":true}}", JsonString(match)) :
             fmt::format("{{\"t\":\"finish\",\"matchId\":{},\"winner\":{}}}", JsonString(match),
                         JsonString(winner));
}

bool DecodeDirectPacket(const std::string& payload, int slot, Packet* packet)
{
  Packet decoded;
  if (!DecodePacket(payload, &decoded) || decoded.seat != slot || !decoded.history.empty())
    return false;
  *packet = std::move(decoded);
  return true;
}

struct RelayRoom::Impl
{
  RoomOptions options;
  std::optional<WifiStreaming> wifi;
  std::thread thread;
  std::atomic<bool> stop{false};

  mutable std::mutex mutex;
  RoomState state = RoomState::Connecting;
  std::string status = "Connecting to the service...";
  std::string error_code;
  std::string leave_reason;
  std::string code;
  int seat = -1;
  std::vector<int> my_co_seats;
  std::array<int, MAX_SEATS> local_indices{-1, -1, -1, -1};
  std::array<std::vector<int>, MAX_SEATS> seat_groups;
  std::map<std::string, std::vector<int>> peer_co_slots;
  std::array<std::string, MAX_SEATS> last_co_owner{};
  std::array<std::set<std::string>, MAX_SEATS> former_co_owners{};
  bool co_malformed_logged = false;
  std::map<int, std::string> seat_names;
  int rtt = -1;
  u32 rtt_sequence = 0;
  std::deque<int> recent_rtts;
  std::vector<Packet> inbox;
  std::vector<std::string> inbox_from;
  std::optional<Packet> outgoing;
  std::map<int, std::optional<Packet>> outgoing_seats;

  std::unique_ptr<Common::WebSocket> ws = std::make_unique<Common::WebSocket>();
  std::string room_url;
  decltype(ws) test_held_socket;
  RoomReconnect reconnect;
  RoomReconnectBudget reconnect_budget;
  RoomRejoinFlaps rejoin_flaps;
  bool dropped = false;
  bool initial_seat_retry = false;
  u32 jitter_sequence = 0;
  unsigned resume_sequence = 0;
  unsigned ReconnectJitter()
  {
    if (test_now)
      return 30;
    if (!jitter_sequence)
      jitter_sequence = static_cast<u32>(std::hash<std::string>{}(run)) | 1;
    jitter_sequence ^= jitter_sequence << 13;
    jitter_sequence ^= jitter_sequence >> 17;
    jitter_sequence ^= jitter_sequence << 5;
    return jitter_sequence % 61;
  }
  bool FriendsRecovery() const
  {
    std::lock_guard lock(mutex);
    return options.recovery_enabled && queue == "private" &&
           (queue_known || options.friends_room);
  }
  bool QueueRecoveryLocked() const
  {
    return options.recovery_enabled && queue_known && welcome_recovery &&
           (queue == "casual" || queue == "ranked");
  }
  bool RoomRecoveryLocked() const
  {
    return options.recovery_enabled &&
           ((queue == "private" && (queue_known || options.friends_room)) || QueueRecoveryLocked());
  }
  bool QueueRecovery() const
  {
    std::lock_guard lock(mutex);
    return QueueRecoveryLocked();
  }
  bool RoomRecovery() const
  {
    std::lock_guard lock(mutex);
    return RoomRecoveryLocked();
  }
  unsigned reconnect_close_code = 0;
  std::string reconnect_reason, reconnect_error;
  std::string reconnect_loss, reconnect_old_colo, reconnect_new_colo;
  std::optional<long> reconnect_errno;
  bool reconnect_logged = false;
  struct ReconnectJob
  {
    std::thread thread;
    std::atomic<bool> done{false}, cancel{false};
    decltype(ws) socket;
    std::string error;
    ~ReconnectJob()
    {
      cancel = true;
      if (thread.joinable())
        thread.join();
    }
  };
  std::unique_ptr<ReconnectJob> reconnect_job;
  std::map<std::string, Clock::time_point> direct_inputs;
  std::optional<Clock::time_point> host_away_until;
  std::optional<Clock::time_point> host_hold_until;
  std::string me, host;
  const std::string run = RandomString("abcdefghijklmnopqrstuvwxyz0123456789", 16);
  int revision = -1;
  struct Peer
  {
    int slot = -1;
    std::vector<int> co_slots;
    std::string name;
    bool heard = false;
    bool heard_us = false;
    bool hello_owed = false;  // their hello asked for one of ours ("w"): sent once more
    bool announced = false;
    bool drop_in_host = false;
    bool sent_packet = false;
    std::vector<u8> controls;
    std::vector<u8> queue;
    bool direct = false;
    bool linked = false;
    std::optional<KeyframeInfo> keyframe;
    std::string bye;
    PeerRoomPresence presence;
    bool local_room_away = false;
    bool away_said = false;  // SayLostPeers
    std::optional<Clock::time_point> lost_until;  // a lost player's seat goes then (SayLostPeers)
    u64 link_received = 0;  // what the direct link had from them, and when that last grew
    std::optional<Clock::time_point> link_heard_at;
    bool back_hello_pending = false;
    bool resume_requested = false;
    bool resume_handled = false;
    bool recovering_arrival = false;
    std::string resume_id, handled_resume_id;
    Clock::time_point resume_retry_at{};
    std::chrono::milliseconds resume_backoff{500};
    Clock::time_point resume_handled_until{};
    std::string run;
    std::deque<int> chat_seen;  // the newest chat counters heard on this connection
  };
  std::map<std::string, Peer> peers;
  Clock::time_point last_send{}, last_ping{}, last_hello{};
  std::vector<PeerEvent> events;
  std::map<int, KeyframeInfo> keyframe_offers;
  std::vector<std::pair<int, std::string>> pending_drops;
  std::vector<SyncMessage> pending_sync, sync_inbox;
  u64 sync_sent = 0, sync_received = 0, sync_refused = 0;
  // Chat (3.3 of the chat plan). Under mutex:
  struct ChatLine
  {
    int counter = 0;
    std::string text;
    int chars = 0;
    Clock::time_point at;
    bool test = false;
  };
  std::deque<ChatLine> chat_out;
  bool chat_open = false;
  ChatRate chat_accept;
  // A With Friends room has its own chat in the launcher: nothing is sent or printed here.
  const bool chat_off = LocalRoom();
  // Room thread only:
  std::string chat_why;  // the last "chat-state" said ("" before the first)
  ChatRate chat_pace;
  int chat_n = 0;
  std::map<std::string, ChatRate> chat_rates;  // by peer id: a peer that is reset keeps its count
  int chat_sent = 0, chat_received = 0, chat_stale = 0, chat_dropped = 0;
  // By peer id: when the launcher was told "peer-left" (SayPeerLeft is called twice for a leave).
  std::map<std::string, Clock::time_point> left_told;
  bool hello_late_said = false;  // ORCA_TEST_HELLO_LATE
  // A room that is left ends in the background while the next one opens: only the room that opened
  // last speaks of the chat's state.
  static inline std::mutex s_chat_owner_mutex;
  static inline const Impl* s_chat_owner = nullptr;
  std::vector<std::string> pending_retries;
  std::map<int, std::string> peer_ids;
  std::map<std::string, Clock::time_point> input_holds;
  // Friends' rooms (HoldInputSilence, SayLostPeers): players whose inputs the game has waited for
  // PEER_SILENCE_LIMIT, when each last came back to the room, and when a lost one's seat went.
  std::set<std::string> input_silent;
  std::map<std::string, Clock::time_point> room_back_at, seat_gone_at;
  Clock::time_point room_recovery_until{};
  std::optional<Clock::time_point> public_self_hold_until;
  std::map<std::string, Clock::time_point> public_peer_holds;
  bool public_socket_reachable = false;

  // The room can (`why` "open") or cannot carry chat now. Never called with `mutex` held.
  void ChatState(bool open, const std::string& why)
  {
    {
      std::lock_guard lock(mutex);
      chat_open = open;
    }
    if (chat_why == why || (chat_why.empty() && !open))
      return;
    chat_why = why;
    std::lock_guard lock(s_chat_owner_mutex);
    if (open)
      s_chat_owner = this;
    const bool ours = s_chat_owner == this;
    NOTICE_LOG_FMT(NETPLAY, "Chat: the room is {} ({} line(s) sent, {} received so far){}", why,
                   chat_sent, chat_received,
                   ours ? "" : "; a newer room is open: the launcher is not told");
    if (ours)
    {
      Orca::Status::Ui("chat-state", picojson::value(picojson::object{
                                         {"open", picojson::value(open)},
                                         {"why", picojson::value(why)}}).serialize());
    }
  }

  static void ChatAnswer(const ChatLine& line, bool ok, const std::string& why)
  {
    if (line.test)
      return;
    Orca::Status::Ui("chat-sent",
                     picojson::value(picojson::object{
                         {"c", picojson::value(static_cast<double>(line.counter))},
                         {"ok", picojson::value(ok)},
                         {"why", picojson::value(why)}}).serialize());
  }

  // At the top of each Tick: at most one line goes out, only while the room's socket is open and a
  // player who has heard from us is there (the relay keeps nothing for one who is not).
  void TickChat(Clock::time_point now)
  {
    if (chat_off)
      return;
    const bool ended = State() == RoomState::Ended;
    const bool open = !ended && welcomed_at && !reconnect.since && (test_now || ws->IsOpen());
    if (open)
      ChatState(true, "open");
    else
      ChatState(false, ended ? "closed" : "reconnecting");
    const bool heard = open && std::ranges::any_of(peers, [](const auto& entry) {
      const Peer& peer = entry.second;
      return peer.announced && peer.heard_us && !peer.presence.away_since &&
             !peer.presence.suspended;
    });
    std::vector<ChatLine> stale;
    std::optional<ChatLine> line;
    {
      std::lock_guard lock(mutex);
      while (!chat_out.empty() && now - chat_out.front().at >= CHAT_STALE)
      {
        stale.push_back(std::move(chat_out.front()));
        chat_out.pop_front();
      }
      if (heard && !chat_out.empty() &&
          (chat_out.front().test || chat_pace.Allow(now, CHAT_SEND_WINDOW)))
      {
        line = std::move(chat_out.front());
        chat_out.pop_front();
      }
    }
    for (const ChatLine& old : stale)
    {
      ++chat_stale;
      NOTICE_LOG_FMT(NETPLAY, "Chat: a line of {} character(s) was dropped: it waited {} s and "
                              "could not be sent (room open {}, a player who hears us {})",
                     old.chars, CHAT_STALE.count(), open ? 1 : 0, heard ? 1 : 0);
      ChatAnswer(old, false, "stale");
    }
    if (!line)
      return;
    picojson::object d;
    d["k"] = picojson::value("chat");
    d["v"] = picojson::value(1.0);
    d["n"] = picojson::value(static_cast<double>(chat_n + 1));
    d["m"] = picojson::value(line->text);
    picojson::object message;
    message["t"] = picojson::value("msg");
    message["d"] = picojson::value(d);
    if (!SendJson(message))
    {
      NOTICE_LOG_FMT(NETPLAY, "Chat: line {} was not taken by the socket; it is kept for another try",
                     chat_n + 1);
      std::lock_guard lock(mutex);
      chat_out.push_front(std::move(*line));
      return;
    }
    ++chat_n;
    ++chat_sent;
    NOTICE_LOG_FMT(NETPLAY, "Chat: line {} sent: {} character(s), waited {} ms{}", chat_n,
                   line->chars,
                   std::chrono::duration_cast<std::chrono::milliseconds>(now - line->at).count(),
                   line->test ? " (TEST line)" : "");
    ChatAnswer(*line, true, "");
  }

  // The room thread leaves its loop: what still waits is answered.
  void ChatClosed()
  {
    if (chat_off)
      return;
    ChatState(false, "closed");
    std::deque<ChatLine> left;
    {
      std::lock_guard lock(mutex);
      left.swap(chat_out);
    }
    for (const ChatLine& line : left)
      ChatAnswer(line, false, "no-room");
    NOTICE_LOG_FMT(NETPLAY, "Chat: totals of this room: {} sent, {} received, {} received but "
                            "dropped, {} too old to send, {} still waiting at the end",
                   chat_sent, chat_received, chat_dropped, chat_stale, left.size());
  }

  // Another player's line. Touches no game state: not sent_packet, not the inbox.
  void OnChat(const std::string& id, Peer& peer, const picojson::object& d)
  {
    if (chat_off)
      return;
    const auto drop = [&](std::string_view why, size_t bytes) {
      if (++chat_dropped <= 20)
      {
        NOTICE_LOG_FMT(NETPLAY, "Chat: a line from seat {} was dropped: {} ({} bytes; {} dropped so "
                                "far{})",
                       peer.slot + 1, why, bytes, chat_dropped,
                       chat_dropped == 20 ? "; no more is said of them" : "");
      }
    };
    const auto m = d.find("m");
    const auto n = Int(d, "n", 1, MAX_FRAME);
    if (m == d.end() || !m->second.is<std::string>() || !n)
      return drop("no text or no counter", 0);
    const std::string& raw = m->second.get<std::string>();
    if (!peer.announced)
      return drop("the player has not been announced yet", raw.size());
    if (raw.size() > CHAT_MAX_RAW)
      return drop("too long", raw.size());
    if (std::ranges::find(peer.chat_seen, *n) != peer.chat_seen.end())
      return drop("a repeated counter", raw.size());
    peer.chat_seen.push_back(*n);
    if (peer.chat_seen.size() > CHAT_REPEATS_KEPT)
      peer.chat_seen.pop_front();
    const ChatText text = CleanChatText(raw);
    if (!text.valid || text.text.empty())
      return drop("not text", raw.size());
    if (text.chars > CHAT_MAX_CHARS || text.text.size() > CHAT_MAX_BYTES)
      return drop("too long", raw.size());
    if (!chat_rates[id].Allow(Now()))
      return drop("too fast", raw.size());
    ++chat_received;
    NOTICE_LOG_FMT(NETPLAY, "Chat: line {} received from seat {}: {} character(s)", *n,
                   peer.slot + 1, text.chars);
    ChatText name = CleanChatText(peer.name.substr(0, 256));
    if (!name.valid || name.text.empty() || name.chars > 64)
      name.text = fmt::format("Player {}", peer.slot + 1);
    Orca::Status::Ui("chat", picojson::value(picojson::object{
                                 {"slot", picojson::value(static_cast<double>(peer.slot))},
                                 {"name", picojson::value(name.text)},
                                 {"m", picojson::value(text.text)},
                                 {"n", picojson::value(static_cast<double>(*n))}}).serialize());
  }

  bool PublicHoldAliveLocked(std::optional<Clock::time_point> deadline,
                            Clock::time_point now) const
  {
    return deadline && now < *deadline +
        (public_socket_reachable ? ROOM_VERDICT_GRACE : std::chrono::seconds(0));
  }

  std::optional<Clock::time_point> PeerDeadlineLocked(const std::string& id) const
  {
    const auto hold = public_peer_holds.find(id);
    return hold == public_peer_holds.end() ? std::nullopt : std::optional(hold->second);
  }

  std::optional<Clock::time_point> WaitingDeadlineLocked() const
  {
    if (public_self_hold_until)
      return public_self_hold_until;
    if (!public_peer_holds.empty())
      return public_peer_holds.begin()->second;
    return std::nullopt;
  }

  std::optional<Clock::time_point> PublicDeadline() const
  {
    std::lock_guard lock(mutex);
    return QueueRecoveryLocked() ? public_self_hold_until : std::nullopt;
  }

  void ReconcilePublicHold(const picojson::object& message, const std::string& peer = {},
                           bool fresh = false)
  {
    std::lock_guard lock(mutex);
    if (!QueueRecoveryLocked() || set_done || set_over)
      return;
    const auto ms = Int(message, "hold_ms", 0, std::numeric_limits<int>::max());
    if (peer.empty())
    {
      if (ms || !public_self_hold_until)
        public_self_hold_until = Now() + (ms ? std::chrono::milliseconds(*ms) : ROOM_HOLD);
      return;
    }
    auto [hold, inserted] = public_peer_holds.try_emplace(peer, Now() + ROOM_HOLD);
    if (ms || fresh)
      hold->second = Now() + (ms ? std::chrono::milliseconds(*ms) : ROOM_HOLD);
    input_holds[peer] = hold->second;
    if (peer == host)
    {
      host_away_until = hold->second;
      host_hold_until = hold->second;
    }
  }
  std::vector<std::string> pending_room_notices;
  std::array<int, MAX_SEATS> input_through{-1, -1, -1, -1};
  std::optional<std::pair<std::vector<KeyframeInfo::Name>, int>> pending_names;
  bool holding = false;
  bool holding_for_fight = false;
  bool hold_told = true;
  bool joining = false;
  bool role_known = false;
  std::atomic<bool> offer_now{false};
  picojson::array room_participants, room_players;
  const u64 generation = ++s_room_generation;
  std::optional<Clock::time_point> welcomed_at;
  bool host_seen = false;
  bool hello_sent = false;
  std::atomic<bool> page_add_before_welcome{false};
  bool co_hello_pending = false;
  bool session_active = false;
  bool local_add_pending = false;
  std::optional<Clock::time_point> co_wait_until;
  bool co_wait_expired = false;
  std::atomic<bool> inherited_co_cleanup{false};
  std::set<std::string> co_removals;
  Clock::time_point last_heard{};

  bool bridged = false;
  bool stdio = false;
  u64 push_token = 0;
  std::string bridge_url, bridge_token;
  std::string site, dev_player, keyframes_url;
  std::string current_ticket;
  picojson::object ticket_lobby;
  Clock::time_point ticket_minted{};
  std::thread bridge_thread, events_thread;
  std::atomic<bool> bridge_done{false};
  std::mutex bridge_mutex;
  std::condition_variable bridge_wake;
  std::optional<std::string> bridge_pending;
  bool mirror_dirty = true;
  std::optional<bool> mirror_co_cap;
  std::string last_published;
  bool mirror_closed = false;
  std::atomic<bool> leave_requested{false};
  std::atomic<bool> test_drop{false};
  std::vector<picojson::object> page_commands;

  std::string queue = "private";
  bool queue_known = false;
  bool welcome_recovery = false;
  bool ticket_tourney = false;
  bool probe_room = false;
  std::atomic<bool> probe_stopped{false};
  std::optional<Clock::time_point> probe_started;
  std::array<std::string, 6> probe_nonces{};
  size_t probe_count = 0;
  bool stay = false;
  bool doubles = false;
  std::map<int, int> seat_teams;
  std::map<int, int> ranked_seen_teams;
  std::map<int, int> match_teams;
  bool teams_ignored = false;
  bool teams_notice = false;
  bool ranked_doubles_refused = false;
  int room_size = MAX_SEATS;
  std::string match_id;
  std::string last_match_id;
  // The replay id and link the room reserved for its next game (under `mutex`; "" when none).
  std::string replay_id, replay_link;
  // The id `replay_id` replaced, the last time a different, non-empty one was replaced (under
  // `mutex`; "" when none was). Once a game's replay is stored this is that game's id.
  std::string replay_id_before;
  std::optional<Clock::time_point> rejoin_verdict_until;
  bool set_done = false;
  bool set_over = false;
  bool opponent_plugged = false;
  struct HeldReport
  {
    GameReport report;
    Clock::time_point at;
    bool game_start = false;
    bool set_end = false;  // RelayRoom::ReportSetEnd: only start, set_done and set_winner_seat count
  };
  std::deque<HeldReport> reports;
  std::deque<std::string> replay_texts;
  size_t replay_text_bytes = 0;
  bool replay_dropped = false;
  // The live feed's blocks ("fd" messages), its own queue: sent in order, kept on a failed send.
  // All under `mutex`.
  struct FeedText
  {
    std::string text;
    u32 tag = 0;
    size_t block_bytes = 0;
    bool again = false;  // put back by RequeueFeed: it went out once on a socket that was lost
    u64 feed2 = 0;       // v2: the serial of the Feed2 it belongs to (0: a legacy block)
  };
  // ---- Live feed, protocol v2 (spectator slice build A; plan section 2.7) ----
  // What the server's welcome / roster said: "feed":{"v":2,"accept":true|false,"quiet":5}.
  std::atomic<int> feed_v{0};
  std::atomic<bool> feed_accept{false};
  // Room thread: accept was last seen false while a feed was open (logged on each change).
  bool feed2_noaccept_said = false;
  int feed_quiet = 0;
  int feed_said = -1;             // the last state logged (L2.4): -1 none, 0 says nothing, 1/2
  bool feed_hello_sent = false;   // P0 went out on this socket
  // Room thread, from the same "feed" object (plan 2, section 2.1). elect 1: the server picks the
  // sender, every seat waits. hash 60 / chks 15: hashes in the notes / CHKS blocks are wanted.
  int feed_elect = 0;
  int feed_hash = 0;
  int feed_chks = 0;
  // ACCOUNTS-HOOK W2 begin (accounts and friends, 2026-12-24)
  // Room thread, from the same "feed" object: "unlisted":1 is a server that can hide a game from
  // the Spectate list and still let it be watched by link. A server without it only knows "off".
  bool feed_unlisted = false;
  // ACCOUNTS-HOOK W2 end
  std::optional<Clock::time_point> feed_lag_until;  // ORCA_TEST_FEED_LAGQ: nothing is sent until then
  // The struggle rules (plan 2, section 2.15), one per game. Room thread only; it reads the
  // session's totals and never changes anything the game uses.
  struct FeedHealth
  {
    struct Sample
    {
      Clock::time_point at;
      u64 late = 0, rollbacks = 0, rerun = 0;
    };
    std::optional<Clock::time_point> first_record;
    bool closed = false;
    Orca::UX::ReplayCapture::HealthCounts last;
    // Since the game's first record. late = hitches + stalls (load hitches are not counted).
    u64 late = 0, rollbacks = 0, rerun = 0;
    std::deque<Sample> samples;  // half a second apart, the oldest 2 s back
    Clock::time_point looked{};
    bool based = false;
    double base_late = 0, base_depth = 1.0;
    double window_late = 0, window_depth = 0;
    u64 window_rollbacks = 0;
    std::string st = "base";
    int p = 0;
    bool futile = false;
    bool trouble = false;
    bool trouble_sending = false;  // the newest trouble began within 2 s of this seat's last block
    std::string trouble_why;
    std::optional<Clock::time_point> clean_since, paused_at, backlog_since, order_at, lone_until;
    std::optional<Clock::time_point> deep_since;  // the 2 s window has been too deep since then
    int deep_blips = 0;                           // times that ended before it counted
    bool pause_counted = false;
    bool backlog_spared_said = false;
    // The byte bucket.
    double bucket = 2048;
    std::optional<Clock::time_point> bucket_at;
    int slow_said = -1;
    Clock::time_point held_said{}, window_said{};
    u64 wire_bytes = 0;
    double worst_late = 0, worst_depth = 0;
    size_t most_q = 0;
    std::optional<Clock::time_point> fake_since;  // ORCA_TEST_FEED_STRUGGLE
    bool fake_over = false;
  };
  // One v2 feed of this game (the open one, and the last ended one). Room thread only.
  struct Feed2
  {
    u64 serial = 0;
    std::string u;
    int n = 0;
    std::string key;
    std::vector<u8> head;
    std::string role;        // "send" | "standby" | "off"
    std::string off_why;
    int next = 0;            // the next record this seat puts on the wire
    int high = 0;            // the most records ever put on the wire
    int have = 0;
    bool head_sent = false;  // on this socket
    bool await_order = false;  // after a socket replace: no RECS until the server orders
    bool endf_sent = false;
    bool ended = false;
    bool gone = false;       // the shadow is no longer held
    bool off_noted = false;
    bool order_fresh = false;  // the next RECS are the first after an order (L2.6)
    int order_from = -1;       // the last order's `from` (-1: no order yet)
    Clock::time_point last_block{};
    Clock::time_point last_note{};
    Clock::time_point ended_at{};
    Clock::time_point touched{};     // the end or the last order: served 20 s past it
    std::optional<Clock::time_point> deep_since;
    FeedHealth health;
    int chks_step = 0;         // hash steps whose CHKS went out
    int hk = 0, hh = 0;        // the shadow's newest whole step (ReplayCapture's FeedShadowView)
    std::string hi, hs;
    std::string noted_st;      // what the last note said
    bool ordered = false;      // the server gave this feed an order
    bool no_order_said = false;
    Clock::time_point head_at{};
    std::optional<Clock::time_point> muted_since;
    bool mute_over = false;
    u64 notes = 0;
    u64 blocks = 0;
    u64 records = 0;
  };
  std::optional<Feed2> feed2, feed2_last;
  u64 feed2_serial = 0;
  struct Feed2In
  {
    std::string u;
    int n = 0;
    std::string key;
    std::vector<u8> head;
  };
  std::deque<Feed2In> feed2_in;                       // under `mutex` (FeedOpen, game thread)
  std::atomic<bool> feed2_poke{false};                // FeedClosed: look at the shadow now
  std::deque<FeedText> feed_texts;
  size_t feed_text_bytes = 0;
  bool feed_dropped = false;  // this feed passed the queue cap; the next HEAD clears it
  bool feed_deep_logged = false;
  u64 feed_number = 0;       // HEAD blocks queued
  u64 feed_queued = 0;       // blocks queued for this feed
  u64 feed_sent = 0;         // blocks of the feed being sent that went out
  u64 feed_sent_bytes = 0;   // their message characters
  u64 feed_sent_number = 0;  // HEAD blocks sent
  u64 feed_total_sent = 0;
  u64 feed_total_bytes = 0;
  u64 feed_send_failures = 0;
  Clock::time_point feed_failure_logged{};
  Clock::time_point feed_retry_at{};
  // The blocks of the feed being sent that went out, its HEAD first: a socket takes a text and
  // can still lose it, so RequeueFeed puts them back when the room socket is replaced. Released
  // at the next HEAD sent. Under `mutex`; only the room thread touches them.
  static constexpr size_t FEED_KEEP_CAP = 2u << 20;
  std::deque<FeedText> feed_kept;
  size_t feed_kept_bytes = 0;
  bool feed_kept_over = false;   // this feed passed FEED_KEEP_CAP: released, can't go out again
  bool feed_sent_ended = false;  // the ENDF of the feed being sent went out
  size_t feed_again_bytes = 0;   // characters in feed_texts that RequeueFeed put back
  u64 feed_requeues = 0;
  std::deque<std::string> replay_packed;
  Clock::time_point packed_sent{};
  bool desync_pending = false;
  int known_games = 0;
  bool fault_pending = false;
  bool stall_pending = false;
  std::optional<Clock::time_point> alive_wanted;
  std::optional<Clock::time_point> alive_sent;
  std::string last_finish;
  std::optional<Clock::time_point> finish_retry_at;
  int finish_retries = 0;
  struct LobbyParticipant
  {
    std::string id, connection;
    int slot = -1;
  };
  std::vector<LobbyParticipant> lobby_participants;
  std::vector<LobbyParticipant> match_participants;
  bool someone_away = false;
  std::optional<Clock::time_point> begin_sent;
  int begin_tries = 0;
  std::optional<Clock::time_point> begin_retry_at;
  int ranked_sent = 0;
  int casual_sent = 0;
  int casual_results = 0;
  int casual_mine = 0, casual_theirs = 0;
  SetTally tally;
  bool finish_sent = false;
  bool stall_claimed = false;  // that "finish" is only this game's claim of a stalled set
  std::set<std::string> verdicts_seen;
  std::map<std::string, std::string> void_why;
  std::map<std::string, std::string> sent_detail;
  std::map<std::string, int> game_numbers;
  struct SetEnd
  {
    int done = 0;
    std::string winner;
  };
  std::map<std::string, SetEnd> set_ends;
  std::set<std::string> block_ids;
  // Ranked games reported at game set whose results screen has not come yet, and the end of the set
  // the room's own tally found in such a game's verdict. The "finish" waits for ReportSetEnd.
  std::set<std::string> early_waiting;
  std::map<std::string, SetTally::End> held_ends;
  std::set<int> starts_sent;
  std::set<int> reports_sent;
  struct PendingReport
  {
    std::string match, id, text;
    std::optional<Clock::time_point> retry;
  };
  std::vector<PendingReport> report_outbox;
  std::optional<picojson::object> pending_ranked_final;
  bool pending_ranked_final_held = false;

  std::optional<DirectOptions> direct_options = DirectOptionsFromEnv();
  const std::unique_ptr<DirectLink> direct =
      direct_options ? std::make_unique<DirectLink>() : nullptr;
  bool direct_started = false;
  std::optional<bool> direct_on;
  bool ticket_direct = true;
  Clock::time_point direct_summary_at{};
  DirectSummary direct_summary;
  IceConfig ice;
  Clock::time_point ice_minted = Clock::now();
  Clock::time_point direct_sent_at{};
  int direct_sent_newest = -1;
  std::array<Clock::time_point, MAX_SEATS> direct_seat_sent_at{};
  std::array<int, MAX_SEATS> direct_seat_sent_newest{-1, -1, -1, -1};
  bool direct_malformed_logged = false;

  struct ProbeReceipt
  {
    Clock::time_point received;
    std::chrono::microseconds read_gap{};
    std::chrono::microseconds read_time{};
    std::string prefix;
  };

  struct Held
  {
    Clock::time_point due;
    std::string text;
    std::optional<ProbeReceipt> probe = std::nullopt;
  };
  std::optional<int> net_delay = TestNetDelayMs();
  int net_jitter = TestNetJitterMs();
  u32 net_count = 0;
  std::deque<Held> held_out, held_in;
  std::optional<TestNetSpikes> net_spikes = TestNetSpikesConfig();
  const Clock::time_point net_opened = Clock::now();
  const std::optional<TestBlackout> blackout = TestBlackoutConfig();
  bool blackout_started = false;
  std::optional<Clock::time_point> blackout_opened;
  bool RoomBlackedOut() const
  {
    return blackout_started && blackout && blackout_opened &&
           blackout->RoomBlocked(Clock::now() - *blackout_opened);
  }
  Clock::time_point spike_from = net_opened;
  Clock::time_point spike_to = net_opened;
  u32 spike_count = 0;
  std::optional<TestNetUplink> net_uplink = TestNetUplinkConfig();
  u32 uplink_count = 0;

  Clock::time_point RadioFree(Clock::time_point now)
  {
    if (!net_spikes)
      return now;
    const auto draw = [this](int lo, int hi) {
      const u32 x = ++spike_count * 2246822519u ^ 0x9e3779b9u;
      return lo + static_cast<int>((x ^ (x >> 15)) % static_cast<u32>(hi - lo + 1));
    };
    const auto gap = [&] {
      if (!net_spikes->poisson)
        return draw(net_spikes->gap_min_ms, net_spikes->gap_max_ms);
      const double u = (draw(0, (1 << 24) - 1) + 1) / static_cast<double>(1 << 24);
      return static_cast<int>(std::lround(-std::log(u) * net_spikes->gap_min_ms));
    };
    while (spike_to <= now)
    {
      spike_from = spike_to + std::chrono::milliseconds(gap());
      spike_to = spike_from + std::chrono::milliseconds(draw(net_spikes->length_min_ms,
                                                             net_spikes->length_max_ms));
    }
    const auto since = std::chrono::duration_cast<std::chrono::seconds>(spike_from - net_opened);
    if (now < spike_from || since.count() < net_spikes->from_s || since.count() >= net_spikes->to_s)
      return now;
    return spike_to;
  }

  Clock::time_point HoldUntil(const std::deque<Held>& line)
  {
    const auto now = Now();
    const u32 extra = net_jitter ? (++net_count * 2654435761u) % static_cast<u32>(net_jitter + 1) : 0;
    auto due = RadioFree(now) + std::chrono::milliseconds(*net_delay + static_cast<int>(extra));
    const auto since = std::chrono::duration_cast<std::chrono::seconds>(now - net_opened).count();
    if (&line == &held_out && net_uplink && since >= net_uplink->from_s && since < net_uplink->to_s)
    {
      const u32 x = ++uplink_count * 2246822519u ^ 0x85ebca6bu;
      const u32 more = (x ^ (x >> 13)) % static_cast<u32>(net_uplink->jitter_ms + 1);
      due += std::chrono::milliseconds(net_uplink->delay_ms + static_cast<int>(more));
    }
    return line.empty() ? due : std::max(due, line.back().due);
  }

  std::optional<Clock::time_point> test_now;
  std::vector<std::string> test_sent;
  unsigned test_send_failures = 0;
  std::vector<std::string> test_notices;
  std::vector<std::string> test_results;
  unsigned test_mirror_serializations = 0;
  std::vector<std::string> test_probe_lines;
  Clock::time_point Now() const { return test_now.value_or(Clock::now()); }

  explicit Impl(RoomOptions room_options, bool start_thread = true) : options(std::move(room_options))
  {
    if (Common::OfflineReplay())
    {
      End("network off for file replay", "network");
      return;
    }
    joining = options.joining;
    site = Env("ORCA_SITE");
    while (site.ends_with("/"))
      site.pop_back();
    if (start_thread)
    {
      wifi.emplace();
      thread = std::thread([this] { Run(); });
    }
  }

  ~Impl()
  {
    stop = true;
    if (thread.joinable())
      thread.join();
    Orca::Bridge::ClearPushHandler(std::exchange(push_token, 0));
    if (direct)
      direct->Stop();
  }

  RoomState State() const
  {
    std::lock_guard lock(mutex);
    return state;
  }

  void SetStatus(std::string line)
  {
    NOTICE_LOG_FMT(NETPLAY, "Orca room: {}", line);
    std::lock_guard lock(mutex);
    status = std::move(line);
  }

  static constexpr const char* LOST_MATCH =
      "Lost the connection to the match. Press Play to look for a new one.";

  void EndRecovery(const std::string& why, const std::string& app_code = "network")
  {
    if (QueueRecovery())
      End(LOST_MATCH, "network");
    else
      End(why, app_code);
  }

  void EndExpiredHold(const std::string& why)
  {
    bool settled;
    {
      std::lock_guard lock(mutex);
      settled = rejoin_verdict_until.has_value();
    }
    if (settled)
      End("The match is over", "match-over");
    else
      EndRecovery(why);
  }

  void End(std::string why, std::string app_code = "network")
  {
    probe_stopped = true;
    if (QueueRecovery())
    {
      RoomNotice("room-leave self ended " + (app_code.empty() ? "left" : app_code));
      Orca::UX::SetEnd::Current().RoomHold(std::nullopt);
    }
    if (reconnect.since)
      ReconnectOutcome(why, false);
    NOTICE_LOG_FMT(NETPLAY, "Orca room ended: {}", why);
    std::lock_guard lock(mutex);
    if (state == RoomState::Ended)
      return;
    if (QueueRecoveryLocked())
    {
      reconnect = {};
      if (reconnect_job)
        reconnect_job->cancel = true;
      input_holds.clear();
      report_outbox.clear();
      room_recovery_until = {};
      public_self_hold_until.reset();
      public_peer_holds.clear();
      rejoin_verdict_until.reset();
      host_away_until.reset();
      host_hold_until.reset();
    }
    state = RoomState::Ended;
    status = std::move(why);
    error_code = std::move(app_code);
  }

  void LogProbe(const ProbeReceipt& probe, std::chrono::microseconds write_time,
                std::string_view result)
  {
    const auto elapsed = write_time.count() < 0 ? -1 :
        std::chrono::duration_cast<std::chrono::microseconds>(Now() - probe.received).count();
    const std::string line = fmt::format(
        "orca probe n={} recv→ack {} us write-flush {} us read-gap {} us read {} us result={}",
        probe.prefix, elapsed, write_time.count(), probe.read_gap.count(), probe.read_time.count(),
        result);
    if (test_now)
      test_probe_lines.push_back(line);
    NOTICE_LOG_FMT(NETPLAY, "{}", line);
  }

  bool WriteText(const std::string& text, std::chrono::milliseconds timeout,
                 const std::optional<ProbeReceipt>& probe = std::nullopt)
  {
    const auto start = probe ? Now() : Clock::time_point{};
    bool sent;
    if (test_now)
    {
      test_sent.push_back(text);
      sent = true;
    }
    else
    {
      sent = ws->SendText(text, timeout);
    }
    if (probe)
      LogProbe(*probe, std::chrono::duration_cast<std::chrono::microseconds>(Now() - start),
               sent ? "sent" : "send-failed");
    if (!sent)
      NOTICE_LOG_FMT(NETPLAY, "Orca room: send failed: {}", ws->Error());
    return sent;
  }

  bool SendJson(const picojson::object& message,
                std::chrono::milliseconds timeout = std::chrono::seconds(2), bool held = true,
                const std::optional<ProbeReceipt>& probe = std::nullopt)
  {
    const std::string text = picojson::value(message).serialize();
    if (held && net_delay)
    {
      held_out.push_back({HoldUntil(held_out), text, probe});
      return true;
    }
    return WriteText(text, timeout, probe);
  }

  std::optional<int> TicketLocalSeats() const
  {
    std::lock_guard lock(mutex);
    if ((queue_known && queue == "ranked" && doubles) || options.mode.ends_with("-2v2-ranked"))
      return std::nullopt;
    if (!my_co_seats.empty() || (local_add_pending && !inherited_co_cleanup))
      return 2;
    const bool allowed = Orca::Status::Cap("coseats") && Env("ORCA_COSEATS") != "0" &&
                         !ticket_tourney && (!queue_known || queue == "private" ||
                                            (queue == "casual" && doubles));
    return allowed && page_add_before_welcome ? 2 : 1;
  }

  bool Ticket(std::string* url, std::string* ticket)
  {
    picojson::object lobby;
    lobby["version"] = picojson::value(1.0);
    lobby["minPlayers"] = picojson::value(2.0);
    lobby["maxLocalPlayers"] = picojson::value(2.0);
    lobby["compatibility"] = picojson::value(options.compatibility);

    const std::string bridge = Env("SUBSPACE_BRIDGE"), token = Env("SUBSPACE_TOKEN");
    const bool local = LocalRoom();
    const std::string dev = local ? "local" : Env("ORCA_TEST_DEV_GAME");
    stdio = !local && Orca::Bridge::Enabled();
    const bool use_bridge = !local && (stdio || (!bridge.empty() && !token.empty()));
    if (!use_bridge && dev.empty())
    {
      End("Start online games from Subspace's NetPlay window");
      return false;
    }
    if (!use_bridge && site.empty())
    {
      End("No online service is configured (set ORCA_SITE)");
      return false;
    }
    if (local && !site.starts_with("http://127.0.0.1:") && !site.starts_with("http://localhost:"))
    {
      End("Start online games from Subspace's NetPlay window");
      return false;
    }
    if (use_bridge && !stdio && !LoopbackBridge(bridge))
    {
      End("Invalid desktop app bridge address");
      return false;
    }
    if (use_bridge)
    {
      bridged = true;
      if (!stdio)
      {
        bridge_url = bridge.ends_with("/") ? bridge.substr(0, bridge.size() - 1) : bridge;
        bridge_token = token;
      }
    }

    Common::HttpRequest http(TICKET_TIMEOUT, [this](s64, s64, s64, s64) { return !stop.load(); });
    const auto post = [&](const std::string& target, const picojson::object& body,
                          const Common::HttpRequest::Headers& headers,
                          picojson::object* result) -> bool {
      Common::HttpRequest::Response response;
      std::optional<picojson::object> answer;
      for (int attempt = 1; attempt <= TICKET_TRIES && !stop; ++attempt)
      {
        const auto start = Clock::now();
        if (stdio)
        {
          answer = Orca::Bridge::Request(body, TICKET_TIMEOUT, [this] { return stop.load(); });
          if (answer)
            break;
        }
        else
        {
          response = http.Post(target, picojson::value(body).serialize(), headers,
                               Common::HttpRequest::AllowedReturnCodes::All);
          if (response)
            break;
        }
        NOTICE_LOG_FMT(
            NETPLAY, "Orca room: no reply from {} in {} ms (HTTP {}, try {} of {})",
            stdio ? "the app" : target,
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count(),
            http.GetLastResponseCode(), attempt, TICKET_TRIES);
        const auto until = Clock::now() + std::chrono::seconds(1);
        while (attempt < TICKET_TRIES && !stop && Clock::now() < until)
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      if (!response && !answer)
      {
        End(stop ? "You left the room" : "The service did not respond", stop ? "" : "network");
        return false;
      }
      picojson::value json;
      if (answer)
      {
        json = picojson::value(std::move(*answer));
      }
      else if (!Json::ParseJson(std::string(response->begin(), response->end()), &json) ||
               !json.is<picojson::object>())
      {
        End(fmt::format("The service sent an unreadable reply (HTTP {})", http.GetLastResponseCode()));
        return false;
      }
      picojson::object o = json.get<picojson::object>();
      if (use_bridge)
      {
        if (!o.count("ok") || !o["ok"].evaluate_as_boolean() ||
            !o["result"].is<picojson::object>())
        {
          End(Str(o, "error").empty() ? "The desktop app refused the request" : Str(o, "error"));
          return false;
        }
        picojson::object unwrapped = o["result"].get<picojson::object>();
        o = std::move(unwrapped);
      }
      else if (http.GetLastResponseCode() != 200)
      {
        End(Str(o, "error").empty() ? "The service refused the ticket" : Str(o, "error"));
        return false;
      }
      *result = std::move(o);
      return true;
    };

    std::string room = options.room_code;
    if (room.empty())
      room = Env("ORCA_TEST_ROOM");
    picojson::object reply;
    if (use_bridge)
    {
      const Common::HttpRequest::Headers headers{{"Authorization", "Bearer " + token},
                                                 {"Content-Type", "application/json"}};
      if (room.empty() && options.ask_app_for_room)
      {
        picojson::object hello;
        hello["type"] = picojson::value("hello");
        if (HarnessInputActive())
          hello["harness"] = picojson::value(true);
        if (!post(bridge + "/sdk", hello, headers, &reply))
          return false;
        room = Str(reply, "room");
        if (!room.empty())
          joining = true;
      }
      if (room.empty())
        room = RandomString(CODE_ALPHABET, 8);
      if (!ValidCode(room))
      {
        End("Room codes are 6 to 12 lowercase letters and digits");
        return false;
      }
      picojson::object request;
      request["type"] = picojson::value("mpTicket");
      request["players"] = picojson::value(static_cast<double>(MAX_SEATS));
      request["mode"] = picojson::value(options.mode);
      if (const auto seats = TicketLocalSeats())
        request["ls"] = picojson::value(static_cast<double>(*seats));
      request["ranked"] = picojson::value(false);
      request["room"] = picojson::value(room);
      request["lobby"] = picojson::value(lobby);
      if (!post(bridge + "/sdk", request, headers, &reply))
        return false;
    }
    else
    {
      if (room.empty())
        room = RandomString(CODE_ALPHABET, 8);
      if (!ValidCode(room))
      {
        End("Room codes are 6 to 12 lowercase letters and digits");
        return false;
      }
      std::string player = Env("ORCA_TEST_PLAYER");
      if (player.empty())
        player = "orca-" + RandomString("abcdefghijklmnopqrstuvwxyz0123456789", 15);
      dev_player = player;
      picojson::object request;
      request["dev"] = picojson::value(dev);
      request["player_id"] = picojson::value(player);
      request["name"] = picojson::value(options.player_name);
      request["players"] = picojson::value(static_cast<double>(MAX_SEATS));
      request["mode"] = picojson::value(options.mode);
      if (const auto seats = TicketLocalSeats())
        request["ls"] = picojson::value(static_cast<double>(*seats));
      request["room"] = picojson::value(room);
      request["lobby"] = picojson::value(lobby);
      if (!post(site + "/api/multiplayer/ticket", request, {{"Content-Type", "application/json"}},
                &reply))
      {
        return false;
      }
    }
    *url = Str(reply, "url");
    *ticket = Str(reply, "ticket");
    if (url->empty() || ticket->empty() || !AcceptableRoomUrl(*url))
    {
      End("The service sent no usable room ticket");
      return false;
    }
    keyframes_url = KeyframesUrl(Str(reply, "keyframes"));
    std::lock_guard lock(mutex);
    mirror_dirty = true;
    code = room;
    ticket_tourney = Int(reply, "tourney", 1, 1).has_value();
    ticket_lobby = lobby;
    if (const auto original = reply.find("lobby");
        original != reply.end() && original->second.is<picojson::object>())
      ticket_lobby = original->second.get<picojson::object>();
    else if (ticket_tourney)
      ticket_lobby["maxLocalPlayers"] = picojson::value(1.0);
    current_ticket = *ticket;
    ticket_minted = Now();
    role_known = true;
    if (const auto it = reply.find("ice"); it != reply.end())
      ParseIce(it->second, &ice);
    ice_minted = Clock::now();
    ticket_direct = TicketAllowsDirect(reply);
    return true;
  }

  std::string KeyframesUrl(const std::string& named) const
  {
    if (!named.empty() && named.starts_with(site + "/"))
      return named.ends_with("/") ? named.substr(0, named.size() - 1) : named;
    return site + "/api/orca/keyframes";
  }

  bool FreshTicket(bool fresh, std::string* ticket, std::string* store_url, std::string* error,
                   const std::atomic<bool>* cancel = nullptr,
                   std::optional<Clock::time_point> deadline = std::nullopt)
  {
    if (Common::OfflineReplay())
    {
      *error = "network off for file replay";
      return false;
    }
    std::string room;
    picojson::object lobby;
    {
      std::lock_guard lock(mutex);
      if (!role_known)
      {
        *error = "the room has no ticket yet";
        return false;
      }
      room = code;
      lobby = ticket_lobby;
      if (!fresh && !current_ticket.empty() &&
          (!deadline || Now() - ticket_minted < std::chrono::seconds(240)))
      {
        *ticket = current_ticket;
        *store_url = keyframes_url + "/" + room;
        return true;
      }
    }
    picojson::object request;
    request["players"] = picojson::value(static_cast<double>(MAX_SEATS));
    request["mode"] = picojson::value(options.mode);
    if (const auto seats = TicketLocalSeats())
      request["ls"] = picojson::value(static_cast<double>(*seats));
    request["room"] = picojson::value(room);
    request["lobby"] = picojson::value(lobby);
    const auto mint_cap = deadline ?
        std::min(std::chrono::milliseconds(25000),
                 std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - Now())) :
        std::chrono::milliseconds(cancel ? 2000 : 10000);
    if (mint_cap <= std::chrono::milliseconds::zero())
    {
      *error = "hold-expired";
      return false;
    }
    const auto cancelled = [this, cancel, deadline] {
      return (cancel && (stop || leave_requested || *cancel)) || (deadline && Now() >= *deadline);
    };
    Common::HttpRequest http(mint_cap, [cancelled](s64, s64, s64, s64) {
      return !cancelled();
    });
    Common::HttpRequest::Response response;
    std::optional<picojson::object> answer;
    if (bridged && stdio)
    {
      request["type"] = picojson::value("mpTicket");
      request["ranked"] = picojson::value(false);
      answer = Orca::Bridge::Request(std::move(request),
                                   deadline ? mint_cap : std::chrono::milliseconds(10000),
                                   cancelled);
    }
    else if (bridged)
    {
      request["type"] = picojson::value("mpTicket");
      request["ranked"] = picojson::value(false);
      response = http.Post(bridge_url + "/sdk", picojson::value(request).serialize(),
                           {{"Authorization", "Bearer " + bridge_token},
                            {"Content-Type", "application/json"}},
                           Common::HttpRequest::AllowedReturnCodes::All);
    }
    else
    {
      request["dev"] = picojson::value(LocalRoom() ? "local" : Env("ORCA_TEST_DEV_GAME"));
      request["player_id"] = picojson::value(dev_player);
      request["name"] = picojson::value(options.player_name);
      response = http.Post(site + "/api/multiplayer/ticket", picojson::value(request).serialize(),
                           {{"Content-Type", "application/json"}},
                           Common::HttpRequest::AllowedReturnCodes::All);
    }
    picojson::value json;
    if (answer)
    {
      json = picojson::value(std::move(*answer));
    }
    else if (stdio)
    {
      *error = "no ticket from the app";
      return false;
    }
    else if (!response || !Json::ParseJson(std::string(response->begin(), response->end()), &json) ||
             !json.is<picojson::object>())
    {
      *error = fmt::format("no ticket from the service (HTTP {})", http.GetLastResponseCode());
      return false;
    }
    picojson::object reply = json.get<picojson::object>();
    if (bridged)
    {
      if (!reply.count("ok") || !reply["ok"].evaluate_as_boolean() ||
          !reply["result"].is<picojson::object>())
      {
        *error = Str(reply, "error").empty() ? "the app refused a ticket" : Str(reply, "error");
        return false;
      }
      picojson::object unwrapped = reply["result"].get<picojson::object>();
      reply = std::move(unwrapped);
    }
    else if (http.GetLastResponseCode() != 200)
    {
      *error = Str(reply, "error").empty() ? "The service refused a ticket" : Str(reply, "error");
      return false;
    }
    *ticket = Str(reply, "ticket");
    if (ticket->empty())
    {
      *error = "The service sent no ticket";
      return false;
    }
    *store_url = KeyframesUrl(Str(reply, "keyframes")) + "/" + room;
    std::lock_guard lock(mutex);
    current_ticket = *ticket;
    ticket_minted = Now();
    if (const auto it = reply.find("ice"); it != reply.end() && ParseIce(it->second, &ice))
      ice_minted = Clock::now();
    ticket_direct = TicketAllowsDirect(reply);
    ticket_tourney = Int(reply, "tourney", 1, 1).has_value();
    return true;
  }

  std::optional<IceConfig> FreshIce()
  {
    std::string ticket, store, error;
    if (!FreshTicket(true, &ticket, &store, &error))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: no fresh ICE servers for a direct link: {}", error);
      return std::nullopt;
    }
    std::lock_guard lock(mutex);
    return ice;
  }

  bool DirectAllowed(std::string* why)
  {
    if (!direct)
    {
      *why = "ORCA_DIRECT=0";
      return false;
    }
    {
      std::lock_guard lock(mutex);
      if (!ticket_direct)
      {
        *why = "The service's ticket turned them off";
        return false;
      }
    }
    if (Orca::Status::Cap("direct") && !Orca::Online::DirectWanted())
    {
      *why = "the player turned them off";
      return false;
    }
    return true;
  }

  void StartDirect()
  {
    if (Common::OfflineReplay())
      return;

    if (!direct || direct_started || me.empty())
      return;
    direct_started = true;
    DirectOptions o = *direct_options;
    o.me = me;
    {
      std::lock_guard lock(mutex);
      o.room = code;
      o.ice = ice;
      o.ice_minted = ice_minted;
    }
    if (blackout && blackout_opened)
      o.blackout = std::pair(*blackout_opened + std::chrono::seconds(blackout->from_s),
                             *blackout_opened + std::chrono::seconds(blackout->to_s));
    o.fresh_ice = [this] { return FreshIce(); };
    NOTICE_LOG_FMT(NETPLAY, "Orca room: direct links on{}{}{}", o.force.empty() ? "" : ", forced ",
                 o.force, o.ice.turn_host.empty() ? ", no TURN in the ticket" : "");
    direct->Start(std::move(o));
  }

  void LinkPeers()
  {
    if (test_now || !direct || me.empty())
      return;
    std::string why;
    const bool on = DirectAllowed(&why);
    if (direct_on != on)
    {
      if (!on)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: direct links off ({}): inputs go through the relay",
                       why);
      }
      else if (direct_on)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: direct links on again");
      }
      direct_on = on;
    }
    if (!on)
    {
      for (auto& [id, peer] : peers)
        UnlinkPeer(id, peer);
      if (direct_started)
        direct->TakeSignals();
      std::lock_guard lock(mutex);
      direct_summary = {};
      return;
    }
    StartDirect();
    for (auto& [id, peer] : peers)
    {
      if (!peer.presence.away_since && peer.announced && peer.heard && peer.heard_us &&
          peer.direct && !peer.linked)
      {
        direct->AddPeer(id, peer.slot);
        peer.linked = true;
      }
    }
    if (!RoomRecovery() || (ws->IsOpen() && !reconnect.since))
    {
      for (auto& [to, d] : direct->TakeSignals())
      {
        if (const auto p = peers.find(to); p != peers.end() && p->second.linked)
          SendTo(to, d);
      }
    }
    const auto now = Clock::now();
    if (now - direct_summary_at < DIRECT_SUMMARY_EVERY)
      return;
    direct_summary_at = now;
    const auto rank = [](LinkKind kind) {
      return kind == LinkKind::Relay ? 0 : kind == LinkKind::Turn ? 1 : 2;
    };
    std::optional<DirectStats> worst;
    std::array<int, MAX_SEATS> seat_rtt_ms{-1, -1, -1, -1};
    for (const auto& [id, peer] : peers)
    {
      if (!peer.announced)
        continue;
      DirectStats stats;
      if (peer.linked)
        stats = direct->Stats(id).value_or(DirectStats{});
      if (stats.kind != LinkKind::Relay && peer.slot >= 0 && peer.slot < MAX_SEATS)
        seat_rtt_ms[peer.slot] = stats.rtt_ms;
      if (!worst || rank(stats.kind) < rank(worst->kind))
        worst = stats;
    }
    DirectSummary summary;
    summary.seat_rtt_ms = seat_rtt_ms;
    if (worst && worst->kind != LinkKind::Relay)
    {
      summary.transport = static_cast<int>(worst->kind);
      summary.rtt_ms = worst->rtt_ms;
      summary.line = fmt::format("{} {}{}", worst->kind == LinkKind::Turn ? "TURN" : "direct",
                                 worst->pair.empty() ? "?" : worst->pair,
                                 worst->rtt_ms >= 0 ? fmt::format(" {} ms", worst->rtt_ms) : "");
    }
    std::lock_guard lock(mutex);
    direct_summary = summary;
  }

  void UnlinkPeer(const std::string& id, Peer& peer)
  {
    if (peer.linked)
      direct->RemovePeer(id);
    peer.linked = false;
  }

  void RoomNotice(const std::string& line)
  {
    if (!RoomRecovery())
      return;
    if (test_now)
      test_notices.push_back(line);
    NOTICE_LOG_FMT(NETPLAY, "Orca room: {}", line);
    Orca::Status::Event(line);
  }

  std::optional<Clock::time_point> LastDirectInput(const std::string& id)
  {
    std::lock_guard lock(mutex);
    const auto input = direct_inputs.find(id);
    return input == direct_inputs.end() ? std::nullopt : std::optional(input->second);
  }

  bool InputHoldAlive(const std::string& id, Clock::time_point now) const
  {
    std::lock_guard lock(mutex);
    const auto hold = input_holds.find(id);
    return hold != input_holds.end() &&
           (QueueRecoveryLocked() ? PublicHoldAliveLocked(PeerDeadlineLocked(id), now) :
                                    now < hold->second);
  }

  bool BackPeer(const std::string& id, Peer& peer, Clock::time_point now)
  {
    const bool live = DirectInputLive(LastDirectInput(id), now);
    if (QueueRecovery())
    {
      std::lock_guard lock(mutex);
      const auto deadline = PeerDeadlineLocked(id);
      const bool keep = !peer.presence.suspended &&
                        (!deadline || PublicHoldAliveLocked(deadline, now));
      if (keep && peer.announced && (peer.sent_packet || direct_inputs.contains(id)))
      {
        const auto [hold, inserted] = public_peer_holds.try_emplace(id, now + ROOM_HOLD);
        input_holds.try_emplace(id, hold->second);
        if (peer.drop_in_host)
          host_hold_until = hold->second;
      }
      peer.presence.away_since.reset();
      peer.presence.suspended = false;
      return keep;
    }
    {
      std::lock_guard lock(mutex);
      input_silent.erase(id);
      room_back_at[id] = now;
    }
    peer.lost_until.reset();
    if (std::exchange(peer.away_said, false))
      Orca::UX::SetEnd::Current().OpponentBack(Orca::UX::SetEnd::NowMs());
    bool keep_session = peer.announced && !peer.presence.suspended &&
                        (!peer.presence.Deadline() || now < *peer.presence.Deadline());
    if (keep_session)
    {
      std::lock_guard lock(mutex);
      keep_session = peer.sent_packet || direct_inputs.contains(id) ||
                     keyframe_offers.contains(peer.slot);
    }
    if (keep_session)
    {
      std::lock_guard lock(mutex);
      const auto [hold, inserted] = input_holds.try_emplace(
          id, peer.presence.Deadline().value_or(now + ROOM_HOLD));
      keep_session = now < hold->second;
      if (keep_session && peer.drop_in_host)
        host_hold_until = hold->second;
    }
    return peer.presence.Back(now, live || keep_session || InputHoldAlive(id, now));
  }

  std::string ReconnectContext() const
  {
    const auto cap = reconnect.UpgradeCap(Now(), PublicDeadline());
    std::lock_guard lock(mutex);
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(Now() - ticket_minted);
    return fmt::format("attempt={} close-code={} ticket_age={} cap_ms={} short-lived={} window_s={} "
                       "close-reason={} last-error={}",
                       reconnect.attempts, reconnect_close_code, age.count(), cap.count(),
                       rejoin_flaps.Count(Now()),
                       std::chrono::duration_cast<std::chrono::seconds>(RoomRejoinFlaps::WINDOW).count(),
                       reconnect_reason, reconnect_error.empty() ? "none" : reconnect_error);
  }

  std::string AwaySelf() const { return "room-away self" + ReconnectDiagnostics(); }

  std::string ReconnectDiagnostics() const
  {
    std::string out = reconnect_loss.empty() ? "" : " " + reconnect_loss;
    if (reconnect_errno)
      out += fmt::format(" errno={}", *reconnect_errno);
    if (!reconnect_old_colo.empty() && !reconnect_new_colo.empty())
      out += " colo=" + reconnect_old_colo + "->" + reconnect_new_colo;
    else if (!reconnect_old_colo.empty())
      out += " colo=" + reconnect_old_colo + "->";
    else if (!reconnect_new_colo.empty())
      out += " colo=->" + reconnect_new_colo;
    return out;
  }

  void CaptureSocketLoss(const std::string& why)
  {
    reconnect_loss = why == "server-silent" ? "silent" : std::string(ws->LossClass());
    if (reconnect_loss.empty() && why.starts_with("WebSocket receive failed"))
      reconnect_loss = "recv";
    if (reconnect_loss.empty() && why.starts_with("WebSocket closed by the server"))
      reconnect_loss = "eof";
    if (reconnect_loss.empty() && why.starts_with("WebSocket send"))
      reconnect_loss = "send";
    reconnect_errno = ws->OsError();
    reconnect_old_colo = ws->EdgeColo();
    reconnect_new_colo.clear();
  }

  void ReconnectOutcome(const std::string& why, bool kept)
  {
    if (reconnect_logged)
      return;
    reconnect_logged = true;
    RoomNotice(fmt::format("{} self{} {} {} {}", kept ? "room-back" : "room-away",
                           ReconnectDiagnostics(), kept ? "kept" : "ended", why,
                           ReconnectContext()));
  }

  void PublishRoomRecovery()
  {
    const auto now = Now();
    if (QueueRecovery())
    {
      std::optional<Clock::time_point> deadline;
      {
        std::lock_guard lock(mutex);
        std::erase_if(public_peer_holds, [&](const auto& hold) {
          const auto peer = peers.find(hold.first);
          const bool recovered = !input_holds.contains(hold.first) &&
                                 (peer == peers.end() || !peer->second.presence.away_since);
          if (recovered && hold.first == host)
          {
            host_away_until.reset();
            host_hold_until.reset();
          }
          return recovered;
        });
        if (state != RoomState::Ended)
          deadline = WaitingDeadlineLocked();
        room_recovery_until = deadline.value_or(Clock::time_point{});
      }
      const double remaining = deadline ?
          std::chrono::duration<double, std::milli>(*deadline - now).count() : 0;
      Orca::UX::SetEnd::Current().RoomHold(deadline ?
          std::optional(Orca::UX::SetEnd::NowMs() + remaining) : std::nullopt);
      return;
    }
    auto until = reconnect.since ? *reconnect.since + ROOM_HOLD : Clock::time_point{};
    for (const auto& [id, peer] : peers)
    {
      if (peer.presence.suspended)
        continue;
      if (const auto deadline = peer.presence.Deadline())
        until = std::max(until, *deadline);
      if (peer.resume_requested || (peer.recovering_arrival && !peer.sent_packet))
        until = std::max(until, now + ROOM_HOLD);
    }
    bool public_room;
    {
      std::lock_guard lock(mutex);
      room_recovery_until = until;
      public_room = QueueRecoveryLocked();
      for (const auto& [id, deadline] : input_holds)
        until = std::max(until, deadline);
      if (state == RoomState::Ended)
        until = {};
    }
    if (public_room)
    {
      const double remaining = std::chrono::duration<double, std::milli>(until - now).count();
      Orca::UX::SetEnd::Current().RoomHold(
          remaining > 0 ? std::optional(Orca::UX::SetEnd::NowMs() + remaining) : std::nullopt);
    }
  }

  bool StartReconnect(unsigned close_code, const std::string& why, bool socket_failed = true)
  {
    const auto now = Now();
    const bool retry = reconnect.since.has_value();
    if (!RoomRecovery() || FinalRoomClose(close_code))
      return false;
    if (!socket_failed)
      rejoin_flaps.welcome.reset();
    if (!retry && socket_failed && rejoin_flaps.Lost(now))
    {
      CaptureSocketLoss(why);
      reconnect_close_code = close_code;
      reconnect_reason = why;
      reconnect_error.clear();
      reconnect_logged = false;
      ReconnectOutcome("room-unstable", false);
      End("The room keeps disconnecting.", "room-unstable");
      ws->Close(4001);
      return true;
    }
    if (!reconnect.Start(now, close_code, ReconnectJitter()))
      return false;
    dropped = true;
    if (QueueRecovery())
    {
      std::lock_guard lock(mutex);
      public_socket_reachable = false;
      if (!public_self_hold_until)
        public_self_hold_until = now + ROOM_HOLD;
    }
    if (!retry)
    {
      reconnect_close_code = close_code;
      reconnect_reason = why;
      CaptureSocketLoss(why);
      if (reconnect_loss == "recv" || reconnect_loss == "eof")
        reconnect.next_attempt =
            now + std::chrono::milliseconds(test_now ? 0 : ReconnectJitter() * 250 / 60);
      reconnect_error.clear();
      reconnect_logged = false;
      for (auto& [id, peer] : peers)
      {
        if (peer.presence.away_since)
          continue;
        peer.presence.Away(now);
        peer.local_room_away = true;
        if (peer.drop_in_host)
        {
          std::lock_guard lock(mutex);
          host_away_until = QueueRecoveryLocked() ? public_self_hold_until : peer.presence.Deadline();
          host_hold_until = host_away_until;
        }
      }
    }
    else
    {
      reconnect_error = fmt::format("close-code={} close-reason={}", close_code, why);
      reconnect.Retry(now, ReconnectJitter(), PublicDeadline());
    }
    if (why == "test-blackout" ||
        (why == "test-drop" && Env("ORCA_TEST_DROP_SILENT") == "1"))
    {
      test_held_socket = std::move(ws);
      ws = std::make_unique<Common::WebSocket>();
    }
    else
    {
      ws->Close(4001);
    }
    held_in.clear();
    held_out.clear();
    if (!retry)
    {
      const bool live = std::ranges::any_of(peers, [&](const auto& p) {
        return p.second.announced && DirectInputLive(LastDirectInput(p.first), now);
      });
      RoomNotice(AwaySelf() + fmt::format(" {} {} {}", live ? "kept" : "retry",
                            live ? "direct-inputs" : "waiting-input-timeout", ReconnectContext()));
    }
    RoomNotice(AwaySelf() + fmt::format(" retry {} {}", retry ? "socket-closed" : "started",
                           ReconnectContext()));
    return true;
  }

  bool OnSocketClose(unsigned close_code, const std::string& why, bool socket_failed = true)
  {
    if (State() == RoomState::Ended)
      return false;
    if (QueueRecovery())
    {
      bool decided;
      {
        std::lock_guard lock(mutex);
        const std::string& match = match_id.empty() ? last_match_id : match_id;
        decided = set_done || set_over || rejoin_verdict_until ||
                  (close_code == CLOSE_MATCH_OVER &&
                   (match.empty() ? std::ranges::any_of(verdicts_seen, [](const auto& id) {
                      return id.ends_with("/$final");
                    }) : verdicts_seen.contains(match + "/$final")));
      }
      if (decided)
      {
        End("The match is over", "match-over");
        return false;
      }
      if (close_code == CLOSE_MATCH_OVER)
      {
        End("You couldn't rejoin the match (the time to reconnect ran out).", "network");
        return false;
      }
    }
    if (StartReconnect(close_code, why, socket_failed))
      return true;
    CaptureSocketLoss(why);
    if (close_code == CLOSE_MATCH_OVER)
    {
      RoomNotice(AwaySelf() + " ended match-over close-code=4004 close-reason=" + why);
      End("The match is over", "match-over");
      return false;
    }
    if (QueueRecovery())
    {
      EndRecovery(why);
      return false;
    }
    const bool replaced = close_code == 4000;
    const char* final = FinalRoomClose(close_code);
    RoomNotice(AwaySelf() + fmt::format(" ended {} close-code={} close-reason={}",
                                        final ? final : "network", close_code, why));
    if (FriendsRecovery() && close_code == 1008)
      End("The room closed because too many or too large messages were sent", "network");
    else if (FriendsRecovery() && close_code == 4001)
      End("You were removed from the room", "kicked");
    else if (FriendsRecovery() && close_code == 4003)
      End("The room is locked", "network");
    else if (close_code == 4005)
    {
      // The host left a friends' room: their launcher closes it, and no "leave" comes.
      for (const auto& [id, peer] : peers)
      {
        if (peer.drop_in_host)
          SayPeerLeft(id, peer, false);
      }
      End("The host closed the room", "network");
    }
    else
      End(fmt::format("{} ({})", replaced ? "Another game of yours took over this room" :
                                           "Lost the connection to the room", why),
          replaced && !joining ? "taken" : "network");
    return false;
  }

  bool RetryInitialRefusal(const std::string& error)
  {
    if (error.find("(HTTP 409)") == std::string::npos ||
        error.find("seat in use") == std::string::npos || !StartReconnect(0, "seat-in-use"))
      return false;
    initial_seat_retry = true;
    reconnect.backoff = std::chrono::milliseconds(1000);
    return true;
  }

  void ReconnectFailed(const std::string& error)
  {
    reconnect_error = error;
    const std::string refusal_code = RefusalCode(error);
    if (refusal_code == "host_gone" || refusal_code == "room-unstable")
    {
      EndRecovery(RoomRefusalReason(error), refusal_code);
      return;
    }
    const auto now = Now();
    const bool seat_in_use = error.find("(HTTP 409)") != std::string::npos &&
                             error.find("seat in use") != std::string::npos;
    const bool restart_refusal = error.find("(HTTP 410)") != std::string::npos || seat_in_use ||
                                 error.find("(HTTP 503)") != std::string::npos;
    const bool server_closed = reconnect_reason.starts_with("WebSocket closed by the server");
    const auto grace_window = seat_in_use ? INITIAL_SEAT_GRACE : REJOIN_REFUSAL_GRACE;
    const bool grace = server_closed && restart_refusal && reconnect.since &&
                       now < *reconnect.since + grace_window;
    if (!grace && error.find("(HTTP 4") != std::string::npos && !seat_in_use)
    {
      EndRecovery(RoomRefusalReason(error), RefusalCode(error));
      return;
    }
    if (seat_in_use && reconnect.since &&
        ((initial_seat_retry && now >= *reconnect.since + INITIAL_SEAT_GRACE) ||
         (server_closed && !grace)))
    {
      EndRecovery("Your seat in that room is still held by your last connection. "
          "Try again in a few seconds.", "network");
      return;
    }
    reconnect.Retry(now, ReconnectJitter(), PublicDeadline());
    if (grace)
      reconnect.next_attempt = std::min(*reconnect.next_attempt, *reconnect.since + grace_window);
    RoomNotice(AwaySelf() + fmt::format(" retry {} {}",
                           error.find("seat in use") != std::string::npos ? "seat-in-use" :
                                                                         "connect-failed",
                           ReconnectContext()));
  }

  void PollReconnect()
  {
    const auto now = Now();
    if (QueueRecovery() && reconnect_job && reconnect_job->done && !reconnect_job->socket &&
        (reconnect_job->error.find("(HTTP 404)") != std::string::npos ||
         reconnect_job->error.find("(HTTP 410)") != std::string::npos))
    {
      bool expired;
      {
        std::lock_guard lock(mutex);
        expired = set_done || set_over ||
                  (public_self_hold_until && !PublicHoldAliveLocked(public_self_hold_until, now));
      }
      if (expired)
      {
        OnSocketClose(CLOSE_MATCH_OVER, reconnect_job->error);
        reconnect_job.reset();
        return;
      }
    }
    if (QueueRecovery() && reconnect_job && reconnect_job->done && reconnect_job->socket)
    {
      std::lock_guard lock(mutex);
      public_socket_reachable = true;
    }
    if (reconnect.Check(now, PublicDeadline()) == RoomLoss::HoldExpired)
    {
      bool waiting = false;
      {
        std::lock_guard lock(mutex);
        waiting = QueueRecoveryLocked() && PublicHoldAliveLocked(public_self_hold_until, now);
      }
      if (!waiting)
      {
        if (reconnect_job)
          reconnect_job->cancel = true;
        EndExpiredHold("Lost the connection to the room (hold-expired)");
        return;
      }
    }
    if (reconnect_job)
    {
      if (!reconnect_job->done)
        return;
      if (reconnect_job->socket)
      {
        reconnect_budget.Take(now);
        ws = std::move(reconnect_job->socket);
        reconnect_new_colo = ws->EdgeColo();
        last_heard = now;
        {
          std::lock_guard lock(mutex);
          public_socket_reachable = true;
        }
        RequeueFeed();
        last_ping = last_hello = {};
        RoomNotice(AwaySelf() + " retry connected-awaiting-welcome " + ReconnectContext());
      }
      else
      {
        ReconnectFailed(reconnect_job->error);
      }
      reconnect_job.reset();
    }
    if (ws->IsOpen() || reconnect_job || !reconnect.Attempt(now, PublicDeadline()))
      return;
    if (!reconnect_budget.Available(now))
    {
      EndRecovery("The room exceeded its reconnect budget (6 reconnects in 5 minutes)", "network");
      return;
    }
    RoomNotice(AwaySelf() + " retry connecting " + ReconnectContext());
    if (RoomBlackedOut())
    {
      ReconnectFailed("network (test-blackout)");
      return;
    }
    if (test_now)
      return;
    auto job = std::make_unique<ReconnectJob>();
    ReconnectJob* const raw = job.get();
    const auto deadline = PublicDeadline().value_or(*reconnect.since + ROOM_HOLD);
    const bool server_closed = reconnect_reason.starts_with("WebSocket closed by the server");
    const auto upgrade_cap = reconnect.UpgradeCap(now, deadline);
    job->thread = std::thread([this, raw, deadline, server_closed, upgrade_cap] {
      std::string ticket, store, ticket_error;
      raw->error = "ticket-refresh-failed";
      for (const bool fresh : {false, true})
      {
        if (raw->cancel || stop || leave_requested || Clock::now() >= deadline)
          break;
        if (!FreshTicket(fresh, &ticket, &store, &ticket_error, &raw->cancel, deadline))
        {
          raw->error = "ticket-refresh-failed";
          break;
        }
        if (raw->cancel || stop || leave_requested || Clock::now() >= deadline)
          break;
        auto socket = std::make_unique<Common::WebSocket>();
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0)
        {
          raw->error = "hold-expired";
          raw->done = true;
          return;
        }
        if (ConnectRoom(*socket, ticket,
                        std::min(remaining, upgrade_cap), &raw->error,
                        [this, raw, deadline] {
                          return stop || leave_requested || raw->cancel || Clock::now() >= deadline;
                        }))
        {
          raw->socket = std::move(socket);
          break;
        }
        if (raw->error.find("(HTTP 4") == std::string::npos ||
            raw->error.find("seat in use") != std::string::npos ||
            (server_closed && raw->error.find("(HTTP 410)") != std::string::npos) ||
            RefusalCode(raw->error) == "host_gone" ||
            RefusalCode(raw->error) == "room-unstable")
          break;
      }
      raw->done = true;
    });
    reconnect_job = std::move(job);
  }

  std::string RoomRefusalReason(const std::string& error) const
  {
    std::string sentence = RefusalReason(error);
    bool queue_room;
    {
      std::lock_guard lock(mutex);
      queue_room = queue_known ? queue != "private" : !options.friends_room;
    }
    if (queue_room)
    {
      if (const auto at = sentence.find("your friend"); at != std::string::npos)
        sentence.replace(at, 11, "the other player");
      if (const auto at = sentence.find("Your friend"); at != std::string::npos)
        sentence.replace(at, 11, "The other player");
    }
    return sentence;
  }

  bool ConnectRoom(Common::WebSocket& socket, const std::string& ticket,
                   std::chrono::milliseconds timeout, std::string* error,
                   const std::function<bool()>& cancelled)
  {
    if (RoomBlackedOut())
    {
      *error = "network (test-blackout)";
      return false;
    }
    Common::HttpRequest escape;
    const std::string url = room_url + "/room/" + CodeForReconnect() + "?ticket=" +
                            escape.EscapeComponent(ticket);
    if (socket.Connect(url, timeout, error,
                       RoomRecovery() ? cancelled : std::function<bool()>{}))
      return true;
    if (!RoomRecovery())
    {
      if (RefusalCode(*error) != "host_gone" && RefusalCode(*error) != "room-unstable")
      {
        if (const auto http_status = error->find("(HTTP 409)"); http_status != std::string::npos)
          error->erase(http_status + 10);
      }
      return false;
    }
    return false;
  }

  void BestEffortLeave(bool connect_on_quit)
  {
    if (!RoomRecovery())
      return;
    const auto deadline = Now() + std::chrono::seconds(2);
    if (!ws->IsOpen())
    {
      if (!connect_on_quit)
        return;
      std::string ticket, room;
      {
        std::lock_guard lock(mutex);
        ticket = current_ticket;
        room = code;
      }
      if (ticket.empty() || room.empty())
        return;
      std::string error;
      if (!ConnectRoom(*ws, ticket, std::chrono::milliseconds(1400), &error,
                       [&] { return Now() >= deadline; }))
        return;
    }
    picojson::object leave;
    leave["t"] = picojson::value("leave");
    SendJson(leave, std::chrono::milliseconds(100), false);
    ws->Close(1000, std::chrono::milliseconds(200));
  }

  std::string CodeForReconnect()
  {
    std::lock_guard lock(mutex);
    return code;
  }

  void SendDirect(const Packet& packet, int recipient = -1)
  {
    if (!direct || recipient >= MAX_SEATS)
      return;
    const auto now = Clock::now();
    auto& sent_at = recipient < 0 ? direct_sent_at : direct_seat_sent_at[recipient];
    auto& sent_newest = recipient < 0 ? direct_sent_newest : direct_seat_sent_newest[recipient];
    const int newest =
        packet.pads.empty() ? -1 : packet.first_frame + static_cast<int>(packet.pads.size()) - 1;
    if (newest < sent_newest - 600)
      sent_newest = -1;
    if (newest <= sent_newest && !packet.checksum_frame && !packet.leaving &&
        now - sent_at < DIRECT_STALL_GAP)
    {
      return;
    }
    sent_at = now;
    sent_newest = std::max(sent_newest, newest);
    const std::string payload = EncodeDirectPacket(packet);
    if (payload.size() <= DirectLink::MAX_PAYLOAD)
      direct->Send(payload, recipient);
  }

  void Run()
  {
    Orca::PrioritizeThread(Orca::LatencyThread::Room);
    std::string url, ticket;
    if (!Ticket(&url, &ticket))
      return;
    if (stop)
    {
      End("You left the room", "");
      return;
    }
    std::string room;
    {
      std::lock_guard lock(mutex);
      room = code;
    }
    room_url = WebSocketUrl(url);
    std::string error;
    if (!ConnectRoom(*ws, ticket,
                    std::chrono::seconds(8), &error, [this] { return stop.load(); }))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: {}", error);
      if (!RetryInitialRefusal(error))
      {
        End(RoomRefusalReason(error), RefusalCode(error));
        return;
      }
    }
    SetStatus(fmt::format("Room {}: establishing connection", room));
    last_heard = Clock::now();
    if (bridged)
    {
      bridge_thread = std::thread([this] { BridgeLoop(); });
      if (stdio)
      {
        push_token = Orca::Bridge::SetPushHandler(
            [this](const picojson::object& event) { OnPageEvent(event); });
      }
      else
      {
        events_thread = std::thread([this] { EventsLoop(); });
      }
    }

    if (net_delay)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: TEST network delay {} ms + 0..{} ms each way", *net_delay,
                   net_jitter);
    }
    if (net_spikes)
    {
      NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: TEST network spikes: dark both ways for {}-{} ms after every "
                   "{}{}-{} ms, from {} s to {} s",
                   net_spikes->length_min_ms, net_spikes->length_max_ms,
                   net_spikes->poisson ? "(on average) " : "", net_spikes->gap_min_ms,
                   net_spikes->gap_max_ms, net_spikes->from_s, net_spikes->to_s);
    }
    if (net_uplink)
    {
      NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: TEST slow uplink: what it sends waits {} ms + 0..{} ms, from {} s "
                   "to {} s",
                   net_uplink->delay_ms, net_uplink->jitter_ms, net_uplink->from_s,
                   net_uplink->to_s);
    }
    auto last_read_end = Now();
    // Used with the delay test switch only (see the read below).
    constexpr auto TEST_DELAY_SPIN_BEFORE_DUE = std::chrono::milliseconds(2);
    u64 test_delay_waits = 0, test_delay_spins = 0, test_delay_late = 0;
    s64 test_delay_worst_late_us = 0;
    while (!stop && State() != RoomState::Ended)
    {
      PublishRoomRecovery();
      if (leave_requested)
      {
        End("You left the room", "");
        break;
      }
      if (blackout && blackout_opened && !blackout_started &&
          Clock::now() >= *blackout_opened + std::chrono::seconds(blackout->from_s) &&
          Clock::now() < *blackout_opened + std::chrono::seconds(blackout->to_s))
      {
        blackout_started = true;
        NOTICE_LOG_FMT(NETPLAY, "Orca room: TEST blackout {}-{} s, room returns {} s before direct",
                     blackout->from_s, blackout->to_s, blackout->room_before_s);
        dropped = true;
        if (RoomRecovery() && OnSocketClose(0, "test-blackout", false))
          continue;
        test_held_socket = std::move(ws);
        ws = std::make_unique<Common::WebSocket>();
        End("Lost the connection to the room (test blackout)");
        break;
      }
      if (test_drop.exchange(false))
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: TEST dropping the connection");
        dropped = true;
        const unsigned test_close_code = Env("ORCA_TEST_ROOM_CLOSE_CODE") == "1013" ? 1013 : 0;
        if (RoomRecovery() && OnSocketClose(test_close_code, "test-drop", false))
          continue;
        End("Lost the connection to the room (test drop)");
        break;
      }
      if (reconnect.since)
      {
        PollReconnect();
        if (State() == RoomState::Ended)
          break;
        if (!ws->IsOpen())
        {
          Tick();
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
          continue;
        }
      }
      if (bridged)
        SendPageCommands();
      if (net_delay)
      {
        // TEST PATH ONLY (net_delay is set by the ORCA_TEST_NET_* switches alone): how late
        // the oldest held text is let go, for the end line below.
        const auto flush_now = Now();
        for (const auto* line : {&held_out, &held_in})
        {
          if (line->empty() || line->front().due > flush_now)
            continue;
          const auto late = std::chrono::duration_cast<std::chrono::microseconds>(
              flush_now - line->front().due).count();
          test_delay_worst_late_us = std::max<s64>(test_delay_worst_late_us, late);
          if (late >= 1000)
            ++test_delay_late;
        }
        FlushHeld();
      }
      const auto read_start = Now();
      // Without the delay test switch: 2, as always. With it the read used to ask for 1 ms,
      // which WebSocket::ReceiveText rounds down to no wait at all, so this thread spun and
      // took a whole processor. Now it waits in the socket poll (2 = a poll of 1 ms, as in a
      // normal session; it still wakes at once when the server sends) while no held text is
      // due within TEST_DELAY_SPIN_BEFORE_DUE, and only reads without a wait (1, as before)
      // in the last stretch before a held text is due, so no text is let go later than it was.
      int read_wait_ms = 2;
      if (net_delay)
      {
        auto next_due = Clock::time_point::max();
        if (!held_out.empty())
          next_due = held_out.front().due;
        if (!held_in.empty())
          next_due = std::min(next_due, held_in.front().due);
        if (next_due - read_start > TEST_DELAY_SPIN_BEFORE_DUE)
        {
          ++test_delay_waits;
        }
        else
        {
          read_wait_ms = 1;
          ++test_delay_spins;
        }
      }
      auto text = ws->ReceiveText(std::chrono::milliseconds(read_wait_ms));
      const auto read_end = Now();
      const ProbeReceipt receipt{
          read_end, std::chrono::duration_cast<std::chrono::microseconds>(read_start - last_read_end),
          std::chrono::duration_cast<std::chrono::microseconds>(read_end - read_start), {}};
      last_read_end = read_end;
      if (text)
      {
        last_heard = Clock::now();
        OnSocketMessage(std::move(*text), receipt);
        continue;
      }
      if (!ws->IsOpen() && net_delay && !held_in.empty())
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      if (!ws->IsOpen())
      {
        const unsigned close_code = ws->CloseCode();
        const std::string why = ws->Error().empty() ? "no reason given" : ws->Error();
        if (OnSocketClose(close_code, why))
        {
          dropped = true;
          continue;
        }
        break;
      }
      if (Clock::now() - last_heard > SERVER_SILENCE_LIMIT)
      {
        dropped = true;
        if (StartReconnect(0, "server-silent"))
          continue;
        End(fmt::format("Lost the connection to the room (no answer for {} s)",
                        SERVER_SILENCE_LIMIT.count()));
        break;
      }
      Tick();
    }
    if (net_delay)
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: TEST network delay: room thread read passes: {} waited in the "
                     "socket poll, {} without a wait (a held text due within {} ms); held texts "
                     "let go 1 ms or more late: {}; worst {} us",
                     test_delay_waits, test_delay_spins, TEST_DELAY_SPIN_BEFORE_DUE.count(),
                     test_delay_late, test_delay_worst_late_us);
    }
    ChatClosed();

    if (reconnect.since)
      ReconnectOutcome("cancelled", false);
    if (reconnect_job)
    {
      reconnect_job->cancel = true;
      if (reconnect_job->thread.joinable())
        reconnect_job->thread.join();
      if (!ws->IsOpen() && reconnect_job->socket)
        ws = std::move(reconnect_job->socket);
      reconnect_job.reset();
    }
    if (dropped && RoomRecovery())
    {
      bool connect_on_quit;
      {
        std::lock_guard lock(mutex);
        connect_on_quit = (stop || leave_requested) &&
                          (state != RoomState::Ended || error_code.empty());
      }
      BestEffortLeave(connect_on_quit);
    }
    if (direct)
      direct->Stop();
    bridge_done = true;
    bridge_wake.notify_all();
    if (bridged)
      PublishEnded();
    std::string reason;
    {
      std::lock_guard lock(mutex);
      reason = leave_reason;
    }
    if (dropped && (!RoomRecovery() || (!stop && !leave_requested)))
    {
      if (RoomRecovery() || Env("ORCA_TEST_DROP_SILENT") != "1")
        ws->Close(4001);
    }
    else
    {
      if (ws->IsOpen())
        FlushLobby();
      // Before "leave": the server ends a feed at once when its sender leaves.
      if (ws->IsOpen())
        FlushFeedBeforeLeave();
      if (!reason.empty() && !peers.empty() && ws->IsOpen())
      {
        picojson::object d;
        d["k"] = picojson::value("bye");
        d["r"] = picojson::value(reason);
        picojson::object message;
        message["t"] = picojson::value("msg");
        message["d"] = picojson::value(d);
        SendJson(message, std::chrono::milliseconds(500), false);
      }
      if (ws->IsOpen())
      {
        picojson::object leave;
        leave["t"] = picojson::value("leave");
        SendJson(leave, std::chrono::milliseconds(500), false);
      }
      ws->Close();
    }
    test_held_socket.reset();
    StopBridge();
  }

  picojson::object RoomMirror(bool ended)
  {
    picojson::object lobby;
    lobby["version"] = picojson::value(1.0);
    lobby["minPlayers"] = picojson::value(2.0);
    {
      std::lock_guard lock(mutex);
      lobby["maxLocalPlayers"] = picojson::value(CoSeatsEnabledLocked() ? 2.0 : 1.0);
    }
    lobby["compatibility"] = picojson::value(options.compatibility);
    picojson::object room;
    room["type"] = picojson::value("mpRoom");
    room["lifecycle"] = picojson::value("game");
    room["participants"] = picojson::value(ended ? picojson::array{} : room_participants);
    room["revision"] = picojson::value(static_cast<double>(revision));
    {
      std::lock_guard lock(mutex);
      room["matchId"] = match_id.empty() || ended ? picojson::value() : picojson::value(match_id);
    }
    room["lobby"] = picojson::value(lobby);
    room["me"] = picojson::value(me);
    {
      std::lock_guard lock(mutex);
      room["code"] = picojson::value(code);
      room["ready"] =
          picojson::value(!ended && std::any_of(peers.begin(), peers.end(),
                                                [](const auto& p) { return p.second.announced; }));
    }
    {
      std::lock_guard lock(mutex);
      room["queue"] = picojson::value(queue);
      room["size"] = picojson::value(static_cast<double>(room_size));
      room["doubles"] = picojson::value(doubles);
    }
    room["host"] = ended ? picojson::value() : picojson::value(host);
    room["readyIds"] = picojson::value(picojson::array{});
    room["players"] = picojson::value(ended ? picojson::array{} : room_players);
    return room;
  }

  bool MirrorNeedsPublish()
  {
    const bool co_cap = Orca::Status::Cap("coseats") && Env("ORCA_COSEATS") != "0";
    if (mirror_co_cap != co_cap)
    {
      mirror_co_cap = co_cap;
      mirror_dirty = true;
    }
    return mirror_dirty;
  }

  void Publish()
  {
    if (!bridged || !MirrorNeedsPublish())
      return;
    mirror_dirty = false;
    std::string snapshot = picojson::value(RoomMirror(false)).serialize();
    if (test_now)
      ++test_mirror_serializations;
    if (snapshot == last_published)
      return;
    last_published = snapshot;
    {
      std::lock_guard lock(bridge_mutex);
      bridge_pending = std::move(snapshot);
    }
    bridge_wake.notify_all();
  }

  void PublishEnded()
  {
    if (last_published.empty())
      return;
    Common::HttpRequest http(MIRROR_END_TIMEOUT);
    if (!PostMirror(http, picojson::value(RoomMirror(true)).serialize(), true, MIRROR_END_TIMEOUT))
      NOTICE_LOG_FMT(NETPLAY, "Orca room: the app did not take the room's end");
  }

  bool PostMirror(Common::HttpRequest& http, const std::string& body, bool last = false,
                  std::chrono::milliseconds timeout = std::chrono::seconds(5),
                  const std::function<bool()>& cancelled = {})
  {
    std::lock_guard lock(s_mirror_mutex);
    if (generation < s_mirror_newest || mirror_closed)
      return true;
    s_mirror_newest = generation;
    mirror_closed = last;
    if (stdio)
    {
      picojson::value request;
      if (!Json::ParseJson(body, &request) || !request.is<picojson::object>())
        return false;
      const auto reply =
          Orca::Bridge::Request(std::move(request.get<picojson::object>()), timeout, cancelled);
      return reply && reply->count("ok") && reply->at("ok").evaluate_as_boolean();
    }
    const auto response = http.Post(
        bridge_url + "/sdk", body,
        {{"Authorization", "Bearer " + bridge_token}, {"Content-Type", "application/json"}},
        Common::HttpRequest::AllowedReturnCodes::All);
    picojson::value reply;
    return response && http.GetLastResponseCode() == 200 &&
           Json::ParseJson(std::string(response->begin(), response->end()), &reply) &&
           reply.is<picojson::object>() && reply.get("ok").evaluate_as_boolean();
  }

  void SendPageCommands()
  {
    std::vector<picojson::object> commands;
    {
      std::lock_guard lock(bridge_mutex);
      commands.swap(page_commands);
    }
    for (const auto& command : commands)
    {
      const auto action = Str(command, "t");
      if (action == "local-add" || action == "local-remove")
        SendLocalCommand(command);
      else
        SendJson(command);
    }
  }

  void LocalStatus(const std::string& line)
  {
    SetStatus(line);
    if (test_now)
      test_notices.push_back(line);
    Orca::Status::Line(line);
  }

  std::string LocalRefusalLocked(bool removing) const
  {
    if (!removing && doubles && queue == "ranked")
      return "ranked";
    if (!Orca::Status::Cap("coseats") || Env("ORCA_COSEATS") == "0")
      return "no-cap";
    if (!queue_known || (queue != "private" && !(queue == "casual" && doubles)) || ticket_tourney)
      return "queue";
    if (!doubles)
      return "not-doubles";
    if (state == RoomState::Ended || stop || leave_requested ||
        (!removing && (session_active || (joining && hello_sent))))
      return "in-match";
    return {};
  }

  void RefuseLocal(const std::string& action, const std::string& reason)
  {
    if (reason == "ranked")
    {
      LocalStatus("Room: Ranked doubles is one player per computer (ranked)");
      return;
    }
    LocalStatus(fmt::format("Room: {} local player isn't available here ({})",
                           action == "local-add" ? "Add" : "Remove", reason));
  }

  void SendLocalCommand(const picojson::object& command)
  {
    const auto action = Str(command, "t");
    if (action == "local-remove" && !welcomed_at)
    {
      RefuseLocal(action, "not-ready");
      return;
    }
    if (action == "local-add" && !welcomed_at)
    {
      page_add_before_welcome = true;
      return;
    }
    std::string reason;
    {
      std::lock_guard lock(mutex);
      const bool removing = action == "local-remove";
      reason = LocalRefusalLocked(removing);
      if (reason.empty() && removing &&
          !std::ranges::any_of(room_participants, [&](const picojson::value& participant) {
            if (!participant.is<picojson::object>())
              return false;
            const auto& p = participant.get<picojson::object>();
            return Str(p, "id") == Str(command, "id") && Str(p, "connectionId") == me &&
                   Int(p, "localIndex", 1, MAX_SEATS - 1).has_value();
          }))
        reason = "not-local";
      if (reason.empty() && action == "local-add")
      {
        if (!my_co_seats.empty())
          reason = "full";
        else if (local_add_pending)
          reason = "in-match";
        else
          local_add_pending = true;
      }
    }
    if (!reason.empty())
    {
      RefuseLocal(action, reason);
      return;
    }
    if (action == "local-add")
    {
      co_wait_expired = false;
      co_wait_until = Now() + CO_SEAT_WAIT;
      co_hello_pending = joining;
    }
    SendJson(command);
  }

  void BridgeLoop()
  {
    if (Common::OfflineReplay())
      return;

    Common::HttpRequest http(std::chrono::seconds(5),
                             [this](s64, s64, s64, s64) { return !bridge_done.load(); });
    while (!bridge_done)
    {
      std::optional<std::string> body;
      {
        std::unique_lock lock(bridge_mutex);
        bridge_wake.wait_for(lock, std::chrono::milliseconds(200),
                             [this] { return bridge_done.load() || bridge_pending.has_value(); });
        body.swap(bridge_pending);
      }
      if (!body || bridge_done)
        continue;
      if (!PostMirror(http, *body, false, std::chrono::seconds(5),
                      [this] { return bridge_done.load(); }))
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: the app did not take the room update (HTTP {})",
                     http.GetLastResponseCode());
      }
    }
  }

  bool CoSeatsEnabledLocked() const
  {
    return Orca::Status::Cap("coseats") && Env("ORCA_COSEATS") != "0" &&
           queue_known && doubles && (queue == "private" || queue == "casual") && !ticket_tourney;
  }

  void OnPageEvent(const std::string& line)
  {
    picojson::value value;
    if (!Json::ParseJson(line, &value) || !value.is<picojson::object>())
      return;
    OnPageEvent(value.get<picojson::object>());
  }

  void OnPageEvent(const picojson::object& e)
  {
    const std::string game = Env("SUBSPACE_GAME");
    if (game.empty() || Str(e, "slug") != game)
      return;
    const std::string cmd = Str(e, "cmd");
    if (cmd == "leave")
    {
      if (Orca::Status::Cap("leave"))
        Orca::Online::RequestLeave();
      else
        leave_requested = true;
    }
    else if (cmd == "kick" && !Str(e, "id").empty())
    {
      picojson::object kick;
      kick["t"] = picojson::value("kick");
      kick["id"] = picojson::value(Str(e, "id"));
      std::lock_guard lock(bridge_mutex);
      if (page_commands.size() < 16)
        page_commands.push_back(std::move(kick));
    }
    else if (cmd == "local-add" || (cmd == "local-remove" && Str(e, "id").starts_with("local:")))
    {
      picojson::object command{{"t", picojson::value(cmd)}};
      if (cmd == "local-remove")
        command["id"] = picojson::value(Str(e, "id"));
      std::lock_guard lock(bridge_mutex);
      if (page_commands.size() < 16)
        page_commands.push_back(std::move(command));
    }
  }

  struct EventStream
  {
    Impl* impl;
    std::string pending;
  };

  static size_t OnEventData(char* data, size_t size, size_t count, void* user)
  {
    auto* stream = static_cast<EventStream*>(user);
    stream->pending.append(data, size * count);
    if (stream->pending.size() > 65536)
      return 0;
    size_t newline;
    while ((newline = stream->pending.find('\n')) != std::string::npos)
    {
      std::string line = stream->pending.substr(0, newline);
      stream->pending.erase(0, newline + 1);
      if (line.ends_with("\r"))
        line.pop_back();
      if (line.starts_with("data:"))
        stream->impl->OnPageEvent(line.substr(line.starts_with("data: ") ? 6 : 5));
    }
    return size * count;
  }

  static int OnEventProgress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
  {
    return static_cast<EventStream*>(user)->impl->bridge_done ? 1 : 0;
  }

  void EventsLoop()
  {
    if (Common::OfflineReplay())
      return;

    int backoff = 500;
    while (!bridge_done)
    {
      CURL* curl = curl_easy_init();
      if (!curl)
      {
        ERROR_LOG_FMT(NETPLAY, "Orca room: couldn't open the app's event stream");
        return;
      }
      EventStream stream{this, {}};
      curl_slist* headers =
          curl_slist_append(nullptr, ("Authorization: Bearer " + bridge_token).c_str());
      curl_easy_setopt(curl, CURLOPT_URL, (bridge_url + "/events").c_str());
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &OnEventData);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &stream);
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &OnEventProgress);
      curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stream);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
      const CURLcode result = curl_easy_perform(curl);
      long http_status = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
      curl_slist_free_all(headers);
      curl_easy_cleanup(curl);
      if (bridge_done)
        return;
      if (http_status == 401 || http_status == 403 || http_status == 404)
      {
        ERROR_LOG_FMT(NETPLAY, "Orca room: the app refused its event stream (HTTP {}); the page's "
                               "lobby commands won't reach this game",
                      http_status);
        return;
      }
      NOTICE_LOG_FMT(NETPLAY, "Orca room: the app's event stream ended ({}, HTTP {})",
                   curl_easy_strerror(result), http_status);
      backoff = std::min(backoff * 2, 10000);
      for (int waited = 0; waited < backoff && !bridge_done; waited += 50)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }

  void StopBridge()
  {
    bridge_done = true;
    bridge_wake.notify_all();
    Orca::Bridge::ClearPushHandler(std::exchange(push_token, 0));
    if (bridge_thread.joinable())
      bridge_thread.join();
    if (events_thread.joinable())
      events_thread.join();
  }

  void FlushHeld()
  {
    const auto now = Now();
    while (!held_out.empty() && held_out.front().due <= now)
    {
      const auto& held = held_out.front();
      if (test_now || ws->IsOpen())
        WriteText(held.text, std::chrono::seconds(2), held.probe);
      else if (held.probe)
        LogProbe(*held.probe, std::chrono::microseconds(-1), "closed");
      held_out.pop_front();
    }
    while (!held_in.empty() && held_in.front().due <= now && State() != RoomState::Ended)
    {
      const Held held = std::move(held_in.front());
      held_in.pop_front();
      OnMessage(held.text, held.probe);
    }
  }

  void LobbyFields(const picojson::object& m)
  {
    if (const auto it = m.find("matchId"); it != m.end())
    {
      std::string id = it->second.is<std::string>() ? it->second.get<std::string>() : "";
      if (id.size() > 64)
        id.clear();
      const bool held_match = id.empty() && QueueHold();
      std::lock_guard lock(mutex);
      if (held_match && !match_id.empty() && !rejoin_verdict_until)
        rejoin_verdict_until = Now() + ROOM_VERDICT_GRACE;
      if (!id.empty())
      {
        last_match_id = id;
        rejoin_verdict_until.reset();
      }
      if (id != match_id && !held_match)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: room match {}", id.empty() ? "over" : id);
        if (!id.empty())
          known_games = RememberKnownSetGames(id, 0);
        if (!id.empty() && known_games > 0)
        {
          NOTICE_LOG_FMT(NETPLAY, "Orca room: back in match {}, which this player knew {} game(s) of",
                         id, known_games);
        }
      }
      if (!held_match)
      {
        mirror_dirty |= match_id != id;
        match_id = std::move(id);
      }
    }
    if (const auto it = m.find("participants");
        !rejoin_verdict_until && it != m.end() && it->second.is<picojson::array>())
    {
      lobby_participants.clear();
      for (const auto& p : it->second.get<picojson::array>())
      {
        if (!p.is<picojson::object>() || lobby_participants.size() >= MAX_SEATS * 2)
          continue;
        const auto& o = p.get<picojson::object>();
        const auto slot = Int(o, "slot", 0, MAX_SEATS - 1);
        const std::string id = Str(o, "id"), connection = Str(o, "connectionId");
        if (!slot || id.empty() || id.size() > 128)
          continue;
        lobby_participants.push_back({id, connection, *slot});
      }
    }
    if (const auto it = m.find("players"); it != m.end() && it->second.is<picojson::array>())
    {
      someone_away = false;
      for (const auto& p : it->second.get<picojson::array>())
      {
        if (p.is<picojson::object>() && p.get<picojson::object>().count("away") &&
            p.get<picojson::object>().at("away").evaluate_as_boolean())
        {
          someone_away = true;
        }
      }
    }
    begin_retry_at.reset();
  }

  const std::vector<LobbyParticipant>& Participants() const
  {
    return match_participants.empty() ? lobby_participants : match_participants;
  }

  std::string ParticipantAt(int slot) const
  {
    for (const auto& p : Participants())
    {
      if (p.slot == slot)
        return p.id;
    }
    return "";
  }

  const std::map<int, int>& ResultTeams() const
  {
    return match_teams.empty() ? seat_teams : match_teams;
  }

  int TeamOf(const std::string& id) const
  {
    for (const auto& p : Participants())
      if (p.id == id)
        if (const auto team = ResultTeams().find(p.slot); team != ResultTeams().end())
          return team->second;
    return -1;
  }

  std::string TeamId(int team) const
  {
    for (const auto& [slot, assigned] : ResultTeams())
      if (assigned == team)
        return ParticipantAt(slot);
    return {};
  }

  std::string MyScoreId() const
  {
    return doubles ? TeamId(TeamOf(MyId())) : MyId();
  }

  std::string TheirScoreId() const
  {
    const int mine = TeamOf(MyId());
    return doubles ? TeamId(mine < 0 ? -1 : 1 - mine) : TheirId();
  }

  std::string TeamOutcome(int winner, const std::string& detail) const
  {
    picojson::array ranking;
    for (int team : {winner, 1 - winner})
      for (const auto& [slot, assigned] : ResultTeams())
        if (assigned == team)
          ranking.emplace_back(ParticipantAt(slot));
    return fmt::format("\"ranking\":{},\"detail\":{}", picojson::value(ranking).serialize(), detail);
  }

  std::string MyId() const
  {
    for (const auto& p : Participants())
    {
      if (p.connection == me)
        return p.id;
    }
    return "";
  }
  int MySlot() const
  {
    for (const auto& p : Participants())
    {
      if (p.connection == me)
        return p.slot;
    }
    return -1;
  }
  std::string TheirId() const
  {
    for (const auto& p : Participants())
    {
      if (p.connection != me)
        return p.id;
    }
    return "";
  }

  bool SendRaw(const std::string& text)
  {
    if (test_now)
    {
      if (test_send_failures)
      {
        --test_send_failures;
        return false;
      }
      test_sent.push_back(text);
      return true;
    }
    if (net_delay)
    {
      held_out.push_back({HoldUntil(held_out), text});
      return false;
    }
    const bool sent = ws->SendText(text, std::chrono::seconds(2));
    if (!sent)
      NOTICE_LOG_FMT(NETPLAY, "Orca room: send failed: {}", ws->Error());
    return sent;
  }

  void FlushReportOutbox(bool replay = false)
  {
    if (!QueueRecovery() || reconnect.since || (!test_now && !ws->IsOpen()))
      return;
    const auto now = Now();
    for (auto& entry : report_outbox)
    {
      if (!replay && (!entry.retry || now < *entry.retry))
        continue;
      const bool sent = SendRaw(entry.text);
      entry.retry = sent && entry.id.starts_with("start:") ? std::nullopt :
                        std::optional(now + KEEP_ALIVE_EVERY);
    }
  }

  void SendMatchReport(const std::string& match, const std::string& id, const std::string& text)
  {
    if (!QueueRecovery())
    {
      SendRaw(text);
      return;
    }
    report_outbox.push_back({match, id, text, Now()});
    FlushReportOutbox();
  }

  void AckMatchReport(const std::string& match, const std::string& id)
  {
    std::erase_if(report_outbox, [&](const PendingReport& entry) {
      return entry.match == match &&
             (entry.id == id || (id == "$final" && entry.id.starts_with("start:")));
    });
  }

  bool MissingGameReceipts(const std::string& match) const
  {
    return std::ranges::any_of(report_outbox, [&](const PendingReport& entry) {
      return entry.match == match && entry.id != "$final" && !entry.id.starts_with("start:");
    });
  }

  std::string ReportQueue() const
  {
    if (doubles && queue != "ranked")
      return "private";
    return queue == "private" && ticket_tourney ? "casual" : queue;
  }

  void TryBegin()
  {
    std::string current_match, room_queue;
    bool plugged, done;
    int my_seat;
    {
      std::lock_guard lock(mutex);
      current_match = match_id;
      room_queue = ReportQueue();
      plugged = opponent_plugged;
      done = set_done;
      my_seat = seat;
    }
    if (room_queue == "private" || !current_match.empty() || (room_queue == "ranked" && done))
      return;
    const auto now = Now();
    if (begin_sent && now - *begin_sent < BEGIN_ANSWER)
      return;
    if ((begin_retry_at && now < *begin_retry_at) || begin_tries >= BEGIN_TRIES ||
        joining || host != me || my_seat != 0 ||
        lobby_participants.size() != (doubles ? 4u : 2u) || someone_away || !plugged)
    {
      return;
    }
    if (doubles && room_queue == "ranked" &&
        !ValidRankedTeams({{"participants", picojson::value(room_participants)}}, true))
      return;
    begin_retry_at.reset();
    begin_sent = now;
    ++begin_tries;
    NOTICE_LOG_FMT(NETPLAY, "Orca room: beginning the room's {} match (revision {}, try {})",
                   room_queue, revision, begin_tries);
    SendRaw(HarnessReport(fmt::format("{{\"t\":\"begin\",\"revision\":{}}}", revision)));
  }

  void SendReport(const GameReport& report, const std::string& match, const std::string& room_queue)
  {
    if (QueueRecovery() && report.start >= 0 && !reports_sent.insert(report.start).second)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: second report of game g{} not sent", report.start);
      return;
    }
    const bool ranked = room_queue == "ranked";
    const int n = ranked ? ++ranked_sent : ++casual_sent;
    const std::string id = ranked && report.start >= 0 ? fmt::format("g{}", report.start) :
                                                         fmt::format("{}{}", ranked ? "g" : "c", n);
    if (ranked)
    {
      game_numbers[id] = report.number > 0 ? report.number : n;
      if (report.from_set_block)
        block_ids.insert(id);
      if (report.early && report.start >= 0)
        early_waiting.insert(id);
      else if (report.set_done)
        set_ends[id] = SetEndOf(report);
    }
    std::string winner;
    GameReport r = report;
    if (r.kind == GameReport::Kind::Win)
    {
      winner = ParticipantAt(r.winner_seat);
      if (winner.empty())
      {
        r.kind = GameReport::Kind::Void;
        r.why = "ports";
      }
    }
    int winning_team = -1;
    if (doubles && r.kind == GameReport::Kind::Win)
    {
      picojson::value detail;
      if (Json::ParseJson(r.detail, &detail) && detail.is<picojson::object>())
        winning_team = Int(detail.get<picojson::object>(), "tw", 0, 1).value_or(-1);
      if (winning_team < 0 || TeamOf(winner) != winning_team)
      {
        r.kind = GameReport::Kind::Void;
        r.why = "teams";
      }
    }
    std::string outcome;
    switch (r.kind)
    {
    case GameReport::Kind::Win:
      outcome = doubles ? TeamOutcome(winning_team, r.detail) :
                          fmt::format("\"winner\":{},\"detail\":{}", JsonString(winner), r.detail);
      break;
    case GameReport::Kind::Draw:
      outcome = fmt::format("\"draw\":true,\"detail\":{}", r.detail);
      break;
    case GameReport::Kind::Void:
      outcome = "\"void\":true";
      void_why[id] = r.why;
      break;
    }
    if (r.kind != GameReport::Kind::Void)
      sent_detail[id] = r.detail;
    const std::string text =
        ranked ? fmt::format("{{\"t\":\"game-report\",\"matchId\":{},\"id\":\"{}\",{}}}",
                             JsonString(match), id, outcome) :
                 fmt::format("{{\"t\":\"finish\",\"matchId\":{},{}}}", JsonString(match), outcome);
    NOTICE_LOG_FMT(NETPLAY, "Orca room: report {}", text);
    SendMatchReport(match, ranked ? id : "$final", HarnessReport(text));
  }

  SetEnd SetEndOf(const GameReport& report) const
  {
    SetEnd end;
    end.done = report.set_done;
    if (report.set_done == 1)
      end.winner = ParticipantAt(report.set_winner_seat);
    return end;
  }

  static SetTally::End TallyEndOf(const SetEnd& end)
  {
    return {end.done == 1 ? end.winner : "", end.done == 1 && !end.winner.empty() ? "" : "limit"};
  }

  // The results screen of a game reported at game set. The game itself was reported and is never
  // reported again; only the end of the set may go out now, or with the verdict when it is not in.
  void SendSetEnd(const GameReport& report, const std::string& match,
                  const std::string& room_queue)
  {
    if (room_queue != "ranked")
      return;
    const std::string id = fmt::format("g{}", report.start);
    const bool waited = early_waiting.erase(id) != 0;
    const bool seen = verdicts_seen.contains(match + "/" + id);
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: results screen of game {}: set_done {}, set winner seat {}; its "
                   "verdict {}{}",
                   id, report.set_done, report.set_winner_seat, seen ? "is in" : "is not in yet",
                   waited ? "" : " (nothing waited for it)");
    if (!waited)
      return;
    if (report.set_done && !doubles)
      set_ends[id] = SetEndOf(report);
    if (!seen)
      return;
    std::optional<SetTally::End> end;
    if (const auto held = held_ends.find(id); held != held_ends.end())
      end = held->second;
    held_ends.erase(id);
    if (block_ids.contains(id))
    {
      end.reset();
      if (const auto it = set_ends.find(id); it != set_ends.end())
        end = TallyEndOf(it->second);
    }
    if (end && !finish_sent && !verdicts_seen.contains(match + "/$final"))
      SendFinish(match, end->winner, end->why);
  }

  void SendGameStart(int start, const std::string& match, const std::string& room_queue,
                     bool decided)
  {
    const std::string text = HarnessReport(GameStartMessage(room_queue, match, decided, start));
    if (text.empty() || !starts_sent.insert(start).second)
      return;
    NoteKnownGames();
    NOTICE_LOG_FMT(NETPLAY, "Orca room: {}", text);
    SendMatchReport(match, fmt::format("start:{}", start), text);
  }

  void NoteKnownGames()
  {
    const int known = std::max(tally.Games(), static_cast<int>(starts_sent.size()));
    std::lock_guard lock(mutex);
    known_games = RememberKnownSetGames(match_id, known);
  }

  void SendFinish(const std::string& match, const std::string& winner, const std::string& why)
  {
    finish_sent = true;
    stall_claimed = false;
    if (!why.empty())
      void_why["$final"] = why;
    const int team = TeamOf(winner);
    const std::string text = HarnessReport(doubles && !winner.empty() && team >= 0 ?
        fmt::format("{{\"t\":\"finish\",\"matchId\":{},{}}}", JsonString(match),
                    TeamOutcome(team, fmt::format("{{\"tw\":{}}}", team))) :
        FinishMessage(match, winner));
    NOTICE_LOG_FMT(NETPLAY, "Orca room: {}", text);
    last_finish = text;
    finish_retry_at.reset();
    SendMatchReport(match, "$final", text);
  }

  void FlushReplayStream()
  {
    constexpr auto PACKED_GAP = std::chrono::milliseconds(200);
    std::deque<std::string> texts;
    std::optional<std::string> piece;
    const auto now = Clock::now();
    {
      std::lock_guard lock(mutex);
      texts.swap(replay_texts);
      replay_text_bytes = 0;
      if (!replay_packed.empty() && now - packed_sent >= PACKED_GAP)
      {
        piece = std::move(replay_packed.front());
        replay_packed.pop_front();
        packed_sent = now;
      }
    }
    for (const std::string& text : texts)
      SendRaw(text);
    if (piece)
      SendRaw(*piece);
  }

  // The live feed's "fd" messages, oldest first. A text that can't be sent goes back to the
  // queue's front with everything behind it and is tried again at the next Tick.
  void FlushFeed()
  {
    constexpr size_t MOST_PER_TICK = 256 * 1024;
    constexpr u32 TAG_HEAD = 0x48454144, TAG_ENDF = 0x454E4446;
    if (feed_lag_until && Now() < *feed_lag_until)
      return;
    // Under the test net delay SendRaw holds the text for later and answers false.
    const bool held = !test_now && net_delay.has_value();
    size_t budget = 0;
    while (budget < MOST_PER_TICK)
    {
      FeedText item;
      {
        std::lock_guard lock(mutex);
        // After a failed send, a quarter second before the next try (a send can block 2 s).
        if (feed_texts.empty() || Clock::now() < feed_retry_at)
          return;
        item = std::move(feed_texts.front());
        feed_texts.pop_front();
      }
      const size_t size = item.text.size();
      const bool open = test_now || ws->IsOpen();
      const bool sent = open && (SendRaw(item.text) || held);
      std::lock_guard lock(mutex);
      if (!sent)
      {
        ++feed_send_failures;
        const auto now = Clock::now();
        if (feed_send_failures == 1 || now - feed_failure_logged >= std::chrono::seconds(5))
        {
          feed_failure_logged = now;
          NOTICE_LOG_FMT(NETPLAY,
                         "Orca room: feed: a block could not be sent ({}); kept with {} more, {} "
                         "characters waiting; {} failed tries so far",
                         open ? "send failed" : "socket closed", feed_texts.size(),
                         feed_text_bytes, feed_send_failures);
        }
        feed_texts.push_front(std::move(item));
        feed_retry_at = now + std::chrono::milliseconds(250);
        return;
      }
      feed_text_bytes -= std::min(feed_text_bytes, size);
      budget += size;
      if (item.tag == TAG_HEAD)
      {
        ++feed_sent_number;
        feed_sent = 0;
        feed_sent_bytes = 0;
      }
      ++feed_sent;
      feed_sent_bytes += size;
      ++feed_total_sent;
      feed_total_bytes += size;
      if (item.again)
        feed_again_bytes -= std::min(feed_again_bytes, size);
      // Keep what went out, from the HEAD on, for RequeueFeed.
      if (item.tag == TAG_HEAD)
      {
        feed_kept.clear();
        feed_kept_bytes = 0;
        feed_kept_over = false;
        feed_sent_ended = false;
      }
      if (item.tag == TAG_ENDF)
        feed_sent_ended = true;
      // A v2 block is never kept: after a socket replace the server orders what it lacks and the
      // room thread builds it again from the shadow.
      if (item.feed2 == 0 && !feed_kept_over && (item.tag == TAG_HEAD || !feed_kept.empty()))
      {
        if (feed_kept_bytes + size > FEED_KEEP_CAP)
        {
          NOTICE_LOG_FMT(NETPLAY,
                         "Orca room: feed {}: the copy kept for a reconnect passed its cap ({} "
                         "blocks {} characters, cap {}); released. Sending goes on, but this feed "
                         "can't be sent again if the room socket is replaced",
                         feed_sent_number, feed_kept.size(), feed_kept_bytes, FEED_KEEP_CAP);
          feed_kept.clear();
          feed_kept_bytes = 0;
          feed_kept_over = true;
        }
        else
        {
          feed_kept_bytes += size;
          feed_kept.push_back({std::move(item.text), item.tag, item.block_bytes});
        }
      }
      if (feed_sent == 1 || item.tag == TAG_HEAD || item.tag == TAG_ENDF)
      {
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: feed {}: sent {} (block {} of the feed, {} bytes, {} "
                       "characters); feed {} characters, all feeds {} blocks {} characters; {} "
                       "blocks {} characters waiting{}",
                       feed_sent_number,
                       item.tag == TAG_HEAD ? "HEAD" : item.tag == TAG_ENDF ? "ENDF" : "first block",
                       feed_sent, item.block_bytes, size, feed_sent_bytes, feed_total_sent,
                       feed_total_bytes, feed_texts.size(), feed_text_bytes,
                       held ? " (TEST net delay holds it)" : "");
      }
      else if (feed_sent % 300 == 0)
      {
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: feed {}: {} blocks sent, {} characters; all feeds {} blocks {} "
                       "characters; {} blocks {} characters waiting; {} failed tries",
                       feed_sent_number, feed_sent, feed_sent_bytes, feed_total_sent,
                       feed_total_bytes, feed_texts.size(), feed_text_bytes, feed_send_failures);
      }
      if (feed_deep_logged && feed_text_bytes < 128 * 1024)
      {
        feed_deep_logged = false;
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: the queue is back under 128 KiB ({} characters)",
                       feed_text_bytes);
      }
    }
  }

  // The room thread calls this when it installs a new room socket. Blocks the lost socket took
  // may never have reached the server, so the feed being sent goes back to the queue's front,
  // HEAD first, and is sent again whole (the server clears its copy on a HEAD, a watcher skips
  // the records it has after a byte-identical HEAD). Only the current feed: when a newer HEAD is
  // already queued the copy is released instead.
  // ---- Live feed, protocol v2: everything below runs on the room thread ----
  static bool FeedTag8(const std::string& text)
  {
    return text.size() == 8 && std::ranges::all_of(text, [](unsigned char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
  }

  // The v2 protocol is used: the welcome advertised it and the legacy switch is not set.
  bool Feed2On() const
  {
    return feed_accept && feed_v >= 2 && Orca::UX::ReplayCapture::FeedRoomSwitch() != 1;
  }

  // ORCA_TEST_FEED_MUTE=<record>[:<seconds>]: from that record on this seat's room thread sends
  // neither "fd" nor "fs" (for good, or for that many seconds). The feed file is still written.
  struct FeedMute
  {
    int record = 0;
    double seconds = 0;
  };
  static const FeedMute& FeedMuteSwitch()
  {
    static const FeedMute s_mute = [] {
      FeedMute mute;
      const std::string text = Env("ORCA_TEST_FEED_MUTE");
      if (!text.empty())
      {
        mute.record = std::max(std::atoi(text.c_str()), 0);
        if (const std::size_t colon = text.find(':'); colon != std::string::npos)
          mute.seconds = std::max(std::atof(text.c_str() + colon + 1), 0.0);
      }
      return mute;
    }();
    return s_mute;
  }

  // "<record>:<seconds>" or "<a>:<b>": the feed's test switches. -1 when not set.
  struct FeedPair
  {
    int a = -1;
    double b = 0;
  };
  static FeedPair ReadFeedPair(const char* name)
  {
    FeedPair out;
    const std::string text = Env(name);
    if (text.empty())
      return out;
    out.a = std::max(std::atoi(text.c_str()), 0);
    if (const std::size_t colon = text.find(':'); colon != std::string::npos)
      out.b = std::max(std::atof(text.c_str() + colon + 1), 0.0);
    return out;
  }
  // ORCA_TEST_FEED_STRUGGLE=<record>:<seconds>: late frames are counted as if they were real.
  static const FeedPair& FeedStruggleSwitch()
  {
    static const FeedPair s_pair = ReadFeedPair("ORCA_TEST_FEED_STRUGGLE");
    return s_pair;
  }
  // ORCA_TEST_FEED_LAGQ=<record>:<seconds>: the feed's queue is not sent for that long.
  static const FeedPair& FeedLagSwitch()
  {
    static const FeedPair s_pair = ReadFeedPair("ORCA_TEST_FEED_LAGQ");
    return s_pair;
  }
  // ORCA_TEST_FEED_HEALTH=<p>:<rb>: the figures the notes report.
  static const FeedPair& FeedHealthSwitch()
  {
    static const FeedPair s_pair = ReadFeedPair("ORCA_TEST_FEED_HEALTH");
    return s_pair;
  }

  // What the note says: while the server's "nobody else can" holds, a struggle is not repeated.
  static std::string ShownState(const FeedHealth& h, Clock::time_point now)
  {
    return h.st == "bad" && h.lone_until && now < *h.lone_until ? "ok" : h.st;
  }

  static bool SlowFeed(const FeedHealth& h, Clock::time_point now)
  {
    return !h.first_record || now - *h.first_record < std::chrono::seconds(10) ||
           (h.lone_until && now < *h.lone_until) || h.st == "rest" || h.st == "stopped";
  }

  // The bytes the bucket allows now, after its refill.
  void RefillFeedBucket(Feed2& f, Clock::time_point now)
  {
    constexpr double ROOM = 2048;
    FeedHealth& h = f.health;
    const bool slow = !f.ended && SlowFeed(h, now);
    const double rate = f.ended ? 16384 : slow ? 1536 : 4096;
    if (h.bucket_at)
    {
      const double seconds = std::chrono::duration<double>(now - *h.bucket_at).count();
      h.bucket = std::min(ROOM, h.bucket + rate * std::max(seconds, 0.0));
    }
    h.bucket_at = now;
    if (f.role == "send" && std::exchange(h.slow_said, slow ? 1 : 0) != (slow ? 1 : 0))
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: slow start {}: at most {:.0f} bytes a second now{}; feed u {} "
                     "n {}, state {}, next record {}, {} in the shadow",
                     slow ? "on" : "off", rate, f.ended ? " (the game has ended here)" : "", f.u, f.n,
                     h.st, f.next, f.have);
    }
  }

  void SetFeedState(Feed2& f, const char* st, const std::string& why)
  {
    if (f.health.st == st)
      return;
    NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: state {} -> {}: {}; feed u {} n {}, role {}, p {}",
                   f.health.st, st, why, f.u, f.n, f.role, f.health.p);
    f.health.st = st;
  }

  // Looked at on every Tick, judged twice a second.
  void TickFeedHealth(Feed2& f, Clock::time_point now, size_t q)
  {
    using std::chrono::seconds;
    FeedHealth& h = f.health;
    if (h.closed)
      return;
    if (f.ended)
    {
      h.closed = true;
      const double played =
          h.first_record ? std::chrono::duration<double>(now - *h.first_record).count() : 0;
      if (!h.based)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: baseline cut short: the game ended {:.1f} s after "
                                "its first record; feed u {} n {}",
                       played, f.u, f.n);
      }
      if (h.st == "bad")
        SetFeedState(f, "ok", "the game has ended here");
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: game's figures: feed u {} n {}: {:.0f} s, late {} (worst "
                     "window {:.1f}, baseline {:.1f}), rollbacks {} depth {:.2f} (worst window "
                     "{:.2f}, baseline {:.2f}), most waiting {} characters, {} bytes of blocks sent "
                     "({:.0f} a second), pauses {}, futility {}, state {}",
                     f.u, f.n, played, h.late, h.worst_late, h.base_late, h.rollbacks,
                     h.rollbacks ? static_cast<double>(h.rerun) / static_cast<double>(h.rollbacks) : 0.0,
                     h.worst_depth, h.base_depth, h.most_q, h.wire_bytes,
                     played > 0 ? static_cast<double>(h.wire_bytes) / played : 0.0, h.p,
                     h.futile ? "yes" : "no", h.st);
      return;
    }
    if (f.have <= 0)
      return;
    if (!h.first_record)
    {
      h.first_record = now;
      h.last = Orca::UX::ReplayCapture::Health();
      h.looked = now;
      h.window_said = now;
      h.samples.push_back({now});
      return;
    }
    h.most_q = std::max(h.most_q, q);
    // The queue: over 8192 for a second. For 5 s after an order its catch-up is not a struggle.
    const bool after_order = h.order_at && now - *h.order_at < seconds(5);
    if (q <= 8192 || after_order)
    {
      h.backlog_since.reset();
      if (q > 8192 && !std::exchange(h.backlog_spared_said, true))
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: backlog not counted: after an order ({} "
                                "characters waiting); feed u {} n {}",
                       q, f.u, f.n);
      }
    }
    else if (!h.backlog_since)
    {
      h.backlog_since = now;
    }
    if (now - h.looked < std::chrono::milliseconds(500))
      return;
    h.looked = now;

    const auto counts = Orca::UX::ReplayCapture::Health();
    // A total below the last one: a new session, which counts from 0 again.
    const bool restarted = counts.rollbacks < h.last.rollbacks ||
                           counts.resimulated_frames < h.last.resimulated_frames ||
                           counts.stalls < h.last.stalls || counts.hitches < h.last.hitches;
    const Orca::UX::ReplayCapture::HealthCounts from =
        restarted ? Orca::UX::ReplayCapture::HealthCounts{} : h.last;
    h.last = counts;
    h.late += static_cast<u64>(std::max(counts.stalls - from.stalls, 0) +
                               std::max(counts.hitches - from.hitches, 0));
    h.rollbacks += static_cast<u64>(std::max(counts.rollbacks - from.rollbacks, 0));
    h.rerun += static_cast<u64>(std::max(counts.resimulated_frames - from.resimulated_frames, 0));
    if (const FeedPair& fake = FeedStruggleSwitch(); fake.a > 0 && !h.fake_over && f.have >= fake.a)
    {
      if (!h.fake_since)
      {
        h.fake_since = now;
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: TEST switch: late frames counted from record {} "
                                "for {} s (ORCA_TEST_FEED_STRUGGLE); feed u {} n {}",
                       f.have, fake.b, f.u, f.n);
      }
      if (std::chrono::duration<double>(now - *h.fake_since).count() >= fake.b)
        h.fake_over = true;
      else
        h.late += 10;
    }
    h.samples.push_back({now, h.late, h.rollbacks, h.rerun});
    while (h.samples.size() > 2 && now - h.samples[1].at >= std::chrono::milliseconds(1950))
      h.samples.pop_front();
    const FeedHealth::Sample& old = h.samples.front();
    const double span = std::chrono::duration<double>(now - old.at).count();
    const bool whole = span >= 1.9;
    // Per 2 s: a window is longer when the room thread itself was held up.
    h.window_late = static_cast<double>(h.late - old.late) * 2.0 / std::max(span, 2.0);
    h.window_rollbacks = h.rollbacks - old.rollbacks;
    h.window_depth = h.window_rollbacks ? static_cast<double>(h.rerun - old.rerun) /
                                              static_cast<double>(h.window_rollbacks) :
                                          0;
    const double played = std::chrono::duration<double>(now - *h.first_record).count();
    if (!h.based && played >= 10)
    {
      h.based = true;
      h.base_late = static_cast<double>(h.late) * 2.0 / played;
      h.base_depth = h.rollbacks < 5 ?
                         1.0 :
                         static_cast<double>(h.rerun) / static_cast<double>(h.rollbacks);
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: baseline: late {:.2f} in 2 s, depth {:.2f} ({} rollbacks) "
                     "over the first {:.1f} s; limits: late {:.2f}, depth {:.2f}; feed u {} n {}",
                     h.base_late, h.base_depth, h.rollbacks, played, 2 * h.base_late + 4,
                     h.base_depth + 1.0, f.u, f.n);
    }
    const bool late = h.based && whole && h.window_late > 2 * h.base_late + 4;
    // A burst of deep rollbacks stays in the 2 s window for 2 s, so depth counts only when it goes
    // on for 3 s: 5 to 10 rollbacks in one window are too few to judge by (runs of 2026-12-22:
    // about 116 triggers in 34 logs, most with next to no late frames).
    const bool deep_now = h.based && whole && h.window_rollbacks >= 5 &&
                          h.window_depth > h.base_depth + 1.0;
    if (!deep_now)
    {
      if (h.deep_since && now - *h.deep_since < seconds(3) && ++h.deep_blips <= 10)
      {
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: feed: rollback depth was high for {} ms only: no struggle "
                       "({} so far); depth now {:.2f} of {} rollbacks; feed u {} n {}",
                       std::chrono::duration_cast<std::chrono::milliseconds>(now - *h.deep_since)
                           .count(),
                       h.deep_blips, h.window_depth, h.window_rollbacks, f.u, f.n);
      }
      h.deep_since.reset();
    }
    else if (!h.deep_since)
    {
      h.deep_since = now;
    }
    const bool deep = deep_now && now - *h.deep_since >= seconds(3);
    const bool backlog = h.based ? h.backlog_since && now - *h.backlog_since >= seconds(1) :
                                   q > 65536;
    if (h.based && whole)
    {
      h.worst_late = std::max(h.worst_late, h.window_late);
      if (h.window_rollbacks >= 5)
        h.worst_depth = std::max(h.worst_depth, h.window_depth);
    }
    const auto figures = [&] {
      return fmt::format("late {:.1f} (limit 2 * {:.2f} + 4), depth {:.2f} of {} rollbacks (limit "
                         "{:.2f} + 1), {} characters waiting{}",
                         h.window_late, h.base_late, h.window_depth, h.window_rollbacks,
                         h.base_depth, q,
                         h.backlog_since ?
                             fmt::format(" (over 8192 for {} ms)",
                                         std::chrono::duration_cast<std::chrono::milliseconds>(
                                             now - *h.backlog_since).count()) :
                             std::string());
    };
    if (now - h.window_said >= seconds(10))
    {
      h.window_said = now;
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: window: {}; bucket {:.0f}, state {}, role {}, p {}, {} "
                     "rollbacks since the first record; feed u {} n {}, next {}, {} in the shadow",
                     figures(), h.bucket, h.st, f.role, h.p, h.rollbacks, f.u, f.n, f.next, f.have);
    }

    // The upload was not the cause: trouble that goes on 4 s into a pause.
    if (h.paused_at && f.role != "send" && (late || deep) && now - *h.paused_at >= seconds(4))
    {
      if (h.pause_counted)
        --h.p;
      h.futile = true;
      h.paused_at.reset();
      h.trouble = false;
      h.clean_since = now;
      SetFeedState(f, "ok",
                   fmt::format("futility: taken back: the trouble goes on 4 s into the pause ({}), "
                               "so sending was not its cause; late frames and rollback depth say "
                               "no more \"bad\" in this game",
                               figures()));
      return;
    }
    const bool trouble = backlog || (!h.futile && (late || deep));
    if (trouble)
    {
      h.clean_since.reset();
      if (!std::exchange(h.trouble, true))
      {
        h.trouble_sending = f.role == "send" && now - f.last_block <= seconds(2);
        h.trouble_why = fmt::format("struggle: {}{}{}: {}", late ? "late frames " : "",
                                    deep ? "rollback depth " : "", backlog ? "backlog " : "",
                                    figures());
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: {}; feed u {} n {}, state {}, role {}{}",
                       h.trouble_why, f.u, f.n, h.st, f.role,
                       h.trouble_sending ? "" : " (nothing was sent in the last 2 s: a pause for it "
                                                "is not counted)");
      }
    }
    else
    {
      h.trouble = false;
      if (!h.clean_since)
        h.clean_since = now;
    }
    const auto quiet_from = h.clean_since ? std::max(*h.clean_since, h.paused_at.value_or(*h.clean_since)) :
                                            now;
    const bool clean = h.clean_since && now - quiet_from >= seconds(5);
    const char* const usual = h.based ? "ok" : "base";
    if (h.st == "rest" || h.st == "stopped")
    {
      if (!clean)
        return;
      h.paused_at.reset();
      if (h.st == "rest")
        SetFeedState(f, usual, "clean for 5 s");
    }
    else if (trouble)
    {
      SetFeedState(f, "bad", h.trouble_why);
    }
    else if (h.st == "bad" ? clean : h.st != usual)
    {
      SetFeedState(f, usual, h.st == "bad" ? "clean for 5 s" : "the first 10 seconds are over");
    }
  }

  // The server took the feed from this seat because it said "bad".
  void PauseFeed(Feed2& f, Clock::time_point now)
  {
    FeedHealth& h = f.health;
    if (h.closed || h.st == "rest" || h.st == "stopped")
      return;
    h.pause_counted = h.trouble_sending;
    if (h.pause_counted)
      ++h.p;
    h.paused_at = now;
    SetFeedState(f, h.p >= 3 ? "stopped" : "rest",
                 h.p >= 3 ? std::string("paused (3 of 3): stopped for this game") :
                            fmt::format("paused ({} of 3){}", h.p,
                                        h.pause_counted ? "" : ", this one is not counted"));
  }

  // fd-note: nobody else can take over for `lone` seconds.
  void OnFeedNote(const picojson::object& m)
  {
    const std::string u = Str(m, "u");
    const std::optional<int> n = Int(m, "n", 0, std::numeric_limits<int>::max());
    const std::optional<int> lone = Int(m, "lone", 1, 600);
    if (!FeedTag8(u) || !n || !lone || !feed2 || feed2->u != u || feed2->n != *n || feed2->ended)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: fd-note ignored: {} (open {})",
                     !FeedTag8(u) || !n || !lone ? "not valid" : "not for the open game",
                     feed2 ? fmt::format("u {} n {}{}", feed2->u, feed2->n,
                                         feed2->ended ? ", ended" : "") :
                             std::string("none"));
      return;
    }
    feed2->health.lone_until = Now() + std::chrono::seconds(*lone);
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed: lone: nobody else can send: goes on slowly for {} s and says "
                   "\"ok\"; feed u {} n {}, state {}, role {}, next record {}, {} in the shadow",
                   *lone, u, *n, feed2->health.st, feed2->role, feed2->next, feed2->have);
  }

  // P0, once after every welcome that advertises the feed.
  void SendFeedHello()
  {
    const std::string u = Orca::UX::ReplayCapture::FeedProcessTag();
    const bool on = Orca::UX::ReplayCapture::FeedRoomSwitch() != -1;
    // The player's "Disallow Spectators" box (it was "Let others watch my casual games"), set by
    // the launcher (casual rooms only): ORCA_WATCH_ALLOW=0 when the box is ticked.
    const bool watch = Env("ORCA_WATCH_ALLOW") != "0";
    // ACCOUNTS-HOOK W2 begin (accounts and friends, 2026-12-24)
    // OWNER'S RULE: "Disallow Spectators" only hides the game from the Spectate list; somebody
    // with its link can still watch. So with the box ticked the hello says "unlisted" to a server
    // that offered it ("unlisted":1 in its feed object), and "off" as before to any other server:
    // stricter, never looser. false here: always "off", as before.
    constexpr bool HIDDEN_MEANS_UNLISTED = true;
    const char* const watch_word =
        watch ? "on" : HIDDEN_MEANS_UNLISTED && feed_unlisted ? "unlisted" : "off";
    // ACCOUNTS-HOOK W2 end
    const std::string test_pc = Env("ORCA_TEST_PLAYBACK_COMPAT");
    const int pc = test_pc.empty() ? Orca::UX::ReplayCapture::PLAYBACK_COMPAT :
                                     std::max(std::atoi(test_pc.c_str()), 0);
    const std::string text =
        fmt::format(R"({{"t":"fs","hello":1,"u":"{}","feed":"{}","watch":"{}","pc":{}}})", u,
                    on ? "on" : "off", watch_word, pc);
    const bool held = !test_now && net_delay.has_value();
    if (!(test_now || ws->IsOpen()) || !(SendRaw(text) || held))
      return;
    feed_hello_sent = true;
    NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: hello sent: u {}, feed {}{}, watch {}{}, pc {}{}", u,
                   on ? "on" : "off",
                   on ? "" : " (ORCA_REPLAY_FEED_ROOM=0: this player's game is not fed)",
                   watch_word,
                   watch          ? "" :
                   feed_unlisted ? " (ORCA_WATCH_ALLOW=0, Disallow Spectators: the game is kept "
                                   "off the Spectate list, a link still works)" :
                                   " (ORCA_WATCH_ALLOW=0, Disallow Spectators: this server knows "
                                   "no unlisted games, so the game is not to be watched at all)",
                   pc, test_pc.empty() ? "" : " (TEST switch ORCA_TEST_PLAYBACK_COMPAT)");
  }

  // The "feed" object of a welcome or a roster (S1). A welcome without it is a server that does
  // not feed: nothing new is sent to it.
  void NoteFeed(const picojson::object& m, const std::string& t)
  {
    const auto it = m.find("feed");
    const bool welcome = t == "welcome";
    if (welcome)
      feed_hello_sent = false;
    if (it == m.end() || !it->second.is<picojson::object>())
    {
      if (!welcome)
        return;
      feed_v = 0;
      feed_accept = false;
      feed_unlisted = false;  // ACCOUNTS-HOOK W2
      if (std::exchange(feed_said, 0) != 0)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: the server says nothing about the feed (a "
                                "server without it): nothing new is sent; ORCA_REPLAY_FEED_ROOM={}",
                       Orca::UX::ReplayCapture::FeedRoomSwitch() == 1 ?
                           "1, the legacy feed from seat 0 is on" :
                           "not 1, no feed");
      }
      return;
    }
    const auto& feed = it->second.get<picojson::object>();
    const int v = Int(feed, "v", 0, 1000).value_or(0);
    const bool accept = v >= 2 && feed.count("accept") && feed.at("accept").is<bool>() &&
                        feed.at("accept").get<bool>();
    feed_quiet = Int(feed, "quiet", 0, 3600).value_or(0);
    feed_v = v;
    feed_accept = accept;
    const int elect = Int(feed, "elect", 0, 1000).value_or(0) == 1 ? 1 : 0;
    const int hash = Int(feed, "hash", 0, 100000).value_or(0);
    const int chks = Int(feed, "chks", 0, 100000).value_or(0);
    // ACCOUNTS-HOOK W2 begin: read before the hello below is sent. Only a welcome sets it: a
    // roster's "feed" object may be a shorter one.
    if (welcome || feed.count("unlisted"))
    {
      const bool unlisted = Int(feed, "unlisted", 0, 1000).value_or(0) == 1;
      if (std::exchange(feed_unlisted, unlisted) != unlisted)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: the server {} unlisted games (a game hidden "
                                "from the Spectate list that a link still opens); from a '{}' "
                                "message",
                       unlisted ? "offers" : "does not offer", t.substr(0, 20));
      }
    }
    // ACCOUNTS-HOOK W2 end
    if (feed_elect != elect || feed_hash != hash || feed_chks != chks)
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: the server's settings: elect {} ({}), hash {} ({}), chks {} "
                     "({}); from a '{}' message",
                     elect, elect ? "it picks the sender" : "seat 0 starts sending", hash,
                     hash == Orca::UX::ReplayCapture::HASH_STEP ? "hashes go in the notes" :
                                                                  "no hashes",
                     chks,
                     chks == Orca::UX::ReplayCapture::CHKS_EVERY ? "the sender sends CHKS" :
                                                                   "no CHKS",
                     t.substr(0, 20));
      feed_elect = elect;
      feed_hash = hash;
      feed_chks = chks;
    }
    const int said = accept ? 2 : 1;
    if (std::exchange(feed_said, said) != said)
    {
      const int choice = Orca::UX::ReplayCapture::FeedRoomSwitch();
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: the server {} this room (v {}, accept {}, quiet {} s; from "
                     "a '{}' message); this game: {}",
                     accept ? "feeds" : "does not feed", v, accept ? "true" : "false", feed_quiet,
                     t.substr(0, 20),
                     choice == 1  ? "ORCA_REPLAY_FEED_ROOM=1, the legacy feed from seat 0" :
                     choice == -1 ? "ORCA_REPLAY_FEED_ROOM=0, off" :
                     accept       ? "prepares the feed (v2)" :
                                    "no feed");
    }
    // Also while "accept" is false: the hello carries this player's "watch" wish, and the server
    // tells only the seats that said hello when "accept" turns true.
    if (v >= 2 && !feed_hello_sent && Orca::UX::ReplayCapture::FeedRoomSwitch() != 1)
      SendFeedHello();
  }

  // Queued v2 texts of one feed are dropped (0: of every v2 feed). `keep_head`: its HEAD stays.
  void PurgeFeed2(u64 serial, bool keep_head)
  {
    constexpr u32 TAG_HEAD = 0x48454144;
    std::lock_guard lock(mutex);
    for (auto it = feed_texts.begin(); it != feed_texts.end();)
    {
      const bool mine = it->feed2 != 0 && (serial == 0 || it->feed2 == serial) &&
                        !(keep_head && it->tag == TAG_HEAD);
      if (!mine)
      {
        ++it;
        continue;
      }
      feed_text_bytes -= std::min(feed_text_bytes, it->text.size());
      it = feed_texts.erase(it);
    }
  }

  bool QueueFeed2(const Feed2& f, const std::vector<u8>& block, u32 tag)
  {
    constexpr size_t TEXT_LIMIT = 60000;
    constexpr u32 TAG_HEAD = 0x48454144;
    std::string text = R"({"t":"fd","b":")" + EncodeInlineKeyframe(block) +
                       fmt::format(R"(","u":"{}","n":{})", f.u, f.n);
    if (tag == TAG_HEAD)
      text += fmt::format(R"(,"k":"{}")", f.key);
    text += "}";
    if (text.size() >= TEXT_LIMIT)
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: refused a v2 block of {} bytes (tag {:08x}): its message "
                     "would be {} characters, the limit is {}",
                     block.size(), tag, text.size(), TEXT_LIMIT);
      return false;
    }
    std::lock_guard lock(mutex);
    if (tag == TAG_HEAD)
    {
      feed_dropped = false;
      feed_queued = 0;
      ++feed_number;
    }
    feed_text_bytes += text.size();
    ++feed_queued;
    feed_texts.push_back({std::move(text), tag, block.size(), false, f.serial});
    return true;
  }

  void Feed2Off(Feed2& f, const std::string& why)
  {
    if (f.role == "off")
      return;
    PurgeFeed2(f.serial, false);
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed: role now off: {}; feed u {} n {} was {}, next record {}, {} "
                   "in the shadow, {} blocks {} records sent",
                   why, f.u, f.n, f.role, f.next, f.have, f.blocks, f.records);
    f.role = "off";
    f.off_why = why;
    f.off_noted = false;
  }

  // P2.
  void SendFeedNote(Feed2& f, Clock::time_point now)
  {
    size_t waiting;
    {
      std::lock_guard lock(mutex);
      waiting = feed_text_bytes;
    }
    const FeedPair& test = FeedHealthSwitch();
    const int p = test.a >= 0 ? test.a : f.health.p;
    const u64 rb = test.a >= 0 ? static_cast<u64>(test.b) :
                                 std::min<u64>(f.health.rollbacks, 0x7FFFFFFF);
    const std::string st = ShownState(f.health, now);
    std::string text =
        fmt::format(R"({{"t":"fs","u":"{}","n":{},"have":{},"role":"{}","q":{},"st":"{}","p":{},"rb":{})",
                    f.u, f.n, f.have, f.role, waiting, st, p, rb);
    if (feed_hash == Orca::UX::ReplayCapture::HASH_STEP && f.hk > 0)
      text += fmt::format(R"(,"hk":{},"hi":"{}","hs":"{}","hh":{})", f.hk, f.hi, f.hs, f.hh);
    text += "}";
    // A note is never kept: one that can't go is dropped, the next comes a second later.
    f.last_note = now;
    const bool held = !test_now && net_delay.has_value();
    if (!(test_now || ws->IsOpen()) || !(SendRaw(text) || held))
      return;
    if (f.role == "off")
      f.off_noted = true;
    f.noted_st = st;
    if (++f.notes == 1 || f.notes % 10 == 0 || f.role == "off")
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: note sent: feed u {} n {}: have {}, role {}, queue {} "
                     "characters, next record {}{} (note {}); state {}, p {}, rb {}{}, hash step {} "
                     "input {} state {} ({} missing)",
                     f.u, f.n, f.have, f.role, waiting, f.next,
                     f.ended ? ", the feed has ended here" : "", f.notes, st, p, rb,
                     test.a >= 0 ? " (TEST switch ORCA_TEST_FEED_HEALTH)" : "", f.hk,
                     f.hi.empty() ? "none" : f.hi, f.hs.empty() ? "none" : f.hs, f.hh);
    }
  }

  // `leaving`: the exit path, where the byte bucket is passed over (a leaver's cut end must go).
  void ServeFeed2(Feed2& f, Clock::time_point now, bool eager, bool current, bool leaving)
  {
    namespace Capture = Orca::UX::ReplayCapture;
    constexpr u32 TAG_HEAD = 0x48454144, TAG_RECS = 0x52454353, TAG_ENDF = 0x454E4446;
    constexpr size_t DEEP = 256 * 1024;
    constexpr size_t PER_TICK = 64 * 1024;
    // An ended feed is served for 20 s past its end or its last order.
    if (f.ended && now - f.touched > std::chrono::seconds(20) && !eager)
      return;
    if (const FeedMute& mute = FeedMuteSwitch();
        mute.record > 0 && current && !f.mute_over && f.have >= mute.record)
    {
      if (!f.muted_since)
      {
        f.muted_since = now;
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: feed: TEST switch: muted from record {} for {} (ORCA_TEST_FEED_"
                       "MUTE): neither fd nor fs is sent; feed u {} n {}, role {}, next record {}, "
                       "{} in the shadow",
                       mute.record,
                       mute.seconds > 0 ? fmt::format("{} s", mute.seconds) : std::string("good"),
                       f.u, f.n, f.role, f.next, f.have);
      }
      if (mute.seconds > 0 &&
          std::chrono::duration<double>(now - *f.muted_since).count() >= mute.seconds)
      {
        f.mute_over = true;
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: TEST switch: the mute is over after {} s; "
                                "sending goes on from record {}",
                       mute.seconds, f.next);
      }
      else
      {
        // Only the count is kept current, so the log shows what was held back.
        Orca::UX::ReplayCapture::FeedShadowView held;
        Orca::UX::ReplayCapture::FeedShadowBlocks(f.u, f.n, f.next, 0, 1, &held);
        if (held.found)
          f.have = held.have;
        return;
      }
    }
    if (const FeedPair& lag = FeedLagSwitch();
        lag.a > 0 && current && !feed_lag_until && f.have >= lag.a)
    {
      feed_lag_until = now + std::chrono::milliseconds(static_cast<int>(lag.b * 1000));
      NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: TEST switch: the queue is not sent for {} s from "
                              "record {} on (ORCA_TEST_FEED_LAGQ); feed u {} n {}, role {}",
                     lag.b, f.have, f.u, f.n, f.role);
    }
    bool want_blocks = f.role == "send" && f.head_sent && !f.await_order;
    size_t waiting;
    {
      std::lock_guard lock(mutex);
      waiting = feed_text_bytes;
    }
    if (want_blocks && waiting > DEEP)
    {
      // The shadow is the buffer: nothing more is built while the socket is behind. The seat
      // stays the sender and says "bad" (TickFeedHealth's backlog), so another one can take over.
      want_blocks = false;
      if (!f.deep_since)
      {
        f.deep_since = now;
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: backlog: {} characters wait to be sent: no more "
                                "blocks are built until the queue is shorter; feed u {} n {}",
                       waiting, f.u, f.n);
      }
    }
    else
    {
      f.deep_since.reset();
    }
    RefillFeedBucket(f, now);
    // Blocks under 256 bytes of room would be mostly overhead: the bucket is given a moment.
    const size_t room = leaving                 ? PER_TICK :
                        f.health.bucket >= 256 ? static_cast<size_t>(f.health.bucket) :
                                                 0;
    const int min_records =
        eager || f.ended || now - f.last_block >= std::chrono::milliseconds(100) ? 1 : 6;
    Orca::UX::ReplayCapture::FeedShadowView view;
    const std::vector<std::vector<u8>> blocks = Orca::UX::ReplayCapture::FeedShadowBlocks(
        f.u, f.n, f.next, want_blocks && f.role == "send" ? room : 0, min_records, &view);
    if (!view.found)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: feed u {} n {} is no longer held by the game (two "
                              "newer feeds began); forgotten here (role {}, next record {})",
                     f.u, f.n, f.role, f.next);
      PurgeFeed2(f.serial, false);
      f.gone = true;
      return;
    }
    f.have = view.have;
    f.hk = view.hk;
    f.hi = view.hi;
    f.hs = view.hs;
    f.hh = view.hh;
    if (view.ended && !f.ended)
    {
      f.ended = true;
      f.ended_at = now;
      f.touched = now;
    }
    TickFeedHealth(f, now, waiting);
    if (view.over && f.role != "off")
      Feed2Off(f, fmt::format("shadow cap: the shadow holds {} bytes", view.bytes));
    if (!f.head_sent && f.role != "off")
    {
      if (QueueFeed2(f, f.head, TAG_HEAD))
      {
        f.head_sent = true;
        f.head_at = now;
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: feed: HEAD queued: feed u {} n {} key {}, {} bytes, role {}{}, "
                       "{} records in the shadow",
                       f.u, f.n, f.key, f.head.size(), f.role,
                       f.await_order ? " (after a socket replace: waiting for the server's order)" :
                                       "",
                       f.have);
      }
      else
      {
        Feed2Off(f, "refused: the HEAD does not fit a room message");
      }
    }
    if (!blocks.empty() && f.role == "send")
    {
      const int from = f.next;
      bool refused = false;
      for (const std::vector<u8>& block : blocks)
      {
        if (!QueueFeed2(f, block, TAG_RECS))
        {
          refused = true;
          break;
        }
      }
      if (refused)
      {
        Feed2Off(f, "refused: a RECS block does not fit a room message");
      }
      else
      {
        f.next = view.next;
        f.last_block = now;
        for (const std::vector<u8>& block : blocks)
        {
          f.health.wire_bytes += block.size();
          if (!leaving)
            f.health.bucket -= static_cast<double>(block.size());
        }
        f.blocks += blocks.size();
        f.records += static_cast<u64>(view.next - from);
        if (std::exchange(f.order_fresh, false))
        {
          NOTICE_LOG_FMT(NETPLAY,
                         "Orca room: feed: RECS {}-{} sent from the shadow after an order (from "
                         "{}): {} records in {} blocks, overlap of {} with what this seat sent "
                         "before; feed u {} n {}, {} in the shadow",
                         from + 1, view.next, f.order_from, view.next - from, blocks.size(),
                         std::max(0, std::min(f.high, view.next) - from), f.u, f.n, f.have);
        }
        f.high = std::max(f.high, f.next);
      }
    }
    const int limit =
        view.ended ? std::min(view.have, static_cast<int>(std::min<u32>(view.total, 0x7FFFFFFF))) :
                     view.have;
    if (want_blocks && f.role == "send" && !leaving && limit - f.next >= 60 &&
        f.health.bucket < 256 && now - f.health.held_said >= std::chrono::seconds(10))
    {
      f.health.held_said = now;
      NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: rate limit held {} records back (at least {} bytes; "
                              "bucket {:.0f}); feed u {} n {}, next record {}, {} in the shadow",
                     limit - f.next, limit - f.next, f.health.bucket, f.u, f.n, f.next, f.have);
    }
    // The gameplay checksums of the steps whose records went out. They may leave the bucket a
    // little below 0 (the records then wait for it), so a long catch-up never starves them.
    const bool checks_wanted = feed_chks == Capture::CHKS_EVERY;
    while (checks_wanted && want_blocks && f.role == "send" &&
           (f.next - 1) / Capture::HASH_STEP > f.chks_step)
    {
      if (!leaving && f.health.bucket <= -256)
        break;
      int next_step = f.chks_step;
      const std::vector<u8> block = Capture::FeedShadowChecks(
          f.u, f.n, f.chks_step, f.next,
          leaving ? PER_TICK : static_cast<size_t>(std::max(f.health.bucket, 0.0)), &next_step);
      if (block.empty() || !QueueFeed2(f, block, Capture::FEED_CHKS))
        break;
      if (f.chks_step == 0 || next_step / 10 != f.chks_step / 10)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: CHKS for records {}-{} queued ({} bytes); feed u "
                                "{} n {}, next record {}",
                       f.chks_step * Capture::HASH_STEP + 1, next_step * Capture::HASH_STEP,
                       block.size(), f.u, f.n, f.next);
      }
      f.chks_step = next_step;
      f.health.wire_bytes += block.size();
      if (!leaving)
        f.health.bucket -= static_cast<double>(block.size());
    }
    if (feed_elect == 1 && f.head_sent && !f.ordered && !f.ended && f.role != "off" &&
        now - f.head_at >= std::chrono::seconds(5) && !std::exchange(f.no_order_said, true))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: feed: no order 5 s after the HEAD (the server may still be "
                              "waiting for the other seats' HEADs); feed u {} n {}, role {}, {} in "
                              "the shadow",
                     f.u, f.n, f.role, f.have);
    }
    // The end closes the game at the server, so the last CHKS goes before it.
    const bool checks_done = !checks_wanted || (limit - 1) / Capture::HASH_STEP <= f.chks_step;
    if (view.ended && !f.endf_sent && f.head_sent && !f.await_order && f.role != "off" &&
        (f.role == "standby" || (f.next >= limit && checks_done)))
    {
      if (QueueFeed2(f, view.endf, TAG_ENDF))
      {
        f.endf_sent = true;
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: feed: ENDF queued: feed u {} n {}: total {}, reason {}, role "
                       "{} at the end, next record {}, shadow {} records {} bytes, {} blocks {} "
                       "records sent by this seat",
                       f.u, f.n, view.total, view.reason, f.role, f.next, view.have, view.bytes,
                       f.blocks, f.records);
      }
      else
      {
        Feed2Off(f, "refused: the ENDF does not fit a room message");
      }
    }
    // At once when the state changes, but never so often that the server's 5 a second is passed.
    if (f.head_sent && (now - f.last_note >= std::chrono::seconds(1) ||
                        (f.role == "off" && !f.off_noted) ||
                        (f.notes > 0 && f.noted_st != ShownState(f.health, now) &&
                         now - f.last_note >= std::chrono::milliseconds(350))))
    {
      SendFeedNote(f, now);
    }
  }

  void TickFeed2(Clock::time_point now, bool leaving = false)
  {
    std::deque<Feed2In> arrived;
    int my_seat;
    {
      std::lock_guard lock(mutex);
      arrived.swap(feed2_in);
      my_seat = seat;
    }
    for (Feed2In& in : arrived)
    {
      if (feed2)
      {
        if (feed2_last)
          PurgeFeed2(feed2_last->serial, false);
        feed2_last = std::move(feed2);
      }
      Feed2 f;
      f.serial = ++feed2_serial;
      f.u = std::move(in.u);
      f.n = in.n;
      f.key = std::move(in.key);
      f.head = std::move(in.head);
      // elect: every seat waits for the server's order. Without it (build A's server) seat 0 starts
      // sending without waiting and the server confirms or changes it (S2).
      f.role = my_seat == 0 && feed_elect != 1 ? "send" : "standby";
      f.touched = now;
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: opened: feed u {} n {} key {}, HEAD {} bytes, seat {}, "
                     "starts as {}{}; v2 {} (v {}, accept {}), hello sent {}",
                     f.u, f.n, f.key, f.head.size(), my_seat, f.role,
                     feed_elect == 1 ? ", the server picks (elect)" : "", Feed2On() ? "on" : "OFF",
                     feed_v.load(), feed_accept.load() ? "true" : "false",
                     feed_hello_sent ? "yes" : "no");
      feed2 = std::move(f);
    }
    const bool poke = feed2_poke.exchange(false);
    if (!feed2 && !feed2_last)
      return;
    // "accept" only says whether NEW feeds are taken (the server puts it in every roster and it
    // turns false when its stored feeds are full). A feed is decided once, at its HEAD
    // (ReplayCapture's FeedRoomDecide, which opens it here only when accept was true); a feed
    // already open is served to its end, as the server keeps taking its blocks. Going silent
    // here would end the game "lost" for the watchers after the server's quiet time.
    if (feed_v < 2 || Orca::UX::ReplayCapture::FeedRoomSwitch() == 1)
      return;
    if (const bool refused = !feed_accept; refused != feed2_noaccept_said)
    {
      feed2_noaccept_said = refused;
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: the server's accept is now {} with a feed open (current {}, "
                     "ended {}): {}",
                     refused ? "false" : "true",
                     feed2 ? fmt::format("u {} n {}", feed2->u, feed2->n) : std::string("none"),
                     feed2_last ? fmt::format("u {} n {}", feed2_last->u, feed2_last->n) :
                                  std::string("none"),
                     refused ? "the open feed is still sent to its end; only new feeds are not "
                               "started" :
                               "new feeds are started again");
    }
    if (!feed_hello_sent)
    {
      SendFeedHello();
      if (!feed_hello_sent)
        return;
    }
    // The ended feed first: its end goes before the next feed's HEAD.
    if (feed2_last)
      ServeFeed2(*feed2_last, now, leaving || poke, false, leaving);
    if (feed2)
      ServeFeed2(*feed2, now, leaving || poke, true, leaving);
    if (feed2_last && feed2_last->gone)
      feed2_last.reset();
    if (feed2 && feed2->gone)
      feed2.reset();
  }

  // S2: the server's order for one feed of this seat.
  void OnFeedRole(const picojson::object& m)
  {
    const auto shown = [](std::string text) {
      text.resize(std::min<std::size_t>(text.size(), 80));
      for (char& c : text)
      {
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) >= 0x7F)
          c = ' ';
      }
      return text;
    };
    const std::string u = Str(m, "u");
    const std::string role = Str(m, "role");
    const std::string why = shown(Str(m, "why"));
    const std::optional<int> n = Int(m, "n", 0, std::numeric_limits<int>::max());
    const std::optional<int> from = Int(m, "from", 0, 1000000);
    const bool known_role = role == "send" || role == "standby" || role == "off";
    if (!FeedTag8(u) || !n || !known_role || (m.count("from") && !from) ||
        (role == "send" && !from))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: feed order: ignored: not valid (u '{}', n {}, role "
                              "'{}', from {})",
                     shown(u), n ? std::to_string(*n) : std::string("bad"), shown(role),
                     from ? std::to_string(*from) : std::string("bad or none"));
      return;
    }
    const auto now = Now();
    Feed2* f = feed2 && feed2->u == u && feed2->n == *n           ? &*feed2 :
               feed2_last && feed2_last->u == u && feed2_last->n == *n ? &*feed2_last :
                                                                          nullptr;
    const int at = from.value_or(0);
    if (!f)
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed order: role {}, from {}, u {}, n {}, why '{}': ignored: no "
                     "such feed here (open {}, last {})",
                     role, at, u, *n, why,
                     feed2 ? fmt::format("u {} n {}", feed2->u, feed2->n) : std::string("none"),
                     feed2_last ? fmt::format("u {} n {}", feed2_last->u, feed2_last->n) :
                                  std::string("none"));
      return;
    }
    const char* const which = f == (feed2 ? &*feed2 : nullptr) ? "the open feed" : "the last ended";
    if (f->role == "off" && role != "off")
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed order: role {}, from {}, u {}, n {}, why '{}': ignored for "
                     "{}: this seat resigned ({}); it says so again",
                     role, at, u, *n, why, which, f->off_why);
      f->off_noted = false;
      return;
    }
    // The first "send from 0" on the socket this seat began sending on only confirms: every
    // record it sent since its HEAD is already on its way in order.
    const bool confirms = role == "send" && f->role == "send" && at == 0 && f->head_sent &&
                          !f->await_order && !f->order_fresh && f->order_from == -1;
    const std::string was = f->role;
    const int next_before = f->next;
    const auto pause_it = m.find("pause");
    const bool pause = role == "standby" && pause_it != m.end() && pause_it->second.is<bool>() &&
                       pause_it->second.get<bool>();
    f->ordered = true;
    f->health.order_at = now;
    f->health.backlog_spared_said = false;
    if (role == "send")
      f->health.paused_at.reset();
    if (confirms)
    {
      f->order_from = 0;
    }
    else
    {
      PurgeFeed2(f->serial, true);
      f->role = role;
      f->await_order = false;
      f->endf_sent = false;
      if (role == "send")
      {
        f->next = at;
        f->chks_step = at / Orca::UX::ReplayCapture::HASH_STEP;
        f->order_fresh = true;
        f->order_from = at;
        f->last_block = {};
      }
      else if (role == "off")
      {
        f->off_why = "the server said off: " + why;
        f->off_noted = true;
      }
    }
    f->touched = now;
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed order: role {}, from {}, u {}, n {}, why '{}': applied to {}"
                   "{}: role was {}, next record was {}, now {}; {} in the shadow, {} sent before "
                   "(overlap {}){}{}",
                   role, at, u, *n, why, which,
                   confirms ? " (confirms what this seat is already sending: no resend)" : "", was,
                   next_before, f->next, f->have, f->high,
                   role == "send" ? std::max(0, f->high - at) : 0,
                   f->ended ? "; the feed has ended here" : "", pause ? "; pause" : "");
    if (pause)
      PauseFeed(*f, now);
  }

  // A new room socket: nothing of a v2 feed is sent again by itself. Each feed's HEAD goes again
  // and the server answers with an order (plan 2.3 H2 / H4).
  void Feed2SocketReplaced()
  {
    feed_hello_sent = false;
    if (!feed2 && !feed2_last)
      return;
    PurgeFeed2(0, false);
    for (Feed2* f : {feed2_last ? &*feed2_last : nullptr, feed2 ? &*feed2 : nullptr})
    {
      if (!f)
        continue;
      f->head_sent = false;
      f->await_order = true;
      f->endf_sent = false;
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: the room socket was replaced: feed u {} n {} (role {}, next "
                     "record {}, {} in the shadow{}) sends its HEAD again after the hello and "
                     "waits for the server's order",
                     f->u, f->n, f->role, f->next, f->have, f->ended ? ", ended" : "");
    }
  }

  // The exit path: what the feed still has to send goes out before "leave" (a game's last RECS
  // and its ENDF), for at most 500 ms.
  void FlushFeedBeforeLeave()
  {
    {
      std::lock_guard lock(mutex);
      if (feed_texts.empty() && !feed2 && !feed2_last && feed2_in.empty())
        return;
    }
    const auto from = Clock::now();
    u64 sent_before;
    {
      std::lock_guard lock(mutex);
      sent_before = feed_total_sent;
    }
    size_t left = 0;
    for (;;)
    {
      TickFeed2(Now(), true);
      {
        std::lock_guard lock(mutex);
        feed_retry_at = {};
      }
      FlushFeed();
      {
        std::lock_guard lock(mutex);
        left = feed_texts.size();
      }
      if (left == 0 || Clock::now() - from >= std::chrono::milliseconds(500) ||
          !(test_now || ws->IsOpen()))
      {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    u64 sent_after;
    {
      std::lock_guard lock(mutex);
      sent_after = feed_total_sent;
    }
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed: flushed before leaving: {} blocks, {:.0f} ms, {} left unsent",
                   sent_after - sent_before,
                   std::chrono::duration<double, std::milli>(Clock::now() - from).count(), left);
  }

  void RequeueFeed()
  {
    Feed2SocketReplaced();
    constexpr u32 TAG_HEAD = 0x48454144;
    std::lock_guard lock(mutex);
    if (feed_number == 0)
      return;
    const auto newer = std::find_if(feed_texts.begin(), feed_texts.end(),
                                    [](const FeedText& item) { return item.tag == TAG_HEAD; });
    const bool has_newer = newer != feed_texts.end();
    if (feed_kept_over)
    {
      // The copy is gone, so the feed can't be made whole again: it is dead for the room. What is
      // left of it in the queue is dropped; a newer feed behind it is kept.
      size_t blocks = 0, bytes = 0;
      while (!feed_texts.empty() && feed_texts.front().tag != TAG_HEAD)
      {
        const size_t size = feed_texts.front().text.size();
        if (feed_texts.front().again)
          feed_again_bytes -= std::min(feed_again_bytes, size);
        feed_text_bytes -= std::min(feed_text_bytes, size);
        bytes += size;
        ++blocks;
        feed_texts.pop_front();
      }
      if (!has_newer && !feed_sent_ended)
        feed_dropped = true;
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed {}: the room socket was replaced and this feed is past the "
                     "{} characters kept for sending it again ({} blocks went out, {}): {}; {} "
                     "waiting blocks {} characters of it dropped; {} blocks {} characters waiting",
                     feed_sent_number, FEED_KEEP_CAP, feed_sent,
                     feed_sent_ended ? "its ENDF too" : "no ENDF yet",
                     has_newer ? "a newer feed is queued and goes on" :
                     feed_sent_ended ? "watchers may miss its last blocks" :
                                       "THIS FEED STOPS HERE, the next feed starts sending again",
                     blocks, bytes, feed_texts.size(), feed_text_bytes);
      return;
    }
    if (feed_kept.empty())
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: the room socket was replaced; no block to send again ({} "
                     "blocks {} characters waiting)",
                     feed_texts.size(), feed_text_bytes);
      return;
    }
    if (has_newer)
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed {}: the room socket was replaced; its {} sent blocks {} "
                     "characters are NOT sent again, a newer feed is already queued ({}); {} "
                     "blocks {} characters waiting",
                     feed_sent_number, feed_kept.size(), feed_kept_bytes,
                     feed_sent_ended ? "its ENDF went out" :
                                       "no ENDF yet, watchers may see it damaged",
                     feed_texts.size(), feed_text_bytes);
      feed_kept.clear();
      feed_kept_bytes = 0;
      return;
    }
    const size_t blocks = feed_kept.size(), bytes = feed_kept_bytes;
    while (!feed_kept.empty())
    {
      feed_kept.back().again = true;
      feed_texts.push_front(std::move(feed_kept.back()));
      feed_kept.pop_back();
    }
    feed_kept_bytes = 0;
    feed_text_bytes += bytes;
    feed_again_bytes += bytes;
    feed_retry_at = {};
    ++feed_requeues;
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed {}: the room socket was replaced; {} blocks {} characters "
                   "that went out on the lost socket are queued again from the HEAD ({}; time {} "
                   "this is done); {} blocks {} characters waiting now",
                   feed_sent_number, blocks, bytes,
                   feed_sent_ended ? "the feed had ended, its ENDF goes again too" :
                                     "the feed is still running",
                   feed_requeues, feed_texts.size(), feed_text_bytes);
    // FlushFeed counts the HEAD again.
    if (feed_sent_number > 0)
      --feed_sent_number;
  }

  void FlushLobby()
  {
    if (QueueRecovery() && (reconnect.since || (!test_now && !ws->IsOpen())))
      return;
    FlushReportOutbox();
    std::string current_match, room_queue;
    bool desync, fault, done, stall;
    std::vector<HeldReport> ready;
    {
      std::lock_guard lock(mutex);
      current_match = match_id;
      room_queue = ReportQueue();
      done = set_done;
      desync = std::exchange(desync_pending, false);
      fault = std::exchange(fault_pending, false);
      stall = std::exchange(stall_pending, false);
      const auto now = Clock::now();
      while (!reports.empty())
      {
        if (room_queue == "private")
        {
          reports.pop_front();
          continue;
        }
        if (current_match.empty())
        {
          if (now - reports.front().at < REPORT_HOLD)
            break;
          NOTICE_LOG_FMT(NETPLAY, "Orca room: a game's {} found no room match in {} s: dropped",
                       reports.front().game_start ? "start" :
                       reports.front().set_end    ? "set end" :
                                                    "report",
                       REPORT_HOLD.count());
          reports.pop_front();
          continue;
        }
        ready.push_back(std::move(reports.front()));
        reports.pop_front();
      }
    }
    if (room_queue == "private" || current_match.empty())
      return;
    if (desync && !finish_sent && !done)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: the games went apart: the room's match is void");
      SendFinish(current_match, "", "desync");
      return;
    }
    if (fault && !finish_sent && !done)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: the session ended for the opponent's doing: the room's "
                              "match is void");
      SendFinish(current_match, "", "fault");
      return;
    }
    if (stall && !QueueRecovery() && room_queue == "ranked" && !finish_sent && !done)
    {
      if (const std::string mine = MyId(); !mine.empty())
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: the opponent stalled: claiming the set");
        SendFinish(current_match, mine, "");
        stall_claimed = true;
        return;
      }
    }
    if (room_queue == "ranked" && (finish_sent || done))
      return;
    for (const HeldReport& held : ready)
    {
      if (held.game_start)
        SendGameStart(held.report.start, current_match, room_queue, finish_sent || done);
      else if (held.set_end)
        SendSetEnd(held.report, current_match, room_queue);
      else
        SendReport(held.report, current_match, room_queue);
    }
  }

  std::string LocalDetail(const picojson::object& event, const std::string& id) const
  {
    if (doubles)
    {
      if (const auto d = event.find("detail"); d != event.end() && d->second.is<picojson::object>() &&
          d->second.get<picojson::object>().count("c"))
        return d->second.serialize();
      const auto sent = sent_detail.find(id);
      return sent == sent_detail.end() ? "" : sent->second;
    }
    std::vector<int> c, st;
    int stage = -1, to = 0;
    bool have = false;
    const auto from = [&](const picojson::object& d) {
      const auto ints = [&](const char* key, std::vector<int>* out) {
        const auto it = d.find(key);
        if (it == d.end() || !it->second.is<picojson::array>())
          return false;
        for (const auto& v : it->second.get<picojson::array>())
        {
          if (!v.is<double>() || out->size() >= 2)
            return false;
          out->push_back(static_cast<int>(v.get<double>()));
        }
        return out->size() == 2;
      };
      const auto s = Int(d, "st", -1, 1 << 30), t = Int(d, "to", 0, 1);
      if (!s || !t || !ints("c", &c) || !ints("s", &st))
        return false;
      stage = *s;
      to = *t;
      return true;
    };
    if (const auto it = event.find("detail");
        it != event.end() && it->second.is<picojson::object>())
      have = from(it->second.get<picojson::object>());
    if (!have)
    {
      c.clear();
      st.clear();
      picojson::value sent;
      if (const auto it = sent_detail.find(id);
          it != sent_detail.end() && Json::ParseJson(it->second, &sent) &&
          sent.is<picojson::object>())
      {
        have = from(sent.get<picojson::object>());
      }
    }
    if (!have)
      return "";
    if (MySlot() == 1)
    {
      std::swap(c[0], c[1]);
      std::swap(st[0], st[1]);
    }
    return fmt::format("{{\"st\":{},\"c\":[{},{}],\"s\":[{},{}],\"to\":{}}}", stage, c[0], c[1],
                       st[0], st[1], to);
  }

  static Orca::UX::SetEnd::Outcome OutcomeOf(const std::string& out)
  {
    using Orca::UX::SetEnd::Outcome;
    return out == "won"  ? Outcome::Won :
           out == "lost" ? Outcome::Lost :
           out == "draw" ? Outcome::Draw :
                           Outcome::Void;
  }

  struct Verdict
  {
    std::string out, why;
    std::string winner;
  };
  Verdict ReadVerdict(const picojson::object& event, const std::string& id) const
  {
    Verdict v;
    const bool is_void = event.count("void") && event.at("void").evaluate_as_boolean();
    const bool draw = event.count("draw") && event.at("draw").evaluate_as_boolean();
    if (const auto it = event.find("ranking");
        it != event.end() && it->second.is<picojson::array>() &&
        !it->second.get<picojson::array>().empty() &&
        it->second.get<picojson::array>()[0].is<std::string>())
    {
      v.winner = it->second.get<picojson::array>()[0].get<std::string>();
    }
    if (is_void)
    {
      v.out = "void";
      v.winner.clear();
      if (Str(event, "reason") == "too_far")
        v.why = "too_far";
      else if (const auto it = void_why.find(id); it != void_why.end())
        v.why = it->second;
      else if (Str(event, "reason").find("could not be recorded") != std::string::npos)
        v.why = "unrecorded";
      else
        v.why = id == "$final" ? "unrecorded" : "mismatch";
      return v;
    }
    if (draw)
    {
      v.out = "draw";
      v.winner.clear();
      return v;
    }
    if (doubles)
    {
      const int team = TeamOf(v.winner);
      if (team < 0)
        return {"void", "teams", ""};
      if (const auto d = event.find("detail"); d != event.end() && d->second.is<picojson::object>())
        if (const auto tw = Int(d->second.get<picojson::object>(), "tw", 0, 1); tw && *tw != team)
          return {"void", "mismatch", ""};
      v.winner = TeamId(team);
    }
    v.out = !v.winner.empty() && v.winner == MyScoreId() ? "won" : "lost";
    return v;
  }

  std::string Score() const
  {
    return fmt::format("[{},{}]", tally.Wins(MyScoreId()), tally.Wins(TheirScoreId()));
  }

  void OnGameResult(const picojson::object& m)
  {
    std::string current_match;
    {
      std::lock_guard lock(mutex);
      current_match = match_id;
    }
    const std::string id = Str(m, "id"), match = Str(m, "matchId");
    const bool pending = pending_ranked_final && Str(*pending_ranked_final, "matchId") == match &&
        std::ranges::any_of(report_outbox, [&](const PendingReport& entry) {
          return entry.match == match && entry.id == id;
        });
    if ((!pending && (current_match.empty() || match != current_match)) || id.size() > 64 ||
        !verdicts_seen.insert(match + "/" + id).second)
    {
      return;
    }
    AckMatchReport(match, id);
    const Verdict v = ReadVerdict(m, id);
    std::optional<SetTally::End> end = tally.Game(v.winner);
    NoteKnownGames();
    int n = 0;
    if (const auto it = game_numbers.find(id); it != game_numbers.end())
      n = it->second;
    else if (id.size() > 1 && id[0] == 'g')
      n = std::atoi(id.c_str() + 1);
    if (block_ids.count(id))
    {
      end.reset();
      if (const auto it = set_ends.find(id); it != set_ends.end())
        end = TallyEndOf(it->second);
    }
    if (end && early_waiting.contains(id))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: game {} ends the set; finish waits for its results screen",
                     id);
      held_ends[id] = *end;
      end.reset();
    }
    const std::string d = LocalDetail(m, id);
    ResultLine(
        fmt::format("{{\"q\":\"ranked\",\"k\":\"game\",\"n\":{},\"out\":\"{}\"{},\"score\":{}{}}}",
                    n, v.out, v.why.empty() ? "" : fmt::format(",\"why\":\"{}\"", v.why), Score(),
                    d.empty() ? "" : ",\"d\":" + d));
    const std::string score = Score();
    NOTICE_LOG_FMT(NETPLAY, "Orca room: game {} {} for this player, set {}", id, v.out, score);
    if (end && !finish_sent && !verdicts_seen.contains(match + "/$final"))
      SendFinish(current_match, end->winner, end->why);
    if (pending_ranked_final && !MissingGameReceipts(match))
    {
      const auto final = std::exchange(pending_ranked_final, std::nullopt);
      PublishRankedFinal(*final);
      if (std::exchange(pending_ranked_final_held, false))
      {
        const auto sentence = CleanLabel(Str(*final, "reason"), 180);
        End(sentence.empty() ? "The match is over" : sentence, "match-over");
      }
    }
  }

  bool QueueHold() const
  {
    if (!QueueRecovery())
      return false;
    if (reconnect.since || std::ranges::any_of(peers, [](const auto& p) {
          return p.second.presence.away_since.has_value();
        }))
      return true;
    std::lock_guard lock(mutex);
    return rejoin_verdict_until || !input_holds.empty();
  }

  void ResultLine(const std::string& line)
  {
    if (test_now)
      test_results.push_back(line);
    Orca::Status::Result(line);
  }

  void PublishRankedFinal(const picojson::object& m, bool score_pending = false)
  {
    const Verdict v = ReadVerdict(m, "$final");
    const bool forfeit = Str(m, "disposition") == "forfeit";
    std::string extra;
    const std::string my_id = MyId();
    int rating_before = -1, rating_after = -1;
    if (const auto r = m.find("ratings"); r != m.end() && r->second.is<picojson::object>() &&
                                          r->second.get<picojson::object>().count(my_id))
    {
      const picojson::value& mine = r->second.get<picojson::object>().at(my_id);
      if (mine.is<picojson::object>())
      {
        const auto& o = mine.get<picojson::object>();
        const auto before = ClampedInt(o, "before", 0, 1 << 20);
        const auto after = ClampedInt(o, "after", 0, 1 << 20);
        rating_before = before.value_or(-1);
        rating_after = after.value_or(-1);
        if (before && after)
          extra += fmt::format(",\"r\":[{},{}]", *before, *after);
        if (const auto rank = o.find("rank");
            rank != o.end() && rank->second.is<picojson::object>())
        {
          const std::string label =
              CleanLabel(Str(rank->second.get<picojson::object>(), "label"), 24);
          if (!label.empty())
            extra += fmt::format(",\"rank\":\"{}\"", label);
        }
      }
    }
    // The other player's: said only after they left (SetEnd's message after a leave).
    int their_before = -1, their_after = -1;
    if (const auto r = m.find("ratings");
        !doubles && r != m.end() && r->second.is<picojson::object>())
    {
      const auto& ratings = r->second.get<picojson::object>();
      if (const auto theirs = ratings.find(TheirId());
          theirs != ratings.end() && theirs->second.is<picojson::object>())
      {
        const auto& o = theirs->second.get<picojson::object>();
        their_before = ClampedInt(o, "before", 0, 1 << 20).value_or(-1);
        their_after = ClampedInt(o, "after", 0, 1 << 20).value_or(-1);
      }
    }
    if (!score_pending)
    {
      ResultLine(fmt::format(
          "{{\"q\":\"ranked\",\"k\":\"set\",\"out\":\"{}\",\"by\":\"{}\"{},\"score\":{}{}}}", v.out,
          forfeit ? "forfeit" : "games", v.why.empty() ? "" : fmt::format(",\"why\":\"{}\"", v.why),
          Score(), extra));
    }
    const int mine = score_pending ? -1 : tally.Wins(MyScoreId());
    const int theirs = score_pending ? -1 : tally.Wins(TheirScoreId());
    Orca::UX::SetEnd::Current().SetVerdict(
        OutcomeOf(v.out), forfeit, mine, theirs, rating_before, rating_after,
        Orca::UX::QueueApp::OwnRating(), Orca::UX::SetEnd::NowMs(), their_before, their_after);
    NOTICE_LOG_FMT(NETPLAY, "Orca room: the set: {} {} ({})", v.out,
                   score_pending ? "score pending" : Score(), Str(m, "disposition"));
    if (score_pending)
      return;
    std::lock_guard lock(mutex);
    set_done = true;
    rejoin_verdict_until.reset();
    mirror_dirty |= !match_id.empty();
    match_id.clear();
  }

  bool OnResult(const picojson::object& m)
  {
    std::string room_queue;
    {
      std::lock_guard lock(mutex);
      room_queue = ReportQueue();
    }
    const std::string match = Str(m, "matchId");
    if (QueueRecovery())
    {
      std::lock_guard lock(mutex);
      const std::string& expected = match_id.empty() ? last_match_id : match_id;
      if (!expected.empty() && match != expected)
        return false;
    }
    if (room_queue == "private" || match.empty() || !verdicts_seen.insert(match + "/$final").second)
      return false;
    probe_stopped = true;
    AckMatchReport(match, "$final");
    if (room_queue == "ranked")
    {
      if (QueueRecovery() && MissingGameReceipts(match))
      {
        pending_ranked_final = m;
        pending_ranked_final_held = QueueHold();
        PublishRankedFinal(m, true);
        std::lock_guard lock(mutex);
        set_done = true;
        rejoin_verdict_until.reset();
        mirror_dirty |= !match_id.empty();
        match_id.clear();
        reconnect = {};
        public_self_hold_until.reset();
        public_peer_holds.clear();
        input_holds.clear();
        host_away_until.reset();
        host_hold_until.reset();
        return false;
      }
      PublishRankedFinal(m);
      return true;
    }
    const int n = ++casual_results;
    const std::string id = fmt::format("c{}", n);
    Verdict v = ReadVerdict(m, id);
    if (const auto it = void_why.find("$final"); it != void_why.end())
    {
      if (v.out == "void" && v.why != "too_far")
        v.why = it->second;
      void_why.erase(it);
    }
    const std::string d = LocalDetail(m, id);
    ResultLine(
        fmt::format("{{\"q\":\"casual\",\"k\":\"game\",\"n\":{},\"out\":\"{}\"{}{}}}", n, v.out,
                    v.why.empty() ? "" : fmt::format(",\"why\":\"{}\"", v.why),
                    d.empty() ? "" : ",\"d\":" + d));
    if (v.out == "won")
      ++casual_mine;
    else if (v.out == "lost")
      ++casual_theirs;
    Orca::UX::SetEnd::Current().CasualGame(OutcomeOf(v.out), casual_mine, casual_theirs,
                                           Orca::UX::SetEnd::NowMs());
    NOTICE_LOG_FMT(NETPLAY, "Orca room: casual game {} {} for this player", n, v.out);
    finish_sent = false;
    std::lock_guard lock(mutex);
    rejoin_verdict_until.reset();
    mirror_dirty |= !match_id.empty();
    match_id.clear();
    return true;
  }

  void OnStart(const picojson::object& m)
  {
    if (doubles && queue == "ranked" && !ValidRankedTeams(m, true))
    {
      RefuseRankedTeams();
      return;
    }
    if (QueueRecovery())
    {
      std::lock_guard lock(mutex);
      if (pending_ranked_final ||
          (!match_id.empty() && Str(m, "matchId") == match_id && !match_participants.empty()))
        return;
    }
    last_finish.clear();
    finish_retry_at.reset();
    finish_retries = 0;
    begin_sent.reset();
    begin_retry_at.reset();
    begin_tries = 0;
    ranked_sent = 0;
    tally.Reset();
    finish_sent = false;
    game_numbers.clear();
    set_ends.clear();
    block_ids.clear();
    early_waiting.clear();
    held_ends.clear();
    starts_sent.clear();
    reports_sent.clear();
    report_outbox.clear();
    match_participants.clear();
    LobbyFields(m);
    NoteKnownGames();
    match_participants = lobby_participants;
    if (doubles && queue == "ranked")
    {
      auto participants = m.at("participants").get<picojson::array>();
      ReadTeams(participants);
      ranked_seen_teams.insert(seat_teams.begin(), seat_teams.end());
    }
    {
      std::lock_guard lock(mutex);
      match_teams = doubles && queue == "ranked" ? seat_teams : std::map<int, int>{};
    }
    std::string room_queue, opponent;
    {
      std::lock_guard lock(mutex);
      room_queue = ReportQueue();
      for (const auto& p : match_participants)
      {
        if (p.connection == me || (doubles && TeamOf(p.id) == TeamOf(MyId())))
          continue;
        if (const auto name = seat_names.find(p.slot); name != seat_names.end())
          opponent += (opponent.empty() ? "" : " & ") + name->second;
      }
    }
    if (room_queue != "private")
    {
      Orca::UX::SetEnd::Current().MatchBegan(room_queue == "ranked", opponent,
                                             Orca::UX::SetEnd::NowMs());
    }
  }

  void Tick()
  {
    const auto now = Now();
    TickChat(now);
    if (welcomed_at && MirrorNeedsPublish())
      Publish();
    std::vector<std::string> retries, notices;
    {
      std::lock_guard lock(mutex);
      retries.swap(pending_retries);
      notices.swap(pending_room_notices);
    }
    for (const auto& notice : notices)
      RoomNotice(notice);
    if (QueueRecovery())
      retries.clear();
    for (const auto& id : retries)
    {
      const auto p = peers.find(id);
      if (p == peers.end())
        continue;
      auto& peer = p->second;
      if (peer.resume_requested)
        continue;
      const auto presence = peer.presence;
      const bool local_room_away = peer.local_room_away;
      const auto name = peer.name;
      const int slot = peer.slot;
      const bool was_host = peer.drop_in_host;
      ResetPeer(p, "room-resume");
      peer.slot = slot;
      peer.name = name;
      peer.drop_in_host = was_host;
      peer.presence = presence;
      peer.local_room_away = local_room_away;
      peer.resume_requested = true;
      peer.recovering_arrival = true;
      peer.resume_id = fmt::format("{}-{}", run, ++resume_sequence);
      peer.resume_retry_at = {};
      if (!joining)
      {
        picojson::object d;
        d["k"] = picojson::value("drop");
        d["r"] = picojson::value("stalled");
        SendTo(id, d);
      }
      last_hello = {};
    }
    CheckAwayPeers(now);
    if (QueueRecovery() && State() == RoomState::Ended)
      return;
    SayLostPeers(now);
    if (RoomRecovery() && ((!test_now && !ws->IsOpen()) || reconnect.since))
    {
      LinkPeers();
      return;
    }

    if (joining && !co_wait_until && !host_seen && welcomed_at && now - *welcomed_at >= HOST_WAIT)
    {
      End("Your friend isn't in that game any more", "peer_left");
      return;
    }
    if (now - last_ping >= PING_EVERY)
    {
      last_ping = now;
      picojson::object ping;
      ping["t"] = picojson::value("ping");
      ping["at"] = picojson::value(static_cast<double>(NowMs()));
      {
        std::lock_guard lock(mutex);
        if (rtt >= 0)
          ping["rtt"] = picojson::value(static_cast<double>(rtt));
      }
      SendJson(ping);
    }

    std::vector<std::pair<int, std::string>> drops;
    {
      std::lock_guard lock(mutex);
      drops.swap(pending_drops);
    }
    std::vector<SyncMessage> syncs;
    {
      std::lock_guard lock(mutex);
      syncs.swap(pending_sync);
    }
    for (const SyncMessage& sync : syncs)
    {
      picojson::object d;
      d["k"] = picojson::value("ms");
      d["m"] = picojson::value(static_cast<double>(sync.match));
      d["y"] = picojson::value(sync.type);
      d["b"] = picojson::value(sync.body);
      int to = 0;
      for (const auto& [id, peer] : peers)
      {
        if (!peer.heard || peer.presence.away_since)
          continue;
        SendTo(id, d);
        ++to;
      }
      u64 count;
      {
        std::lock_guard lock(mutex);
        count = ++sync_sent;
      }
      // The menus' pad stream (local menus) is some twenty messages a second: counted, and
      // logged by its sender in totals; a message that reached nobody is still said.
      if (sync.type == "pad" && to > 0)
        continue;
      NOTICE_LOG_FMT(NETPLAY, "Orca room: match sync sent: '{}' for match {}, {} bytes, to {} "
                              "player(s) ({} sent so far)",
                     sync.type, sync.match, sync.body.size(), to, count);
    }
    std::optional<std::pair<std::vector<KeyframeInfo::Name>, int>> names;
    {
      std::lock_guard lock(mutex);
      names.swap(pending_names);
    }
    if (names)
    {
      picojson::object d;
      d["k"] = picojson::value("nm");
      d["nm"] = NamesToJson(names->first);
      d["v"] = picojson::value(static_cast<double>(names->second));
      for (const auto& [id, peer] : peers)
      {
        if (peer.heard)
          SendTo(id, d);
      }
    }
    for (const auto& [slot, reason] : drops)
    {
      for (const auto& [id, peer] : peers)
      {
        if (peer.slot != slot || peer.presence.away_since)
          continue;
        picojson::object d;
        d["k"] = picojson::value("drop");
        d["r"] = picojson::value(reason);
        SendTo(id, d);
      }
    }
    {
      bool hold_now, hold_changed, fight_now;
      {
        std::lock_guard lock(mutex);
        hold_now = holding;
        fight_now = holding_for_fight;
        hold_changed = !std::exchange(hold_told, true);
      }
      if (!joining && (hold_changed || (hold_now && now - last_hello >= HELLO_EVERY)))
      {
        picojson::object d;
        d["k"] = picojson::value("hold");
        d["on"] = picojson::value(hold_now);
        if (hold_now && fight_now)
          d["why"] = picojson::value("fight");
        for (const auto& [id, peer] : peers)
        {
          if (peer.heard && !peer.drop_in_host && !peer.sent_packet)
            SendTo(id, d);
        }
      }
    }

    if (co_wait_until)
    {
      if (co_wait_expired)
      {
        if (now >= *co_wait_until)
        {
          const std::string line =
              "Room: Local player removal did not finish; leave and rejoin the room";
          LocalStatus(line);
          End(line, "room-refused");
          return;
        }
      }
      else if (!my_co_seats.empty())
      {
        co_wait_until.reset();
        last_hello = {};
      }
      else if (now >= *co_wait_until)
      {
        co_wait_expired = true;
        co_wait_until = now + CO_SEAT_WAIT;
        LocalStatus("Room: Add local player timed out; waiting for its removal");
      }
    }
    if ((!joining || !co_wait_until) &&
        (co_hello_pending || now - last_hello >= HELLO_EVERY || offer_now.exchange(false)))
    {
      last_hello = now;
      std::map<int, KeyframeInfo> offers;
      {
        std::lock_guard lock(mutex);
        offers = keyframe_offers;
      }
      for (auto& [id, peer] : peers)
      {
        if (peer.presence.away_since)
          continue;
        bool resume_expired = false;
        {
          std::lock_guard lock(mutex);
          resume_expired = joining && peer.resume_requested && host_hold_until &&
                           now >= *host_hold_until;
        }
        if (resume_expired)
        {
          peer.resume_requested = false;
          End("The host stepped away and didn't come back before the hold ran out (hold-expired)", "peer_left");
          return;
        }
        const bool retry_resume = peer.resume_requested && now >= peer.resume_retry_at;
        const bool owed = std::exchange(peer.hello_owed, false);
        // Test: no hello before theirs is heard, so that the first one carries "r".
        static const bool s_hello_late =
            Orca::GetEnv("ORCA_TEST_HELLO_LATE") == "1" && Orca::UX::TestKnobsAllowed();
        const bool held = s_hello_late && !peer.heard && !peer.resume_requested;
        if (held && !std::exchange(hello_late_said, true))
        {
          NOTICE_LOG_FMT(NETPLAY, "Orca room: TEST: ORCA_TEST_HELLO_LATE: no hello to seat {} "
                                  "before theirs is heard",
                         peer.slot + 1);
        }
        if (peer.resume_requested ? retry_resume :
                                   (!held && (co_hello_pending || !peer.heard || !peer.heard_us ||
                                              owed)))
        {
          picojson::object d;
          d["k"] = picojson::value("hello");
          if (HarnessInputActive())
            d["harness"] = picojson::value(true);
          d["c"] = picojson::value(options.compatibility);
          // Readable performance switches, for the logs when they differ (older builds omit it).
          d["s"] = picojson::value(SettingsText());
          d["r"] = picojson::value(peer.heard);
          // "Send me a hello with r": theirs may have gone out only before they heard this side
          // (older builds ignore it, and never ask).
          d["w"] = picojson::value(!peer.heard_us);
          d["h"] = picojson::value(!joining);
          {
            std::lock_guard lock(mutex);
            if (doubles)
              d["doubles"] = picojson::value(true);
          }
          if (FriendsRecovery())
            d["run"] = picojson::value(run);
          if (peer.resume_requested)
          {
            d["resume"] = picojson::value(true);
            d["resume_id"] = picojson::value(peer.resume_id);
          }
          if (direct)
            d["dl"] = picojson::value(1.0);
          if (joining && !options.controls.empty() && options.controls.size() <= MAX_CONTROLS)
            d["ct"] = picojson::value(ToHex(options.controls.data(), options.controls.size()));
          if (joining && !options.queue.empty() && options.queue.size() <= MAX_QUEUE)
            d["qi"] = picojson::value(ToHex(options.queue.data(), options.queue.size()));
          SendTo(id, d);
          hello_sent = true;
          if (peer.resume_requested)
          {
            peer.resume_retry_at = now + peer.resume_backoff;
            peer.resume_backoff = std::min(peer.resume_backoff * 2, std::chrono::milliseconds(4000));
          }
        }
        if (const auto offer = offers.find(peer.slot);
            offer != offers.end() && peer.heard && !peer.sent_packet)
        {
          SendTo(id, KeyframeOfferToJson(offer->second));
        }
      }
      co_hello_pending = false;
    }

    LinkPeers();

    TryBegin();
    FlushLobby();
    FlushReplayStream();
    TickFeed2(now);
    FlushFeed();
    KeepAliveAndRetry(now);

    if (now - last_send < SEND_GAP)
      return;
    std::optional<Packet> packet;
    std::map<int, std::optional<Packet>> seat_packets;
    {
      std::lock_guard lock(mutex);
      packet.swap(outgoing);
      seat_packets.swap(outgoing_seats);
    }
    if (!packet && seat_packets.empty())
      return;
    last_send = now;
    picojson::object message;
    message["t"] = picojson::value("msg");
    if (!seat_packets.empty())
    {
      picojson::object batch;
      batch["k"] = picojson::value("bp");
      picojson::array entries;
      for (const auto& [recipient, pending] : seat_packets)
      {
        if (pending)
          entries.emplace_back(picojson::array{picojson::value(static_cast<double>(recipient)),
                                               picojson::value(PacketToJson(*pending))});
      }
      batch["p"] = picojson::value(entries);
      message["d"] = picojson::value(batch);
    }
    else
    {
      message["d"] = picojson::value(PacketToJson(*packet));
    }
    SendJson(message);
  }

  void KeepAliveAndRetry(Clock::time_point now)
  {
    bool live;
    std::optional<Clock::time_point> wanted;
    {
      std::lock_guard lock(mutex);
      live = queue == "ranked" && !match_id.empty() && !set_done && !set_over;
      wanted = alive_wanted;
    }
    if (!live)
    {
      finish_retry_at.reset();
      return;
    }
    if (finish_retry_at && now >= *finish_retry_at && !last_finish.empty())
    {
      finish_retry_at.reset();
      NOTICE_LOG_FMT(NETPLAY, "Orca room: {} (again)", last_finish);
      SendRaw(last_finish);
    }
    if (KeepAliveDue(now, wanted, alive_sent))
    {
      alive_sent = now;
      picojson::object alive;
      alive["t"] = picojson::value("alive");
      SendJson(alive);
    }
  }

  void SendTo(const std::string& to, const picojson::object& d)
  {
    picojson::object message;
    message["t"] = picojson::value("msg");
    message["to"] = picojson::value(to);
    message["d"] = picojson::value(d);
    SendJson(message);
  }

  void ForgetPackets(const std::string& id)
  {
    std::lock_guard lock(mutex);
    for (size_t i = inbox.size(); i-- > 0;)
    {
      if (inbox_from[i] == id)
      {
        inbox.erase(inbox.begin() + static_cast<std::ptrdiff_t>(i));
        inbox_from.erase(inbox_from.begin() + static_cast<std::ptrdiff_t>(i));
      }
    }
  }

  void Emit(PeerEvent event)
  {
    std::lock_guard lock(mutex);
    if (events.size() < 256)
      events.push_back(std::move(event));
  }

  void EmitLeft(const Peer& peer, const std::string& reason)
  {
    Emit({PeerEvent::Kind::Left, peer.slot, peer.drop_in_host, peer.name, {}, {}, reason});
    for (int slot : peer.co_slots)
      Emit({PeerEvent::Kind::Left, slot, false, {}, {}, {}, reason});
  }

  void ResetPeer(std::map<std::string, Peer>::iterator p, const std::string& why = "")
  {
    mirror_dirty |= p->second.announced;
    if (p->second.announced || p->second.presence.suspended)
    {
      EmitLeft(p->second, why.empty() ? p->second.bye : why);
    }
    const bool recovery = RoomRecovery();
    {
      std::lock_guard lock(mutex);
      keyframe_offers.erase(p->second.slot);
      direct_inputs.erase(p->first);
      if (why == "room-resume")
      {
        input_holds.erase(p->first);
        public_peer_holds.erase(p->first);
      }
      if (recovery)
        std::erase_if(pending_drops, [&](const auto& drop) { return drop.first == p->second.slot; });
    }
    ForgetPackets(p->first);
    UnlinkPeer(p->first, p->second);
    const int slot = RoomRecovery() ? p->second.slot : -1;
    const auto resume_id = p->second.resume_requested ? p->second.resume_id : "";
    auto co_slots = std::move(p->second.co_slots);
    p->second = {};
    p->second.slot = slot;
    p->second.co_slots = std::move(co_slots);
    p->second.resume_id = resume_id;
  }

  // Their inputs arrive over the direct link: the fight goes on, whatever the room says.
  bool DirectInputsCome(const std::string& id, Clock::time_point now)
  {
    constexpr auto INPUTS_STOPPED = std::chrono::milliseconds(1000);
    const auto input = LastDirectInput(id);
    return input && now - *input < INPUTS_STOPPED;
  }

  // Or anything at all does: a game that still loads sends no inputs, and its link stays up.
  bool DirectLinkAlive(const std::string& id, Peer& peer, Clock::time_point now)
  {
    constexpr auto LINK_STOPPED = std::chrono::milliseconds(2000);
    if (direct && peer.linked)
    {
      const auto stats = direct->Stats(id);
      if (stats && stats->received > 0 && stats->received != peer.link_received)
      {
        peer.link_received = stats->received;
        peer.link_heard_at = now;
      }
    }
    return peer.link_heard_at && now - *peer.link_heard_at < LINK_STOPPED;
  }

  // Inputs the game has waited for too long mean a lost player even in the room and with the link
  // up; a player away from the room is lost once the direct link is silent too.
  bool PeerLost(const std::string& id, Peer& peer, Clock::time_point now)
  {
    const bool link_alive = DirectLinkAlive(id, peer, now);
    if (DirectInputsCome(id, now))
      return false;
    {
      std::lock_guard lock(mutex);
      if (input_silent.contains(id) && input_holds.contains(id))
        return true;
    }
    return peer.presence.away_since && !link_alive;
  }

  // A player whose seat went while they were gone may not know: their game would wait on.
  void TellSeatGone(const std::string& id, const Peer& peer)
  {
    if (joining)
      return;
    NOTICE_LOG_FMT(NETPLAY, "Orca room: seat {} came back after their seat was given up: told so, for "
                            "a fresh join",
                   peer.slot + 1);
    picojson::object d;
    d["k"] = picojson::value("drop");
    d["r"] = picojson::value("stalled");
    d["gone"] = picojson::value(true);
    SendTo(id, d);
  }

  void CheckAwayPeers(Clock::time_point now)
  {
    if (!RoomRecovery())
      return;
    if (QueueRecovery())
    {
      bool expired;
      {
        std::lock_guard lock(mutex);
        expired = public_self_hold_until ?
            !PublicHoldAliveLocked(public_self_hold_until, now) :
            std::ranges::any_of(public_peer_holds, [&](const auto& hold) {
              return !PublicHoldAliveLocked(hold.second, now);
            });
        expired = expired || (rejoin_verdict_until && now >= *rejoin_verdict_until);
      }
      if (expired)
        EndExpiredHold("room-hold-expired");
      return;
    }
    for (auto& [id, peer] : peers)
    {
      RoomLoss loss = peer.presence.Check(now, LastDirectInput(id));
      {
        std::lock_guard lock(mutex);
        if (const auto hold = input_holds.find(id);
            hold != input_holds.end() && now >= hold->second)
        {
          loss = RoomLoss::HoldExpired;
          input_holds.erase(hold);
        }
      }
      const bool lost = peer.lost_until && now >= *peer.lost_until && PeerLost(id, peer, now);
      if (lost)
      {
        loss = RoomLoss::HoldExpired;
        std::lock_guard lock(mutex);
        input_holds.erase(id);
        input_silent.erase(id);
        seat_gone_at[id] = now;
        if (peer.drop_in_host)
        {
          host_away_until = now;
          host_hold_until = now;
        }
      }
      if (loss == RoomLoss::None || peer.presence.suspended)
        continue;
      if (QueueRecovery())
      {
        EndRecovery("room-hold-expired");
        return;
      }
      const int slot = peer.slot;
      const std::string name = peer.name;
      const bool was_host = peer.drop_in_host;
      PeerRoomPresence presence = peer.presence;
      const bool local_room_away = peer.local_room_away;
      // Still in the room (only their inputs stopped): no "back" will come, their next hello counts.
      presence.suspended = !lost || presence.away_since.has_value();
      const std::string why = loss == RoomLoss::HoldExpired ? "room-hold-expired" : "room-away-silent";
      RoomNotice(fmt::format("room-away peer {} ended {}", slot + 1, why));
      ResetPeer(peers.find(id), why);
      peer.slot = slot;
      peer.name = name;
      peer.drop_in_host = was_host;
      peer.presence = presence;
      peer.local_room_away = local_room_away;
    }
  }

  bool InMatch(const std::string& id) const
  {
    return std::ranges::any_of(match_participants,
                               [&](const LobbyParticipant& p) { return p.connection == id; });
  }

  // The overlay's messages after the one other player left (`lost`: their connection went). Told
  // before the game thread hears of it, so that nothing else says it too. A player who went for
  // another reason (a desync, a stall) keeps that reason's texts. `wait_ms`: what is left of the
  // wait for them, when the room holds their seat for less than all of it.
  void SayPeerLeft(const std::string& id, const Peer& peer, bool lost, double wait_ms = 0)
  {
    // The launcher's chat says a leave too (not a lost connection: they may come back), once: the
    // room's "leave" and the roster both come here. The game window may close before the overlay
    // draws a frame.
    constexpr auto LEFT_TOLD_ONCE = std::chrono::seconds(10);
    bool in_chat = false;
    if (!chat_off && !lost && (peer.announced || peer.presence.suspended || InMatch(id)))
    {
      const auto now = Now();
      const auto told = left_told.find(id);
      if (told != left_told.end() && now - told->second < LEFT_TOLD_ONCE)
      {
        in_chat = true;
      }
      else
      {
        ChatText name = CleanChatText(peer.name.substr(0, 256));
        if (!name.valid || name.text.empty() || name.chars > 64)
          name.text = fmt::format("Player {}", peer.slot + 1);
        in_chat = Orca::Status::Ui(
            "peer-left", picojson::value(picojson::object{
                             {"slot", picojson::value(static_cast<double>(peer.slot))},
                             {"name", picojson::value(name.text)}}).serialize());
        if (in_chat)
          left_told[id] = now;
        NOTICE_LOG_FMT(NETPLAY, "Chat: seat {} left: the launcher {}", peer.slot + 1,
                       in_chat ? "is told (peer-left)" : "is not told: none is listening");
      }
    }
    if (doubles || (!peer.announced && !peer.presence.suspended && !InMatch(id)) ||
        std::ranges::count_if(peers, [](const auto& p) { return p.second.announced; }) > 1)
    {
      return;
    }
    Orca::UX::SetEnd::Leaving leaving;
    std::string room_queue;
    bool local_players;
    {
      std::lock_guard lock(mutex);
      room_queue = ReportQueue();
      const bool over = set_done || set_over;
      leaving.match = !match_id.empty() || over || casual_results > 0;
      // The server waits out a lost connection even with a stall's claim in: they may come back.
      leaving.decided = (finish_sent && !(lost && stall_claimed)) || !held_ends.empty() || over;
      local_players = !my_co_seats.empty() || !peer.co_slots.empty();
      if (const auto name = seat_names.find(seat); name != seat_names.end())
        leaving.self = name->second;
      if (const auto name = seat_names.find(peer.slot); name != seat_names.end())
        leaving.opponent = name->second;
    }
    if (leaving.opponent.empty())
      leaving.opponent = CleanName(peer.name);
    leaving.lost = lost;
    leaving.in_chat = in_chat;
    leaving.wait_ms = wait_ms;
    leaving.room = room_queue == "ranked" ? Orca::UX::SetEnd::LeaveRoom::Ranked :
                   room_queue == "casual" ? Orca::UX::SetEnd::LeaveRoom::Casual :
                                            Orca::UX::SetEnd::LeaveRoom::Friends;
    const char* const other = local_players                 ? "more than two players" :
                              !peer.bye.empty()              ? peer.bye.c_str() :
                              lost && QueueRecovery()        ? "the room's own reconnect notice" :
                              room_queue == "ranked" && leaving.match && !InMatch(id) ?
                                                               "not a player of the match" :
                                                               nullptr;
    NOTICE_LOG_FMT(NETPLAY, "Orca room: seat {} is gone: {}, {} room{}{}", peer.slot + 1,
                   lost ? "their connection was lost" : "they left", room_queue,
                   other ? "; no messages of the leave: " : "", other ? other : "");
    if (!other)
      Orca::UX::SetEnd::Current().PeerLeft(leaving, Orca::UX::SetEnd::NowMs());
  }

  // Friends' rooms keep an "away" player's session, and over the direct link the fight goes on:
  // they are lost to this player only once their inputs stop too, and not if those come again. The
  // room can hear of a dead connection late or never: inputs the game has waited for too long say
  // it as well. The messages and the seat (CheckAwayPeers) end together, at lost_until. While this
  // PC's own room connection is out it says nothing, and the seat ends the same way.
  void SayLostPeers(Clock::time_point now)
  {
    if (!RoomRecovery() || QueueRecovery())
      return;
    for (auto& [id, peer] : peers)
    {
      if (peer.presence.suspended)
        continue;
      const auto deadline = peer.presence.Deadline();
      if (!PeerLost(id, peer, now))
      {
        if (!peer.lost_until)
          continue;
        NOTICE_LOG_FMT(NETPLAY,
                       "Orca room: seat {} is no longer lost ({}): their seat was held for {:.1f} s more",
                       peer.slot + 1, deadline ? "their direct link is alive" : "they are back",
                       std::chrono::duration<double>(*peer.lost_until - now).count());
        peer.lost_until.reset();
        if (std::exchange(peer.away_said, false))
          Orca::UX::SetEnd::Current().OpponentBack(Orca::UX::SetEnd::NowMs());
        continue;
      }
      if (!peer.lost_until)
      {
        peer.lost_until = now + LOST_PLAYER_HOLD;
        if (deadline)
          peer.lost_until = std::min(*peer.lost_until, *deadline);
        bool silent;
        {
          std::lock_guard lock(mutex);
          silent = input_silent.contains(id);
          if (const auto hold = input_holds.find(id); hold != input_holds.end())
            peer.lost_until = std::min(*peer.lost_until, hold->second);
        }
        NOTICE_LOG_FMT(NETPLAY, "Orca room: seat {} is lost ({}{}): their seat is held for {:.1f} s",
                       peer.slot + 1,
                       peer.local_room_away ? "this PC's room connection is out" :
                       deadline             ? "away from the room" :
                                              "no word from the room",
                       silent ? ", the game waits for their inputs" : ", the direct link is silent",
                       std::chrono::duration<double>(*peer.lost_until - now).count());
      }
      const double left_ms =
          std::chrono::duration<double, std::milli>(*peer.lost_until - now).count();
      if (peer.away_said || peer.local_room_away || reconnect.since || left_ms <= 0)
        continue;
      peer.away_said = true;
      SayPeerLeft(id, peer, true, left_ms);
    }
  }

  void OpponentGone(const std::string& id)
  {
    std::string room_queue;
    bool live = false, over = false;
    {
      std::lock_guard lock(mutex);
      room_queue = queue;
      live = !match_id.empty() && !set_done;
      over = set_over;
    }
    if (doubles && room_queue == "ranked" && live && InMatch(id) && !finish_sent)
    {
      FlushLobby();
      const auto player = std::ranges::find(match_participants, id, &LobbyParticipant::connection);
      const int left_team = player == match_participants.end() ? -1 : TeamOf(player->id);
      // The set was already decided by its games: whoever leaves now, that stands.
      if (!finish_sent && !held_ends.empty() && !verdicts_seen.contains(match_id + "/$final"))
      {
        const SetTally::End end = held_ends.begin()->second;
        SendFinish(match_id, end.winner, end.why);
      }
      if (!finish_sent && left_team >= 0)
        SendFinish(match_id, starts_sent.empty() && !ranked_sent ? "" : TeamId(1 - left_team),
                   starts_sent.empty() && !ranked_sent ? "unplayed" : "");
    }
    if (doubles)
      for (const auto& p : match_participants)
        if (p.connection == id && TeamOf(p.id) == TeamOf(MyId()))
          return;
    if (room_queue == "ranked" && over && InMatch(id))
      Orca::UX::SetEnd::Current().OpponentLeftAfterSet(Orca::UX::SetEnd::NowMs());
    else if (room_queue == "ranked" && live && InMatch(id))
      Orca::UX::SetEnd::Current().OpponentLeft(Orca::UX::SetEnd::NowMs());
    else if (room_queue == "casual")
      Orca::UX::SetEnd::Current().CasualOpponentLeft(Orca::UX::SetEnd::NowMs());
  }

  bool ValidRankedTeams(const picojson::object& message, bool complete = false) const
  {
    const auto found = message.find("participants");
    if (found == message.end() || !found->second.is<picojson::array>())
      return false;
    const auto& participants = found->second.get<picojson::array>();
    if (participants.empty() || participants.size() > 4 || (complete && participants.size() != 4))
      return false;
    std::set<std::string> ids, connections;
    std::map<int, int> teams;
    std::array<int, 2> count{};
    for (const auto& value : participants)
    {
      if (!value.is<picojson::object>())
        return false;
      const auto& p = value.get<picojson::object>();
      const auto slot = Int(p, "slot", 0, 3), team = Int(p, "team", 0, 1);
      const auto id = Str(p, "id"), connection = Str(p, "connectionId");
      if (!slot || !team || id.empty() || id.size() > 128 || connection.empty() ||
          connection.size() > 128 ||
          (p.count("localIndex") && Int(p, "localIndex", 0, 0) != 0) ||
          !ids.insert(id).second || !connections.insert(connection).second ||
          !teams.emplace(*slot, *team).second)
        return false;
      if (++count[*team] > 2)
        return false;
      if (const auto seen = ranked_seen_teams.find(*slot);
          seen != ranked_seen_teams.end() && seen->second != *team)
        return false;
    }
    return !complete || (count[0] == 2 && count[1] == 2);
  }

  void RefuseRankedTeams()
  {
    if (std::exchange(ranked_doubles_refused, true))
      return;
    const std::string line =
        "Room: ranked doubles requires four single-seat players and two complete teams";
    LocalStatus(line);
    End(line, "room_mismatch");
  }

  void ReadTeams(picojson::array& participants)
  {
    std::map<int, int> parsed;
    bool any = false, valid = true;
    for (const auto& participant : participants)
    {
      if (!participant.is<picojson::object>())
      {
        valid = false;
        continue;
      }
      const auto& p = participant.get<picojson::object>();
      any |= p.count("team") != 0;
      const auto slot = Int(p, "slot", 0, MAX_SEATS - 1);
      const auto team = Int(p, "team", 0, 1);
      const auto index = p.count("localIndex") ? Int(p, "localIndex", 0, MAX_SEATS - 1) :
                                                std::optional<int>(0);
      if (Str(p, "connectionId").empty() || !index || !slot || !team ||
          !parsed.emplace(*slot, *team).second)
        valid = false;
    }
    const bool invalid = any && !valid;
    const bool notify_invalid = invalid && !teams_ignored;
    teams_ignored |= invalid;
    {
      std::lock_guard lock(mutex);
      seat_teams = any && valid && !teams_ignored ? std::move(parsed) : std::map<int, int>{};
    }
    if (teams_ignored)
      for (auto& participant : participants)
        if (participant.is<picojson::object>())
          participant.get<picojson::object>().erase("team");
    if (notify_invalid)
      LocalStatus("Room: invalid or incomplete teams; ignoring teams for this room");
    else if (any && valid && !teams_ignored && !std::exchange(teams_notice, true))
      LocalStatus("Room: teams set by the match; host chooses Team battle on the select");
  }

  void Roster(const picojson::object& m, bool fresh_without_add = false)
  {
    if (doubles && queue == "ranked" && match_participants.empty() &&
        m.count("participants") && !ValidRankedTeams(m))
    {
      RefuseRankedTeams();
      return;
    }
    mirror_dirty = true;
    LobbyFields(m);
    if (QueueRecovery() && rejoin_verdict_until)
      return;
    if (m.count("host"))
      host = Str(m, "host");
    if (const auto players = m.find("players");
        players != m.end() && players->second.is<picojson::array>())
    {
      room_players = players->second.get<picojson::array>();
    }
    const auto it = m.find("participants");
    if (it == m.end() || !it->second.is<picojson::array>())
    {
      Publish();
      return;
    }
    room_participants = it->second.get<picojson::array>();
    ReadTeams(room_participants);
    if (doubles && queue == "ranked" && match_participants.empty())
      ranked_seen_teams.insert(seat_teams.begin(), seat_teams.end());
    if (const auto rev = Int(m, "revision", 0, MAX_FRAME))
      revision = *rev;
    struct Participant
    {
      int slot;
      std::string name;
    };
    std::map<std::string, std::map<int, Participant>> connections;
    std::map<int, std::string> names;
    std::vector<std::string> local_co_ids;
    for (const auto& p : room_participants)
    {
      if (!p.is<picojson::object>())
        continue;
      const auto& o = p.get<picojson::object>();
      const std::string id = Str(o, "connectionId");
      const auto slot = Int(o, "slot", 0, MAX_SEATS - 1);
      const auto index = o.count("localIndex") ? Int(o, "localIndex", 0, MAX_SEATS - 1) :
                                                std::optional<int>(0);
      if (id.empty() || !slot || !index)
        continue;
      if (id == me && *index > 0 && Str(o, "id").starts_with("local:"))
      {
        local_co_ids.push_back(Str(o, "id"));
        if (fresh_without_add)
          inherited_co_cleanup = true;
        if (inherited_co_cleanup)
          continue;
      }
      names[*slot] = CleanName(Str(o, "name"));
      connections[id].emplace(*index, Participant{*slot, Str(o, "name")});
    }
    struct Group
    {
      int slot;
      std::string name;
      std::vector<int> co_slots;
    };
    std::map<std::string, Group> present;
    int my_seat;
    bool friends_room;
    std::vector<int> removed_local;
    {
      std::lock_guard lock(mutex);
      const auto previous_local = my_co_seats;
      if (inherited_co_cleanup && !local_co_ids.empty())
      {
        local_add_pending = true;
        if (!co_wait_expired)
        {
          co_wait_expired = true;
          co_wait_until = Now() + CO_SEAT_WAIT;
          co_hello_pending = joining;
        }
      }
      seat_names = std::move(names);
      peer_ids.clear();
      peer_co_slots.clear();
      my_co_seats.clear();
      local_indices.fill(-1);
      seat_groups = {};
      for (const auto& [id, participants] : connections)
      {
        const auto lead = participants.find(0);
        if (lead == participants.end())
          continue;
        Group group{lead->second.slot, lead->second.name, {}};
        std::vector<int> slots;
        for (const auto& [index, participant] : participants)
        {
          local_indices[participant.slot] = index;
          auto& previous = last_co_owner[participant.slot];
          const std::string current = index > 0 ? id : std::string{};
          if (!previous.empty() && previous != current)
            former_co_owners[participant.slot].insert(previous);
          previous = current;
          slots.push_back(participant.slot);
          if (index > 0)
            group.co_slots.push_back(participant.slot);
          if (id != me)
            peer_ids[participant.slot] = id;
        }
        for (int slot : slots)
          seat_groups[slot] = slots;
        if (id == me)
        {
          seat = group.slot;
          my_co_seats = group.co_slots;
        }
        else
        {
          peer_co_slots[id] = group.co_slots;
          present.emplace(id, std::move(group));
        }
      }
      for (auto& owners : former_co_owners)
        std::erase_if(owners, [&](const std::string& id) { return !connections.contains(id); });
      if (!co_wait_expired && !my_co_seats.empty())
        local_add_pending = false;
      for (const int previous : previous_local)
        if (std::ranges::find(my_co_seats, previous) == my_co_seats.end())
          removed_local.push_back(previous);
      my_seat = seat;
      friends_room = queue_known && (queue == "private" || doubles);
    }
    if (co_wait_expired)
    {
      for (const auto& participant : local_co_ids)
        if (co_removals.insert(participant).second)
          SendJson({{"t", picojson::value("local-remove")},
                    {"id", picojson::value(participant)}});
      if (!co_removals.empty() && local_co_ids.empty())
      {
        co_removals.clear();
        co_wait_until.reset();
        co_wait_expired = false;
        inherited_co_cleanup = false;
        {
          std::lock_guard lock(mutex);
          local_add_pending = false;
        }
        last_hello = {};
        LocalStatus("Room: Add local player cancelled; continuing with one local player");
      }
    }
    for (const int removed : removed_local)
    {
      PeerEvent event{PeerEvent::Kind::CoSeatLeft, removed};
      event.lead = my_seat;
      Emit(std::move(event));
    }
    if (!joining && options.join_if_taken && friends_room && my_seat > 0 &&
        present.contains(host) && present.at(host).slot == 0)
    {
      std::lock_guard lock(mutex);
      joining = true;
    }
    if (!joining && !me.empty() && (my_seat != 0 || host != me))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: this game's host got seat {} of a room hosted by {}",
                   my_seat + 1, host == me ? "it" : "someone else");
      if (QueueRecovery())
        EndRecovery("Your room seat changed while reconnecting");
      else
        End("Someone else was already hosting this room, so your game opened a new one", "taken");
      return;
    }
    for (auto p = peers.begin(); p != peers.end();)
    {
      if (present.contains(p->first) ||
          (p->second.presence.away_since && Now() < *p->second.presence.Deadline()))
      {
        ++p;
        continue;
      }
      if (p->second.announced || p->second.presence.suspended)
      {
        RoomNotice(fmt::format("room-leave peer {} ended roster-removed", p->second.slot + 1));
        SayPeerLeft(p->first, p->second, false);
        EmitLeft(p->second, p->second.bye);
      }
      if (p->second.announced || p->second.presence.suspended ||
          (doubles && queue == "ranked" && InMatch(p->first)))
      {
        OpponentGone(p->first);
      }
      {
        std::lock_guard lock(mutex);
        keyframe_offers.erase(p->second.slot);
        direct_inputs.erase(p->first);
        input_holds.erase(p->first);
        public_peer_holds.erase(p->first);
        if (p->second.drop_in_host)
        {
          host_away_until.reset();
          host_hold_until.reset();
        }
      }
      ForgetPackets(p->first);
      UnlinkPeer(p->first, p->second);
      p = peers.erase(p);
    }
    for (const auto& [id, info] : present)
    {
      auto [p, inserted] = peers.try_emplace(id);
      if (p->second.linked && p->second.slot != info.slot)
        UnlinkPeer(p->first, p->second);
      if (p->second.announced)
      {
        for (int slot : p->second.co_slots)
        {
          if (std::ranges::find(info.co_slots, slot) != info.co_slots.end())
            continue;
          PeerEvent event{PeerEvent::Kind::CoSeatLeft, slot};
          event.lead = info.slot;
          Emit(std::move(event));
        }
        for (int slot : info.co_slots)
        {
          if (std::ranges::find(p->second.co_slots, slot) != p->second.co_slots.end())
            continue;
          PeerEvent event{PeerEvent::Kind::CoSeatArrived, slot};
          event.lead = info.slot;
          Emit(std::move(event));
        }
      }
      p->second.slot = info.slot;
      p->second.name = info.name;
      p->second.co_slots = info.co_slots;
      if (inserted)
        last_hello = {};
    }
    std::string room;
    {
      std::lock_guard lock(mutex);
      room = code;
    }
    if (peers.empty())
      SetStatus(fmt::format("Room {}: establishing connection", room));
    Publish();
  }

  void OnProbe(const picojson::object& m, ProbeReceipt receipt)
  {
    if (!probe_room)
      return;
    const auto n = m.find("n");
    if (n == m.end() || !n->second.is<std::string>())
      return;
    const auto& nonce = n->second.get<std::string>();
    if (nonce.empty() || nonce.size() > 64 ||
        !std::all_of(nonce.begin(), nonce.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; }))
      return;
    receipt.prefix = nonce.size() > 8 ? nonce.substr(0, 8) : "-";
    for (char& c : receipt.prefix)
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_'))
        c = '_';
    const auto skipped = [&](std::string_view result) {
      LogProbe(receipt, std::chrono::microseconds(-1), result);
    };
    if (probe_stopped.load())
      return skipped("stopped");
    if (probe_count == probe_nonces.size())
      return skipped("budget");
    if (std::ranges::find(probe_nonces, nonce) != probe_nonces.end())
      return skipped("duplicate");
    const auto now = Now();
    if (probe_started && now - *probe_started >= std::chrono::seconds(6))
      return skipped("expired");
    if (!probe_started)
      probe_started = now;
    probe_nonces[probe_count++] = nonce;
    SendJson({{"t", picojson::value("probe-ack")}, {"n", n->second}},
             std::chrono::milliseconds(100), true, receipt);
  }

  void OnSocketMessage(std::string text, const std::optional<ProbeReceipt>& received = std::nullopt)
  {
    const auto receipt = received.value_or(ProbeReceipt{Now(), {}, {}, {}});
    if (!net_delay)
    {
      OnMessage(text, receipt);
      return;
    }
    held_in.push_back({HoldUntil(held_in), std::move(text), receipt});
  }

  // The room's reserved replay id for its next game. The servers send {"t":"replay","id","link"}
  // when it changes and a top-level "replay":{"id","link"} object in every roster and welcome
  // message (subspace-server.py Rooms.roster, doubles-rooms.py roster). "replayId" / "replayLink"
  // (at the top or inside "room") are read as a fallback only; no server sends them. A message
  // without any of the forms changes nothing; the latest pair is kept.
  void NoteReplay(const picojson::object& m, const std::string& t)
  {
    const picojson::object* from = nullptr;
    const char* id_key = "replayId";
    const char* link_key = "replayLink";
    const auto nested = m.find("replay");
    if (t == "replay")
    {
      from = &m;
      id_key = "id";
      link_key = "link";
    }
    else if (nested != m.end() && nested->second.is<picojson::object>())
    {
      from = &nested->second.get<picojson::object>();
      id_key = "id";
      link_key = "link";
    }
    else if (nested != m.end())
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: WARNING: ignored the \"replay\" field of a '{}' message: "
                              "it is not an object with an id and a link",
                     t.substr(0, 80));
      return;
    }
    else if (const auto top = m.find("replayId"); top != m.end())
    {
      from = &m;
    }
    else if (const auto room = m.find("room");
             room != m.end() && room->second.is<picojson::object>() &&
             room->second.get<picojson::object>().count("replayId"))
    {
      from = &room->second.get<picojson::object>();
    }
    if (!from)
    {
      if (t == "welcome")
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: the welcome names no replay id for the next game (a "
                                "server without reserved replay ids)");
      }
      return;
    }
    const auto printable = [](const std::string& text) {
      return std::ranges::all_of(text, [](unsigned char c) { return c > 0x20 && c < 0x7F; });
    };
    const auto shown = [](std::string text) {
      text.resize(std::min<std::size_t>(text.size(), 80));
      for (char& c : text)
      {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
          c = ' ';
      }
      return text;
    };
    std::string id = Str(*from, id_key);
    std::string link = Str(*from, link_key);
    if (id.size() > 128 || !printable(id))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: WARNING: ignored a replay id that is not usable ('{}', {} "
                              "bytes, in a '{}' message)",
                     shown(id), id.size(), shown(t));
      return;
    }
    if (!link.empty() && (id.empty() || link.size() > 512 || !printable(link) ||
                          !(link.starts_with("https://") || link.starts_with("http://"))))
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: WARNING: the link of replay id '{}' is not usable and is "
                              "not kept ('{}', {} bytes, in a '{}' message)",
                     id, shown(link), link.size(), shown(t));
      link.clear();
    }
    std::string old_id;
    {
      std::lock_guard lock(mutex);
      if (replay_id == id && replay_link == link)
        return;
      old_id = std::exchange(replay_id, id);
      replay_link = link;
      // A change of the link alone, or from no id, replaces no id.
      if (!old_id.empty() && old_id != id)
        replay_id_before = old_id;
    }
    if (id.empty())
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: this room's next game has no replay id now (it was {}; "
                              "from a '{}' message)",
                     old_id.empty() ? "none" : old_id, shown(t));
      return;
    }
    NOTICE_LOG_FMT(NETPLAY, "Orca room: this room's next game will be replay {} ({}); it was {}, "
                            "from a '{}' message",
                   id, link.empty() ? "no link" : link, old_id.empty() ? "none" : old_id, shown(t));
  }

  void OnMessage(const std::string& text, const std::optional<ProbeReceipt>& receipt = std::nullopt)
  {
    picojson::value value;
    if (!Json::ParseJson(text, &value) || !value.is<picojson::object>())
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: ignored an unreadable message ({} bytes)", text.size());
      return;
    }
    auto& m = value.get<picojson::object>();
    if (const auto room = m.find("room"); room != m.end() && room->second.is<picojson::object>())
    {
      for (const char* field : {"participants", "lifecycle", "revision", "matchId"})
        if (const auto detail = room->second.get<picojson::object>().find(field);
            !m.count(field) && detail != room->second.get<picojson::object>().end())
          m.emplace(field, detail->second);
    }
    const std::string t = Str(m, "t");
    if (ranked_doubles_refused)
      return;
    if (t == "probe")
    {
      OnProbe(m, receipt.value_or(ProbeReceipt{Now(), {}, {}, {}}));
      return;
    }
    // The feed's order is taken whatever the room's state: a takeover must not wait for a match.
    if (t == "fd-role")
    {
      OnFeedRole(m);
      return;
    }
    if (t == "fd-note")
    {
      OnFeedNote(m);
      return;
    }
    if (QueueRecovery() && State() == RoomState::Ended)
      return;
    NoteReplay(m, t);
    NoteFeed(m, t);

    if (t == "welcome")
    {
      const bool recovering = reconnect.since.has_value();
      const bool held_seat = recovering && !me.empty();
      if (recovering && QueueRecovery())
      {
        const auto metadata = m.find("room");
        bool same_policy = false;
        if (metadata != m.end() && metadata->second.is<picojson::object>())
        {
          const auto& room = metadata->second.get<picojson::object>();
          std::lock_guard lock(mutex);
          same_policy = Str(room, "queue") == queue && room.count("recovery") &&
                        room.at("recovery").is<bool>() && room.at("recovery").get<bool>();
        }
        if (!same_policy)
        {
          EndRecovery("The room changed while reconnecting");
          return;
        }
      }
      if (recovering && QueueRecovery())
      {
        {
          std::lock_guard lock(mutex);
          public_socket_reachable = true;
        }
        ReconcilePublicHold(m);
      }
      if (recovering && !QueueRecovery() && reconnect.Check(Now()) == RoomLoss::HoldExpired)
      {
        EndRecovery("Lost the connection to the room (hold-expired)");
        return;
      }
      const std::string identity = Str(m, "me");
      int old_seat;
      {
        std::lock_guard lock(mutex);
        old_seat = seat;
      }
      if (held_seat && identity != me)
      {
        EndRecovery("Your room seat changed while reconnecting");
        return;
      }
      me = identity;

      if (Str(m, "lifecycle") != "game")
      {
        End("This room is not a Subspace lobby", "room_mismatch");
        return;
      }
      const bool first_welcome = !welcomed_at;
      welcomed_at = Now();
      if (!blackout_opened)
        blackout_opened = welcomed_at;
      bool kept_session = true;
      if (recovering)
      {
        CheckAwayPeers(Now());
        if (State() == RoomState::Ended)
          return;
        for (auto p = peers.begin(); p != peers.end(); ++p)
        {
          auto& peer = p->second;
          if (!QueueRecovery() && !peer.local_room_away && !peer.presence.away_since)
            continue;
          const auto participants = m.find("players");
          const picojson::object* present = nullptr;
          if (participants != m.end() && participants->second.is<picojson::array>())
          {
            for (const auto& participant : participants->second.get<picojson::array>())
            {
              if (participant.is<picojson::object>() &&
                  Str(participant.get<picojson::object>(), "id") == p->first)
                present = &participant.get<picojson::object>();
            }
          }
          peer.local_room_away = false;
          if (present && present->count("away") && present->at("away").evaluate_as_boolean())
          {
            ReconcilePublicHold(*present, p->first, true);
            continue;
          }
          if (QueueRecovery())
          {
            std::lock_guard lock(mutex);
            const auto input = input_holds.find(p->first);
            if (present && input != input_holds.end() && !set_done && !set_over)
            {
              auto [hold, inserted] = public_peer_holds.try_emplace(p->first, input->second);
              if (Now() >= hold->second)
                hold->second = Now() + ROOM_HOLD;
              input->second = hold->second;
            }
            else
            {
              public_peer_holds.erase(p->first);
              input_holds.erase(p->first);
            }
            if (p->first == host)
            {
              host_away_until.reset();
              host_hold_until = PeerDeadlineLocked(p->first);
            }
            peer.presence.away_since.reset();
            peer.presence.suspended = false;
          }
          if (!present)
          {
            peer.presence.away_since.reset();
            kept_session = false;
            continue;
          }
          const bool was_host = peer.drop_in_host;
          const bool resume = peer.resume_requested;
          const bool seat_gone = peer.presence.suspended;
          if (!QueueRecovery() && !BackPeer(p->first, peer, Now()))
          {
            kept_session = false;
            ResetPeer(p);
            if (seat_gone)
              TellSeatGone(p->first, peer);
            peer.resume_requested = resume;
            last_hello = {};
          }
          peer.local_room_away = false;
          peer.back_hello_pending = peer.announced;
          peer.resume_handled = false;
          if (was_host)
          {
            std::lock_guard lock(mutex);
            host_away_until.reset();
          }
        }
      }

      bool refuse_ranked_doubles = false;
      if (const auto r = m.find("room"); r != m.end() && r->second.is<picojson::object>())
      {
        const auto& room = r->second.get<picojson::object>();
        const std::string q = Str(room, "queue");
        std::lock_guard lock(mutex);
        queue = q == "casual" || q == "ranked" ? q : "private";
        queue_known = true;
        if (const auto original = room.find("lobby");
            first_welcome && original != room.end() && original->second.is<picojson::object>())
          ticket_lobby = original->second.get<picojson::object>();
        welcome_recovery = room.count("recovery") && room.at("recovery").is<bool>() &&
                           room.at("recovery").get<bool>();
        stay = room.count("stay") && room.at("stay").evaluate_as_boolean();
        room_size = Int(room, "size", 2, MAX_SEATS).value_or(MAX_SEATS);
        const bool wants_doubles = room.count("doubles") && room.at("doubles").is<bool>() &&
                                   room.at("doubles").get<bool>();
        refuse_ranked_doubles = queue == "ranked" && wants_doubles &&
            (Int(room, "size", 4, 4) != 4 || !ValidRankedTeams(m));
        doubles = wants_doubles && (queue == "private" || room_size == MAX_SEATS) &&
                  !refuse_ranked_doubles;
        if (queue != "private")
        {
          NOTICE_LOG_FMT(NETPLAY, "Orca room: a matchmade {} room{}", queue,
                         stay ? " (the players stay together)" : "");
        }
      }
      if (refuse_ranked_doubles)
      {
        RefuseRankedTeams();
        return;
      }
      if (QueueRecovery())
      {
        std::lock_guard lock(mutex);
        public_socket_reachable = true;
      }
      LinkPeers();
      bool add_pending;
      {
        std::lock_guard lock(mutex);
        add_pending = local_add_pending ||
                      (page_add_before_welcome && LocalRefusalLocked(false).empty());
      }
      Roster(m, first_welcome && !add_pending);
      if (first_welcome && page_add_before_welcome.exchange(false) && my_co_seats.empty())
        SendLocalCommand({{"t", picojson::value("local-add")}});
      if (QueueRecovery() &&
          (m.count("hold_ms") || (m.count("recovering") && m.at("recovering").is<bool>() &&
                                  m.at("recovering").get<bool>())))
        ReconcilePublicHold(m);
      if (recovering)
      {
        if (State() == RoomState::Ended)
          return;
        {
          std::lock_guard lock(mutex);
          bool local_present = false;
          for (const auto& participant : room_participants)
          {
            if (participant.is<picojson::object>() &&
                Str(participant.get<picojson::object>(), "connectionId") == me)
              local_present = true;
          }
          if (seat != old_seat || !local_present)
          {
            old_seat = -1;
          }
        }
        if (held_seat && old_seat < 0)
        {
          EndRecovery("Your room seat changed while reconnecting");
          return;
        }
        ReconnectOutcome(kept_session ? "same-seat" : "same-seat-fresh-drop-in", kept_session);
        if (held_seat)
          rejoin_flaps.Rejoined(Now());
        reconnect = {};
        {
          std::lock_guard lock(mutex);
          if (!rejoin_verdict_until)
            public_self_hold_until.reset();
        }
        dropped = false;
        initial_seat_retry = false;
        test_held_socket.reset();
        FlushReportOutbox(true);
      }
      {
        std::lock_guard lock(mutex);
        probe_room = queue_known && !ticket_tourney && (!doubles || queue == "ranked") &&
                     (queue == "casual" || queue == "ranked");
        NOTICE_LOG_FMT(NETPLAY, "Orca room: in room {} on seat {}, {}", code, seat + 1,
                       joining ? "joining" : "hosting");
        if (state == RoomState::Connecting)
          state = RoomState::Waiting;
      }
      if (probe_room)
        SendJson({{"t", picojson::value("join")}, {"probe", picojson::value(1.0)}});
    }
    else if (t == "recovering" && QueueRecovery())
    {
      ReconcilePublicHold(m);
    }
    else if (t == "join" || t == "back" || t == "leave" || t == "away" || t == "lobby")
    {
      if (t != "lobby")
      {
        if (const auto player = m.find("player");
            player != m.end() && player->second.is<picojson::object>())
        {
          const std::string id = Str(player->second.get<picojson::object>(), "id");
          if (const auto p = peers.find(id); p != peers.end())
          {
            const auto now = Now();
            // A friends' room's "away" is SayLostPeers's to say.
            if (t == "leave" || (t == "away" && (!RoomRecovery() || QueueRecovery())))
              SayPeerLeft(id, p->second, t == "away");
            if (!RoomRecovery())
            {
              if (t != "leave")
              {
                ResetPeer(p);
                if (t != "away")
                  last_hello = {};
              }
            }
            else if (t == "away")
            {
              ReconcilePublicHold(m, id);
              p->second.presence.Away(now);
              p->second.resume_handled = false;
              if (p->second.drop_in_host)
              {
                std::lock_guard lock(mutex);
                host_away_until = QueueRecoveryLocked() ? PeerDeadlineLocked(id) :
                                                         p->second.presence.Deadline();
                host_hold_until = host_away_until;
              }
              RoomNotice(fmt::format("room-away peer {} kept {}", p->second.slot + 1,
                                    DirectInputLive(LastDirectInput(id), now) ?
                                        "direct-inputs" : "waiting-input-timeout"));
              SayLostPeers(now);
            }
            else if (t == "leave")
            {
              RoomNotice(fmt::format("room-leave peer {} ended real-leave", p->second.slot + 1));
              if (p->second.drop_in_host)
              {
                std::lock_guard lock(mutex);
                host_away_until.reset();
                host_hold_until.reset();
              }
              {
                std::lock_guard lock(mutex);
                input_holds.erase(id);
                public_peer_holds.erase(id);
              }
              OpponentGone(id);
              ResetPeer(p);
              peers.erase(p);
            }
            else
            {
              CheckAwayPeers(now);
              const int slot = p->second.slot;
              p->second.resume_handled = false;
              const bool was_host = p->second.drop_in_host;
              const bool resume = p->second.resume_requested;
              const bool seat_gone = p->second.presence.suspended;
              const bool keep = BackPeer(id, p->second, now);
              p->second.back_hello_pending = keep && p->second.announced;
              if (was_host)
              {
                std::lock_guard lock(mutex);
                host_away_until.reset();
              }
              RoomNotice(fmt::format("room-back peer {} {} {}", slot + 1,
                                    keep ? "kept" : "ended", keep ? "same-peer" : "fresh-drop-in"));
              if (!keep)
              {
                ResetPeer(p);
                if (seat_gone && !QueueRecovery())
                  TellSeatGone(id, p->second);
                p->second.resume_requested = resume;
                last_hello = {};
              }
            }
          }
          if ((t == "back" || t == "join") && (InMatch(id) || peers.contains(id)))
            Orca::UX::SetEnd::Current().OpponentBack(Orca::UX::SetEnd::NowMs());
        }
      }
      Roster(m);
    }
    else if (t == "msg")
    {
      const auto p = peers.find(Str(m, "from"));
      if (p == peers.end())
        return;
      const auto d = m.find("d");
      if (d == m.end() || !d->second.is<picojson::object>())
        return;
      OnPeerMessage(p->first, p->second, d->second.get<picojson::object>());
    }
    else if (t == "pong")
    {
      if (const auto at = m.find("at"); at != m.end() && at->second.is<double>())
      {
        const double sent = at->second.get<double>();
        const double now = static_cast<double>(NowMs());
        if (sent <= now && now - sent < 60000)
        {
          std::lock_guard lock(mutex);
          rtt = static_cast<int>(now - sent);
          ++rtt_sequence;
          recent_rtts.push_back(rtt);
          if (recent_rtts.size() > static_cast<size_t>(RTT_SAMPLES))
            recent_rtts.pop_front();
        }
      }
    }
    else if (t == "start")
    {
      if (pending_ranked_final && Str(m, "matchId") != Str(*pending_ranked_final, "matchId"))
        return;
      OnStart(m);
      if (!ranked_doubles_refused)
        Roster(m);
    }
    else if (t == "game-result")
    {
      OnGameResult(m);
    }
    else if (t == "result" || (t == "finish" && QueueRecovery()))
    {
      const bool held = QueueHold();
      if (OnResult(m) && held)
      {
        const std::string sentence = CleanLabel(Str(m, "reason"), 180);
        End(sentence.empty() ? "The match is over" : sentence, "match-over");
      }
    }
    else if (t == "set-over")
    {
      const int ms = Int(m, "ms", 0, 3600000).value_or(0);
      const bool held = QueueHold();
      {
        std::lock_guard lock(mutex);
        set_over = true;
        rejoin_verdict_until.reset();
      }
      NOTICE_LOG_FMT(NETPLAY, "Orca room: set over: the room stays open until the players leave "
                              "({} s at most)",
                     ms / 1000);
      Orca::UX::SetEnd::Current().SetOver(Orca::UX::SetEnd::NowMs());
      if (held && !pending_ranked_final)
        End("The match is over", "match-over");
    }
    else if (t == "command-error")
    {
      const auto action = Str(m, "action");
      if (action == "local-add" || action == "local-remove")
      {
        const auto error = Str(m, "error");
        const std::string reason = error == "No local player slot is available" ? "full" :
            error == "Only your additional local players can be removed" ? "not-local" :
            error == "The set is over" || error == "This match is complete" ? "in-match" :
            "room-refused";
        RefuseLocal(action, reason);
        if (action == "local-add")
        {
          co_wait_until.reset();
          {
            std::lock_guard lock(mutex);
            local_add_pending = false;
          }
          co_wait_expired = false;
          last_hello = {};
        }
      }
      NOTICE_LOG_FMT(NETPLAY, "Orca room: {} refused: {}", Str(m, "action"), Str(m, "error"));
      if (Str(m, "action") == "finish" && last_finish.find("\"void\":true") != std::string::npos &&
          finish_retries < FINISH_RETRIES)
      {
        ++finish_retries;
        finish_retry_at = Clock::now() + KEEP_ALIVE_EVERY;
      }
      if (Str(m, "action") == "begin")
      {
        begin_sent.reset();
        begin_retry_at = Now() + BEGIN_RETRY_AFTER;
      }
    }
    else if (t == "error")
    {
      End(Str(m, "error").empty() ? "The room reported an error" : Str(m, "error"));
    }
    else if (t == "kicked")
    {
      End("You were removed from the room", "kicked");
    }
  }

  bool CoSeatsOwned(Packet& packet, const std::string& id)
  {
    if (packet.groups)
    {
      if (id != host || !packet.roster)
        return false;
      for (int slot = 0; slot < MAX_SEATS; ++slot)
      {
        const int lead = (*packet.groups)[slot];
        if (lead >= 0 && !seat_groups[slot].empty() && seat_groups[slot].front() != lead)
        {
          const auto owner = peer_ids.find(lead);
          const std::string previous = lead == seat ? me :
              (owner == peer_ids.end() ? std::string{} : owner->second);
          if ((*packet.roster)[slot].unplug_from == NEVER ||
              !former_co_owners[slot].contains(previous))
            return false;
        }
      }
    }
    const auto owned = peer_co_slots.find(id);
    for (auto it = packet.co.begin(); it != packet.co.end();)
    {
      const int slot = it->first;
      if (slot < 0 || slot >= MAX_SEATS)
        return false;
      if ((owned != peer_co_slots.end() &&
           std::ranges::find(owned->second, slot) != owned->second.end()) ||
          (!id.empty() && seat_groups[slot].empty() && last_co_owner[slot] == id))
      {
        ++it;
        continue;
      }
      if (former_co_owners[slot].contains(id))
      {
        it = packet.co.erase(it);
        continue;
      }
      if (!std::exchange(co_malformed_logged, true))
        NOTICE_LOG_FMT(NETPLAY, "Orca room: a co-seat packet for seat {} from seat {}",
                     slot + 1, packet.seat + 1);
      return false;
    }
    return true;
  }

  bool ReceiveDirect(const std::string& payload, int slot, const std::string& from, Packet* packet)
  {
    if (!DecodeDirectPacket(payload, slot, packet))
    {
      if (!std::exchange(direct_malformed_logged, true))
        NOTICE_LOG_FMT(NETPLAY, "Orca room: a malformed direct packet from seat {}", slot + 1);
      return false;
    }
    std::lock_guard lock(mutex);
    if (!CoSeatsOwned(*packet, from))
      return false;
    if (!packet->pads.empty())
      direct_inputs[from] = Now();
    return true;
  }

  void OnPeerMessage(const std::string& id, Peer& peer, const picojson::object& d)
  {
    if (peer.presence.suspended)
      return;
    const std::string kind = Str(d, "k");
    if (kind == "bye")
    {
      if (const std::string reason = Str(d, "r");
          reason == "desync" || reason == "stalled" ||
          (reason == "mismatch" && peer.drop_in_host && joining))
      {
        peer.bye = reason;
      }
      return;
    }
    if (kind == "drop")
    {
      if (!peer.drop_in_host || !joining)
        return;
      const std::string reason = Str(d, "r");
      // The host gave this seat up while one of the two was out of the room (TellSeatGone).
      const bool gone = d.count("gone") && d.at("gone").evaluate_as_boolean();
      if (gone && (!RoomRecovery() || QueueRecovery() || !peer.announced))
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: the host gave this seat up; no session here to end");
        return;
      }
      bool recovery_drop;
      {
        std::lock_guard lock(mutex);
        if (gone)
          host_hold_until = Now() + ROOM_HOLD;  // for the fresh join
        recovery_drop = reason == "stalled" && queue == "private" && host_hold_until &&
                        Now() < *host_hold_until;
      }
      if (recovery_drop)
      {
        if (peer.resume_requested)
          return;
        const int slot = peer.slot;
        const auto name = peer.name;
        const auto presence = peer.presence;
        ResetPeer(peers.find(id), "room-away-silent");
        peer.slot = slot;
        peer.name = name;
        peer.drop_in_host = true;
        peer.presence = presence;
        peer.presence.suspended = false;
        {
          // The old session's wait is over: its hold must not cut off the fresh join.
          std::lock_guard lock(mutex);
          input_holds.erase(id);
          input_silent.erase(id);
        }
        // Local menus have no game to load: the next hello is enough.
        peer.resume_requested = !(gone && Orca::LocalMenus());
        if (peer.resume_requested)
          peer.resume_id = fmt::format("{}-{}", run, ++resume_sequence);
        last_hello = {};
        RoomNotice("room-away host ended old-session-stalled waiting-back");
        return;
      }
      bool keep_room;
      {
        std::lock_guard lock(mutex);
        keep_room = DropKeepsRoom(queue, !match_id.empty() && !set_done, set_over);
        if (keep_room)
        {
          if (reason == "desync")
            desync_pending = true;
          else
            fault_pending = true;
        }
      }
      if (keep_room)
      {
        NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: the host unplugged this player mid set ({}): the match "
                     "is void, and this game waits for the verdict",
                     reason);
        FlushLobby();
        Emit({PeerEvent::Kind::Left,
              peer.slot,
              true,
              peer.name,
              {},
              {},
              reason == "desync" ? std::string("desync") : std::string("dropped")});
        return;
      }
      if (reason == "desync")
      {
        {
          std::lock_guard lock(mutex);
          desync_pending = true;
        }
        FlushLobby();
      }
      if (reason == "desync")
        End("Your games went out of sync, so you left your friend's game", "desync");
      else if (reason == "stalled")
        End("The connection with your friend stalled, so you left the game", "peer_left");
      else if (reason == "signed_out")
        End("Your friend needs to sign in to the service to share their game", "signed_out");
      else if (reason == "refused")
        End("The service couldn't pass your friend's game to you", "network");
      else if (reason == "room_full")
        End("Your friend's game already has another friend in it", "room_full");
      else if (reason == "hour_limit")
        End("The host's game has been open for over an hour, so joining is no longer possible. "
            "To join, the host must close the game window and restart.", "network");
      else if (reason == "replay_limit")
        End("Your friend's game couldn't send the match to you (too long to catch up). "
            "Try again at the next character select.", "network");
      else
        End("Your friend's game disconnected you", "network");
      return;
    }
    if (kind == "hello")
    {
      const std::string their_settings = Str(d, "s");
      const std::string our_settings = SettingsText();
      if (Str(d, "c") != options.compatibility)
      {
        NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: {} runs a different Orca build or setup (key {} here {}; "
                     "settings {} here {})",
                     id, Str(d, "c"), options.compatibility,
                     their_settings.empty() ? "(not sent: an older build)" : their_settings,
                     our_settings);
        if (joining && id == host)
          End("Game window closed. Host is running a different Subspace version.", "room_mismatch");
        return;
      }
      {
        // Once per peer: their switches next to ours. Host-only ones (hide, keepcode) may differ.
        static std::mutex settings_mutex;
        static std::set<std::string> settings_logged;
        std::lock_guard settings_lock(settings_mutex);
        if (settings_logged.insert(id + "|" + their_settings).second)
        {
          NOTICE_LOG_FMT(NETPLAY, "Orca room: {} settings {}, here {}{}", id,
                         their_settings.empty() ? "(not sent)" : their_settings, our_settings,
                         their_settings == our_settings ? "" : " (differ; host-only switches)");
        }
      }
      {
        // The menu mode (local or shared menus) must be the same on both PCs: one side would
        // wait for a keyframe or an "init" the other never sends. Settings field "lm=0|1".
        const auto menu_mode = [](const std::string& settings) -> std::optional<std::string> {
          size_t at = 0;
          while ((at = settings.find("lm=", at)) != std::string::npos)
          {
            if (at == 0 || settings[at - 1] == ' ')
            {
              const size_t from = at + 3;
              const size_t end = std::min(settings.find(' ', from), settings.size());
              const std::string value = settings.substr(from, end - from);
              if (value == "0" || value == "1")
                return value;
              return std::nullopt;
            }
            at += 3;
          }
          return std::nullopt;
        };
        auto theirs = menu_mode(their_settings);
        const auto ours = menu_mode(our_settings);
        // A build from before the lm field sends settings without it and runs shared menus. With
        // local menus here that is a mismatch. No settings at all (older still), or shared menus
        // here, stays unchecked.
        const bool assumed = !theirs && ours && *ours == "1" && !their_settings.empty() &&
                             their_settings.find("lm=") == std::string::npos;
        if (assumed)
          theirs = "0";
        const bool differ = theirs && ours && *theirs != *ours;
        static std::mutex menu_mutex;
        static std::set<std::string> menu_logged;
        bool first = false;
        {
          std::lock_guard menu_lock(menu_mutex);
          first = menu_logged.insert(id + "|" + theirs.value_or("-") + "|" + ours.value_or("-"))
                      .second;
        }
        if (first || differ)
        {
          NOTICE_LOG_FMT(NETPLAY,
                         "Orca room: menu mode: {} has lm={}, here lm={}: {} (joining {}, they "
                         "are the host {})",
                         id, assumed ? "0 (not sent, taken as shared menus: an older build)" :
                                       theirs.value_or("(not sent)"),
                         ours.value_or("(not set)"),
                         differ ? "DIFFERENT menu modes" :
                         theirs && ours ? "the same" : "can't compare, not checked",
                         joining, id == host);
        }
        if (differ && joining && id == host)
        {
          End("Game window closed. Host chose a different menu mode (local or shared menus).",
              "room_mismatch");
          return;
        }
      }
      const std::string their_run = Str(d, "run");
      const bool new_run = FriendsRecovery() && !peer.run.empty() && !their_run.empty() &&
                           their_run != peer.run;
      peer.back_hello_pending = false;
      const bool resume = FriendsRecovery() && d.count("resume") && d.at("resume").is<bool>() &&
                          d.at("resume").get<bool>();
      const auto their_resume_id = Str(d, "resume_id");
      bool offer_pending;
      {
        std::lock_guard lock(mutex);
        offer_pending = keyframe_offers.contains(peer.slot);
      }
      if (new_run || (!joining && peer.announced && resume &&
                      (!peer.resume_handled ||
                       (!their_resume_id.empty() && their_resume_id != peer.handled_resume_id) ||
                       (Now() >= peer.resume_handled_until &&
                                               !peer.sent_packet && !offer_pending))))
      {
        const int slot = peer.slot;
        const std::string name = peer.name;
        ResetPeer(peers.find(id), "room-resume");
        peer.slot = slot;
        peer.name = name;
        peer.resume_handled = true;
        peer.recovering_arrival = !new_run && resume;
        peer.handled_resume_id = their_resume_id;
        peer.resume_handled_until = Now() + std::chrono::seconds(4);
        RoomNotice(fmt::format("room-back peer {} ended fresh-drop-in-request", slot + 1));
      }
      const bool was_heard = peer.heard;
      peer.heard = true;
      peer.run = their_run;
      peer.resume_handled = peer.resume_handled || (!joining && resume);
      peer.direct = d.count("dl") && d.at("dl").is<double>() && d.at("dl").get<double>() == 1;
      const bool heard_us_before = peer.heard_us;
      peer.heard_us = peer.heard_us || (d.count("r") && d.at("r").evaluate_as_boolean());
      if (peer.heard_us && !heard_us_before)
        NOTICE_LOG_FMT(NETPLAY, "Orca room: seat {} has heard us (by hello)", peer.slot + 1);
      // They have not heard that this side hears them: one hello with "r" more. That one carries
      // "w" false, so it is not answered again.
      if (peer.heard_us && d.count("w") && d.at("w").evaluate_as_boolean())
      {
        peer.hello_owed = true;
        last_hello = {};
      }
      peer.drop_in_host = d.count("h") && d.at("h").evaluate_as_boolean() && id == host;
      if (!peer.drop_in_host && d.count("ct"))
        peer.controls = ControlsFromHex(d.at("ct"));
      if (!peer.drop_in_host && d.count("qi"))
        peer.queue = ControlsFromHex(d.at("qi"), MAX_QUEUE);
      host_seen = host_seen || peer.drop_in_host;
      if (!was_heard)
        last_hello = {};
      if (!peer.announced && peer.slot >= 0)
      {
        mirror_dirty = true;
        peer.announced = true;
        left_told.erase(id);
        std::string room;
        {
          std::lock_guard lock(mutex);
          room = code;
        }
        SetStatus(fmt::format("Room {}: {} is here", room, peer.name.empty() ? "a friend" : peer.name));
        PeerEvent event{
            PeerEvent::Kind::Arrived, peer.slot, peer.drop_in_host, peer.name, peer.controls,
            {}, {}, peer.queue, false, peer.recovering_arrival,
            d.count("doubles") && d.at("doubles").is<bool>() && d.at("doubles").get<bool>()};
        event.co_seats = peer.co_slots;
        Orca::UX::SetEnd::Current().PeerArrived(Orca::UX::SetEnd::NowMs());
        Emit(std::move(event));
        Publish();
      }
      return;
    }
    if (kind == "hold")
    {
      if (!peer.drop_in_host || !joining)
        return;
      PeerEvent event{PeerEvent::Kind::Hold, peer.slot, true, peer.name, {}, {}};
      event.holding = d.count("on") && d.at("on").evaluate_as_boolean();
      if (event.holding && d.count("why") && d.at("why").is<std::string>() &&
          d.at("why").get<std::string>() == "fight")
        event.reason = "fight";
      Emit(std::move(event));
      return;
    }
    if (kind == "ms")
    {
      const std::string type = Str(d, "y");
      const auto match = Int(d, "m", 0, MAX_FRAME);
      const bool body_ok = d.count("b") && d.at("b").is<std::string>() &&
                           d.at("b").get<std::string>().size() <= MAX_SYNC_BODY;
      std::lock_guard lock(mutex);
      if (!peer.announced || !SyncTypeValid(type) || !match || !body_ok || sync_inbox.size() >= 64)
      {
        if (sync_refused++ < 10)
        {
          NOTICE_LOG_FMT(NETPLAY, "Orca room: match sync refused from seat {} ('{}', announced "
                                  "{}, match {}, body {}, {} waiting)",
                         peer.slot, type.substr(0, 16), peer.announced, match.has_value(), body_ok,
                         sync_inbox.size());
        }
        return;
      }
      ++sync_received;
      if (type != "pad")
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: match sync received: '{}' for match {}, {} bytes, "
                                "from seat {} ({} received so far)",
                       type, *match, d.at("b").get<std::string>().size(), peer.slot,
                       sync_received);
      }
      sync_inbox.push_back({peer.slot, *match, type, d.at("b").get<std::string>()});
      return;
    }
    if (kind == "chat")
    {
      OnChat(id, peer, d);
      return;
    }
    if (kind == "nm")
    {
      if (!peer.drop_in_host || !joining)
        return;
      KeyframeInfo info;
      info.names = NamesFromJson(d);
      if (const auto version = Int(d, "v", 0, MAX_FRAME))
        info.names_version = *version;
      Emit({PeerEvent::Kind::Names, peer.slot, true, peer.name, {}, info});
      return;
    }
    if (kind == "kf")
    {
      if (joining && co_wait_until)
        return;
      if (!peer.drop_in_host || !joining)
        return;
      if (peer.keyframe && peer.keyframe->id == Str(d, "id"))
        return;
      std::optional<KeyframeInfo> info = KeyframeOfferFromJson(d);
      if (!info)
      {
        NOTICE_LOG_FMT(NETPLAY, "Orca room: ignored a malformed keyframe offer from the host");
        return;
      }
      peer.keyframe = *info;
      peer.resume_requested = false;
      Emit({PeerEvent::Kind::Keyframe, peer.slot, true, peer.name, {}, std::move(*info)});
      return;
    }
    if (kind == "dl" || kind == "dlc" || kind == "dlr")
    {
      if (!direct_started || !direct_on.value_or(false) || !peer.announced || !peer.direct)
        return;
      // A player offers a link only once they have heard this side (LinkPeers), and this side
      // offers none without heard_us: their signal says what a hello with "r" would.
      if (!peer.heard_us)
      {
        peer.heard_us = true;
        NOTICE_LOG_FMT(NETPLAY, "Orca room: seat {} has heard us (by direct-link signal)",
                       peer.slot + 1);
      }
      if (!peer.linked)
      {
        direct->AddPeer(id, peer.slot);
        peer.linked = true;
      }
      direct->OnSignal(id, d);
      return;
    }
    const picojson::object* packet_data = &d;
    if (kind == "bp")
    {
      bool enabled;
      int local;
      {
        std::lock_guard lock(mutex);
        enabled = doubles;
        local = seat;
      }
      if (!enabled || !peer.announced || !d.count("p") || !d.at("p").is<picojson::array>())
        return;
      const auto& entries = d.at("p").get<picojson::array>();
      if (entries.size() > MAX_SEATS - 1)
        return;
      packet_data = nullptr;
      for (const auto& entry : entries)
      {
        if (!entry.is<picojson::array>())
          return;
        const auto& pair = entry.get<picojson::array>();
        if (pair.size() != 2 || !pair[0].is<double>() || !pair[1].is<picojson::object>())
          return;
        if (pair[0].get<double>() == local)
        {
          if (packet_data)
            return;
          packet_data = &pair[1].get<picojson::object>();
        }
      }
      if (!packet_data)
        return;
    }
    else if (kind != "p")
      return;
    if (!peer.announced)
      return;
    Packet packet;
    if (!PacketFromJson(*packet_data, &packet) || packet.seat != peer.slot)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: a malformed packet from seat {}", peer.slot + 1);
      return;
    }
    {
      std::lock_guard lock(mutex);
      if (!CoSeatsOwned(packet, id))
        return;
    }
    peer.sent_packet = true;
    if (!joining)
      peer.resume_requested = false;
    if (peer.linked)
      direct->OnRelayPacket(id);
    std::lock_guard lock(mutex);
    if (inbox.size() >= MAX_INBOX)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: inbox full, dropping the {} oldest packets", MAX_INBOX / 2);
      inbox.erase(inbox.begin(), inbox.begin() + MAX_INBOX / 2);
      inbox_from.erase(inbox_from.begin(), inbox_from.begin() + MAX_INBOX / 2);
    }
    inbox.push_back(std::move(packet));
    inbox_from.push_back(id);
  }
};

RelayRoom::RelayRoom(RoomOptions options) : m_impl(std::make_unique<Impl>(std::move(options)))
{
}

RelayRoom::RelayRoom(RoomOptions options, bool start_io)
    : m_impl(std::make_unique<Impl>(std::move(options), start_io))
{
}

RelayRoom::~RelayRoom() = default;

std::vector<RoomTestSnapshot> TraceRoomForTest(const RoomOptions& options,
                                             const std::vector<RoomTestStep>& steps,
                                             const std::function<void(RelayRoom&)>& observe)
{
  RelayRoom owner(options, false);
  auto& room = *owner.m_impl;
  room.code = options.room_code;
  room.bridged = true;
  std::vector<RoomTestSnapshot> trace;
  for (const RoomTestStep& step : steps)
  {
    room.test_now = Clock::time_point{} + std::chrono::milliseconds(step.milliseconds);
    bool reconnect_started = false;
    std::optional<bool> input_held;
    switch (step.kind)
    {
    case RoomTestStep::Kind::Message:
      room.OnMessage(step.text);
      break;
    case RoomTestStep::Kind::SocketMessage:
      room.OnSocketMessage(step.text);
      break;
    case RoomTestStep::Kind::FlushHeld:
      room.FlushHeld();
      break;
    case RoomTestStep::Kind::PageEvent:
      room.OnPageEvent(step.text);
      room.SendPageCommands();
      break;
    case RoomTestStep::Kind::SessionActive:
      if (step.close_code)
        input_held = owner.TryStartSession(owner.CoSeats());
      else
        owner.SetSessionActive(false);
      break;
    case RoomTestStep::Kind::OfferKeyframe:
    {
      picojson::value value;
      if (Json::ParseJson(step.text, &value) && value.is<picojson::object>())
        if (const auto info = KeyframeOfferFromJson(value.get<picojson::object>()))
          owner.OfferKeyframe(static_cast<int>(step.close_code), *info);
      break;
    }
    case RoomTestStep::Kind::Tournament:
      room.ticket_tourney = true;
      break;
    case RoomTestStep::Kind::AppCaps:
      Orca::Status::SetAppCaps(step.text);
      break;
    case RoomTestStep::Kind::ReportGame:
    case RoomTestStep::Kind::GameStart:
    {
      if (room.reports.size() >= 16)
      {
        std::fputs("TraceRoomForTest: report queue full (16 entries)\n", stderr);
        std::abort();
      }
      GameReport report;
      report.start = static_cast<int>(step.close_code);
      report.number = step.text.empty() ? 1 : std::atoi(step.text.c_str());
      report.kind = GameReport::Kind::Win;
      report.winner_seat = 1;
      report.detail = "{}";
      if (step.kind == RoomTestStep::Kind::GameStart)
        owner.ReportGameStart(report.start);
      else
        owner.ReportGame(report);
      room.reports.back().at = *room.test_now;
      break;
    }
    case RoomTestStep::Kind::InputSilence:
      input_held = owner.HoldInputSilence(
          Clock::time_point{} + std::chrono::milliseconds(step.close_code), *room.test_now,
          step.text.empty() ? std::nullopt :
                             std::optional<std::vector<int>>(
                                 std::vector<int>{std::atoi(step.text.c_str())}));
      break;
    case RoomTestStep::Kind::SocketConnected:
      room.public_socket_reachable = true;
      break;
    case RoomTestStep::Kind::SendFailure:
      room.test_send_failures = step.close_code;
      break;
    case RoomTestStep::Kind::Stall:
      room.stall_pending = true;
      break;
    case RoomTestStep::Kind::DirectPacket:
    {
      const int slot = static_cast<int>(step.close_code);
      const auto id = room.peer_ids.find(slot);
      Packet packet;
      if (room.ReceiveDirect(step.text, slot,
                             id == room.peer_ids.end() ? "" : id->second, &packet))
      {
        room.inbox.push_back(std::move(packet));
        room.inbox_from.push_back(id == room.peer_ids.end() ? "" : id->second);
      }
      break;
    }
    case RoomTestStep::Kind::LinkPeer:
      if (room.direct)
        room.peers.at(step.text).linked = true;
      break;
    case RoomTestStep::Kind::DirectInput:
      room.direct_inputs[step.text] = *room.test_now;
      break;
    case RoomTestStep::Kind::Tick:
      room.Tick();
      break;
    case RoomTestStep::Kind::SocketClose:
      reconnect_started = room.OnSocketClose(step.close_code,
                                            step.text.empty() ? "no reason given" : step.text);
      break;
    case RoomTestStep::Kind::Chat:
    {
      const int counter = static_cast<int>(step.close_code);
      if (const std::string why = owner.QueueChat(counter, step.text); !why.empty())
        RelayRoom::Impl::ChatAnswer({counter}, false, why);
      break;
    }
    case RoomTestStep::Kind::RetryPeer:
      owner.RetryPeer(static_cast<int>(step.close_code));
      break;
    case RoomTestStep::Kind::PollReconnect:
      room.PollReconnect();
      if (room.State() != RoomState::Ended)
        room.Tick();
      break;
    case RoomTestStep::Kind::ConnectFailure:
      room.reconnect_job = std::make_unique<RelayRoom::Impl::ReconnectJob>();
      room.reconnect_job->error = step.text;
      room.reconnect_job->done = true;
      room.PollReconnect();
      if (room.State() != RoomState::Ended)
        room.Tick();
      break;
    case RoomTestStep::Kind::InitialConnectFailure:
      reconnect_started = room.RetryInitialRefusal(step.text);
      if (!reconnect_started)
        room.End(room.RoomRefusalReason(step.text), RefusalCode(step.text));
      break;
    }
    if (observe)
      observe(owner);
    trace.push_back({room.state, std::exchange(room.events, {}), std::exchange(room.inbox, {}),
                     room.host_away_until, room.reconnect.since.has_value(), reconnect_started,
                     std::exchange(room.test_sent, {}), room.reconnect.attempts,
                     room.reconnect.next_attempt, std::exchange(room.test_notices, {}), room.status,
                     room.error_code, room.RoomRecovery(), room.known_games,
                     std::exchange(room.test_results, {}), room.WaitingDeadlineLocked(),
                     owner.RoomRecovering(*room.test_now), input_held});
    auto& snapshot = trace.back();
    snapshot.mirror = room.RoomMirror(false);
    snapshot.published_mirror = room.last_published;
    snapshot.mirror_serializations = room.test_mirror_serializations;
    snapshot.probe_lines = std::exchange(room.test_probe_lines, {});
    snapshot.host_input_deadline = owner.HostAwayDeadline();
    snapshot.seat = owner.Seat();
    snapshot.co_seats = owner.CoSeats();
    snapshot.ticket_local_seats = room.TicketLocalSeats();
    snapshot.teams = owner.Teams();
    for (int slot = 0; slot < MAX_SEATS; ++slot)
    {
      snapshot.local_indices[slot] = owner.LocalIndex(slot);
      snapshot.groups[slot] = owner.GroupOf(slot);
    }
    for (const auto& [id, peer] : room.peers)
    {
      if (peer.linked)
        snapshot.linked_seats.push_back(peer.slot);
    }
    room.inbox_from.clear();
  }
  return trace;
}

RoomState RelayRoom::GetState() const
{
  return m_impl->State();
}

int RelayRoom::Seat() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->seat;
}

std::vector<int> RelayRoom::CoSeats() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->my_co_seats;
}

std::optional<std::vector<int>> RelayRoom::CoSeatsForSolo() const
{
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->local_add_pending)
    return std::nullopt;
  return m_impl->my_co_seats;
}

void RelayRoom::SetSessionActive(bool active)
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->session_active = active;
}

bool RelayRoom::TryStartSession(const std::vector<int>& co_seats)
{
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->local_add_pending || m_impl->my_co_seats != co_seats ||
      (!co_seats.empty() && m_impl->state == RoomState::Ended))
    return false;
  m_impl->session_active = true;
  return true;
}

int RelayRoom::LocalIndex(int seat, bool only_mine) const
{
  std::lock_guard lock(m_impl->mutex);
  if (seat < 0 || seat >= MAX_SEATS ||
      (only_mine && (m_impl->seat_groups[seat].empty() ||
                     m_impl->seat_groups[seat].front() != m_impl->seat)))
    return -1;
  return m_impl->local_indices[seat];
}

std::vector<int> RelayRoom::GroupOf(int seat) const
{
  std::lock_guard lock(m_impl->mutex);
  return seat >= 0 && seat < MAX_SEATS ? m_impl->seat_groups[seat] : std::vector<int>{};
}

std::optional<bool> RelayRoom::Joining() const
{
  std::lock_guard lock(m_impl->mutex);
  if (!m_impl->role_known)
    return std::nullopt;
  return m_impl->joining;
}

std::vector<PeerEvent> RelayRoom::TakePeerEvents()
{
  std::lock_guard lock(m_impl->mutex);
  return std::exchange(m_impl->events, {});
}

bool RelayRoom::InputHoldFor(const std::string& id) const
{
  return m_impl->InputHoldAlive(id, std::chrono::steady_clock::now());
}

bool RelayRoom::ArrivalPending() const
{
  std::lock_guard lock(m_impl->mutex);
  return std::ranges::any_of(m_impl->events, [](const PeerEvent& event) {
    return event.kind == PeerEvent::Kind::Arrived && event.seat > 0 && !event.host;
  });
}

std::vector<int> RelayRoom::LeftSeatsPending() const
{
  std::lock_guard lock(m_impl->mutex);
  std::vector<int> seats;
  for (const PeerEvent& event : m_impl->events)
  {
    if (event.kind == PeerEvent::Kind::Left && !event.host && event.seat > 0)
      seats.push_back(event.seat);
  }
  return seats;
}

bool RelayRoom::HostLeftPending() const
{
  std::lock_guard lock(m_impl->mutex);
  return std::ranges::any_of(m_impl->events, [](const PeerEvent& event) {
    return event.kind == PeerEvent::Kind::Left && event.host;
  });
}

std::optional<std::chrono::steady_clock::time_point> RelayRoom::HostAwayDeadline() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->state == RoomState::Ended ? std::nullopt : m_impl->host_hold_until;
}

void RelayRoom::RetryPeer(int seat)
{
  std::lock_guard lock(m_impl->mutex);
  if (const auto id = m_impl->peer_ids.find(seat); id != m_impl->peer_ids.end() &&
      std::ranges::find(m_impl->pending_retries, id->second) == m_impl->pending_retries.end())
    m_impl->pending_retries.push_back(id->second);
}

bool RelayRoom::HoldInputSilence(Clock::time_point since, Clock::time_point now,
                                  std::optional<std::vector<int>> missing)
{
  std::lock_guard lock(m_impl->mutex);
  if (!m_impl->RoomRecoveryLocked() || m_impl->state != RoomState::Waiting ||
      m_impl->peer_ids.empty())
    return false;
  bool held = false;
  std::set<std::string> visited;
  for (const auto& [group_seat, id] : m_impl->peer_ids)
  {
    if (!visited.insert(id).second)
      continue;
    const auto& group = m_impl->seat_groups[group_seat];
    const int slot = group.empty() ? group_seat : group.front();
    if (missing && std::ranges::none_of(*missing, [&](int seat) {
          const auto peer = m_impl->peer_ids.find(seat);
          return peer != m_impl->peer_ids.end() && peer->second == id;
        }))
      continue;
    held = true;
    if (std::ranges::any_of(m_impl->events, [&](const PeerEvent& e) {
          return e.kind == PeerEvent::Kind::Left && e.seat == slot;
        }))
      return false;
    if (m_impl->QueueRecoveryLocked())
    {
      if (m_impl->set_done || m_impl->set_over)
        return false;
      if (m_impl->public_self_hold_until)
      {
        if (!m_impl->PublicHoldAliveLocked(m_impl->public_self_hold_until, now))
          return false;
        m_impl->input_holds.try_emplace(id, since + ROOM_HOLD);
        continue;
      }
      if (!m_impl->public_peer_holds.contains(id) && now >= since + ROOM_HOLD)
        return false;
      const auto [hold, inserted] = m_impl->public_peer_holds.try_emplace(id, since + ROOM_HOLD);
      m_impl->input_holds.try_emplace(id, hold->second);
      if (m_impl->joining && slot == 0)
        m_impl->host_hold_until = hold->second;
      if (!m_impl->PublicHoldAliveLocked(hold->second, now))
        return false;
      continue;
    }
    // This wait is for a player whose seat is gone.
    if (const auto gone = m_impl->seat_gone_at.find(id);
        gone != m_impl->seat_gone_at.end() && since < gone->second)
      return false;
    const auto back = m_impl->room_back_at.find(id);
    const auto waiting_since =
        back == m_impl->room_back_at.end() ? since : std::max(since, back->second);
    if (now - waiting_since >= PEER_SILENCE_LIMIT)
      m_impl->input_silent.insert(id);
    if (!m_impl->input_holds.contains(id) && now >= since + ROOM_HOLD)
      return false;
    const auto [hold, inserted] = m_impl->input_holds.try_emplace(id, since + ROOM_HOLD);
    if (inserted)
      m_impl->pending_room_notices.push_back(
          fmt::format("room-away peer {} kept waiting-room-verdict", slot + 1));
    if (m_impl->joining && slot == 0)
    {
      if (!m_impl->host_hold_until || now >= *m_impl->host_hold_until)
        m_impl->host_hold_until = hold->second;
    }
    if (now >= hold->second)
      return false;
  }
  return held;
}

bool RelayRoom::RoomRecovering(Clock::time_point now) const
{
  std::lock_guard lock(m_impl->mutex);
  if (!m_impl->RoomRecoveryLocked() || m_impl->state != RoomState::Waiting)
    return false;
  if (m_impl->QueueRecoveryLocked())
    return !m_impl->set_done && !m_impl->set_over &&
           m_impl->PublicHoldAliveLocked(m_impl->WaitingDeadlineLocked(), now);
  return now < m_impl->room_recovery_until ||
         std::ranges::any_of(m_impl->input_holds,
                             [&](const auto& hold) { return now < hold.second; });
}

bool RelayRoom::FreshTicket(bool fresh, std::string* ticket, std::string* store_url,
                              std::string* error)
{
  return m_impl->FreshTicket(fresh, ticket, store_url, error);
}

std::string RelayRoom::HeldTicket() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->current_ticket;
}

void RelayRoom::DropPeer(int seat, const std::string& reason)
{
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->pending_drops.size() < 16)
    m_impl->pending_drops.emplace_back(seat, reason);
}

void RelayRoom::HoldJoins(bool holding, bool fight)
{
  std::lock_guard lock(m_impl->mutex);
  fight = holding && fight;
  if (m_impl->holding == holding && m_impl->holding_for_fight == fight)
    return;
  m_impl->holding = holding;
  m_impl->holding_for_fight = fight;
  m_impl->hold_told = false;
}

bool RelayRoom::SendSync(const SyncMessage& message)
{
  std::lock_guard lock(m_impl->mutex);
  if (!SyncTypeValid(message.type) || message.body.size() > MAX_SYNC_BODY || message.match < 0 ||
      m_impl->pending_sync.size() >= 64)
  {
    return false;
  }
  m_impl->pending_sync.push_back(message);
  return true;
}

std::vector<SyncMessage> RelayRoom::TakeSyncMessages()
{
  std::lock_guard lock(m_impl->mutex);
  return std::exchange(m_impl->sync_inbox, {});
}

std::string RelayRoom::QueueChat(int counter, const std::string& text, bool test)
{
  const ChatText clean = CleanChatText(text.substr(0, CHAT_MAX_RAW + 1));
  if (text.size() > CHAT_MAX_RAW)
    return "too-long";
  if (!clean.valid || clean.text.empty())
    return "not-text";
  if (clean.chars > CHAT_MAX_CHARS || clean.text.size() > CHAT_MAX_BYTES)
    return "too-long";
  const auto now = m_impl->Now();
  std::lock_guard lock(m_impl->mutex);
  if (!m_impl->chat_open)
    return "no-room";
  if (m_impl->chat_out.size() >= CHAT_QUEUE || (!test && !m_impl->chat_accept.Allow(now)))
    return "too-fast";
  m_impl->chat_out.push_back({counter, clean.text, clean.chars, now, test});
  NOTICE_LOG_FMT(NETPLAY, "Chat: a line of {} character(s) waits to be sent ({} waiting)",
                 clean.chars, m_impl->chat_out.size());
  return {};
}

void RelayRoom::BroadcastNames(const std::vector<KeyframeInfo::Name>& names, int version)
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->pending_names = std::pair(names, version);
  m_impl->offer_now = true;
}

void RelayRoom::OfferKeyframe(int seat, const KeyframeInfo& info)
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->keyframe_offers[seat] = info;
  m_impl->offer_now = true;
}

std::string RelayRoom::SeatName(int seat) const
{
  std::lock_guard lock(m_impl->mutex);
  const auto it = m_impl->seat_names.find(seat);
  return it == m_impl->seat_names.end() ? std::string() : it->second;
}

std::vector<u8> RelayRoom::HelloControls() const
{
  std::lock_guard lock(m_impl->mutex);
  const auto& controls = m_impl->options.controls;
  return m_impl->joining && controls.size() <= MAX_CONTROLS ? controls : std::vector<u8>{};
}

std::vector<u8> RelayRoom::HelloQueue() const
{
  std::lock_guard lock(m_impl->mutex);
  const auto& queue = m_impl->options.queue;
  return m_impl->joining && queue.size() <= MAX_QUEUE ? queue : std::vector<u8>{};
}

std::string RelayRoom::Code() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->code;
}

u64 RelayRoom::Generation() const
{
  return m_impl->generation;
}

std::string RelayRoom::Status() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->status;
}

void RelayRoom::SetLeaveReason(std::string reason)
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->leave_reason = std::move(reason);
}

std::string RelayRoom::ErrorCode() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->state == RoomState::Ended ? m_impl->error_code : "";
}

int RelayRoom::RoundTripMs(u32* sequence) const
{
  std::lock_guard lock(m_impl->mutex);
  if (sequence)
    *sequence = m_impl->rtt_sequence;
  return m_impl->rtt;
}

std::vector<int> RelayRoom::RecentRoundTrips(u32* sequence) const
{
  std::lock_guard lock(m_impl->mutex);
  *sequence = m_impl->rtt_sequence;
  return {m_impl->recent_rtts.begin(), m_impl->recent_rtts.end()};
}

std::optional<SetTally::End> SetTally::Game(const std::string& winner)
{
  if (m_ended)
    return std::nullopt;
  ++m_games;
  if (!winner.empty() && ++m_wins[winner] >= SET_WINS)
  {
    m_ended = true;
    return End{winner, ""};
  }
  if (m_games >= SET_GAMES)
  {
    m_ended = true;
    return End{"", "limit"};
  }
  return std::nullopt;
}

int SetTally::Wins(const std::string& id) const
{
  const auto it = m_wins.find(id);
  return it == m_wins.end() ? 0 : it->second;
}

void SetTally::Reset()
{
  m_wins.clear();
  m_games = 0;
  m_ended = false;
}

void CoalescePacket(std::optional<Packet>* outgoing, const Packet& packet)
{
  std::optional<Packet>& pending = *outgoing;
  if (!pending)
  {
    pending = packet;
    return;
  }
  Packet merged = packet;
  const int old_last = pending->first_frame + static_cast<int>(pending->pads.size()) - 1;
  if (pending->first_frame < merged.first_frame && old_last >= merged.first_frame - 1)
  {
    const int extra = std::min(merged.first_frame - pending->first_frame,
                               MAX_PADS_IN_PACKET - static_cast<int>(merged.pads.size()));
    if (extra > 0)
    {
      const auto from = pending->pads.begin() + (merged.first_frame - extra - pending->first_frame);
      merged.pads.insert(merged.pads.begin(), from, from + extra);
      for (auto& [seat, inputs] : merged.co)
      {
        const auto old = std::ranges::find_if(pending->co,
            [seat](const auto& entry) { return entry.first == seat; });
        if (old == pending->co.end())
          inputs.insert(inputs.begin(), extra, UNPLUGGED_PAD);
        else
        {
          const auto co_from = old->second.begin() +
                              (merged.first_frame - extra - pending->first_frame);
          inputs.insert(inputs.begin(), co_from, co_from + extra);
        }
      }
      for (const auto& [seat, inputs] : pending->co)
      {
        if (std::ranges::any_of(merged.co,
                               [seat](const auto& entry) { return entry.first == seat; }))
          continue;
        const auto co_from = inputs.begin() +
                             (merged.first_frame - extra - pending->first_frame);
        std::vector<Pad> joined(co_from, co_from + extra);
        joined.insert(joined.end(), packet.pads.size(), UNPLUGGED_PAD);
        merged.co.emplace_back(seat, std::move(joined));
      }
      merged.first_frame -= extra;
    }
  }
  if (pending->checksum_frame && !merged.checksum_frame)
  {
    merged.checksum_frame = pending->checksum_frame;
    merged.checksum = pending->checksum;
  }
  if (!pending->history.empty())
  {
    if (merged.history.empty())
    {
      merged.history_seat = pending->history_seat;
      merged.history_first = pending->history_first;
      merged.history = pending->history;
    }
    else if (merged.history_seat == pending->history_seat &&
             pending->history_first + static_cast<int>(pending->history.size()) ==
                 merged.history_first &&
             pending->history.size() + merged.history.size() <= MAX_HISTORY_FRAMES_IN_PACKET)
    {
      std::vector<Pads> joined = pending->history;
      joined.insert(joined.end(), merged.history.begin(), merged.history.end());
      merged.history = std::move(joined);
      merged.history_first = pending->history_first;
    }
  }
  for (const auto& [seat, stay] : pending->departed)
  {
    auto [entry, inserted] = merged.departed.emplace(seat, stay);
    if (!inserted && entry->second.until == stay.until &&
        stay.first_frame < entry->second.first_frame)
    {
      auto& next = entry->second;
      const int extra = next.first_frame - stay.first_frame;
      if (extra <= static_cast<int>(stay.pads.size()) &&
          extra + next.pads.size() <= MAX_PADS_IN_PACKET)
      {
        next.pads.insert(next.pads.begin(), stay.pads.begin(), stay.pads.begin() + extra);
        next.first_frame = stay.first_frame;
      }
    }
  }
  merged.leaving = merged.leaving || pending->leaving;
  pending = std::move(merged);
}

void CoalesceBroadcast(std::optional<Packet>* outgoing,
                       std::map<int, std::optional<Packet>>* addressed, const Packet& packet)
{
  if (!addressed->empty() && packet.history_seat >= 0 && !packet.history.empty())
    addressed->try_emplace(packet.history_seat);
  for (auto& [recipient, pending] : *addressed)
  {
    Packet copy = packet;
    if (copy.history_seat != recipient)
      copy.history.clear();
    CoalescePacket(&pending, copy);
  }
  CoalescePacket(outgoing, packet);
}

void CoalesceToSeats(std::optional<Packet>* outgoing,
                     std::map<int, std::optional<Packet>>* addressed,
                     const std::map<int, Packet>& packets)
{
  if (*outgoing)
  {
    for (const auto& [recipient, packet] : packets)
    {
      Packet pending = **outgoing;
      if (pending.history_seat != recipient)
        pending.history.clear();
      CoalescePacket(&(*addressed)[recipient], pending);
    }
    outgoing->reset();
  }
  std::erase_if(*addressed, [&](const auto& entry) { return !packets.contains(entry.first); });
  for (const auto& [recipient, packet] : packets)
    CoalescePacket(&(*addressed)[recipient], packet);
}

bool RelayRoom::RoomRecovery() const
{
  return m_impl->RoomRecovery();
}

std::string RelayRoom::Queue() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->queue;
}

std::string RelayRoom::MatchId() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->match_id.empty() ? m_impl->last_match_id : m_impl->match_id;
}

std::string RelayRoom::ReplayId() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->replay_id;
}

std::string RelayRoom::ReplayLink() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->replay_link;
}

std::string RelayRoom::ReplayIdBefore() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->replay_id_before;
}

std::string RelayRoom::Site() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->site;
}

std::string RelayRoom::PlayQueue() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->doubles ? "private" : m_impl->queue;
}

std::map<int, int> RelayRoom::Teams() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->match_teams.empty() ? m_impl->seat_teams : m_impl->match_teams;
}

bool RelayRoom::Doubles() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->doubles;
}

bool RelayRoom::MatchLive() const
{
  std::lock_guard lock(m_impl->mutex);
  return !m_impl->match_id.empty() && !m_impl->set_done;
}

bool RelayRoom::SetOver() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->set_over;
}

void RelayRoom::SetOpponentPlugged(bool plugged)
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->opponent_plugged = plugged;
}

void RelayRoom::ReportGame(GameReport report)
{
  m_impl->probe_stopped = true;
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->reports.size() < 16)
    m_impl->reports.push_back({std::move(report), Clock::now()});
}

void RelayRoom::ReportGameStart(int start)
{
  if (start >= 0)
    m_impl->probe_stopped = true;
  GameReport report;
  report.start = start;
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->reports.size() < 16)
    m_impl->reports.push_back({std::move(report), Clock::now(), true});
}

void RelayRoom::ReportSetEnd(int start, int set_done, int set_winner_seat)
{
  if (start < 0)
    return;
  GameReport report;
  report.start = start;
  report.set_done = set_done;
  report.set_winner_seat = set_winner_seat;
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->reports.size() < 16)
    m_impl->reports.push_back({std::move(report), Clock::now(), false, true});
}

void RelayRoom::ReportDesync()
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->desync_pending = true;
}

void RelayRoom::ReportStall()
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->stall_pending = true;
}

int RelayRoom::KnownSetGames() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->known_games;
}

void RelayRoom::ReportFault()
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->fault_pending = true;
}

void RelayRoom::KeepAlive()
{
  std::lock_guard lock(m_impl->mutex);
  m_impl->alive_wanted = Clock::now();
}

void RelayRoom::SendReplayStream(const std::vector<u8>& bytes)
{
  if (bytes.empty())
    return;
  std::string text = R"({"t":"rs","b":")" + EncodeInlineKeyframe(bytes) + R"("})";
  std::lock_guard lock(m_impl->mutex);
  if (m_impl->replay_dropped)
    return;
  if (m_impl->replay_text_bytes + text.size() > (4u << 20))
  {
    if (!std::exchange(m_impl->replay_dropped, true))
      NOTICE_LOG_FMT(NETPLAY, "Orca room: the replay stream fell 4 MB behind; dropping it");
    return;
  }
  m_impl->replay_text_bytes += text.size();
  m_impl->replay_texts.push_back(std::move(text));
}

bool RelayRoom::SendFeedBlock(const std::vector<u8>& block)
{
  constexpr size_t TEXT_LIMIT = 60000;
  constexpr size_t QUEUE_CAP = 2u << 20;
  constexpr size_t QUEUE_DEEP = 256 * 1024;
  constexpr u32 TAG_HEAD = 0x48454144;
  if (block.size() < 12)
    return false;
  const u32 tag = (u32(block[0]) << 24) | (u32(block[1]) << 16) | (u32(block[2]) << 8) | block[3];
  // 17 characters around the base64.
  const size_t text_size = 17 + (block.size() + 2) / 3 * 4;
  if (text_size >= TEXT_LIMIT)
  {
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed: refused a block of {} bytes (tag {:08x}): its message would "
                   "be {} characters, the limit is {}",
                   block.size(), tag, text_size, TEXT_LIMIT);
    return false;
  }
  std::string text = R"({"t":"fd","b":")" + EncodeInlineKeyframe(block) + R"("})";
  std::lock_guard lock(m_impl->mutex);
  if (tag == TAG_HEAD)
  {
    if (m_impl->feed_dropped)
    {
      NOTICE_LOG_FMT(NETPLAY,
                     "Orca room: feed: a new feed starts; sending is on again ({} blocks {} "
                     "characters of older feeds still waiting)",
                     m_impl->feed_texts.size(), m_impl->feed_text_bytes);
    }
    m_impl->feed_dropped = false;
    m_impl->feed_queued = 0;
    ++m_impl->feed_number;
  }
  if (m_impl->feed_dropped)
    return false;
  // Blocks queued again after a reconnect (at most one more QUEUE_CAP) don't count to the cap.
  if (m_impl->feed_text_bytes - std::min(m_impl->feed_again_bytes, m_impl->feed_text_bytes) +
          text.size() > QUEUE_CAP)
  {
    m_impl->feed_dropped = true;
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed {}: {} blocks {} characters are waiting to be sent (cap {}); "
                   "this feed stops here after {} blocks queued, {} blocks sent in all, {} failed "
                   "tries; the next feed starts sending again",
                   m_impl->feed_number, m_impl->feed_texts.size(), m_impl->feed_text_bytes,
                   QUEUE_CAP, m_impl->feed_queued, m_impl->feed_total_sent,
                   m_impl->feed_send_failures);
    return false;
  }
  m_impl->feed_text_bytes += text.size();
  ++m_impl->feed_queued;
  m_impl->feed_texts.push_back({std::move(text), tag, block.size()});
  if (m_impl->feed_text_bytes > QUEUE_DEEP && !std::exchange(m_impl->feed_deep_logged, true))
  {
    NOTICE_LOG_FMT(NETPLAY,
                   "Orca room: feed {}: the queue passed 256 KiB: {} blocks {} characters waiting "
                   "(cap {}); {} blocks sent in all, {} failed tries",
                   m_impl->feed_number, m_impl->feed_texts.size(), m_impl->feed_text_bytes,
                   QUEUE_CAP, m_impl->feed_total_sent, m_impl->feed_send_failures);
  }
  return true;
}

bool RelayRoom::FeedAccept() const
{
  return m_impl->feed_accept && m_impl->feed_v >= 2;
}

bool RelayRoom::FeedV2() const
{
  return FeedAccept() && Orca::UX::ReplayCapture::FeedRoomSwitch() != 1;
}

void RelayRoom::FeedOpen(const std::string& u, int n, const std::string& key,
                         const std::vector<u8>& head)
{
  std::lock_guard lock(m_impl->mutex);
  // The room thread takes these within a Tick; more than a few waiting means it is gone.
  if (m_impl->feed2_in.size() >= 4)
    m_impl->feed2_in.pop_front();
  m_impl->feed2_in.push_back({u, n, key, head});
}

void RelayRoom::FeedClosed(const std::string&, int)
{
  // The end itself is in ReplayCapture's shadow; the room thread looks at it on its next Tick.
  m_impl->feed2_poke = true;
}

bool RelayRoom::QueueKnown() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->queue_known;
}

void RelayRoom::SendReplayPacked(const std::vector<std::vector<u8>>& pieces, int frames)
{
  if (pieces.empty() || frames <= 0)
    return;
  size_t packed_bytes = 0;
  for (const auto& piece : pieces)
  {
    if (piece.empty() || piece.size() > REPLAY_PACKED_PIECE_MAX)
      return;
    packed_bytes += piece.size();
    if (packed_bytes > REPLAY_PACKED_MAX)
    {
      NOTICE_LOG_FMT(NETPLAY, "Orca room: packed replay exceeds 1 MiB; skipping it");
      return;
    }
  }
  const u64 ms = static_cast<u64>(frames) * 1000 / 60;
  std::vector<std::string> texts;
  texts.reserve(pieces.size());
  for (size_t i = 0; i < pieces.size(); ++i)
  {
    texts.push_back(fmt::format(
        "{{\"t\":\"rp\",\"b\":\"{}\",\"i\":{},\"n\":{},\"f\":{},\"ms\":{}}}",
        EncodeInlineKeyframe(pieces[i]), i, pieces.size(), frames, ms));
  }
  std::lock_guard lock(m_impl->mutex);
  m_impl->replay_packed.assign(std::make_move_iterator(texts.begin()),
                               std::make_move_iterator(texts.end()));
}

void RelayRoom::TestDropConnection(std::chrono::seconds ticket_age)
{
  if (Env("ORCA_TEST_ROOM_DROP") == "1")
  {
    if (ticket_age > std::chrono::seconds::zero())
    {
      std::lock_guard lock(m_impl->mutex);
      m_impl->ticket_minted = Clock::now() - ticket_age;
    }
    m_impl->test_drop = true;
  }
}

void RelayRoom::Send(const Packet& packet)
{
  {
    std::lock_guard lock(m_impl->mutex);
    CoalesceBroadcast(&m_impl->outgoing, &m_impl->outgoing_seats, packet);
    m_impl->input_through = packet.ack;
  }
  m_impl->SendDirect(packet);
}

void RelayRoom::SendToSeats(const std::map<int, Packet>& packets)
{
  {
    std::lock_guard lock(m_impl->mutex);
    CoalesceToSeats(&m_impl->outgoing, &m_impl->outgoing_seats, packets);
    for (const auto& [recipient, packet] : packets)
    {
      m_impl->input_through = packet.ack;
    }
  }
  for (const auto& [recipient, packet] : packets)
    m_impl->SendDirect(packet, recipient);
}

std::vector<Packet> RelayRoom::Receive()
{
  std::vector<Packet> packets;
  {
    std::lock_guard lock(m_impl->mutex);
    m_impl->inbox_from.clear();
    packets = std::exchange(m_impl->inbox, {});
  }
  if (m_impl->direct)
  for (DirectLink::Received& received : m_impl->direct->Receive())
  {
    Packet packet;
    if (!m_impl->ReceiveDirect(received.payload, received.slot, received.from, &packet))
      continue;
    packets.push_back(std::move(packet));
  }
  {
    std::lock_guard lock(m_impl->mutex);
    std::erase_if(packets, [&](const Packet& packet) {
      const auto id = m_impl->peer_ids.find(packet.seat);
      if (id == m_impl->peer_ids.end() || packet.pads.empty())
        return false;
      const auto hold = m_impl->input_holds.find(id->second);
      if (hold == m_impl->input_holds.end() ||
          (m_impl->QueueRecoveryLocked() ?
               !m_impl->PublicHoldAliveLocked(m_impl->PeerDeadlineLocked(id->second), m_impl->Now()) :
               m_impl->Now() >= hold->second))
        return false;
      if (std::ranges::find(m_impl->pending_retries, id->second) != m_impl->pending_retries.end())
        return true;
      const int through = m_impl->input_through[packet.seat];
      if (through >= 0 && (packet.first_frame > through + 1 ||
                           packet.current_frame > through + MAX_FRAMES_AHEAD))
      {
        if (std::ranges::find(m_impl->pending_retries, id->second) == m_impl->pending_retries.end())
        {
          m_impl->pending_retries.push_back(id->second);
          m_impl->pending_room_notices.push_back(
              fmt::format("room-back peer {} retry input-buffers", packet.seat + 1));
        }
        return true;
      }
      if (packet.first_frame + static_cast<int>(packet.pads.size()) > through + 1)
      {
        m_impl->input_holds.erase(id->second);
        m_impl->input_silent.erase(id->second);
        m_impl->pending_room_notices.push_back(
            fmt::format("room-back peer {} kept buffered-inputs", packet.seat + 1));
      }
      return false;
    });
  }
  return packets;
}

DirectSummary RelayRoom::Direct() const
{
  std::lock_guard lock(m_impl->mutex);
  return m_impl->direct_summary;
}

void RelayRoom::TestDirect(const std::string& command)
{
  if (m_impl->direct && !Orca::UX::TestSwitchesBlocked())
    m_impl->direct->Test(command);
}

bool RelayRoom::Connected() const
{
  return GetState() == RoomState::Waiting;
}

void RelayRoom::Leave()
{
  m_impl->stop = true;
  if (m_impl->thread.joinable())
    m_impl->thread.join();
  m_impl->End("You left the room", "");
}
}
