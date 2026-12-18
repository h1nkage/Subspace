// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinNoGUI/ClipWriter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Swap.h"
#include "Core/Orca/Games/Brawl/ReplayVideoInfo.h"

namespace ClipWriter
{
namespace
{
using Orca::UX::ReplayClip::Job;

constexpr int SOUND_RATE = 48000;
constexpr int SOUND_CHANNELS = 2;
constexpr int KEYFRAME_SECONDS = 2;
constexpr int MAX_RATE_TERM = 1000000;
constexpr const char* QUALITY_PRESET = "fast";
constexpr const char* QUALITY_CRF = "19";
constexpr const char* SIZED_PRESET = "medium";
constexpr const char* PART_SUFFIX = ".part";

std::string ErrorText(int code)
{
  std::array<char, AV_ERROR_MAX_STRING_SIZE> text{};
  av_strerror(code, text.data(), text.size());
  return text.data();
}

std::string WriteError(std::string_view what, int code)
{
  if (code == AVERROR(ENOSPC))
    return "the disk is full";
  return std::string(what) + ErrorText(code);
}

class Writer final : public Orca::UX::ReplayClip::Encoder
{
public:
  explicit Writer(const Job& job) : m_job(job), m_part(job.path + PART_SUFFIX) {}

  ~Writer() override
  {
    std::lock_guard lock(m_lock);
    Close();
    if (!m_saved && m_file_made)
    {
      std::error_code ec;
      std::filesystem::remove(StringToPath(m_part), ec);
    }
  }

  void Frame(const u8* rgba, int width, int height, int stride, int index) override
  {
    std::lock_guard lock(m_lock);
    if (m_failed || m_finished || !rgba || width < 2 || height < 2 || index < m_next_frame)
      return;
    if (!m_open)
    {
      int out_width = width & ~1;
      int out_height = height & ~1;
      if (m_job.max_height >= 2 && height > m_job.max_height)
      {
        out_height = m_job.max_height & ~1;
        out_width = std::max(2, (width * out_height / height + 1) & ~1);
      }
      if (!Open(out_width, out_height))
        return;
    }
    while (m_have_picture && m_next_frame < index)
    {
      if (!EncodePicture(m_next_frame++))
        return;
    }
    const int used_width = width & ~1;
    const int used_height = height & ~1;
    m_scale = sws_getCachedContext(m_scale, used_width, used_height, AV_PIX_FMT_RGBA,
                                   m_video->width, m_video->height, AV_PIX_FMT_YUV420P,
                                   SWS_BICUBIC, nullptr, nullptr, nullptr);
    if (!m_scale)
    {
      Fail("the picture converter couldn't start");
      return;
    }
    sws_setColorspaceDetails(m_scale, sws_getCoefficients(SWS_CS_DEFAULT), 1,
                             sws_getCoefficients(SWS_CS_ITU709), 0, 0, 1 << 16, 1 << 16);
    if (const int made = av_frame_make_writable(m_picture); made < 0)
    {
      Fail("the picture buffer couldn't be written: " + ErrorText(made));
      return;
    }
    const u8* const planes[4] = {rgba, nullptr, nullptr, nullptr};
    const int strides[4] = {stride, 0, 0, 0};
    sws_scale(m_scale, planes, strides, 0, used_height, m_picture->data, m_picture->linesize);
    m_have_picture = true;
    m_next_frame = index;
    if (!EncodePicture(m_next_frame++))
      return;
    PumpSound(false);
  }

  void Sound(const s16* big_endian_right_left, std::size_t count, u32 rate) override
  {
    if (!big_endian_right_left || count == 0 || rate == 0)
      return;
    std::lock_guard lock(m_sound_lock);
    if (rate != m_pending_rate)
    {
      m_pending.clear();
      m_pending_rate = rate;
    }
    const std::size_t at = m_pending.size();
    m_pending.resize(at + count * SOUND_CHANNELS);
    for (std::size_t i = 0; i < count; ++i)
    {
      m_pending[at + i * 2] = static_cast<s16>(Common::swap16(
          static_cast<u16>(big_endian_right_left[i * 2 + 1])));
      m_pending[at + i * 2 + 1] = static_cast<s16>(Common::swap16(
          static_cast<u16>(big_endian_right_left[i * 2])));
    }
  }

  bool Failed() const override { return m_failed_seen.load(std::memory_order_acquire); }

  void EndAt(int frames) override
  {
    std::lock_guard lock(m_lock);
    m_end_at = std::max(frames, m_next_frame);
  }

  bool Finish(std::string* error) override
  {
    std::lock_guard lock(m_lock);
    if (!m_open && !m_failed)
      Fail("no picture was captured");
    if (!m_failed)
    {
      const int wanted = m_end_at > 0 ? std::min(m_end_at, m_job.frames) : m_job.frames;
      while (m_have_picture && m_next_frame < wanted)
      {
        if (!EncodePicture(m_next_frame++))
          break;
      }
    }
    if (!m_failed)
      PumpSound(true);
    if (!m_failed)
      Flush(m_video, m_video_stream);
    if (!m_failed)
      Flush(m_sound, m_sound_stream);
    if (!m_failed)
    {
      if (const int wrote = av_write_trailer(m_format); wrote < 0)
        Fail(WriteError("the file couldn't be finished: ", wrote));
    }
    m_finished = true;
    Close();
    if (!m_failed)
    {
      std::error_code ec;
      std::filesystem::rename(StringToPath(m_part), StringToPath(m_job.path), ec);
      if (ec)
        Fail("the file couldn't be renamed: " + ec.message());
      else
        m_saved = true;
    }
    if (error)
      *error = m_error;
    return m_saved;
  }

private:
  void Fail(std::string why)
  {
    if (m_failed)
      return;
    m_failed = true;
    m_failed_seen.store(true, std::memory_order_release);
    m_error = std::move(why);
    ERROR_LOG_FMT(FRAMEDUMP, "Replay clip: {}", m_error);
  }

  bool Open(int width, int height)
  {
    int code = avformat_alloc_output_context2(&m_format, nullptr, "mp4", m_part.c_str());
    if (code < 0 || !m_format)
    {
      Fail("the mp4 writer couldn't start: " + ErrorText(code));
      return false;
    }
    if (!OpenVideo(width, height) || !OpenSound())
      return false;
    code = avio_open(&m_format->pb, m_part.c_str(), AVIO_FLAG_WRITE);
    if (code < 0)
    {
      Fail("the file couldn't be created: " + ErrorText(code));
      return false;
    }
    m_file_made = true;
    AVDictionary* options = nullptr;
    av_dict_set(&options, "movflags", "+faststart+use_metadata_tags", 0);
    if (!m_job.info.empty())
    {
      const std::string info = Orca::UX::ReplayVideoInfo::WithSize(m_job.info, width, height);
      av_dict_set(&m_format->metadata, Orca::UX::ReplayVideoInfo::TAG_KEY, info.c_str(), 0);
    }
    code = avformat_write_header(m_format, &options);
    av_dict_free(&options);
    if (code < 0)
    {
      Fail(WriteError("the file's header couldn't be written: ", code));
      return false;
    }
    m_packet = av_packet_alloc();
    if (!m_packet)
    {
      Fail("out of memory");
      return false;
    }
    m_open = true;
    NOTICE_LOG_FMT(FRAMEDUMP, "Replay clip: writing {}x{} at {}/{} fps, {}", width, height,
                   m_job.rate_num, m_job.rate_den,
                   m_job.video_kbps > 0 ? fmt::format("{} kbps", m_job.video_kbps) :
                                          std::string("by quality"));
    return true;
  }

  bool OpenVideo(int width, int height)
  {
    const AVCodec* const codec = avcodec_find_encoder_by_name("libx264");
    if (!codec)
    {
      Fail("this build has no x264 encoder");
      return false;
    }
    m_video_stream = avformat_new_stream(m_format, nullptr);
    m_video = avcodec_alloc_context3(codec);
    if (!m_video_stream || !m_video)
    {
      Fail("out of memory");
      return false;
    }
    m_video->width = width;
    m_video->height = height;
    m_video->pix_fmt = AV_PIX_FMT_YUV420P;
    int rate_num = 60;
    int rate_den = 1;
    av_reduce(&rate_num, &rate_den, m_job.rate_num, m_job.rate_den, MAX_RATE_TERM);
    m_video->time_base = AVRational{rate_den, rate_num};
    m_video->framerate = AVRational{rate_num, rate_den};
    m_video->gop_size = KEYFRAME_SECONDS * rate_num / std::max(rate_den, 1);
    m_video->color_range = AVCOL_RANGE_MPEG;
    m_video->colorspace = AVCOL_SPC_BT709;
    m_video->color_primaries = AVCOL_PRI_BT709;
    m_video->color_trc = AVCOL_TRC_BT709;
    if (m_format->oformat->flags & AVFMT_GLOBALHEADER)
      m_video->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary* options = nullptr;
    if (m_job.video_kbps > 0)
    {
      const s64 rate = static_cast<s64>(m_job.video_kbps) * 1000;
      m_video->bit_rate = rate;
      m_video->rc_max_rate = rate * 2;
      m_video->rc_buffer_size = static_cast<int>(std::min<s64>(rate * 4, 0x7FFFFFFF));
      av_dict_set(&options, "preset", SIZED_PRESET, 0);
    }
    else
    {
      av_dict_set(&options, "preset", QUALITY_PRESET, 0);
      av_dict_set(&options, "crf", QUALITY_CRF, 0);
    }
    const int code = avcodec_open2(m_video, codec, &options);
    av_dict_free(&options);
    if (code < 0)
    {
      Fail("the video encoder couldn't start: " + ErrorText(code));
      return false;
    }
    if (avcodec_parameters_from_context(m_video_stream->codecpar, m_video) < 0)
    {
      Fail("the video settings couldn't be stored");
      return false;
    }
    m_video_stream->time_base = m_video->time_base;
    m_video_stream->avg_frame_rate = m_video->framerate;
    m_picture = av_frame_alloc();
    if (!m_picture)
    {
      Fail("out of memory");
      return false;
    }
    m_picture->format = AV_PIX_FMT_YUV420P;
    m_picture->width = width;
    m_picture->height = height;
    m_picture->color_range = AVCOL_RANGE_MPEG;
    m_picture->colorspace = AVCOL_SPC_BT709;
    if (const int got = av_frame_get_buffer(m_picture, 0); got < 0)
    {
      Fail("the picture buffer couldn't be made: " + ErrorText(got));
      return false;
    }
    return true;
  }

  bool OpenSound()
  {
    const AVCodec* const codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!codec)
    {
      Fail("this build has no AAC encoder");
      return false;
    }
    m_sound_stream = avformat_new_stream(m_format, nullptr);
    m_sound = avcodec_alloc_context3(codec);
    if (!m_sound_stream || !m_sound)
    {
      Fail("out of memory");
      return false;
    }
    m_sound->sample_fmt = AV_SAMPLE_FMT_FLTP;
    m_sound->sample_rate = SOUND_RATE;
    m_sound->bit_rate = static_cast<s64>(m_job.sound_kbps) * 1000;
    m_sound->time_base = AVRational{1, SOUND_RATE};
    av_channel_layout_default(&m_sound->ch_layout, SOUND_CHANNELS);
    if (m_format->oformat->flags & AVFMT_GLOBALHEADER)
      m_sound->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (const int code = avcodec_open2(m_sound, codec, nullptr); code < 0)
    {
      Fail("the sound encoder couldn't start: " + ErrorText(code));
      return false;
    }
    if (avcodec_parameters_from_context(m_sound_stream->codecpar, m_sound) < 0)
    {
      Fail("the sound settings couldn't be stored");
      return false;
    }
    m_sound_stream->time_base = m_sound->time_base;
    m_sound_frame_size = m_sound->frame_size > 0 ? m_sound->frame_size : 1024;
    m_block = av_frame_alloc();
    if (!m_block)
    {
      Fail("out of memory");
      return false;
    }
    m_block->format = AV_SAMPLE_FMT_FLTP;
    m_block->sample_rate = SOUND_RATE;
    m_block->nb_samples = m_sound_frame_size;
    av_channel_layout_default(&m_block->ch_layout, SOUND_CHANNELS);
    if (const int got = av_frame_get_buffer(m_block, 0); got < 0)
    {
      Fail("the sound buffer couldn't be made: " + ErrorText(got));
      return false;
    }
    return true;
  }

  bool EncodePicture(int index)
  {
    m_picture->pts = index;
    const int code = avcodec_send_frame(m_video, m_picture);
    if (code < 0)
    {
      Fail("a picture couldn't be encoded: " + ErrorText(code));
      return false;
    }
    return Drain(m_video, m_video_stream);
  }

  bool Drain(AVCodecContext* codec, AVStream* stream)
  {
    for (;;)
    {
      const int code = avcodec_receive_packet(codec, m_packet);
      if (code == AVERROR(EAGAIN) || code == AVERROR_EOF)
        return true;
      if (code < 0)
      {
        Fail("the encoder failed: " + ErrorText(code));
        return false;
      }
      av_packet_rescale_ts(m_packet, codec->time_base, stream->time_base);
      m_packet->stream_index = stream->index;
      const int wrote = av_interleaved_write_frame(m_format, m_packet);
      av_packet_unref(m_packet);
      if (wrote < 0)
      {
        Fail(WriteError("the file couldn't be written: ", wrote));
        return false;
      }
    }
  }

  void Flush(AVCodecContext* codec, AVStream* stream)
  {
    if (!codec || !stream)
      return;
    const int code = avcodec_send_frame(codec, nullptr);
    if (code < 0 && code != AVERROR_EOF)
    {
      Fail("the encoder couldn't finish: " + ErrorText(code));
      return;
    }
    Drain(codec, stream);
  }

  bool Resampler(u32 rate)
  {
    if (m_resample && rate == m_resample_rate)
      return true;
    swr_free(&m_resample);
    AVChannelLayout layout;
    av_channel_layout_default(&layout, SOUND_CHANNELS);
    const int code = swr_alloc_set_opts2(&m_resample, &layout, AV_SAMPLE_FMT_FLTP, SOUND_RATE,
                                         &layout, AV_SAMPLE_FMT_S16, static_cast<int>(rate), 0,
                                         nullptr);
    av_channel_layout_uninit(&layout);
    if (code < 0 || !m_resample || swr_init(m_resample) < 0)
    {
      Fail("the sound converter couldn't start");
      return false;
    }
    m_resample_rate = rate;
    return true;
  }

  void Convert(const s16* samples, int count)
  {
    const int room = swr_get_out_samples(m_resample, count);
    if (room <= 0)
      return;
    std::vector<float> left(static_cast<std::size_t>(room));
    std::vector<float> right(static_cast<std::size_t>(room));
    u8* const out[2] = {reinterpret_cast<u8*>(left.data()), reinterpret_cast<u8*>(right.data())};
    const u8* const in[1] = {reinterpret_cast<const u8*>(samples)};
    const int made = swr_convert(m_resample, out, room, samples ? in : nullptr, count);
    if (made <= 0)
      return;
    m_left.insert(m_left.end(), left.begin(), left.begin() + made);
    m_right.insert(m_right.end(), right.begin(), right.begin() + made);
  }

  void PumpSound(bool last)
  {
    std::vector<s16> taken;
    u32 rate = 0;
    {
      std::lock_guard lock(m_sound_lock);
      taken.swap(m_pending);
      rate = m_pending_rate;
    }
    if (!taken.empty() && rate != 0 && Resampler(rate))
      Convert(taken.data(), static_cast<int>(taken.size() / SOUND_CHANNELS));
    if (m_failed)
      return;
    if (last && m_resample)
      Convert(nullptr, 0);
    const std::size_t size = static_cast<std::size_t>(m_sound_frame_size);
    if (last && !m_left.empty() && m_left.size() % size != 0)
    {
      const std::size_t padded = (m_left.size() / size + 1) * size;
      m_left.resize(padded, 0.0f);
      m_right.resize(padded, 0.0f);
    }
    std::size_t used = 0;
    while (m_left.size() - used >= size)
    {
      if (av_frame_make_writable(m_block) < 0)
      {
        Fail("the sound buffer couldn't be written");
        return;
      }
      std::memcpy(m_block->data[0], m_left.data() + used, size * sizeof(float));
      std::memcpy(m_block->data[1], m_right.data() + used, size * sizeof(float));
      m_block->pts = m_sound_position;
      m_sound_position += m_sound_frame_size;
      used += size;
      const int code = avcodec_send_frame(m_sound, m_block);
      if (code < 0)
      {
        Fail("the sound couldn't be encoded: " + ErrorText(code));
        return;
      }
      if (!Drain(m_sound, m_sound_stream))
        return;
    }
    m_left.erase(m_left.begin(), m_left.begin() + static_cast<std::ptrdiff_t>(used));
    m_right.erase(m_right.begin(), m_right.begin() + static_cast<std::ptrdiff_t>(used));
  }

  void Close()
  {
    if (m_format && m_format->pb)
      avio_closep(&m_format->pb);
    avcodec_free_context(&m_video);
    avcodec_free_context(&m_sound);
    av_frame_free(&m_picture);
    av_frame_free(&m_block);
    av_packet_free(&m_packet);
    sws_freeContext(m_scale);
    m_scale = nullptr;
    swr_free(&m_resample);
    if (m_format)
    {
      avformat_free_context(m_format);
      m_format = nullptr;
    }
    m_open = false;
  }

  const Job m_job;
  const std::string m_part;
  std::mutex m_lock;
  std::mutex m_sound_lock;
  std::vector<s16> m_pending;
  u32 m_pending_rate = 0;
  std::vector<float> m_left;
  std::vector<float> m_right;
  AVFormatContext* m_format = nullptr;
  AVCodecContext* m_video = nullptr;
  AVCodecContext* m_sound = nullptr;
  AVStream* m_video_stream = nullptr;
  AVStream* m_sound_stream = nullptr;
  AVFrame* m_picture = nullptr;
  AVFrame* m_block = nullptr;
  AVPacket* m_packet = nullptr;
  SwsContext* m_scale = nullptr;
  SwrContext* m_resample = nullptr;
  u32 m_resample_rate = 0;
  int m_sound_frame_size = 1024;
  s64 m_sound_position = 0;
  int m_next_frame = 0;
  int m_end_at = 0;
  std::atomic<bool> m_failed_seen{false};
  bool m_have_picture = false;
  bool m_open = false;
  bool m_file_made = false;
  bool m_failed = false;
  bool m_finished = false;
  bool m_saved = false;
  std::string m_error;
};
}

std::shared_ptr<Orca::UX::ReplayClip::Encoder> Make(const Orca::UX::ReplayClip::Job& job)
{
  return std::make_shared<Writer>(job);
}
}
