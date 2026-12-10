#include "Language.h"
#include "Exporter.h"

#include <QFile>
#include <QSaveFile>
#include <QTextStream>

#include <QElapsedTimer>
#include <QFileInfo>

#include <atomic>
#include <cmath>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <functional>
#include <optional>
#include <mutex>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/spherical.h>
#include <libswresample/swresample.h>
}

QString codecExtension(OutCodec c) { return isProRes(c) ? "mov" : "mp4"; }

QString codecName(OutCodec c)
{
    switch (c) {
    case OutCodec::ProResProxy: return "ProRes 422 Proxy";
    case OutCodec::ProResLT: return "ProRes 422 LT";
    case OutCodec::ProRes422: return "ProRes 422";
    case OutCodec::ProResHQ: return "ProRes 422 HQ";
    case OutCodec::HEVC: return "H.265";
    case OutCodec::H264: return "H.264";
    }
    return {};
}

namespace {

QString averr(int e)
{
    char buf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(e, buf, sizeof buf);
    return QString::fromUtf8(buf);
}

struct FrameDel { void operator()(AVFrame *f) const { av_frame_free(&f); } };
using FramePtr = std::unique_ptr<AVFrame, FrameDel>;

// yuv420p10le -> p010le (NVENC's 10-bit input): samples shifted to the top bits, chroma interleaved
FramePtr toP010(const AVFrame *f)
{
    FramePtr o(av_frame_alloc());
    o->format = AV_PIX_FMT_P010LE;
    o->width = f->width;
    o->height = f->height;
    if (av_frame_get_buffer(o.get(), 64) < 0) return {};
    av_frame_copy_props(o.get(), f);
    for (int y = 0; y < f->height; ++y) {
        const auto *src = reinterpret_cast<const uint16_t *>(f->data[0] + y * f->linesize[0]);
        auto *dst = reinterpret_cast<uint16_t *>(o->data[0] + y * o->linesize[0]);
        for (int x = 0; x < f->width; ++x) dst[x] = uint16_t(src[x] << 6);
    }
    for (int y = 0; y < (f->height + 1) / 2; ++y) {
        const auto *u = reinterpret_cast<const uint16_t *>(f->data[1] + y * f->linesize[1]);
        const auto *v = reinterpret_cast<const uint16_t *>(f->data[2] + y * f->linesize[2]);
        auto *dst = reinterpret_cast<uint16_t *>(o->data[1] + y * o->linesize[1]);
        for (int x = 0; x < (f->width + 1) / 2; ++x) {
            dst[2 * x] = uint16_t(u[x] << 6);
            dst[2 * x + 1] = uint16_t(v[x] << 6);
        }
    }
    return o;
}

enum AVPixelFormat pickCuda(AVCodecContext *, const enum AVPixelFormat *fmts)
{
    for (auto *p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_CUDA) return *p;
    return fmts[0];
}

// Re-encodes the audio track like Insta360 Studio's exports (FFmpegEncoder "set codec:aac",
// "set audio bitrate:128000"): AAC-LC, 128 kb/s, same sample rate and channels as the source.
// Studio also runs an AI wind-noise filter (AIDenoiseWindFilter) that is not reproduced.
class AudioTranscoder {
public:
    ~AudioTranscoder()
    {
        avcodec_free_context(&m_dec);
        avcodec_free_context(&m_enc);
        swr_free(&m_swr);
        if (m_fifo) av_audio_fifo_free(m_fifo);
        av_frame_free(&m_in);
        av_frame_free(&m_out);
    }
    bool active() const { return m_enc != nullptr; }
    AVRational timeBase() const { return m_enc->time_base; }
    std::function<void(AVPacket *)> write;

    bool open(AVStream *in, AVStream *out, AVFormatContext *ofmt, QString *err)
    {
        const AVCodec *dc = avcodec_find_decoder(in->codecpar->codec_id);
        const AVCodec *ecd = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!dc || !ecd) { *err = Language::tr("Audio codec not found"); return false; }
        m_dec = avcodec_alloc_context3(dc);
        avcodec_parameters_to_context(m_dec, in->codecpar);
        m_dec->pkt_timebase = in->time_base;
        int r = avcodec_open2(m_dec, dc, nullptr);
        if (r < 0) { *err = Language::tr("Audio decoder: ") + averr(r); return false; }
        m_enc = avcodec_alloc_context3(ecd);
        m_enc->sample_rate = in->codecpar->sample_rate;
        av_channel_layout_copy(&m_enc->ch_layout, &in->codecpar->ch_layout);
        if (m_enc->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
            av_channel_layout_default(&m_enc->ch_layout, m_enc->ch_layout.nb_channels);
        m_enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        m_enc->bit_rate = 128000;
        m_enc->time_base = {1, m_enc->sample_rate};
        if (ofmt->oformat->flags & AVFMT_GLOBALHEADER) m_enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if ((r = avcodec_open2(m_enc, ecd, nullptr)) < 0) { *err = Language::tr("AAC encoder: ") + averr(r); return false; }
        avcodec_parameters_from_context(out->codecpar, m_enc);
        out->time_base = m_enc->time_base;
        m_inTb = in->time_base;
        m_fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, m_enc->ch_layout.nb_channels, m_enc->frame_size * 4);
        m_in = av_frame_alloc();
        m_out = av_frame_alloc();
        return true;
    }

    void feed(const AVPacket *p, int64_t start)
    {
        if (avcodec_send_packet(m_dec, p) < 0) return;
        while (avcodec_receive_frame(m_dec, m_in) >= 0) {
            if (m_next == AV_NOPTS_VALUE) {
                const int64_t pts = m_in->pts == AV_NOPTS_VALUE ? start : m_in->pts;
                m_next = av_rescale_q(pts - start, m_inTb, m_enc->time_base);
            }
            if (!m_swr && (m_in->format != AV_SAMPLE_FMT_FLTP || m_in->sample_rate != m_enc->sample_rate)) {
                swr_alloc_set_opts2(&m_swr, &m_enc->ch_layout, AV_SAMPLE_FMT_FLTP, m_enc->sample_rate,
                                    &m_in->ch_layout, AVSampleFormat(m_in->format), m_in->sample_rate, 0, nullptr);
                swr_init(m_swr);
            }
            if (m_swr) {
                const int n = int(swr_get_out_samples(m_swr, m_in->nb_samples));
                uint8_t **buf = nullptr;
                av_samples_alloc_array_and_samples(&buf, nullptr, m_enc->ch_layout.nb_channels, n, AV_SAMPLE_FMT_FLTP, 0);
                const int got = swr_convert(m_swr, buf, n, const_cast<const uint8_t **>(m_in->extended_data), m_in->nb_samples);
                if (got > 0) av_audio_fifo_write(m_fifo, reinterpret_cast<void **>(buf), got);
                av_freep(&buf[0]);
                av_freep(&buf);
            } else {
                av_audio_fifo_write(m_fifo, reinterpret_cast<void **>(m_in->extended_data), m_in->nb_samples);
            }
            av_frame_unref(m_in);
            encodeAvailable(false);
        }
    }

    void flush()
    {
        if (!m_enc) return;
        encodeAvailable(true);
        avcodec_send_frame(m_enc, nullptr);
        drain();
    }

private:
    void encodeAvailable(bool all)
    {
        const int fs = m_enc->frame_size;
        while (av_audio_fifo_size(m_fifo) >= fs || (all && av_audio_fifo_size(m_fifo) > 0)) {
            const int n = std::min(fs, av_audio_fifo_size(m_fifo));
            m_out->nb_samples = n;
            m_out->format = AV_SAMPLE_FMT_FLTP;
            m_out->sample_rate = m_enc->sample_rate;
            av_channel_layout_copy(&m_out->ch_layout, &m_enc->ch_layout);
            if (av_frame_get_buffer(m_out, 0) < 0) return;
            av_audio_fifo_read(m_fifo, reinterpret_cast<void **>(m_out->data), n);
            m_out->pts = m_next;
            m_next += n;
            if (avcodec_send_frame(m_enc, m_out) >= 0) drain();
            av_frame_unref(m_out);
        }
    }
    void drain()
    {
        AVPacket *p = av_packet_alloc();
        while (avcodec_receive_packet(m_enc, p) >= 0) {
            if (write) write(p);
            av_packet_unref(p);
        }
        av_packet_free(&p);
    }

    AVCodecContext *m_dec = nullptr, *m_enc = nullptr;
    SwrContext *m_swr = nullptr;
    AVAudioFifo *m_fifo = nullptr;
    AVFrame *m_in = nullptr, *m_out = nullptr;
    AVRational m_inTb{1, 1};
    int64_t m_next = AV_NOPTS_VALUE;
};

// Demuxes an .insv and decodes its two fisheye streams in lock-step.
class InsvReader {
public:
    ~InsvReader()
    {
        for (auto &q : m_q) q.clear();
        for (auto *&c : m_dec) avcodec_free_context(&c);
        av_buffer_unref(&m_hw);
        avformat_close_input(&m_fmt);
    }

    bool open(const QString &path, bool hw, QString *err)
    {
        int r = avformat_open_input(&m_fmt, path.toUtf8().constData(), nullptr, nullptr);
        if (r < 0) { *err = Language::tr("Opening file: ") + averr(r); return false; }
        if ((r = avformat_find_stream_info(m_fmt, nullptr)) < 0) { *err = averr(r); return false; }
        int n = 0;
        for (unsigned i = 0; i < m_fmt->nb_streams; ++i) {
            auto *par = m_fmt->streams[i]->codecpar;
            if (par->codec_type == AVMEDIA_TYPE_VIDEO && n < 2 && par->width == par->height) m_vi[n++] = int(i);
            else if (par->codec_type == AVMEDIA_TYPE_AUDIO && m_ai < 0) m_ai = int(i);
        }
        if (n != 2) { *err = Language::tr("The file does not contain two fisheye streams"); return false; }

        if (hw && av_hwdevice_ctx_create(&m_hw, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 0) < 0) m_hw = nullptr;
        for (int i = 0; i < 2; ++i) {
            auto *par = m_fmt->streams[m_vi[i]]->codecpar;
            const AVCodec *codec = avcodec_find_decoder(par->codec_id);
            if (!codec) { *err = Language::tr("Decoder not found"); return false; }
            m_dec[i] = avcodec_alloc_context3(codec);
            avcodec_parameters_to_context(m_dec[i], par);
            m_dec[i]->pkt_timebase = m_fmt->streams[m_vi[i]]->time_base;
            if (m_hw) {
                m_dec[i]->hw_device_ctx = av_buffer_ref(m_hw);
                m_dec[i]->get_format = pickCuda;
                // frames kept on the GPU hold a decoder surface until they are rendered (queue of
                // decoded pairs + seam window)
                m_dec[i]->extra_hw_frames = 24;
            } else {
                m_dec[i]->thread_count = 0;
                m_dec[i]->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
            }
            if ((r = avcodec_open2(m_dec[i], codec, nullptr)) < 0) { *err = Language::tr("Decoder: ") + averr(r); return false; }
        }
        return true;
    }

    AVFormatContext *fmt() const { return m_fmt; }
    AVStream *video(int i) const { return m_fmt->streams[m_vi[i]]; }
    AVStream *audio() const { return m_ai >= 0 ? m_fmt->streams[m_ai] : nullptr; }
    bool usingHw() const { return m_hw != nullptr; }
    int damaged() const { return m_damaged; } // unreadable video packets skipped so far
    AVBufferRef *hwDevice() const { return m_hw; }
    // decoded frames stay on the GPU (AV_PIX_FMT_CUDA) instead of being copied to system memory
    void keepOnGpu(bool keep) { m_keepGpu = keep; }
    std::function<void(AVPacket *)> onAudio;

    // 1: got a pair, 0: end of file, <0: error
    int nextPair(FramePtr &a, FramePtr &b, QString *err)
    {
        for (;;) {
            if (m_seekTarget != AV_NOPTS_VALUE || m_damaged) alignPairs();
            if (!m_q[0].empty() && !m_q[1].empty()) break;
            if (m_eof) return 0;
            AVPacket *pkt = av_packet_alloc();
            int r = av_read_frame(m_fmt, pkt);
            if (r == AVERROR_EOF) {
                for (int i = 0; i < 2; ++i) { avcodec_send_packet(m_dec[i], nullptr); drain(i); }
                m_eof = true;
            } else if (r < 0) {
                av_packet_free(&pkt);
                *err = Language::tr("Reading: ") + averr(r);
                return -1;
            } else {
                for (int i = 0; i < 2; ++i) {
                    if (pkt->stream_index != m_vi[i]) continue;
                    r = avcodec_send_packet(m_dec[i], pkt);
                    // a damaged part of the file (zeros instead of video): the frame is skipped, the
                    // lenses are paired again by their times, the output keeps the times of the source
                    if (r == AVERROR_INVALIDDATA) { ++m_damaged; continue; }
                    if (r < 0 && r != AVERROR(EAGAIN)) { av_packet_free(&pkt); *err = Language::tr("Decoding: ") + averr(r); return -1; }
                    if (!drain(i)) { av_packet_free(&pkt); *err = Language::tr("Decoding failed during GPU transfer"); return -1; }
                }
                if (pkt->stream_index == m_ai && onAudio) onAudio(pkt);
            }
            av_packet_free(&pkt);
        }
        a = std::move(m_q[0].front()); m_q[0].pop_front();
        b = std::move(m_q[1].front()); m_q[1].pop_front();
        return 1;
    }

    // exact: the frames before `seconds` are decoded and dropped; otherwise the first pair
    // returned is the key frame before that time
    bool seek(double seconds, bool exact = true)
    {
        AVStream *s = video(0);
        int64_t ts = s->start_time == AV_NOPTS_VALUE ? 0 : s->start_time;
        ts += int64_t(seconds / av_q2d(s->time_base));
        if (av_seek_frame(m_fmt, s->index, ts, AVSEEK_FLAG_BACKWARD) < 0) return false;
        for (auto *c : m_dec) avcodec_flush_buffers(c);
        for (auto &q : m_q) q.clear();
        m_eof = false;
        m_seekTarget = exact ? ts : INT64_MIN / 2;
        return true;
    }

private:
    // After a seek the two decoders may not restart on the same frame (each waits for its own
    // key frame): drop the frames that have no partner, so that the lenses stay in lock-step.
    void alignPairs()
    {
        const AVRational tb = video(0)->time_base;
        const AVRational rate = video(0)->avg_frame_rate.num ? video(0)->avg_frame_rate : video(0)->r_frame_rate;
        const int64_t half = rate.num ? std::max<int64_t>(1, av_rescale_q(1, av_inv_q(rate), tb) / 2) : 1;
        auto rel = [&](int i) {
            AVStream *s = video(i);
            const int64_t start = s->start_time == AV_NOPTS_VALUE ? 0 : s->start_time;
            return av_rescale_q(m_q[i].front()->pts - start, s->time_base, tb);
        };
        while (!m_q[0].empty() && !m_q[1].empty()) {
            if (m_q[0].front()->pts == AV_NOPTS_VALUE || m_q[1].front()->pts == AV_NOPTS_VALUE) return;
            const int64_t d = rel(1) - rel(0);
            if (d > half) m_q[0].pop_front();
            else if (d < -half) m_q[1].pop_front();
            else return;
        }
    }

    bool drain(int i)
    {
        for (;;) {
            FramePtr f(av_frame_alloc());
            int r = avcodec_receive_frame(m_dec[i], f.get());
            if (r < 0) return true;
            if (f->format == AV_PIX_FMT_CUDA && m_keepGpu) {
                if (f->color_range == AVCOL_RANGE_UNSPECIFIED) f->color_range = m_dec[i]->color_range;
            } else if (f->format == AV_PIX_FMT_CUDA) {
                FramePtr sw(av_frame_alloc());
                if (av_hwframe_transfer_data(sw.get(), f.get(), 0) < 0) return false;
                av_frame_copy_props(sw.get(), f.get());
                if (sw->color_range == AVCOL_RANGE_UNSPECIFIED) sw->color_range = m_dec[i]->color_range;
                f = std::move(sw);
            }
            if (m_seekTarget != AV_NOPTS_VALUE && f->pts != AV_NOPTS_VALUE) {
                int64_t t = av_rescale_q(f->pts, video(i)->time_base, video(0)->time_base);
                if (t < m_seekTarget) continue;
            }
            m_q[i].push_back(std::move(f));
        }
    }

    AVFormatContext *m_fmt = nullptr;
    AVCodecContext *m_dec[2] = {nullptr, nullptr};
    AVBufferRef *m_hw = nullptr;
    int m_vi[2] = {-1, -1};
    int m_ai = -1;
    bool m_eof = false;
    bool m_keepGpu = false;
    int64_t m_seekTarget = AV_NOPTS_VALUE;
    std::atomic<int> m_damaged{0};
    std::deque<FramePtr> m_q[2];
};

double frameRate(AVStream *s)
{
    AVRational r = s->avg_frame_rate.num ? s->avg_frame_rate : s->r_frame_rate;
    return r.num ? av_q2d(r) : 30.0;
}

int frameIndex(AVStream *s, int64_t pts)
{
    int64_t start = s->start_time == AV_NOPTS_VALUE ? 0 : s->start_time;
    return int(std::llround((pts - start) * av_q2d(s->time_base) * frameRate(s)));
}

// Decodes ahead in its own thread; the pairs wait in a short queue for the stitching thread.
// The reader (and its audio callback) is then used by that thread only, until stop().
class PairQueue {
public:
    PairQueue(InsvReader &reader, size_t depth) : rd(reader), depth(depth) {}
    ~PairQueue() { stop(); }
    void start() { worker = std::thread([this] { run(); }); }
    void stop()
    {
        {
            std::lock_guard lock(mutex);
            quit = true;
        }
        changed.notify_all();
        if (worker.joinable()) worker.join();
    }
    // same contract as InsvReader::nextPair
    int next(FramePtr &a, FramePtr &b, QString *error)
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return !pairs.empty() || status != 1; });
        if (pairs.empty()) {
            if (status < 0 && error) *error = message;
            return status;
        }
        a = std::move(pairs.front().first);
        b = std::move(pairs.front().second);
        pairs.pop_front();
        lock.unlock();
        changed.notify_all();
        return 1;
    }

private:
    void run()
    {
        for (;;) {
            {
                std::lock_guard lock(mutex);
                if (quit) return;
            }
            FramePtr a, b;
            QString error;
            const int result = rd.nextPair(a, b, &error);
            std::unique_lock lock(mutex);
            if (result != 1) {
                status = result;
                message = error;
                lock.unlock();
                changed.notify_all();
                return;
            }
            changed.wait(lock, [&] { return pairs.size() < depth || quit; });
            if (quit) return;
            pairs.emplace_back(std::move(a), std::move(b));
            lock.unlock();
            changed.notify_all();
        }
    }

    InsvReader &rd;
    const size_t depth;
    std::thread worker;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::pair<FramePtr, FramePtr>> pairs;
    int status = 1; // 0: end of file, < 0: error (once the queue is empty)
    QString message;
    bool quit = false;
};

// Keep only the next two decoded pairs and a few small seam fields. Original
// timestamps and audio packets continue through the usual reader and muxer.
class SeamWindow {
public:
    using Source = std::function<int(FramePtr &, FramePtr &, QString *)>; // InsvReader::nextPair or a queue of it
    SeamWindow(InsvReader &reader, Source source, StitchRenderer &renderer, const std::vector<Mat3> &rotations,
               const std::vector<RsPath> &paths)
        : rd(reader), nextPair(std::move(source)), stitch(renderer), rot(rotations), rs(paths),
          radius(stitch.flowWindowRadius()) {}

    int next(FramePtr &a, FramePtr &b, StitchRenderer::Flow &mean, QString *error)
    {
        if (!radius) {
            mean.clear();
            return nextPair(a, b, error);
        }
        while (!eof && int(pending.size()) <= radius) {
            Sample sample;
            const int status = nextPair(sample.a, sample.b, error);
            if (status < 0) return status;
            if (status == 0) { eof = true; break; }
            const int k = std::clamp(frameIndex(rd.video(0), sample.a->pts), 0, int(rot.size()) - 1);
            if (!stitch.measureFlow(sample.a.get(), sample.b.get(), rot[k], rs[k], sample.flow, error)) return -1;
            pending.push_back(std::move(sample));
        }
        if (pending.empty()) return 0;
        auto &current = pending.front();
        mean.assign(current.flow.size(), 0.f);
        // Replicate the first and last observations at the clip boundaries.
        for (int i = -radius; i <= radius; ++i) {
            const int j = std::clamp(i, -int(history.size()), int(pending.size()) - 1);
            const auto &field = j < 0 ? history[history.size() + j] : pending[j].flow;
            for (size_t n = 0; n < mean.size(); ++n) mean[n] += field[n];
        }
        const float weight = 1.f / (2 * radius + 1);
        for (float &value : mean) value *= weight;
        a = std::move(current.a);
        b = std::move(current.b);
        history.push_back(std::move(current.flow));
        if (int(history.size()) > radius) history.pop_front();
        pending.pop_front();
        return 1;
    }

private:
    struct Sample { FramePtr a, b; StitchRenderer::Flow flow; };
    InsvReader &rd; // stream description only
    const Source nextPair;
    StitchRenderer &stitch;
    const std::vector<Mat3> &rot;
    const std::vector<RsPath> &rs;
    const int radius;
    bool eof = false;
    std::deque<Sample> pending;
    std::deque<StitchRenderer::Flow> history;
};

std::vector<int64_t> frameTimes(const InsvMetadata &md, AVStream *s, int count)
{
    // Prefer the camera's own per-frame timestamps: the real frame interval
    // differs slightly from the nominal rate (~1.4 ms drift per 1000 frames).
    std::vector<int64_t> t(count);
    const double fps = frameRate(s);
    const auto &ft = md.frameTimesUs;
    const bool legacyTime = qEnvironmentVariableIntValue("INSV360_FRAMETIME_LEGACY") == 1; // debug
    const int64_t gyroDelayUs = int64_t(std::llround(md.gyroTimestampMs * 1000.0));
    for (int k = 0; k < count; ++k) {
        if (k < int(ft.size())) {
            // Mid-exposure on the gyro clock, as Insta360's MediaSDK 3.1.1 computes it (the times
            // it asks its stabilizer for, traced on an X5 clip, fit to 5 us): the record's
            // timestamp is the END of the exposure, and the file's gyro_timestamp (1.6 ms on
            // the X5) is the delay of the frame clock on the gyro's.
            t[k] = legacyTime ? ft[k] + int64_t(md.exposureSec[k] * 0.5e6)
                              : ft[k] - int64_t(md.exposureSec[k] * 0.5e6) + gyroDelayUs;
        } else if (!ft.empty()) {
            const double dt = ft.size() > 1 ? double(ft.back() - ft.front()) / double(ft.size() - 1) : 1e6 / fps;
            t[k] = t[int(ft.size()) - 1] + int64_t(std::llround((k - int(ft.size()) + 1) * dt));
        } else {
            t[k] = md.firstFrameUs + int64_t(std::llround(k * 1e6 / fps));
        }
    }
    // debug: INSV360_DUMPEXP = file receiving {frame timestamp us, exposure s} doubles per frame
    if (const QString f = qEnvironmentVariable("INSV360_DUMPEXP"); !f.isEmpty()) {
        QFile file(f);
        if (file.open(QIODevice::WriteOnly))
            for (int k = 0; k < count && k < int(ft.size()); ++k) {
                const double r[2] = {double(ft[k]), double(md.exposureSec[k])};
                file.write(reinterpret_cast<const char *>(r), sizeof r);
            }
    }
    return t;
}

// Fallback when the file has no rolling_shutter_time: X5 8K 29.97 measured at
// ~22 ms (66 % of the frame interval) against Insta360 Studio's export.
constexpr double kReadoutFraction = 0.66;

StitchOptions resolveStitch(StitchOptions o, AVStream *s, const InsvMetadata &md)
{
    if (o.readoutMs < 0)
        o.readoutMs = md.rollingShutterMs > 0 ? md.rollingShutterMs : kReadoutFraction * 1000.0 / frameRate(s);
    bool ok;
    double v = qEnvironmentVariable("INSV360_READOUT_MS").toDouble(&ok);
    if (ok) o.readoutMs = v;
    int a = qEnvironmentVariable("INSV360_READOUT_AXIS").toInt(&ok);
    if (ok) o.readoutAxis = a;
    a = qEnvironmentVariable("INSV360_LENS_ONLY").toInt(&ok);
    if (ok) o.lensOnly = a;
    v = qEnvironmentVariable("INSV360_STITCH_DIST").toDouble(&ok);
    if (ok) o.stitchDistM = v;
    return o;
}

int estimateFrames(AVStream *s, AVFormatContext *fmt)
{
    if (s->nb_frames > 0) return int(s->nb_frames);
    double dur = s->duration != AV_NOPTS_VALUE ? s->duration * av_q2d(s->time_base) : fmt->duration / double(AV_TIME_BASE);
    return int(std::ceil(dur * frameRate(s))) + 1;
}

} // namespace

bool Exporter::concat(const QStringList &parts, const QString &output, QString *error)
{
    if (parts.isEmpty()) { *error = Language::tr("No clips to join"); return false; }
    AVFormatContext *out = nullptr;
    int r = avformat_alloc_output_context2(&out, nullptr, nullptr, output.toUtf8().constData());
    if (r < 0) { *error = Language::tr("Output: ") + averr(r); return false; }
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext *)> outGuard(out, [](AVFormatContext *c) {
        if (c && c->pb && !(c->oformat->flags & AVFMT_NOFILE)) avio_closep(&c->pb);
        avformat_free_context(c);
    });
    out->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL; // spherical boxes

    AVStream *outStream[2] = {nullptr, nullptr}; // video, audio
    int64_t lastDts[2] = {AV_NOPTS_VALUE, AV_NOPTS_VALUE};
    double offset = 0; // start of the current clip in the output, seconds
    AVPacket *pkt = av_packet_alloc();
    std::unique_ptr<AVPacket, void (*)(AVPacket *)> pktGuard(pkt, [](AVPacket *p) { av_packet_free(&p); });
    for (int n = 0; n < parts.size(); ++n) {
        AVFormatContext *in = nullptr;
        if ((r = avformat_open_input(&in, parts[n].toUtf8().constData(), nullptr, nullptr)) < 0) {
            *error = parts[n] + " : " + averr(r);
            return false;
        }
        std::unique_ptr<AVFormatContext, void (*)(AVFormatContext *)> inGuard(in, [](AVFormatContext *c) { avformat_close_input(&c); });
        if ((r = avformat_find_stream_info(in, nullptr)) < 0) { *error = parts[n] + " : " + averr(r); return false; }
        int index[2] = {av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0),
                        av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0)};
        if (index[0] < 0) { *error = parts[n] + Language::tr(": no video track"); return false; }
        if (n == 0) {
            for (int t = 0; t < 2; ++t) {
                if (index[t] < 0) continue;
                outStream[t] = avformat_new_stream(out, nullptr);
                avcodec_parameters_copy(outStream[t]->codecpar, in->streams[index[t]]->codecpar);
                outStream[t]->time_base = in->streams[index[t]]->time_base;
                outStream[t]->avg_frame_rate = in->streams[index[t]]->avg_frame_rate;
                av_dict_copy(&outStream[t]->metadata, in->streams[index[t]]->metadata, 0);
            }
            av_dict_copy(&out->metadata, in->metadata, 0);
            if (!(out->oformat->flags & AVFMT_NOFILE) && (r = avio_open(&out->pb, output.toUtf8().constData(), AVIO_FLAG_WRITE)) < 0) {
                *error = Language::tr("Writing: ") + averr(r);
                return false;
            }
            if ((r = avformat_write_header(out, nullptr)) < 0) { *error = Language::tr("Header: ") + averr(r); return false; }
        } else {
            const AVCodecParameters *a = outStream[0]->codecpar, *b = in->streams[index[0]]->codecpar;
            if (a->codec_id != b->codec_id || a->width != b->width || a->height != b->height || a->format != b->format
                || (outStream[1] != nullptr) != (index[1] >= 0)) {
                *error = parts[n] + Language::tr(": the format differs from earlier clips and they cannot be joined");
                return false;
            }
        }
        double videoEnd = 0; // length of this clip
        while ((r = av_read_frame(in, pkt)) >= 0) {
            const int t = pkt->stream_index == index[0] ? 0 : pkt->stream_index == index[1] ? 1 : -1;
            if (t < 0 || !outStream[t] || pkt->pts == AV_NOPTS_VALUE) { av_packet_unref(pkt); continue; }
            AVStream *is = in->streams[index[t]];
            const int64_t start = is->start_time == AV_NOPTS_VALUE || t == 1 ? 0 : is->start_time; // audio keeps its offset to the video
            if (t == 0) videoEnd = std::max(videoEnd, (pkt->pts - start + pkt->duration) * av_q2d(is->time_base));
            const int64_t shift = std::llround(offset / av_q2d(outStream[t]->time_base));
            pkt->pts = av_rescale_q(pkt->pts - start, is->time_base, outStream[t]->time_base) + shift;
            pkt->dts = pkt->dts == AV_NOPTS_VALUE ? pkt->pts
                                                  : av_rescale_q(pkt->dts - start, is->time_base, outStream[t]->time_base) + shift;
            if (lastDts[t] != AV_NOPTS_VALUE && pkt->dts <= lastDts[t]) { // clips overlap by a fraction of a packet
                pkt->pts += lastDts[t] + 1 - pkt->dts;
                pkt->dts = lastDts[t] + 1;
            }
            lastDts[t] = pkt->dts;
            pkt->duration = av_rescale_q(pkt->duration, is->time_base, outStream[t]->time_base);
            pkt->stream_index = outStream[t]->index;
            pkt->pos = -1;
            if ((r = av_interleaved_write_frame(out, pkt)) < 0) { *error = Language::tr("Writing: ") + averr(r); return false; }
        }
        if (r != AVERROR_EOF) { *error = parts[n] + " : " + averr(r); return false; }
        offset += videoEnd;
    }
    if ((r = av_write_trailer(out)) < 0) { *error = Language::tr("Writing: ") + averr(r); return false; }
    return true;
}

bool Exporter::writeSdkHeading(const QString &input, const QString &output, double smoothSec, QString *error)
{
    auto md = readInsvMetadata(input, error);
    if (!md) return false;
    InsvReader reader;
    if (!reader.open(input, false, error)) return false;
    Stabilizer stabilizer;
    if (!stabilizer.prepare(*md)) {
        *error = Language::tr("The file contains no usable gyroscope data");
        return false;
    }
    AVStream *video = reader.video(0);
    const auto times = frameTimes(*md, video, estimateFrames(video, reader.fmt()));
    StabSettings mode;
    mode.mode = StabMode::Lock;
    const auto fixed = stabilizer.frameRotations(times, mode);
    mode.mode = StabMode::Follow;
    mode.followSmoothSec = smoothSec;
    const auto direction = stabilizer.frameRotations(times, mode);

    QSaveFile file(output);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        *error = file.errorString();
        return false;
    }
    QTextStream text(&file);
    text.setRealNumberPrecision(13);
    text << "# image cap_deg\n";
    for (size_t i = 0; i < times.size(); ++i) {
        const Mat3 relative = fixed[i].transposed() * direction[i];
        text << qulonglong(i) << '\t' << -std::atan2(relative(0,2), relative(2,2))*180.0/M_PI << '\n';
    }
    text.flush();
    if (text.status() != QTextStream::Ok || !file.commit()) {
        *error = file.errorString();
        return false;
    }
    return true;
}

struct Previewer::Impl {
    QSurface *surface = nullptr;
    // what is open
    QString input;
    bool hw = false;
    std::optional<InsvMetadata> md;
    std::unique_ptr<InsvReader> rd;
    Stabilizer stab;
    int total = 0;
    std::vector<int64_t> ftimes;
    // stabilisation of the whole clip, for the settings it was computed with
    bool haveRots = false;
    StabSettings rotKey;
    std::vector<Mat3> rots;
    double rsReadout = -2;
    std::vector<RsPath> rsPaths;
    std::unique_ptr<StitchRenderer> renderer;
    bool gpuFrames = false;
    // position: frames are read through this window; those before `target` are skipped
    std::unique_ptr<SeamWindow> window;
    int64_t target = INT64_MIN;

    void close()
    {
        window.reset();
        renderer.reset();
        rd.reset();
        md.reset();
        input.clear();
        haveRots = false;
    }
};

Previewer::Previewer(QSurface *surface) : d(std::make_unique<Impl>()) { d->surface = surface; }
Previewer::~Previewer() = default;

// From the container: the per-frame timestamps of the Insta360 trailer are missing in some files
// (the first file of a recording the camera split in two), and its "last frame" field is unreliable.
double Exporter::duration(const QString &file)
{
    AVFormatContext *fmt = nullptr;
    if (avformat_open_input(&fmt, file.toUtf8().constData(), nullptr, nullptr) < 0) return 0;
    double seconds = 0;
    if (avformat_find_stream_info(fmt, nullptr) >= 0) {
        const int v = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (v >= 0 && fmt->streams[v]->duration > 0) seconds = fmt->streams[v]->duration * av_q2d(fmt->streams[v]->time_base);
        else if (fmt->duration > 0) seconds = double(fmt->duration) / AV_TIME_BASE;
    }
    avformat_close_input(&fmt);
    return seconds;
}

QImage Previewer::render(const ExportSettings &s, double seconds, int width, bool fast, QString *error)
{
    return renderFrame(s, seconds, width, fast, error).toImage();
}

PreviewFrame Previewer::renderFrame(const ExportSettings &s, double seconds, int width, bool fast, QString *error)
{
    if (!start(s, seconds, fast, error)) return {};
    double got = seconds;
    PreviewFrame frame = nextFrame(width, &got, error);
    if (frame.isNull() && error && error->isEmpty()) *error = Language::tr("No frame at this position");
    // a damaged part of the file is skipped by the reader: the first readable frame is not this position
    if (!frame.isNull() && got > seconds + 1) {
        if (error) *error = Language::tr("Damaged file: video cannot be read until %1:%2")
                                .arg(int(got) / 60).arg(int(got) % 60, 2, 10, QChar('0'));
        return {};
    }
    return frame;
}

QImage Previewer::next(int width, double *seconds, QString *error) { return nextFrame(width, seconds, error).toImage(); }

QImage PreviewFrame::toImage() const
{
    if (isNull()) return {};
    QImage img(width, height, QImage::Format_RGB888);
    const size_t plane = size_t(width) * height;
    for (int y = 0; y < height; ++y) {
        const uint8_t *Y = planes->data() + size_t(y) * width;
        const uint8_t *U = Y + plane;
        const uint8_t *V = U + plane;
        uint8_t *line = img.scanLine(y);
        for (int x = 0; x < width; ++x) {
            double yy = (Y[x] - 16) * (255.0 / 219.0), u = (U[x] - 128) * (255.0 / 224.0), v = (V[x] - 128) * (255.0 / 224.0);
            auto c = [](double x) { return uint8_t(std::clamp(x + 0.5, 0.0, 255.0)); };
            line[3 * x] = c(yy + 1.5748 * v);
            line[3 * x + 1] = c(yy - 0.1873 * u - 0.4681 * v);
            line[3 * x + 2] = c(yy + 1.8556 * u);
        }
    }
    return img;
}

bool Previewer::start(const ExportSettings &s, double seconds, bool fast, QString *error)
{
    d->window.reset();
    if (!d->rd || d->input != s.input || d->hw != s.hwDecode) {
        d->close();
        d->md = readInsvMetadata(s.input, error);
        if (!d->md) return false;
        d->rd = std::make_unique<InsvReader>();
        if (!d->rd->open(s.input, s.hwDecode, error)) { d->close(); return false; }
        d->stab = Stabilizer();
        d->stab.prepare(*d->md);
        d->total = estimateFrames(d->rd->video(0), d->rd->fmt());
        d->ftimes = frameTimes(*d->md, d->rd->video(0), d->total);
        d->renderer = std::make_unique<StitchRenderer>();
        if (!d->renderer->init(d->surface, error)) { d->close(); return false; }
        d->renderer->setCalibration(*d->md, d->rd->video(0)->codecpar->width, d->rd->video(0)->codecpar->height);
        d->gpuFrames = d->rd->usingHw() && qEnvironmentVariable("INSV360_GPU_FRAMES", "1") != "0"
                       && d->renderer->canTakeGpuFrames(d->rd->hwDevice());
        d->input = s.input;
        d->hw = s.hwDecode;
    }
    InsvReader &rd = *d->rd;
    StitchRenderer &r = *d->renderer;
    const StabSettings &k = d->rotKey;
    if (!d->haveRots || k.mode != s.stab.mode || k.followSmoothSec != s.stab.followSmoothSec
        || k.yawOffsetDeg != s.stab.yawOffsetDeg || k.pitchOffsetDeg != s.stab.pitchOffsetDeg
        || k.rollOffsetDeg != s.stab.rollOffsetDeg || k.timeOffsetMs != s.stab.timeOffsetMs) {
        d->rots = d->stab.frameRotations(d->ftimes, s.stab);
        d->rotKey = s.stab;
        d->haveRots = true;
        d->rsReadout = -2;
    }
    const StitchOptions so = resolveStitch(s.stitch, rd.video(0), *d->md);
    if (d->rsReadout != so.readoutMs) {
        d->rsPaths = d->stab.frameRsPaths(d->ftimes, so.readoutMs * 1e-3, s.stab);
        d->rsReadout = so.readoutMs;
    }
    r.setOptions(so);
    if (QString aiErr; so.aiFlow && !r.aiFlowReady(&aiErr) && !aiErr.isEmpty()) qWarning("%s", qPrintable(aiErr));
    r.resetTemporal(); // a preview or a playback starts like the first frame of an export
    rd.keepOnGpu(d->gpuFrames && !so.matchExposure);

    AVStream *video = rd.video(0);
    const double fps = std::max(1., av_q2d(av_guess_frame_rate(rd.fmt(), video, nullptr)));
    const double from = std::max(0., seconds - r.flowWindowRadius()/fps);
    if (!rd.seek(fast ? seconds : from, !fast)) {
        if (error) *error = Language::tr("Could not seek to the requested position");
        d->close();
        return false;
    }
    // fast: no frame is skipped, the first one returned is the key frame before `seconds`
    d->target = fast ? INT64_MIN : (video->start_time == AV_NOPTS_VALUE ? 0 : video->start_time)
                                   + int64_t(seconds / av_q2d(video->time_base));
    InsvReader *reader = d->rd.get();
    d->window = std::make_unique<SeamWindow>(rd, [reader](FramePtr &x, FramePtr &y, QString *e) { return reader->nextPair(x, y, e); },
                                             r, d->rots, d->rsPaths);
    return true;
}

PreviewFrame Previewer::nextFrame(int width, double *seconds, QString *error)
{
    if (!d->window) {
        if (error) *error = Language::tr("Preview position not set");
        return {};
    }
    AVStream *video = d->rd->video(0);
    FramePtr a, b;
    StitchRenderer::Flow field;
    do {
        const int status = d->window->next(a, b, field, error);
        if (status != 1) {
            d->window.reset();
            if (status < 0) d->close(); // reopen the file next time
            return {};
        }
    } while (a->pts != AV_NOPTS_VALUE && a->pts < d->target);
    d->target = INT64_MIN; // the following frames come one after the other
    const int index = std::clamp(frameIndex(video, a->pts), 0, d->total - 1);
    if (seconds)
        *seconds = (a->pts - (video->start_time == AV_NOPTS_VALUE ? 0 : video->start_time)) * av_q2d(video->time_base);
    FramePtr out(av_frame_alloc());
    out->format = AV_PIX_FMT_YUV444P;
    out->width = qEnvironmentVariableIntValue("INSV360_PREVIEW_W") > 0 ? qEnvironmentVariableIntValue("INSV360_PREVIEW_W") & ~1 : width & ~1;
    out->height = out->width / 2;
    av_frame_get_buffer(out.get(), 64);
    if (!d->renderer->render(a.get(), b.get(), d->rots[index], d->rsPaths[index], out.get(), error, field.empty() ? nullptr : &field)) {
        d->close();
        return {};
    }

    PreviewFrame frame;
    frame.width = out->width;
    frame.height = out->height;
    auto pixels = std::make_shared<std::vector<uint8_t>>(size_t(3) * out->width * out->height);
    for (int p = 0; p < 3; ++p)
        for (int y = 0; y < out->height; ++y)
            memcpy(pixels->data() + (size_t(p) * out->height + y) * out->width, out->data[p] + y * out->linesize[p], size_t(out->width));
    frame.planes = std::move(pixels);
    return frame;
}

QImage Exporter::preview(QSurface *surface, const ExportSettings &s, double seconds, int width, QString *error)
{
    Previewer previewer(surface);
    // debug: INSV360_PREVIEW_FIRST=t renders another time first, in the same session
    if (const QString first = qEnvironmentVariable("INSV360_PREVIEW_FIRST"); !first.isEmpty()) {
        QElapsedTimer clock;
        clock.start();
        previewer.render(s, first.toDouble(), width, false, error);
        const qint64 cold = clock.restart();
        previewer.render(s, seconds, width, true, error);
        const qint64 quick = clock.restart();
        const QImage image = previewer.render(s, seconds, width, false, error);
        const qint64 exact = clock.restart();
        int played = 0; // playback: 150 frames at the width used on screen
        if (previewer.start(s, seconds, false, error))
            while (played < 150 && !previewer.nextFrame(1280, nullptr, error).isNull()) ++played;
        const double flat = played * 1000.0 / std::max<qint64>(1, clock.restart());
        played = 0; // and at the width used for the reframed view
        if (previewer.start(s, seconds, false, error))
            while (played < 150 && !previewer.nextFrame(3840, nullptr, error).isNull()) ++played;
        fprintf(stderr, "aperçu : première image %lld ms, image clé %lld ms, image exacte %lld ms, lecture %.1f im/s (1280), %.1f im/s (3840)\n",
                cold, quick, exact, flat, played * 1000.0 / std::max<qint64>(1, clock.elapsed()));
        return image;
    }
    return previewer.render(s, seconds, width, false, error);
}

bool Exporter::run(const ExportSettings &s, QString *error)
{
    m_cancel = false;
    auto md = readInsvMetadata(s.input, error);
    if (!md) return false;
    emit log(QStringLiteral("%1 (%2), firmware %3").arg(md->camera, md->serial, md->firmware));

    InsvReader rd;
    if (!rd.open(s.input, s.hwDecode, error)) return false;
    emit log(rd.usingHw() ? Language::tr("Hardware decoding (NVDEC/CUDA)") : Language::tr("Software decoding"));

    Stabilizer stab;
    const bool haveImu = stab.prepare(*md);
    if (!haveImu && s.stab.mode != StabMode::Off) emit log(Language::tr("No usable gyroscope data: stabilization disabled"));
    AVStream *vin = rd.video(0);
    const int total = estimateFrames(vin, rd.fmt());
    const auto ftimes = frameTimes(*md, vin, total);
    const auto rots = stab.frameRotations(ftimes, s.stab);
    if (const QString f = qEnvironmentVariable("INSV360_DUMPVIEW"); !f.isEmpty()) { // debug: 9 doubles per frame
        QFile file(f);
        if (file.open(QIODevice::WriteOnly))
            for (const Mat3 &m : rots) file.write(reinterpret_cast<const char *>(m.m), sizeof m.m);
    }
    const StitchOptions stitchOpt = resolveStitch(s.stitch, vin, *md);
    const auto rsPaths = stab.frameRsPaths(ftimes, stitchOpt.readoutMs * 1e-3, s.stab);

    const int lensW = vin->codecpar->width;
    int outW = s.width > 0 ? s.width : 2 * lensW;
    outW &= ~3;
    const int outH = outW / 2;

    // ---- output
    AVFormatContext *ofmt = nullptr;
    int r = avformat_alloc_output_context2(&ofmt, nullptr, isProRes(s.codec) ? "mov" : "mp4",
                                           s.output.toUtf8().constData());
    if (r < 0) { *error = Language::tr("Output: ") + averr(r); return false; }
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext *)> ofmtGuard(ofmt, [](AVFormatContext *c) {
        if (c && !(c->oformat->flags & AVFMT_NOFILE)) avio_closep(&c->pb);
        avformat_free_context(c);
    });
    ofmt->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL; // needed for sv3d/st3d boxes

    const AVCodec *enc = nullptr;
    AVPixelFormat encFmt;    // format the encoder receives
    AVPixelFormat renderFmt; // format the renderer writes (converted to encFmt if they differ)
    const bool tenBit = !isProRes(s.codec) && s.bitDepth >= 10;
    if (!isProRes(s.codec)) {
        const bool hevc = s.codec == OutCodec::HEVC;
        enc = avcodec_find_encoder_by_name(hevc ? "hevc_nvenc" : "h264_nvenc");
        // NVENC has no 10-bit H.264, and its H.264 is limited to 4096 px wide
        if (!hevc && (tenBit || outW > 4096)) enc = nullptr;
        if (!enc) enc = avcodec_find_encoder_by_name(hevc ? "libx265" : "libx264");
        const bool nvenc = enc && QString(enc->name).endsWith("_nvenc");
        renderFmt = tenBit ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
        encFmt = tenBit && nvenc ? AV_PIX_FMT_P010LE : renderFmt;
    } else {
        enc = avcodec_find_encoder_by_name(s.proresKs ? "prores_ks" : "prores_aw");
        if (!enc) enc = avcodec_find_encoder_by_name("prores_ks");
        encFmt = renderFmt = AV_PIX_FMT_YUV422P10LE;
    }
    if (!enc) { *error = Language::tr("Encoder not found"); return false; }

    std::unique_ptr<AVCodecContext, void (*)(AVCodecContext *)> ec(avcodec_alloc_context3(enc),
                                                                     [](AVCodecContext *c) { avcodec_free_context(&c); });
    ec->width = outW;
    ec->height = outH;
    ec->pix_fmt = encFmt;
    const AVRational srcRate = vin->avg_frame_rate.num ? vin->avg_frame_rate : vin->r_frame_rate;
    const bool cfr = s.fps > 0;
    AVRational outRate = srcRate;
    if (cfr) {
        // 23.976 / 29.97 / 59.94 as NTSC fractions
        const double ntsc = s.fps * 1.001;
        outRate = std::abs(ntsc - std::round(ntsc)) < 0.01 && std::abs(s.fps - std::round(s.fps)) > 0.01
                      ? AVRational{int(std::lround(ntsc)) * 1000, 1001}
                      : av_d2q(s.fps, 100000);
    }
    ec->time_base = cfr ? av_inv_q(outRate) : vin->time_base;
    ec->framerate = outRate;
    ec->sample_aspect_ratio = {1, 1};
    ec->color_range = AVCOL_RANGE_MPEG;
    ec->color_primaries = AVCOL_PRI_BT709;
    ec->color_trc = AVCOL_TRC_BT709;
    ec->colorspace = AVCOL_SPC_BT709;
    ec->thread_count = 0;
    if (ofmt->oformat->flags & AVFMT_GLOBALHEADER) ec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    AVDictionary *opts = nullptr;
    if (!isProRes(s.codec)) {
        ec->bit_rate = int64_t(s.hevcBitrateMbps) * 1000000;
        ec->rc_max_rate = ec->bit_rate * 3 / 2;
        ec->rc_buffer_size = int(ec->bit_rate * 2);
        ec->gop_size = int(std::lround(av_q2d(outRate)));
        ec->max_b_frames = 0;
        if (s.codec == OutCodec::H264 && QString(enc->name) == "libx264" && tenBit) av_dict_set(&opts, "profile", "high10", 0);
        if (s.codec == OutCodec::HEVC && tenBit) av_dict_set(&opts, "profile", "main10", 0);
        if (QString(enc->name).endsWith("_nvenc")) {
            av_dict_set(&opts, "preset", "p5", 0);
            av_dict_set(&opts, "tune", "hq", 0);
            av_dict_set(&opts, "rc", "vbr", 0);
        } else {
            av_dict_set(&opts, "preset", "medium", 0);
        }
    } else {
        const char *profile = s.codec == OutCodec::ProResProxy ? "proxy"
                              : s.codec == OutCodec::ProResLT  ? "lt"
                              : s.codec == OutCodec::ProRes422 ? "standard" : "hq";
        if (QString(enc->name) == "prores_ks") {
            av_dict_set(&opts, "profile", profile, 0);
        } else {
            ec->profile = s.codec == OutCodec::ProResProxy ? AV_PROFILE_PRORES_PROXY
                          : s.codec == OutCodec::ProResLT  ? AV_PROFILE_PRORES_LT
                          : s.codec == OutCodec::ProRes422 ? AV_PROFILE_PRORES_STANDARD : AV_PROFILE_PRORES_HQ;
        }
        av_dict_set(&opts, "vendor", "apl0", 0);
    }
    if ((r = avcodec_open2(ec.get(), enc, &opts)) < 0) {
        av_dict_free(&opts);
        *error = Language::tr("Encoder %1: %2").arg(enc->name, averr(r));
        return false;
    }
    av_dict_free(&opts);
    emit log(Language::tr("Encoder: %1, %2x%3, %4 fps%5").arg(enc->name).arg(outW).arg(outH)
                 .arg(av_q2d(outRate), 0, 'f', 3).arg(cfr ? Language::tr(" (constant)") : ""));

    AVStream *vout = avformat_new_stream(ofmt, nullptr);
    avcodec_parameters_from_context(vout->codecpar, ec.get());
    vout->time_base = ec->time_base;
    vout->avg_frame_rate = ec->framerate;
    if (s.codec == OutCodec::HEVC) vout->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
    if (s.codec == OutCodec::H264) vout->codecpar->codec_tag = MKTAG('a', 'v', 'c', '1');
    {
        size_t sz = 0;
        AVSphericalMapping *sph = av_spherical_alloc(&sz);
        sph->projection = AV_SPHERICAL_EQUIRECTANGULAR;
        if (!av_packet_side_data_add(&vout->codecpar->coded_side_data, &vout->codecpar->nb_coded_side_data,
                                     AV_PKT_DATA_SPHERICAL, sph, sz, 0))
            av_free(sph);
    }
    av_dict_set(&vout->metadata, "handler_name", "VideoHandler", 0);
    av_dict_set(&ofmt->metadata, "comment", "Stitched by insv360", 0);
    av_dict_copy(&ofmt->metadata, rd.fmt()->metadata, AV_DICT_DONT_OVERWRITE);

    AVStream *ain = s.audio == AudioMode::None ? nullptr : rd.audio();
    AVStream *aout = nullptr;
    AudioTranscoder atc;
    if (ain) {
        aout = avformat_new_stream(ofmt, nullptr);
        if (s.audio == AudioMode::Aac128) {
            if (!atc.open(ain, aout, ofmt, error)) return false;
        } else {
            avcodec_parameters_copy(aout->codecpar, ain->codecpar);
            aout->codecpar->codec_tag = 0;
            aout->time_base = ain->time_base;
        }
    }

    if (!(ofmt->oformat->flags & AVFMT_NOFILE)) {
        if ((r = avio_open(&ofmt->pb, s.output.toUtf8().constData(), AVIO_FLAG_WRITE)) < 0) {
            *error = Language::tr("Writing: ") + averr(r);
            return false;
        }
    }
    if ((r = avformat_write_header(ofmt, nullptr)) < 0) { *error = Language::tr("Header: ") + averr(r); return false; }

    const int64_t vstart = vin->start_time == AV_NOPTS_VALUE ? 0 : vin->start_time;
    const int64_t astart = ain && ain->start_time != AV_NOPTS_VALUE ? ain->start_time : 0;

    // In / out markers, snapped to source frames: frames [firstFrame, lastFrame) are exported and
    // the output starts at time 0. The stabilisation is still computed on the whole clip.
    const double srcFps = frameRate(vin);
    const int firstFrame = std::clamp(int(std::llround(std::max(0.0, s.startSec) * srcFps)), 0, std::max(0, total - 1));
    const int lastFrame = s.endSec > s.startSec ? std::max(firstFrame + 1, int(std::llround(s.endSec * srcFps))) : -1;
    const int partTotal = std::max(1, (lastFrame < 0 ? total : std::min(lastFrame, total)) - firstFrame);
    const int64_t aFirst = ain ? std::llround(firstFrame / srcFps / av_q2d(ain->time_base)) : 0;
    const int64_t aLast = ain && lastFrame >= 0 ? std::llround(lastFrame / srcFps / av_q2d(ain->time_base)) : -1;
    if (firstFrame > 0 || lastFrame >= 0)
        emit log(Language::tr("Clip: frames %1 to %2 (%3 s to %4 s)").arg(firstFrame).arg(firstFrame + partTotal - 1)
                     .arg(firstFrame / srcFps, 0, 'f', 2).arg((firstFrame + partTotal) / srcFps, 0, 'f', 2));

    // The muxer is fed from two threads (audio: reader, video: encoder).
    std::mutex muxMutex;
    QString muxErr;
    auto writeAudio = [&](AVPacket *c) {
        c->stream_index = aout->index;
        c->pos = -1;
        std::lock_guard lk(muxMutex);
        int e = av_interleaved_write_frame(ofmt, c);
        if (e < 0 && muxErr.isEmpty()) muxErr = Language::tr("Audio: ") + averr(e);
    };
    if (atc.active())
        atc.write = [&](AVPacket *c) {
            av_packet_rescale_ts(c, atc.timeBase(), aout->time_base);
            writeAudio(c);
        };
    rd.onAudio = [&](AVPacket *p) {
        if (!aout) return;
        if (p->pts != AV_NOPTS_VALUE) { // outside the in / out markers
            if (p->pts - astart < aFirst) return;
            if (aLast >= 0 && p->pts - astart >= aLast) return;
        }
        if (atc.active()) { atc.feed(p, astart + aFirst); return; }
        AVPacket *c = av_packet_clone(p);
        if (c->pts != AV_NOPTS_VALUE) c->pts -= astart + aFirst;
        if (c->dts != AV_NOPTS_VALUE) c->dts -= astart + aFirst;
        av_packet_rescale_ts(c, ain->time_base, aout->time_base);
        c->stream_index = aout->index;
        c->pos = -1;
        std::lock_guard lk(muxMutex);
        int e = av_interleaved_write_frame(ofmt, c);
        if (e < 0 && muxErr.isEmpty()) muxErr = Language::tr("Audio: ") + averr(e);
        av_packet_free(&c);
    };

    // ---- encoder thread: bounded queue of rendered frames, nullptr = flush
    std::mutex qMutex;
    std::condition_variable qCv;
    std::deque<FramePtr> queue;
    constexpr size_t kMaxQueued = 4;
    std::atomic<bool> encFailed{false};
    QString encErr;
    std::thread encThread([&] {
        AVPacket *p = av_packet_alloc();
        auto drain = [&]() -> bool {
            for (;;) {
                int e = avcodec_receive_packet(ec.get(), p);
                if (e == AVERROR(EAGAIN) || e == AVERROR_EOF) return true;
                if (e < 0) { encErr = Language::tr("Encoding: ") + averr(e); return false; }
                av_packet_rescale_ts(p, ec->time_base, vout->time_base);
                p->stream_index = vout->index;
                std::lock_guard lk(muxMutex);
                e = av_interleaved_write_frame(ofmt, p);
                if (e < 0) { encErr = Language::tr("Writing: ") + averr(e); return false; }
            }
        };
        for (;;) {
            FramePtr f;
            {
                std::unique_lock lk(qMutex);
                qCv.wait(lk, [&] { return !queue.empty(); });
                f = std::move(queue.front());
                queue.pop_front();
            }
            qCv.notify_all();
            const bool flush = !f;
            if (f && f->format != encFmt) f = toP010(f.get());
            int e = avcodec_send_frame(ec.get(), f.get());
            if (e < 0 && e != AVERROR_EOF) { encErr = Language::tr("Encoding: ") + averr(e); encFailed = true; break; }
            if (!drain()) { encFailed = true; break; }
            if (flush) break;
        }
        av_packet_free(&p);
        // keep the producer from blocking forever after a failure
        std::lock_guard lk(qMutex);
        queue.clear();
        qCv.notify_all();
    });
    auto push = [&](FramePtr f) {
        std::unique_lock lk(qMutex);
        qCv.wait(lk, [&] { return queue.size() < kMaxQueued || encFailed; });
        if (encFailed) return;
        queue.push_back(std::move(f));
        lk.unlock();
        qCv.notify_all();
    };

    StitchRenderer renderer;
    bool ok = renderer.init(m_surface, error);
    renderer.setCalibration(*md, lensW, vin->codecpar->height);
    renderer.setOptions(stitchOpt);
    if (QString aiErr; ok && stitchOpt.aiFlow && !renderer.aiFlowReady(&aiErr)) qWarning("%s", qPrintable(aiErr));
    // Decoded frames go from NVDEC to the renderer on the GPU when both can share them. Not with
    // the exposure match, which reads the frames on the CPU. INSV360_GPU_FRAMES=0: debug.
    if (ok && rd.usingHw() && !stitchOpt.matchExposure && qEnvironmentVariable("INSV360_GPU_FRAMES", "1") != "0"
        && renderer.canTakeGpuFrames(rd.hwDevice())) {
        rd.keepOnGpu(true);
        emit log(Language::tr("Decoded frames kept on the GPU"));
    }

    QElapsedTimer timer;
    timer.start();
    const bool prof = qEnvironmentVariableIsSet("INSV360_PROFILE");
    qint64 tDec = 0, tRen = 0, tWait = 0;
    QElapsedTimer pt;
    int done = 0;
    int64_t nextOut = 0; // next output frame index (constant frame rate)
    int64_t cfrBase = AV_NOPTS_VALUE;
    // debug: export only a section (INSV360_START_S seconds, INSV360_MAX_FRAMES frames)
    // The seam (flow, fusion, adaptive blend) is smoothed over time: the frames of the second
    // before the in marker are rendered too, without being written, so that a part does not
    // start from scratch.
    const int warmUp = std::min(firstFrame, qEnvironmentVariable("INSV360_WARMUP", "30").toInt());
    if (firstFrame > 0) {
        if (!rd.seek(std::max(0.0, (firstFrame - warmUp - 0.5) / srcFps))) { *error = Language::tr("Could not seek to the in point"); ok = false; }
    } else if (const double st = qEnvironmentVariable("INSV360_START_S").toDouble(); st > 0) rd.seek(st);
    int64_t partStart = AV_NOPTS_VALUE; // timestamp of the first exported frame
    const int maxFrames = qEnvironmentVariableIntValue("INSV360_MAX_FRAMES");
    PairQueue decoded(rd, 4);
    if (ok) decoded.start();
    SeamWindow window(rd, [&](FramePtr &x, FramePtr &y, QString *e) { return decoded.next(x, y, e); }, renderer, rots, rsPaths);
    StitchRenderer::Flow field;
    while (ok) {
        if (m_cancel) { *error = Language::tr("Cancelled"); ok = false; break; }
        if (maxFrames > 0 && done >= maxFrames) break;
        FramePtr a, b;
        pt.start();
        r = window.next(a, b, field, error);
        tDec += pt.nsecsElapsed();
        if (r < 0) { ok = false; break; }
        if (r == 0) break;
        {
            std::lock_guard lk(muxMutex);
            if (!muxErr.isEmpty()) { *error = muxErr; ok = false; break; }
        }
        if (encFailed) { ok = false; break; }

        const int k = std::clamp(frameIndex(vin, a->pts), 0, int(rots.size()) - 1);
        if (k < firstFrame - warmUp) continue;
        if (lastFrame >= 0 && k >= lastFrame) break;
        if (partStart == AV_NOPTS_VALUE && k >= firstFrame) partStart = firstFrame > 0 ? a->pts : vstart;
        FramePtr out(av_frame_alloc());
        out->format = renderFmt;
        out->width = outW;
        out->height = outH;
        out->color_range = AVCOL_RANGE_MPEG;
        out->colorspace = AVCOL_SPC_BT709;
        out->color_primaries = AVCOL_PRI_BT709;
        out->color_trc = AVCOL_TRC_BT709;
        if (av_frame_get_buffer(out.get(), 64) < 0) { *error = Language::tr("Out of memory"); ok = false; break; }
        pt.start();
        if (!renderer.render(a.get(), b.get(), rots[k], rsPaths[k], out.get(), error, field.empty() ? nullptr : &field)) { ok = false; break; }
        if (k < firstFrame) continue; // warm-up frame
        tRen += pt.nsecsElapsed();
        pt.start();
        if (!cfr) {
            out->pts = a->pts - partStart;
            push(std::move(out));
        } else {
            // constant frame rate: each output frame j (time j / rate) takes the nearest source frame
            if (cfrBase == AV_NOPTS_VALUE) cfrBase = a->pts; // output starts at the first exported frame
            const double ts = (a->pts - cfrBase) * av_q2d(vin->time_base);
            const double half = 0.5 / av_q2d(srcRate);
            std::vector<int64_t> js;
            while (nextOut * av_q2d(ec->time_base) < ts + half) js.push_back(nextOut++);
            for (size_t i = 0; i < js.size(); ++i) {
                FramePtr o(i + 1 < js.size() ? av_frame_clone(out.get()) : out.release());
                o->pts = js[i];
                push(std::move(o));
            }
        }
        tWait += pt.nsecsElapsed();
        ++done;
        if (prof && done % 100 == 0)
            emit log(Language::tr("\n[profile] decode %1 ms, render %2 ms, encoder wait %3 ms per frame")
                         .arg(tDec / 1e6 / done, 0, 'f', 1).arg(tRen / 1e6 / done, 0, 'f', 1).arg(tWait / 1e6 / done, 0, 'f', 1));
        if (done % 5 == 0 || done == partTotal)
            emit progress(done, partTotal, done / std::max(0.001, timer.elapsed() / 1000.0));
    }

    decoded.stop(); // no more audio from the reader thread
    // flush (also on error, so that the encoder thread terminates)
    {
        std::lock_guard lk(qMutex);
        queue.push_back(nullptr);
    }
    qCv.notify_all();
    encThread.join();
    if (ok && encFailed) { *error = encErr; ok = false; }

    atc.flush(); // the encoder thread has finished: only this thread writes now
    av_write_trailer(ofmt);
    if (ok) {
        emit progress(partTotal, partTotal, done / std::max(0.001, timer.elapsed() / 1000.0));
        emit log(Language::tr("Finished: %1 frames in %2 s").arg(done).arg(timer.elapsed() / 1000.0, 0, 'f', 1));
        if (rd.damaged())
            emit log(Language::tr("⚠ Damaged source file: skipped %1 unreadable video packets (the picture freezes at those points)").arg(rd.damaged()));
    }
    return ok;
}
