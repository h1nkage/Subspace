// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Engine/GuestMemory.h"

#include "Core/Orca/Engine/Regions.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace Orca::UX
{
namespace
{
constexpr u32 MAPPED_BASE = 0x80000000;
constexpr u32 PHYSICAL_MASK = 0x1FFFFFFF;

bool RealMode(const Core::CPUThreadGuard& guard)
{
  return !guard.GetSystem().GetPPCState().msr.DR;
}

template <typename T>
T ReadAt(const Core::CPUThreadGuard& guard, u32 address)
{
  if (!RealMode(guard))
    return PowerPC::MMU::HostRead<T>(guard, address);
  const auto result = PowerPC::MMU::HostTryRead<T>(guard, address & PHYSICAL_MASK,
                                                   PowerPC::RequestedAddressSpace::Physical);
  return result ? result->value : T{};
}

template <typename T>
void WriteAt(const Core::CPUThreadGuard& guard, T value, u32 address)
{
  if (!RealMode(guard))
  {
    PowerPC::MMU::HostWrite<T>(guard, value, address);
    return;
  }
  PowerPC::MMU::HostTryWrite<T>(guard, value, address & PHYSICAL_MASK,
                                PowerPC::RequestedAddressSpace::Physical);
}
}

bool GuardMemory::Valid(u32 address) const
{
  if (!RealMode(m_guard))
    return PowerPC::MMU::HostIsRAMAddress(m_guard, address);
  return address >= MAPPED_BASE &&
         PowerPC::MMU::HostIsRAMAddress(m_guard, address & PHYSICAL_MASK,
                                        PowerPC::RequestedAddressSpace::Physical);
}
u32 GuardMemory::Read32(u32 address) const
{
  return ReadAt<u32>(m_guard, address);
}
u16 GuardMemory::Read16(u32 address) const
{
  return ReadAt<u16>(m_guard, address);
}
u8 GuardMemory::Read8(u32 address) const
{
  return ReadAt<u8>(m_guard, address);
}
void GuardMemory::Write8(u32 address, u8 value)
{
  Orca::Engine::NoteWrite(address, 1);
  WriteAt<u8>(m_guard, value, address);
}
void GuardMemory::Write16(u32 address, u16 value)
{
  Orca::Engine::NoteWrite(address, 2);
  WriteAt<u16>(m_guard, value, address);
}
void GuardMemory::Write32(u32 address, u32 value)
{
  Orca::Engine::NoteWrite(address, 4);
  WriteAt<u32>(m_guard, value, address);
}
}
