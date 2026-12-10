#include "Language.h"
#include "AudioPreview.h"

#include <QAudioFormat>
#include <QAudioSink>
#include <QByteArray>
#include <QIODevice>
#include <QMediaDevices>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <functional>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

// Lives in the sound thread: reads and decodes the audio track of the .insv (the video packets
// are skipped by the demuxer), converts it to what the output device takes, and keeps the
// device's buffer filled.
class AudioPreview::Worker : public QObject {
public:
    std::function<void(const QString &)> onError;

    ~Worker() override { stop(); closeFile(); }

    void play(const QString &file, double seconds)
    {
        stop();
        QString error;
        if (!openFile(file, &error) || !startSink(&error) || !seek(seconds, &error)) {
            stop();
            if (onError && error != m_lastError) onError(error); // (once, not at each resynchronisation)
            m_lastError = error;
            return;
        }
        m_lastError.clear();
        if (!m_timer) {
            m_timer = new QTimer(this);
            m_timer->setInterval(10);
            connect(m_timer, &QTimer::timeout, this, [this] { feed(); });
        }
        feed();
        m_timer->start();
    }

    void stop()
    {
        if (m_timer) m_timer->stop();
        if (m_sink) {
            m_sink->stop();
            delete m_sink;
            m_sink = nullptr;
        }
        m_out = nullptr;
        m_pending.clear();
        m_pendingPos = 0;
        swr_free(&m_swr);
    }

private:
    bool openFile(const QString &file, QString *error)
    {
        if (m_fmt && file == m_file) return true;
        closeFile();
        if (avformat_open_input(&m_fmt, file.toUtf8().constData(), nullptr, nullptr) < 0 || avformat_find_stream_info(m_fmt, nullptr) < 0) {
            *error = Language::tr("Could not read file");
            closeFile();
            return false;
        }
        m_stream = av_find_best_stream(m_fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (m_stream < 0) {
            *error = Language::tr("No audio track in this file");
            closeFile();
            return false;
        }
        // clip time 0 is the start of the video
        m_videoStart = 0;
        if (const int v = av_find_best_stream(m_fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0); v >= 0 && m_fmt->streams[v]->start_time != AV_NOPTS_VALUE)
            m_videoStart = m_fmt->streams[v]->start_time * av_q2d(m_fmt->streams[v]->time_base);
        for (unsigned i = 0; i < m_fmt->nb_streams; ++i)
            if (int(i) != m_stream) m_fmt->streams[i]->discard = AVDISCARD_ALL;
        const AVStream *st = m_fmt->streams[m_stream];
        const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
        m_dec = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!m_dec || avcodec_parameters_to_context(m_dec, st->codecpar) < 0 || avcodec_open2(m_dec, codec, nullptr) < 0) {
            *error = Language::tr("Audio decoder not found");
            closeFile();
            return false;
        }
        m_pkt = av_packet_alloc();
        m_frame = av_frame_alloc();
        m_file = file;
        return true;
    }

    void closeFile()
    {
        av_packet_free(&m_pkt);
        av_frame_free(&m_frame);
        avcodec_free_context(&m_dec);
        if (m_fmt) avformat_close_input(&m_fmt);
        m_file.clear();
        m_stream = -1;
    }

    bool startSink(QString *error)
    {
        const QAudioDevice device = QMediaDevices::defaultAudioOutput();
        if (device.isNull()) { *error = Language::tr("No audio output device"); return false; }
        m_format = QAudioFormat();
        m_format.setSampleRate(m_dec->sample_rate);
        m_format.setChannelCount(2);
        m_format.setSampleFormat(QAudioFormat::Int16);
        if (!device.isFormatSupported(m_format)) m_format = device.preferredFormat();
        switch (m_format.sampleFormat()) {
        case QAudioFormat::UInt8: m_avFormat = AV_SAMPLE_FMT_U8; break;
        case QAudioFormat::Int16: m_avFormat = AV_SAMPLE_FMT_S16; break;
        case QAudioFormat::Int32: m_avFormat = AV_SAMPLE_FMT_S32; break;
        case QAudioFormat::Float: m_avFormat = AV_SAMPLE_FMT_FLT; break;
        default: *error = Language::tr("Unsupported audio output format"); return false;
        }
        AVChannelLayout layout;
        av_channel_layout_default(&layout, m_format.channelCount());
        const int r = swr_alloc_set_opts2(&m_swr, &layout, m_avFormat, m_format.sampleRate(),
                                          &m_dec->ch_layout, m_dec->sample_fmt, m_dec->sample_rate, 0, nullptr);
        av_channel_layout_uninit(&layout);
        if (r < 0 || swr_init(m_swr) < 0) { *error = Language::tr("Audio conversion failed"); return false; }
        m_sink = new QAudioSink(device, m_format, this);
        m_sink->setBufferSize(m_format.bytesForDuration(100000)); // 0.1 s: a short delay to the picture
        m_out = m_sink->start();
        if (!m_out) { *error = Language::tr("Could not open audio output"); return false; }
        return true;
    }

    bool seek(double seconds, QString *error)
    {
        const AVStream *st = m_fmt->streams[m_stream];
        m_from = seconds + m_videoStart;
        if (av_seek_frame(m_fmt, m_stream, int64_t(m_from / av_q2d(st->time_base)), AVSEEK_FLAG_BACKWARD) < 0) {
            *error = Language::tr("Could not seek in audio track");
            return false;
        }
        avcodec_flush_buffers(m_dec);
        m_end = false;
        return true;
    }

    // next decoded frame -> m_pending, in the format of the device; false at the end of the track
    bool decode()
    {
        const AVStream *st = m_fmt->streams[m_stream];
        while (!m_end) {
            int r = avcodec_receive_frame(m_dec, m_frame);
            if (r == AVERROR(EAGAIN)) {
                r = av_read_frame(m_fmt, m_pkt);
                if (r < 0) { avcodec_send_packet(m_dec, nullptr); continue; }
                if (m_pkt->stream_index == m_stream) avcodec_send_packet(m_dec, m_pkt);
                av_packet_unref(m_pkt);
                continue;
            }
            if (r < 0) { m_end = true; break; }
            const int frameBytes = m_format.bytesPerFrame();
            const int room = swr_get_out_samples(m_swr, m_frame->nb_samples);
            m_pending.resize(qsizetype(room) * frameBytes);
            uint8_t *out[1] = {reinterpret_cast<uint8_t *>(m_pending.data())};
            const int got = swr_convert(m_swr, out, room, const_cast<const uint8_t **>(m_frame->extended_data), m_frame->nb_samples);
            int skip = 0; // after a seek: what comes before the position asked is dropped
            if (m_from >= 0 && m_frame->pts != AV_NOPTS_VALUE) {
                const double at = m_frame->pts * av_q2d(st->time_base);
                skip = std::clamp(int((m_from - at) * m_format.sampleRate()), 0, std::max(0, got));
                if (skip < got) m_from = -1;
            }
            av_frame_unref(m_frame);
            if (got <= skip) continue;
            m_pending.resize(qsizetype(got) * frameBytes);
            m_pendingPos = qsizetype(skip) * frameBytes;
            return true;
        }
        return false;
    }

    void feed()
    {
        while (m_out && m_sink) {
            if (m_pendingPos >= m_pending.size() && !decode()) { m_timer->stop(); return; }
            const qint64 room = m_sink->bytesFree() / m_format.bytesPerFrame() * m_format.bytesPerFrame();
            if (room <= 0) return;
            const qint64 n = m_out->write(m_pending.constData() + m_pendingPos, std::min<qint64>(room, m_pending.size() - m_pendingPos));
            if (n <= 0) return;
            m_pendingPos += n;
        }
    }

    QString m_file, m_lastError;
    AVFormatContext *m_fmt = nullptr;
    AVCodecContext *m_dec = nullptr;
    AVPacket *m_pkt = nullptr;
    AVFrame *m_frame = nullptr;
    SwrContext *m_swr = nullptr;
    int m_stream = -1;
    double m_videoStart = 0;
    double m_from = -1; // file time to start from after a seek, < 0: reached
    bool m_end = false;
    QAudioFormat m_format;
    AVSampleFormat m_avFormat = AV_SAMPLE_FMT_S16;
    QAudioSink *m_sink = nullptr;
    QIODevice *m_out = nullptr;
    QTimer *m_timer = nullptr;
    QByteArray m_pending;
    qsizetype m_pendingPos = 0;
};

AudioPreview::AudioPreview(QObject *parent) : QObject(parent), m_thread(new QThread(this)), m_worker(new Worker)
{
    m_worker->onError = [this](const QString &message) {
        QMetaObject::invokeMethod(this, [this, message] { emit failed(message); }, Qt::QueuedConnection);
    };
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread->start();
}

AudioPreview::~AudioPreview()
{
    m_thread->quit();
    m_thread->wait();
}

void AudioPreview::play(const QString &file, double seconds)
{
    if (m_muted) return;
    QMetaObject::invokeMethod(m_worker, [w = m_worker, file, seconds] { w->play(file, seconds); }, Qt::QueuedConnection);
}

void AudioPreview::stop()
{
    QMetaObject::invokeMethod(m_worker, [w = m_worker] { w->stop(); }, Qt::QueuedConnection);
}

void AudioPreview::setMuted(bool muted)
{
    m_muted = muted;
    if (muted) stop();
}
