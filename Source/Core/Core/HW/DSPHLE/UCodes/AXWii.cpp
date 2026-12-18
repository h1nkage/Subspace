// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
#define AX_WII  // Used in AXVoice.

#include "Core/HW/DSPHLE/UCodes/AXWii.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/HW/DSPHLE/DSPHLE.h"
#include "Core/HW/DSPHLE/MailHandler.h"
#include "Core/HW/DSPHLE/UCodes/AXStructs.h"
#include "Core/HW/DSPHLE/UCodes/AXVoice.h"
#include "Core/HW/DSPHLE/UCodes/UCodes.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Voices.h"
#include "Core/Rollback/Diag.h"

namespace DSP::HLE
{
struct AXWiiUCode::Voices
{
  static constexpr u16 PCM16 = 0x000A;
  static constexpr u32 RESYNC_SAMPLES = 256;
  static constexpr std::size_t MAX_TAILS = 32;

  struct Ghost
  {
    u32 end = 0;
    bool checked = false;
    const Orca::Voices::Clip* clip = nullptr;
    u32 base = 0;
    bool following = false;
    bool near_end = false;
    bool rendered = false;
    u16 running = 0;
    u32 position = 0;
    u16 frac = 0;
    std::array<s16, 4> last{};
    u64 seen = 0;
    AXPBWii voice{};
  };

  struct Tail
  {
    const Orca::Voices::Clip* clip = nullptr;
    u32 base = 0;
    AXPBWii voice{};
  };

  explicit Voices(DSPManager& dsp) : accelerator(dsp) {}

  AXBuffers Buffers(int* left, int* right)
  {
    AXBuffers out{};
    for (auto& ptr : out.regular_ptrs)
      ptr = junk.data();
    for (auto& ptr : out.wiimote_ptrs)
      ptr = junk.data();
    out.main_left = left;
    out.main_right = right;
    return out;
  }

  void Stop(Ghost& g)
  {
    if (g.following && g.rendered && g.running == 1 && g.near_end)
    {
      Tail t{g.clip, g.base, g.voice};
      for (VolumeData* v : {&t.voice.mixer.main_left, &t.voice.mixer.main_right,
                            &t.voice.mixer.auxA_left, &t.voice.mixer.auxA_right,
                            &t.voice.mixer.auxB_left, &t.voice.mixer.auxB_right,
                            &t.voice.mixer.auxC_left, &t.voice.mixer.auxC_right,
                            &t.voice.mixer.main_surround, &t.voice.mixer.auxA_surround,
                            &t.voice.mixer.auxB_surround, &t.voice.mixer.auxC_surround})
      {
        v->volume_delta = 0;
      }
      t.voice.vol_env.cur_volume_delta = 0;
      if (tails.size() >= MAX_TAILS)
        tails.erase(tails.begin());
      tails.push_back(t);
    }
    g.following = false;
    g.rendered = false;
  }

  void DropTails(const Orca::Voices::Clip* clip, u32 base)
  {
    std::erase_if(tails, [&](const Tail& t) { return t.clip == clip && t.base == base; });
  }

  Ghost* Follow(u32 address, const AXPBWii& voice, const DSPManager& dsp)
  {
    const bool playable = voice.running == 1 && voice.is_stream != 1 &&
                          voice.audio_addr.looping == 0 && voice.audio_addr.sample_format == 0;
    if (!playable)
    {
      if (const auto it = ghosts.find(address); it != ghosts.end())
        Stop(it->second);
      return nullptr;
    }
    Ghost& g = ghosts[address];
    g.seen = frame;
    const u32 end = HILO_TO_32(voice.audio_addr.end_addr);
    const u32 current = HILO_TO_32(voice.audio_addr.cur_addr);
    if (!g.checked || g.end != end)
    {
      Stop(g);
      g.checked = true;
      g.end = end;
      g.clip = Orca::Voices::Find(
          end, current, [&dsp](u32 at) { return dsp.ReadARAM(at); }, &g.base);
    }
    if (!g.clip || current < g.base || current > end + 2)
    {
      Stop(g);
      return nullptr;
    }
    const Orca::Voices::Clip& clip = *g.clip;
    const u32 heard = Orca::Voices::SamplesAt(current - g.base);
    const u32 target = static_cast<u32>(u64{heard} * clip.jp_rate / clip.rate);
    g.near_end = heard + ((u64{HILO_TO_32(voice.src.ratio)} * 96) >> 16) + 16 >= clip.samples;
    const bool ended = g.following && g.running != 1;
    const u32 distance = g.position > target ? g.position - target : target - g.position;
    if (!g.following ||
        (ended ? target + RESYNC_SAMPLES < clip.jp_samples : distance > RESYNC_SAMPLES))
    {
      if (!g.following)
        Orca::Voices::NoteSwap(clip);
      g.following = true;
      g.running = 1;
      g.position = std::min(target, clip.jp_samples - 1);
      g.frac = 0;
      g.last = {};
      DropTails(g.clip, g.base);
    }
    return &g;
  }

  void Play(AXPBWii& v, const Orca::Voices::Clip& clip, const AXBuffers& out, u16 count,
            const s16* coeffs, bool new_filter)
  {
    accelerator.host_data = clip.jp_pcm.data();
    accelerator.host_size = clip.jp_pcm.size();
    ProcessVoice(&accelerator, v, out, count, ConvertMixerControl(HILO_TO_32(v.mixer_control)),
                 coeffs, new_filter);
    accelerator.host_data = nullptr;
    accelerator.host_size = 0;
  }

  void Render(Ghost& g, const AXPBWii& voice, const AXBuffers& out, u16 count, const s16* coeffs,
              bool new_filter)
  {
    AXPBWii clone = voice;
    clone.running = g.running;
    clone.is_stream = 0;
    clone.remote = 0;
    clone.audio_addr.looping = 0;
    clone.audio_addr.sample_format = PCM16;
    clone.audio_addr.loop_addr_hi = 0;
    clone.audio_addr.loop_addr_lo = 0;
    const u32 last_sample = g.clip->jp_samples - 1;
    clone.audio_addr.end_addr_hi = static_cast<u16>(last_sample >> 16);
    clone.audio_addr.end_addr_lo = static_cast<u16>(last_sample);
    clone.audio_addr.cur_addr_hi = static_cast<u16>(g.position >> 16);
    clone.audio_addr.cur_addr_lo = static_cast<u16>(g.position);
    clone.adpcm = {};
    clone.adpcm.gain = 0x0800;
    const u32 ratio = static_cast<u32>(std::min<u64>(
        u64{HILO_TO_32(voice.src.ratio)} * g.clip->jp_rate / g.clip->rate, 0xFFFFFFFF));
    clone.src.ratio_hi = static_cast<u16>(ratio >> 16);
    clone.src.ratio_lo = static_cast<u16>(ratio);
    clone.src.cur_addr_frac = g.frac;
    std::copy(g.last.begin(), g.last.end(), clone.src.last_samples);
    Play(clone, *g.clip, out, count, coeffs, new_filter);
    g.running = clone.running;
    g.position = HILO_TO_32(clone.audio_addr.cur_addr);
    g.frac = clone.src.cur_addr_frac;
    std::copy_n(clone.src.last_samples, g.last.size(), g.last.begin());
    g.voice = clone;
    g.rendered = true;
  }

  void Finish(const AXBuffers& out, const s16* coeffs, bool new_filter)
  {
    for (auto& entry : ghosts)
    {
      if (entry.second.following && entry.second.seen != frame)
        Stop(entry.second);
    }
    for (Tail& t : tails)
      Play(t.voice, *t.clip, out, static_cast<u16>(Orca::Music::FRAME_SAMPLES), coeffs, new_filter);
    std::erase_if(tails, [](const Tail& t) { return t.voice.running != 1; });
  }

  HLEAccelerator accelerator;
  std::array<int, 32 * 3> junk{};
  std::map<u32, Ghost> ghosts;
  std::vector<Tail> tails;
  u64 frame = 0;
};

AXWiiUCode::AXWiiUCode(DSPHLE* dsphle, u32 crc)
    : AXUCode(dsphle, crc, false), m_last_main_volume(0x8000)
{
  INFO_LOG_FMT(DSPHLE, "Instantiating AXWiiUCode: crc={:08x}", crc);

  for (u16& volume : m_last_aux_volumes)
    volume = 0x8000;

  m_old_axwii = crc == 0xfa450138 || crc == 0x7699af32;
  m_new_filter = crc == 0x347112ba || crc == 0x4cc52064;

  m_accelerator = std::make_unique<HLEAccelerator>(dsphle->GetSystem().GetDSP());
  m_voices = std::make_unique<Voices>(dsphle->GetSystem().GetDSP());
}

AXWiiUCode::~AXWiiUCode() = default;

void AXWiiUCode::Initialize()
{
  InitializeShared();
}

void AXWiiUCode::HandleCommandList()
{
  const Rollback::Diag::CatchUpTimer catch_up_timer(Rollback::Diag::CatchUpPart::Sound);
  // Temp variables for addresses computation
  u16 addr_hi, addr_lo;
  u16 addr2_hi, addr2_lo;
  u16 volume;

  u32 pb_addr = 0;

  u32 curr_idx = 0;
  bool end = false;
  while (!end)
  {
    u16 cmd = m_cmdlist[curr_idx++];

    if (m_old_axwii)
    {
      switch (cmd)
      {
        // Some of these commands are unknown, or unused in this AX HLE.
        // We still need to skip their arguments using "curr_idx += N".

      case CMD_SETUP_OLD:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        SetupProcessing(HILO_TO_32(addr));
        break;

      case CMD_ADD_TO_LR_OLD:
      case CMD_SUB_TO_LR_OLD:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        AddToLR(HILO_TO_32(addr), cmd == CMD_SUB_TO_LR_OLD);
        break;

      case CMD_ADD_SUB_TO_LR_OLD:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        AddSubToLR(HILO_TO_32(addr));
        break;

      case CMD_PB_ADDR_OLD:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        pb_addr = HILO_TO_32(addr);
        break;

      case CMD_PROCESS_OLD:
        ProcessPBList(pb_addr);
        break;

      case CMD_MIX_AUXA_OLD:
      case CMD_MIX_AUXB_OLD:
      case CMD_MIX_AUXC_OLD:
        volume = m_cmdlist[curr_idx++];
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        addr2_hi = m_cmdlist[curr_idx++];
        addr2_lo = m_cmdlist[curr_idx++];
        MixAUXSamples(cmd - CMD_MIX_AUXA_OLD, HILO_TO_32(addr), HILO_TO_32(addr2), volume);
        break;

      case CMD_UPL_AUXA_MIX_LRSC_OLD:
      case CMD_UPL_AUXB_MIX_LRSC_OLD:
      {
        volume = m_cmdlist[curr_idx++];
        u32 addresses[6] = {
            (u32)(m_cmdlist[curr_idx + 0] << 16) | m_cmdlist[curr_idx + 1],
            (u32)(m_cmdlist[curr_idx + 2] << 16) | m_cmdlist[curr_idx + 3],
            (u32)(m_cmdlist[curr_idx + 4] << 16) | m_cmdlist[curr_idx + 5],
            (u32)(m_cmdlist[curr_idx + 6] << 16) | m_cmdlist[curr_idx + 7],
            (u32)(m_cmdlist[curr_idx + 8] << 16) | m_cmdlist[curr_idx + 9],
            (u32)(m_cmdlist[curr_idx + 10] << 16) | m_cmdlist[curr_idx + 11],
        };
        curr_idx += 12;
        UploadAUXMixLRSC(cmd == CMD_UPL_AUXB_MIX_LRSC_OLD, addresses, volume);
        break;
      }

      case CMD_COMPRESSOR_OLD:
      {
        u16 threshold = m_cmdlist[curr_idx++];
        u16 frames = m_cmdlist[curr_idx++];
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        RunCompressor(threshold, frames, HILO_TO_32(addr), 3,
                      m_speaker_split ? m_speaker_minus_left : nullptr,
                      m_speaker_split ? m_speaker_minus_right : nullptr);
        break;
      }

      case CMD_OUTPUT_OLD:
      case CMD_OUTPUT_DPL2_OLD:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        addr2_hi = m_cmdlist[curr_idx++];
        addr2_lo = m_cmdlist[curr_idx++];
        OutputSamples(HILO_TO_32(addr2), HILO_TO_32(addr), 0x8000, cmd == CMD_OUTPUT_DPL2_OLD);
        break;

      case CMD_WM_OUTPUT_OLD:
      {
        u32 addresses[4] = {
            (u32)(m_cmdlist[curr_idx + 0] << 16) | m_cmdlist[curr_idx + 1],
            (u32)(m_cmdlist[curr_idx + 2] << 16) | m_cmdlist[curr_idx + 3],
            (u32)(m_cmdlist[curr_idx + 4] << 16) | m_cmdlist[curr_idx + 5],
            (u32)(m_cmdlist[curr_idx + 6] << 16) | m_cmdlist[curr_idx + 7],
        };
        curr_idx += 8;
        OutputWMSamples(addresses);
        break;
      }

      case CMD_END_OLD:
        end = true;
        break;
      }
    }
    else
    {
      switch (cmd)
      {
        // Some of these commands are unknown, or unused in this AX HLE.
        // We still need to skip their arguments using "curr_idx += N".

      case CMD_SETUP:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        SetupProcessing(HILO_TO_32(addr));
        break;

      case CMD_ADD_TO_LR:
      case CMD_SUB_TO_LR:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        AddToLR(HILO_TO_32(addr), cmd == CMD_SUB_TO_LR);
        break;

      case CMD_ADD_SUB_TO_LR:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        AddSubToLR(HILO_TO_32(addr));
        break;

      case CMD_PROCESS:
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        ProcessPBList(HILO_TO_32(addr));
        break;

      case CMD_MIX_AUXA:
      case CMD_MIX_AUXB:
      case CMD_MIX_AUXC:
        volume = m_cmdlist[curr_idx++];
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        addr2_hi = m_cmdlist[curr_idx++];
        addr2_lo = m_cmdlist[curr_idx++];
        MixAUXSamples(cmd - CMD_MIX_AUXA, HILO_TO_32(addr), HILO_TO_32(addr2), volume);
        break;

      case CMD_UPL_AUXA_MIX_LRSC:
      case CMD_UPL_AUXB_MIX_LRSC:
      {
        volume = m_cmdlist[curr_idx++];
        u32 addresses[6] = {
            (u32)(m_cmdlist[curr_idx + 0] << 16) | m_cmdlist[curr_idx + 1],
            (u32)(m_cmdlist[curr_idx + 2] << 16) | m_cmdlist[curr_idx + 3],
            (u32)(m_cmdlist[curr_idx + 4] << 16) | m_cmdlist[curr_idx + 5],
            (u32)(m_cmdlist[curr_idx + 6] << 16) | m_cmdlist[curr_idx + 7],
            (u32)(m_cmdlist[curr_idx + 8] << 16) | m_cmdlist[curr_idx + 9],
            (u32)(m_cmdlist[curr_idx + 10] << 16) | m_cmdlist[curr_idx + 11],
        };
        curr_idx += 12;
        UploadAUXMixLRSC(cmd == CMD_UPL_AUXB_MIX_LRSC, addresses, volume);
        break;
      }

      case CMD_COMPRESSOR:
      {
        u16 threshold = m_cmdlist[curr_idx++];
        u16 frames = m_cmdlist[curr_idx++];
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        RunCompressor(threshold, frames, HILO_TO_32(addr), 3,
                      m_speaker_split ? m_speaker_minus_left : nullptr,
                      m_speaker_split ? m_speaker_minus_right : nullptr);
        break;
      }

      case CMD_OUTPUT:
      case CMD_OUTPUT_DPL2:
        volume = m_crc == 0xd9c4bf34 ? 0x8000 : m_cmdlist[curr_idx++];
        addr_hi = m_cmdlist[curr_idx++];
        addr_lo = m_cmdlist[curr_idx++];
        addr2_hi = m_cmdlist[curr_idx++];
        addr2_lo = m_cmdlist[curr_idx++];
        OutputSamples(HILO_TO_32(addr2), HILO_TO_32(addr), volume, cmd == CMD_OUTPUT_DPL2);
        break;

      case CMD_WM_OUTPUT:
      {
        u32 addresses[4] = {
            (u32)(m_cmdlist[curr_idx + 0] << 16) | m_cmdlist[curr_idx + 1],
            (u32)(m_cmdlist[curr_idx + 2] << 16) | m_cmdlist[curr_idx + 3],
            (u32)(m_cmdlist[curr_idx + 4] << 16) | m_cmdlist[curr_idx + 5],
            (u32)(m_cmdlist[curr_idx + 6] << 16) | m_cmdlist[curr_idx + 7],
        };
        curr_idx += 8;
        OutputWMSamples(addresses);
        break;
      }

      case CMD_END:
        end = true;
        break;
      }
    }
  }
}

void AXWiiUCode::SetupProcessing(u32 init_addr)
{
  const std::array<BufferDesc, 20> buffers = {{
      {m_samples_main_left, 32}, {m_samples_main_right, 32}, {m_samples_main_surround, 32},
      {m_samples_auxA_left, 32}, {m_samples_auxA_right, 32}, {m_samples_auxA_surround, 32},
      {m_samples_auxB_left, 32}, {m_samples_auxB_right, 32}, {m_samples_auxB_surround, 32},
      {m_samples_auxC_left, 32}, {m_samples_auxC_right, 32}, {m_samples_auxC_surround, 32},

      {m_samples_wm0, 6},        {m_samples_aux0, 6},        {m_samples_wm1, 6},
      {m_samples_aux1, 6},       {m_samples_wm2, 6},         {m_samples_aux2, 6},
      {m_samples_wm3, 6},        {m_samples_aux3, 6},
  }};
  InitMixingBuffers<3 /*ms*/>(init_addr, buffers);

  m_music_off = !Orca::Music::On();
  m_voices_on = Orca::Voices::Active();
  m_speaker_split = m_music_off || m_voices_on;
  std::fill(std::begin(m_speaker_minus_left), std::end(m_speaker_minus_left), 0);
  std::fill(std::begin(m_speaker_minus_right), std::end(m_speaker_minus_right), 0);
}

void AXWiiUCode::AddToLR(u32 val_addr, bool neg)
{
  auto& memory = m_dsphle->GetSystem().GetMemory();
  int* ptr = reinterpret_cast<int*>(memory.GetPointerForRange(val_addr, 32 * 3 * sizeof(int)));
  for (int i = 0; i < 32 * 3; ++i)
  {
    int val = (int)Common::swap32(*ptr++);
    if (neg)
      val = -val;

    m_samples_main_left[i] += val;
    m_samples_main_right[i] += val;
  }
}

void AXWiiUCode::AddSubToLR(u32 val_addr)
{
  auto& memory = m_dsphle->GetSystem().GetMemory();
  int* ptr = reinterpret_cast<int*>(memory.GetPointerForRange(val_addr, 2 * 32 * 3 * sizeof(int)));
  for (int i = 0; i < 32 * 3; ++i)
  {
    int val = (int)Common::swap32(*ptr++);
    m_samples_main_left[i] += val;
  }
  for (int i = 0; i < 32 * 3; ++i)
  {
    int val = (int)Common::swap32(*ptr++);
    m_samples_main_right[i] -= val;
  }
}

AXMixControl AXWiiUCode::ConvertMixerControl(u32 mixer_control)
{
  u32 ret = 0;

  if (mixer_control & 0x00000001)
    ret |= MIX_MAIN_L;
  if (mixer_control & 0x00000002)
    ret |= MIX_MAIN_R;
  if (mixer_control & 0x00000004)
    ret |= MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_L_RAMP | MIX_MAIN_R_RAMP;
  if (mixer_control & 0x00000008)
    ret |= MIX_MAIN_S;
  if (mixer_control & 0x00000010)
    ret |= MIX_MAIN_S | MIX_MAIN_S_RAMP;
  if (mixer_control & 0x00010000)
    ret |= MIX_AUXA_L;
  if (mixer_control & 0x00020000)
    ret |= MIX_AUXA_R;
  if (mixer_control & 0x00040000)
    ret |= MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_L_RAMP | MIX_AUXA_R_RAMP;
  if (mixer_control & 0x00080000)
    ret |= MIX_AUXA_S;
  if (mixer_control & 0x00100000)
    ret |= MIX_AUXA_S | MIX_AUXA_S_RAMP;
  if (mixer_control & 0x00200000)
    ret |= MIX_AUXB_L;
  if (mixer_control & 0x00400000)
    ret |= MIX_AUXB_R;
  if (mixer_control & 0x00800000)
    ret |= MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_L_RAMP | MIX_AUXB_R_RAMP;
  if (mixer_control & 0x01000000)
    ret |= MIX_AUXB_S;
  if (mixer_control & 0x02000000)
    ret |= MIX_AUXB_S | MIX_AUXB_S_RAMP;
  if (mixer_control & 0x04000000)
    ret |= MIX_AUXC_L;
  if (mixer_control & 0x08000000)
    ret |= MIX_AUXC_R;
  if (mixer_control & 0x10000000)
    ret |= MIX_AUXC_L | MIX_AUXC_R | MIX_AUXC_L_RAMP | MIX_AUXC_R_RAMP;
  if (mixer_control & 0x20000000)
    ret |= MIX_AUXC_S;
  if (mixer_control & 0x40000000)
    ret |= MIX_AUXC_S | MIX_AUXC_S_RAMP;

  return (AXMixControl)ret;
}

void AXWiiUCode::GenerateVolumeRamp(u16* output, u16 vol1, u16 vol2, size_t nvals)
{
  float curr = vol1;
  for (size_t i = 0; i < nvals; ++i)
  {
    curr += (vol2 - vol1) / (float)nvals;
    output[i] = (u16)curr;
  }
}

void AXWiiUCode::ReadPB(Memory::MemoryManager& memory, u32 addr, AXPBWii& pb)
{
  // The Wii PB memory layout changed twice.
  // For HLE, we use the largest struct version.
  char* dst = (char*)&pb;
  constexpr size_t updates_begin = offsetof(AXPBWii, updates);
  constexpr size_t updates_end = offsetof(AXPBWii, updates) + sizeof(PBUpdatesWii);
  constexpr size_t gap_begin = offsetof(AXPBWii, hpf) + sizeof(PBHighPassFilter);
  constexpr size_t gap_end = offsetof(AXPBWii, biquad) + sizeof(PBBiquadFilter);
  switch (m_crc)
  {
  case 0x7699af32:
  case 0xfa450138:
    // The hpf field is a bit smaller than the biquad. Skip the difference.
    memory.CopyFromEmuSwapped<u16>((u16*)dst, addr, gap_begin);
    memset(dst + gap_begin, 0, gap_end - gap_begin);
    memory.CopyFromEmuSwapped<u16>((u16*)(dst + gap_end), addr + gap_begin, sizeof(pb) - gap_end);
    break;
  case 0xd9c4bf34:
  case 0xadbc06bd:
    // Skip updates field and skip gap after hpf.
    memory.CopyFromEmuSwapped<u16>((u16*)dst, addr, updates_begin);
    memset(dst + updates_begin, 0, sizeof(PBUpdatesWii));
    memory.CopyFromEmuSwapped<u16>((u16*)(dst + updates_end), addr + updates_begin,
                                   gap_begin - updates_end);
    memset(dst + gap_begin, 0, gap_end - gap_begin);
    memory.CopyFromEmuSwapped<u16>((u16*)(dst + gap_end), addr + gap_begin, sizeof(pb) - gap_end);
    break;
  case 0x347112ba:
  case 0x4cc52064:
    // Just skip updates field.
    memory.CopyFromEmuSwapped<u16>((u16*)dst, addr, updates_begin);
    memset(dst + updates_begin, 0, sizeof(PBUpdatesWii));
    memory.CopyFromEmuSwapped<u16>((u16*)(dst + updates_end), addr + updates_begin,
                                   sizeof(pb) - updates_end);
    break;
  }
}

void AXWiiUCode::WritePB(Memory::MemoryManager& memory, u32 addr, const AXPBWii& pb)
{
  const char* src = (const char*)&pb;
  constexpr size_t updates_begin = offsetof(AXPBWii, updates);
  constexpr size_t updates_end = offsetof(AXPBWii, updates) + sizeof(PBUpdatesWii);
  constexpr size_t gap_begin = offsetof(AXPBWii, hpf) + sizeof(PBHighPassFilter);
  constexpr size_t gap_end = offsetof(AXPBWii, biquad) + sizeof(PBBiquadFilter);
  switch (m_crc)
  {
  case 0x7699af32:
  case 0xfa450138:
    memory.CopyToEmuSwapped<u16>(addr, (const u16*)src, gap_begin);
    memory.CopyToEmuSwapped<u16>(addr + gap_begin, (const u16*)(src + gap_end),
                                 sizeof(pb) - gap_end);
    break;
  case 0xd9c4bf34:
  case 0xadbc06bd:
    memory.CopyToEmuSwapped<u16>(addr, (const u16*)src, updates_begin);
    memory.CopyToEmuSwapped<u16>(addr + updates_begin, (const u16*)(src + updates_end),
                                 gap_begin - updates_end);
    memory.CopyToEmuSwapped<u16>(addr + gap_begin, (const u16*)(src + gap_end),
                                 sizeof(pb) - gap_end);
    break;
  case 0x347112ba:
  case 0x4cc52064:
    memory.CopyToEmuSwapped<u16>(addr, (const u16*)src, updates_begin);
    memory.CopyToEmuSwapped<u16>(addr + updates_begin, (const u16*)(src + updates_end),
                                 sizeof(pb) - updates_end);
    break;
  }
}

void AXWiiUCode::ProcessPBList(u32 pb_addr)
{
  // Samples per millisecond. In theory DSP sampling rate can be changed from
  // 32KHz to 48KHz, but AX always process at 32KHz.
  constexpr u32 spms = 32;

  AXPBWii pb;

  auto& memory = m_dsphle->GetSystem().GetMemory();
  const auto& dsp = m_dsphle->GetSystem().GetDSP();
  const s16* const coeffs = m_coeffs_checksum ? m_coeffs.data() : nullptr;
  Voices& voices = *m_voices;
  ++voices.frame;
  while (pb_addr)
  {
    AXBuffers buffers = {{m_samples_main_left, m_samples_main_right, m_samples_main_surround,
                          m_samples_auxA_left, m_samples_auxA_right, m_samples_auxA_surround,
                          m_samples_auxB_left, m_samples_auxB_right, m_samples_auxB_surround,
                          m_samples_auxC_left, m_samples_auxC_right, m_samples_auxC_surround,
                          m_samples_wm0,       m_samples_aux0,       m_samples_wm1,
                          m_samples_aux1,      m_samples_wm2,        m_samples_aux2,
                          m_samples_wm3,       m_samples_aux3}};

    ReadPB(memory, pb_addr, pb);

    // A music voice mixes as any other; its share of the main bus is what it added there. Not
    // checked for running: an old AXWii's per-ms updates can start it mid-frame. A stream voice
    // stays music through its song's loops, when the game makes it a normal voice for a moment.
    const bool music =
        m_stream_voices.IsMusic(pb_addr, pb.is_stream, HILO_TO_32(pb.audio_addr.loop_addr),
                                HILO_TO_32(pb.audio_addr.end_addr),
                                HILO_TO_32(pb.audio_addr.cur_addr)) &&
        m_music_off;
    Voices::Ghost* const ghost = m_voices_on ? voices.Follow(pb_addr, pb, dsp) : nullptr;
    // The main buffers are sized for AX GC's 5 ms; a Wii frame uses the first 3 ms.
    std::array<int, Orca::Music::FRAME_SAMPLES> left_before, right_before;
    static_assert(Orca::Music::FRAME_SAMPLES <= std::extent_v<decltype(m_samples_main_left)> &&
                  Orca::Music::FRAME_SAMPLES <= std::extent_v<decltype(m_samples_main_right)>);
    if (music || ghost)
    {
      std::copy_n(m_samples_main_left, left_before.size(), left_before.begin());
      std::copy_n(m_samples_main_right, right_before.size(), right_before.begin());
    }
    std::array<int, Orca::Music::FRAME_SAMPLES> jp_left{}, jp_right{};
    AXBuffers jp_buffers = voices.Buffers(jp_left.data(), jp_right.data());

    if (m_old_axwii &&
        (pb.updates.num_updates[0] | pb.updates.num_updates[1] | pb.updates.num_updates[2]))
    {
      PBUpdateData updates = LoadPBUpdates(memory, pb);
      for (int curr_ms = 0; curr_ms < 3; ++curr_ms)
      {
        ApplyUpdatesForMs(curr_ms, pb, pb.updates.num_updates, updates);
        if (ghost)
          voices.Render(*ghost, pb, jp_buffers, spms, coeffs, m_new_filter);
        ProcessVoice(static_cast<HLEAccelerator*>(m_accelerator.get()), pb, buffers, spms,
                     ConvertMixerControl(HILO_TO_32(pb.mixer_control)),
                     m_coeffs_checksum ? m_coeffs.data() : nullptr, m_new_filter);

        // Forward the buffers
        for (auto& ptr : buffers.regular_ptrs)
          ptr += spms;
        for (auto& ptr : buffers.wiimote_ptrs)
          ptr += 6;
        jp_buffers.main_left += spms;
        jp_buffers.main_right += spms;
      }
    }
    else
    {
      if (ghost)
        voices.Render(*ghost, pb, jp_buffers, 96, coeffs, m_new_filter);
      ProcessVoice(static_cast<HLEAccelerator*>(m_accelerator.get()), pb, buffers, 96,
                   ConvertMixerControl(HILO_TO_32(pb.mixer_control)),
                   m_coeffs_checksum ? m_coeffs.data() : nullptr, m_new_filter);
    }

    if (music || ghost)
    {
      for (size_t i = 0; i < left_before.size(); ++i)
      {
        m_speaker_minus_left[i] += static_cast<int>(static_cast<u32>(m_samples_main_left[i]) -
                                                    static_cast<u32>(left_before[i])) -
                                   jp_left[i];
        m_speaker_minus_right[i] += static_cast<int>(static_cast<u32>(m_samples_main_right[i]) -
                                                     static_cast<u32>(right_before[i])) -
                                    jp_right[i];
      }
    }

    WritePB(memory, pb_addr, pb);
    pb_addr = HILO_TO_32(pb.next_pb);
  }

  if (m_voices_on)
  {
    std::array<int, Orca::Music::FRAME_SAMPLES> tail_left{}, tail_right{};
    voices.Finish(voices.Buffers(tail_left.data(), tail_right.data()), coeffs, m_new_filter);
    for (size_t i = 0; i < tail_left.size(); ++i)
    {
      m_speaker_minus_left[i] -= tail_left[i];
      m_speaker_minus_right[i] -= tail_right[i];
    }
  }
}

void AXWiiUCode::MixAUXSamples(int aux_id, u32 write_addr, u32 read_addr, u16 volume)
{
  std::array<u16, 96> volume_ramp;
  GenerateVolumeRamp(volume_ramp.data(), m_last_aux_volumes[aux_id], volume, volume_ramp.size());
  m_last_aux_volumes[aux_id] = volume;

  std::array<int*, 3> main_buffers{
      m_samples_main_left,
      m_samples_main_right,
      m_samples_main_surround,
  };

  std::array<const int*, 3> buffers{};
  switch (aux_id)
  {
  case 0:
    buffers = {
        m_samples_auxA_left,
        m_samples_auxA_right,
        m_samples_auxA_surround,
    };
    break;

  case 1:
    buffers = {
        m_samples_auxB_left,
        m_samples_auxB_right,
        m_samples_auxB_surround,
    };
    break;

  case 2:
    buffers = {
        m_samples_auxC_left,
        m_samples_auxC_right,
        m_samples_auxC_surround,
    };
    break;
  }

  // Send the content of AUX buffers to the CPU
  auto& memory = m_dsphle->GetSystem().GetMemory();
  if (write_addr)
  {
    for (const auto& buffer : buffers)
    {
      memory.CopyToEmuSwapped(write_addr, buffer, 3 * 32 * sizeof(int));
      write_addr += 3 * 32 * sizeof(int);
    }
  }

  // Then read the buffers from the CPU and add to our main buffers.
  const int* ptr = reinterpret_cast<int*>(
      memory.GetPointerForRange(read_addr, main_buffers.size() * 3 * 32 * sizeof(int)));
  for (auto& main_buffer : main_buffers)
  {
    for (u32 j = 0; j < 3 * 32; ++j)
    {
      s64 sample = (s64)(s32)Common::swap32(*ptr++);
      sample *= volume_ramp[j];
      main_buffer[j] += (s32)(sample >> 15);
    }
  }
}

void AXWiiUCode::UploadAUXMixLRSC(int aux_id, u32* addresses, u16 volume)
{
  int* aux_left = aux_id ? m_samples_auxB_left : m_samples_auxA_left;
  int* aux_right = aux_id ? m_samples_auxB_right : m_samples_auxA_right;
  int* aux_surround = aux_id ? m_samples_auxB_surround : m_samples_auxA_surround;
  int* auxc_buffer = aux_id ? m_samples_auxC_surround : m_samples_auxC_right;

  auto& memory = m_dsphle->GetSystem().GetMemory();
  memory.CopyToEmuSwapped(addresses[0], aux_left, 96 * sizeof(int));
  memory.CopyToEmuSwapped(addresses[0] + 96 * sizeof(int), aux_right, 96 * sizeof(int));
  memory.CopyToEmuSwapped(addresses[0] + 2 * 96 * sizeof(int), aux_surround, 96 * sizeof(int));

  memory.CopyToEmuSwapped(addresses[1], auxc_buffer, 96 * sizeof(int));

  u16 volume_ramp[96];
  GenerateVolumeRamp(volume_ramp, m_last_aux_volumes[aux_id], volume, 96);
  m_last_aux_volumes[aux_id] = volume;

  int* mix_dest[4] = {m_samples_main_left, m_samples_main_right, m_samples_main_surround,
                      m_samples_auxC_left};
  for (u32 mix_i = 0; mix_i < 4; ++mix_i)
  {
    memory.CopyFromEmuSwapped(aux_left, addresses[2 + mix_i], 96 * sizeof(int));

    for (u32 i = 0; i < 96; ++i)
    {
      s64 sample = (s64)(s32)aux_left[i];
      sample *= volume_ramp[i];
      mix_dest[mix_i][i] += (s32)(sample >> 15);
    }
  }
}

void AXWiiUCode::OutputSamples(u32 lr_addr, u32 surround_addr, u16 volume, bool upload_auxc)
{
  std::array<u16, 96> volume_ramp;
  GenerateVolumeRamp(volume_ramp.data(), m_last_main_volume, volume, volume_ramp.size());
  m_last_main_volume = volume;

  // The same frame without the music, for this machine's speakers only (Orca/Music.h).
  std::optional<Orca::Music::Frame> quiet;
  if (m_speaker_split)
  {
    using Bus = std::span<const int, Orca::Music::FRAME_SAMPLES>;
    quiet = Orca::Music::MixFrame(Bus{m_samples_main_left, Bus::extent},
                                  Bus{m_samples_main_right, Bus::extent}, m_speaker_minus_left,
                                  m_speaker_minus_right, volume_ramp);
  }

  auto& memory = m_dsphle->GetSystem().GetMemory();
  memory.CopyToEmuSwapped(surround_addr, m_samples_main_surround, 3 * 32 * sizeof(int));

  if (upload_auxc)
  {
    memory.CopyToEmuSwapped(surround_addr + 3 * 32 * sizeof(int), m_samples_auxC_left,
                            3 * 32 * sizeof(int));
  }

  // Clamp internal buffers to 16 bits.
  for (size_t i = 0; i < volume_ramp.size(); ++i)
  {
    // Cast to s64 to avoid overflow.
    s64 left = m_samples_main_left[i];
    s64 right = m_samples_main_right[i];

    // Apply global volume.
    left = (left * volume_ramp[i]) >> 15;
    right = (right * volume_ramp[i]) >> 15;

    m_samples_main_left[i] = ClampS16(left);
    m_samples_main_right[i] = ClampS16(right);
  }

  std::array<s16, 3 * 32 * 2> buffer;
  for (size_t i = 0; i < 3 * 32; ++i)
  {
    buffer[2 * i] = Common::swap16(m_samples_main_right[i]);
    buffer[2 * i + 1] = Common::swap16(m_samples_main_left[i]);
  }

  memory.CopyToEmu(lr_addr, buffer.data(), sizeof(buffer));
  if (quiet)
  {
    Orca::Music::Frame written;
    static_assert(sizeof(buffer) == written.size());
    std::memcpy(written.data(), buffer.data(), written.size());
    Orca::Music::GetShadow().Put(lr_addr, written, *quiet);
  }
  m_mail_handler.PushMail(DSP_SYNC, true);
}

void AXWiiUCode::OutputWMSamples(u32* addresses)
{
  int* buffers[] = {m_samples_wm0, m_samples_wm1, m_samples_wm2, m_samples_wm3};

  auto& memory = m_dsphle->GetSystem().GetMemory();
  for (u32 i = 0; i < 4; ++i)
  {
    int* in = buffers[i];
    u16* out = reinterpret_cast<u16*>(memory.GetPointerForRange(addresses[i], 3 * 6 * sizeof(s16)));
    for (u32 j = 0; j < 3 * 6; ++j)
    {
      s16 sample = ClampS16(in[j]);
      out[j] = Common::swap16((u16)sample);
    }
  }
}

void AXWiiUCode::DoState(PointerWrap& p)
{
  DoStateShared(p);
  DoAXState(p);

  p.Do(m_samples_auxC_left);
  p.Do(m_samples_auxC_right);
  p.Do(m_samples_auxC_surround);

  p.Do(m_samples_wm0);
  p.Do(m_samples_wm1);
  p.Do(m_samples_wm2);
  p.Do(m_samples_wm3);

  p.Do(m_samples_aux0);
  p.Do(m_samples_aux1);
  p.Do(m_samples_aux2);
  p.Do(m_samples_aux3);

  p.Do(m_last_main_volume);
  p.Do(m_last_aux_volumes);
}
}  // namespace DSP::HLE
