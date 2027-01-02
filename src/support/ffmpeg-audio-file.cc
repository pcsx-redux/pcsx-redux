/*

MIT License

Copyright (c) 2022 PCSX-Redux authors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

*/

// v1 wasm drops FFmpeg; compressed CD audio tracks lose sound.
#ifndef __EMSCRIPTEN__

#include "support/ffmpeg-audio-file.h"

#include <stdint.h>

#include <bit>
#include <limits>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
}

struct PCSX::FFmpegAudioFile::Private {
    AVFormatContext* formatContext = nullptr;
    AVIOContext* ioContext = nullptr;
    AVFrame* decodedFrame = nullptr;
    AVFrame* resampledFrame = nullptr;
    AVPacket* packet = nullptr;
    AVCodecContext* codecContext = nullptr;
    SwrContext* resamplerContext = nullptr;
    bool flushed = false;
};

int PCSX::FFmpegAudioFile::getSampleFormat() const {
    switch (m_sampleFormat) {
        case SampleFormat::U8:
            return AV_SAMPLE_FMT_U8;
        case SampleFormat::S16:
            return AV_SAMPLE_FMT_S16;
        case SampleFormat::S32:
            return AV_SAMPLE_FMT_S32;
        case SampleFormat::F32:
            return AV_SAMPLE_FMT_FLT;
        case SampleFormat::D64:
            return AV_SAMPLE_FMT_DBL;
        default:
            return AV_SAMPLE_FMT_NONE;
    }
}

unsigned PCSX::FFmpegAudioFile::getSampleSize() const {
    switch (m_sampleFormat) {
        case SampleFormat::U8:
            return 1;
        case SampleFormat::S16:
            return 2;
        case SampleFormat::S32:
            return 4;
        case SampleFormat::F32:
            return 4;
        case SampleFormat::D64:
            return 8;
        default:
            return 0;
    }
}

PCSX::FFmpegAudioFile::FFmpegAudioFile(IO<File> file, Channels channels, Endianness endianess,
                                       SampleFormat sampleFormat, unsigned frequency)
    : File(RO_SEEKABLE),
      m_file(file),
      m_channels(channels),
      m_endianess(endianess),
      m_sampleFormat(sampleFormat),
      m_frequency(frequency) {
    m_priv = new Private();
    av_log_set_level(AV_LOG_QUIET);

    unsigned char* buffer = reinterpret_cast<unsigned char*>(av_malloc(4096));

    m_priv->ioContext = avio_alloc_context(
        buffer, 4096, 0, this,
        [](void* opaque, uint8_t* buf, int bufSize) -> int {
            FFmpegAudioFile* f = reinterpret_cast<FFmpegAudioFile*>(opaque);
            if (f->m_file->failed()) return AVERROR_STREAM_NOT_FOUND;
            // Positional, so that a dup() reading the same input does not move this one's place in it.
            auto ret = f->m_file->readAt(buf, bufSize, f->m_inputPtr);
            if (ret <= 0) return AVERROR_EOF;
            f->m_inputPtr += ret;
            return ret;
        },
        nullptr,
        [](void* opaque, int64_t offset, int whence) -> int64_t {
            FFmpegAudioFile* f = reinterpret_cast<FFmpegAudioFile*>(opaque);
            if (f->m_file->failed()) return AVERROR_STREAM_NOT_FOUND;
            if ((whence & AVSEEK_SIZE) == AVSEEK_SIZE) {
                return f->m_file->size();
            }
            int64_t target;
            switch (whence & 0xffff) {
                case SEEK_SET:
                    target = offset;
                    break;
                case SEEK_CUR:
                    target = f->m_inputPtr + offset;
                    break;
                case SEEK_END:
                    target = int64_t(f->m_file->size()) + offset;
                    break;
                default:
                    return AVERROR(EINVAL);
            }
            if (target < 0) return AVERROR(EINVAL);
            f->m_inputPtr = target;
            return target;
        });

    if (!m_priv->ioContext) {
        av_freep(&buffer);
        m_failed = true;
        return;
    }

    if (!openInput()) {
        m_failed = true;
        return;
    }
    double duration = ((double)m_priv->formatContext->duration) / ((double)AV_TIME_BASE);
    unsigned sampleSize = getSampleSize();
    if (channels == Channels::Stereo) sampleSize *= 2;
    m_size = ceil(duration * frequency * sampleSize);

    m_priv->packet = av_packet_alloc();
    m_priv->decodedFrame = av_frame_alloc();
    m_priv->resampledFrame = av_frame_alloc();
    if (!m_priv->packet || !m_priv->decodedFrame || !m_priv->resampledFrame) {
        m_failed = true;
        return;
    }

    AVChannelLayout layout;
    if (channels == Channels::Stereo) {
        layout = AV_CHANNEL_LAYOUT_STEREO;
    } else {
        layout = AV_CHANNEL_LAYOUT_MONO;
    }
    if (swr_alloc_set_opts2(&m_priv->resamplerContext, &layout, static_cast<AVSampleFormat>(getSampleFormat()),
                            frequency, &m_priv->codecContext->ch_layout, m_priv->codecContext->sample_fmt,
                            m_priv->codecContext->sample_rate, 0, nullptr) < 0) {
        m_failed = true;
        return;
    }

    swr_init(m_priv->resamplerContext);
    if (!swr_is_initialized(m_priv->resamplerContext)) m_failed = true;
}

// Opens the demuxer and the decoder at the start of the input. This is also the way back there: what a seek
// does, and whether there is one, depends on the format.
bool PCSX::FFmpegAudioFile::openInput() {
    avcodec_free_context(&m_priv->codecContext);
    avformat_close_input(&m_priv->formatContext);
    if (avio_seek(m_priv->ioContext, 0, SEEK_SET) < 0) return false;

    m_priv->formatContext = avformat_alloc_context();
    if (!m_priv->formatContext) return false;
    m_priv->formatContext->pb = m_priv->ioContext;
    if (avformat_open_input(&m_priv->formatContext, nullptr, nullptr, nullptr) < 0) return false;
    if (avformat_find_stream_info(m_priv->formatContext, nullptr) < 0) return false;

    const AVCodec* codec;
    m_audioStreamIndex = av_find_best_stream(m_priv->formatContext, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (m_audioStreamIndex < 0) return false;

    m_priv->codecContext = avcodec_alloc_context3(codec);
    if (!m_priv->codecContext) return false;
    avcodec_parameters_to_context(m_priv->codecContext, m_priv->formatContext->streams[m_audioStreamIndex]->codecpar);
    return avcodec_open2(m_priv->codecContext, codec, nullptr) >= 0;
}

PCSX::FFmpegAudioFile::~FFmpegAudioFile() { delete m_priv; }

void PCSX::FFmpegAudioFile::closeInternal() {
    avformat_close_input(&m_priv->formatContext);
    if (m_priv->ioContext) {
        av_freep(&m_priv->ioContext->buffer);
        avio_context_free(&m_priv->ioContext);
    }
    if (m_priv->packet) av_packet_free(&m_priv->packet);
    if (m_priv->decodedFrame) av_frame_free(&m_priv->decodedFrame);
    if (m_priv->resampledFrame) av_frame_free(&m_priv->resampledFrame);
    if (m_priv->codecContext) avcodec_free_context(&m_priv->codecContext);
    if (m_priv->resamplerContext) swr_free(&m_priv->resamplerContext);
}

ssize_t PCSX::FFmpegAudioFile::rSeek(ssize_t pos, int wheel) {
    ssize_t base;
    switch (wheel) {
        case SEEK_SET:
            base = 0;
            break;
        case SEEK_END:
            base = m_size;
            break;
        case SEEK_CUR:
            base = m_filePtr;
            break;
        default:
            return m_filePtr;
    }
    // base is never negative, so neither sum can overflow.
    if (pos < 0) {
        m_filePtr = pos < -base ? 0 : base + pos;
    } else {
        m_filePtr = pos > std::numeric_limits<ssize_t>::max() - base ? std::numeric_limits<ssize_t>::max() : base + pos;
    }
    return m_filePtr;
}

ssize_t PCSX::FFmpegAudioFile::read(void* dest_, size_t size) {
    uint8_t* dest = reinterpret_cast<uint8_t*>(dest_);
    if (m_failed) return -1;

    ssize_t dumpDelta = m_filePtr - m_totalOut;
    if (dumpDelta < 0) {
        // Decode again from the start, dropping every frame and sample buffered for the old position.
        dumpDelta = m_filePtr;
        m_hitEOF = false;
        if (!openInput()) {
            m_failed = true;
            return -1;
        }
        swr_close(m_priv->resamplerContext);
        if (swr_init(m_priv->resamplerContext) < 0) return -1;
        m_priv->resampledFrame->nb_samples = 0;
        m_priv->flushed = false;
        m_packetPtr = 0;
        m_totalOut = 0;
    }
    if (m_hitEOF) return -1;
    ssize_t ret = 0;
    while (dumpDelta) {
        uint8_t dummy[256];
        ssize_t toDump = std::min(ssize_t(sizeof(dummy)), dumpDelta);
        ssize_t p = decompSome(dummy, toDump);
        if (p < 0) return p;
        dumpDelta -= p;
        if (m_hitEOF || !p) break;
    }
    while (size) {
        if (m_hitEOF) break;
        ssize_t p = decompSome(dest, size);
        if (p < 0) return p;
        if (!p) break;
        size -= p;
        ret += p;
        dest += p;
        m_filePtr += p;
    }

    return ret;
}

// pcm_* decoders report an unspecified channel order; swr_init() normalizes it to the default layout, so
// swr_convert_frame() fails with AVERROR_INPUT_CHANGED on every frame unless the frame gets the same layout.
static void normalizeChannelLayout(AVFrame* frame) {
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC && frame->ch_layout.nb_channels > 0) {
        av_channel_layout_default(&frame->ch_layout, frame->ch_layout.nb_channels);
    }
}

// Puts the next frame through the resampler, all of it at once. Without a frame, it gives back what it held.
bool PCSX::FFmpegAudioFile::resample(AVFrame* inFrame) {
    AVFrame* out = m_priv->resampledFrame;
    av_frame_unref(out);
    out->sample_rate = m_frequency;
    out->format = static_cast<AVSampleFormat>(getSampleFormat());
    av_channel_layout_default(&out->ch_layout, m_channels == Channels::Stereo ? 2 : 1);
    return swr_convert_frame(m_priv->resamplerContext, out, inFrame) >= 0;
}

// A packet can hold any number of frames, and a frame can take several packets.
bool PCSX::FFmpegAudioFile::nextFrame() {
    while (true) {
        int ret = avcodec_receive_frame(m_priv->codecContext, m_priv->decodedFrame);
        if (ret == 0) {
            normalizeChannelLayout(m_priv->decodedFrame);
            return resample(m_priv->decodedFrame);
        }
        if (ret == AVERROR_EOF) {
            if (m_priv->flushed) {
                m_hitEOF = true;
                return true;
            }
            m_priv->flushed = true;
            return resample(nullptr);
        }
        if (ret != AVERROR(EAGAIN)) return false;
        do {
            av_packet_unref(m_priv->packet);
            ret = av_read_frame(m_priv->formatContext, m_priv->packet);
        } while ((ret >= 0) && (m_priv->packet->stream_index != m_audioStreamIndex));
        // At the end, the decoder gives what it still has.
        ret = avcodec_send_packet(m_priv->codecContext, ret < 0 ? nullptr : m_priv->packet);
        av_packet_unref(m_priv->packet);
        if (ret < 0) return false;
    }
}

ssize_t PCSX::FFmpegAudioFile::decompSome(void* dest_, ssize_t size) {
    unsigned sampleSize = getSampleSize();
    if (m_channels == Channels::Stereo) sampleSize *= 2;
    ssize_t dataRead = 0;
    uint8_t* dest = reinterpret_cast<uint8_t*>(dest_);
    ssize_t available = m_priv->resampledFrame->nb_samples * sampleSize - m_packetPtr;

    while (true) {
        ssize_t toCopy = std::min(available, size);
        if (toCopy) {
            if (((std::endian::native == std::endian::little) && (m_endianess == Endianness::Little)) ||
                ((std::endian::native == std::endian::big) && (m_endianess == Endianness::Big))) {
                memcpy(dest, m_priv->resampledFrame->data[0] + m_packetPtr, toCopy);
            } else {
                // Each sample of each channel is reversed on its own. A read can start or end inside one.
                const size_t flip = getSampleSize() - 1;
                for (ssize_t i = 0; i < toCopy; i++) {
                    dest[i] = m_priv->resampledFrame->data[0][size_t(m_packetPtr + i) ^ flip];
                }
            }
            m_packetPtr += toCopy;
            m_totalOut += toCopy;
            size -= toCopy;
            dest += toCopy;
            dataRead += toCopy;
            available -= toCopy;
        }
        if (size == 0) return dataRead;

        m_packetPtr = 0;

        m_priv->resampledFrame->nb_samples = 0;
        if (!nextFrame()) return -1;
        if (m_hitEOF) return dataRead;
        available = m_priv->resampledFrame->nb_samples * sampleSize;
    }
}

#endif
