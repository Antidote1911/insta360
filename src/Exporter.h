#pragma once

#include "InsvMetadata.h"
#include "Stabilizer.h"
#include "StitchRenderer.h"

#include <QImage>
#include <QObject>
#include <QString>
#include <QStringList>
#include <atomic>
#include <memory>
#include <vector>

class QSurface;

enum class OutCodec { ProResProxy, ProResLT, ProRes422, ProResHQ, HEVC, H264 };

inline bool isProRes(OutCodec c) { return c != OutCodec::HEVC && c != OutCodec::H264; }

// audio track: copied as is, or re-encoded like Insta360 Studio (AAC-LC 128 kb/s)
enum class AudioMode { Copy, Aac128, None };

struct ExportSettings {
    QString input;
    QString output;
    int width = 0;            // 0 = match source (2 x lens width)
    OutCodec codec = OutCodec::ProResLT;
    int hevcBitrateMbps = 189; // H.264 / H.265 bitrate (Studio: 189 Mb/s for 8K)
    int bitDepth = 8;          // H.264 / H.265: 8 or 10 bits (ProRes is always 10-bit 4:2:2)
    double fps = 0;            // 0 = match the source ("Correspondre au débit d'images source"),
                               // otherwise constant frame rate, nearest source frame for each output frame
    AudioMode audio = AudioMode::Copy;
    double startSec = 0;      // in / out markers: only this part of the clip is exported, snapped to
    double endSec = 0;        // source frames; endSec <= startSec = up to the end of the clip
    bool hwDecode = true;
    bool proresKs = false;    // prores_ks: slower, finer rate control
    StabSettings stab;
    StitchOptions stitch;
};

QString codecExtension(OutCodec c);
QString codecName(OutCodec c);

// A rendered equirectangular frame as the renderer leaves it: three full-size planes (Y, U, V,
// BT.709 limited range), one after the other. Cheap to copy (the pixels are shared).
struct PreviewFrame {
    int width = 0, height = 0;
    std::shared_ptr<const std::vector<uint8_t>> planes;
    bool isNull() const { return !planes; }
    QImage toImage() const; // RGB
};

// Renders single preview frames. The file, its decoders, the stabilisation and the renderer stay
// open between two calls, so that only the first frame of a clip pays for them.
// All calls (and the destruction) must happen on the same thread.
class Previewer {
public:
    explicit Previewer(QSurface *surface); // a created QOffscreenSurface
    ~Previewer();
    // Equirectangular RGB frame at `seconds`. fast: the key frame before that time instead of the
    // exact frame (up to 2 s earlier, much quicker: for scrubbing).
    QImage render(const ExportSettings &s, double seconds, int width, bool fast, QString *error);

    // Playback: start() positions the clip, each next() then returns the following frame (the seam
    // is smoothed over time as in an export). next() returns a null image at the end of the clip
    // (error left empty) or on error. seconds: time of the frame returned.
    bool start(const ExportSettings &s, double seconds, bool fast, QString *error);
    QImage next(int width, double *seconds, QString *error);
    // the same two, without the conversion to RGB (the monitor converts only what it shows)
    PreviewFrame renderFrame(const ExportSettings &s, double seconds, int width, bool fast, QString *error);
    PreviewFrame nextFrame(int width, double *seconds, QString *error);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

class Exporter : public QObject {
    Q_OBJECT
public:
    explicit Exporter(QSurface *surface, QObject *parent = nullptr) : QObject(parent), m_surface(surface) {}

    // Blocking. Emits progress() along the way. Returns false on error/cancel.
    bool run(const ExportSettings &s, QString *error);
    void cancel() { m_cancel = true; }

    // Joins exported clips end to end in one file, in this order, without re-encoding (the clips
    // must come from the same export settings). The container follows the extension of `output`.
    static double duration(const QString &file); // of the video, seconds; 0 if unreadable
    static bool concat(const QStringList &parts, const QString &output, QString *error);

    // Relative yaw from the SDK FlowState sphere to the camera-following panorama, per source frame.
    static bool writeSdkHeading(const QString &input, const QString &output, double smoothSec, QString *error);

    // Renders a single equirectangular RGB preview at time `seconds`.
    static QImage preview(QSurface *surface, const ExportSettings &s, double seconds, int width, QString *error);

signals:
    void progress(int frame, int total, double fps);
    void log(const QString &msg);

private:
    QSurface *m_surface;
    std::atomic<bool> m_cancel{false};
};
