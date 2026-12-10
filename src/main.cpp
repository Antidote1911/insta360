#include "Language.h"
#include <algorithm>
#include "Exporter.h"
#include "InsvMetadata.h"
#include "MainWindow.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QOffscreenSurface>
#include <QSurfaceFormat>
#include <QTextStream>

#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <string_view>

// "12.5", "1:02.5" or "1:02:03" -> seconds; < 0 if not a time
static double parseTime(const QString &text)
{
    double seconds = 0;
    const QStringList parts = text.trimmed().split(':');
    if (parts.isEmpty() || parts.size() > 3) return -1;
    for (const QString &part : parts) {
        bool ok = false;
        const double v = part.toDouble(&ok);
        if (!ok || v < 0) return -1;
        seconds = seconds * 60 + v;
    }
    return seconds;
}

static int runCli(const QCommandLineParser &p)
{
    QTextStream err(stderr);
    ExportSettings base;
    // --range in-out, repeatable; an empty end ("90-") = up to the end of the clip
    struct Range { double in, out; };
    QList<Range> ranges;
    for (const QString &text : p.values("range")) {
        const int dash = int(text.indexOf('-'));
        const double in = dash < 0 ? -1 : (dash == 0 ? 0 : parseTime(text.left(dash)));
        const QString end = dash < 0 ? QString() : text.mid(dash + 1).trimmed();
        const double out = end.isEmpty() ? 0 : parseTime(end);
        if (in < 0 || out < 0 || (!end.isEmpty() && out <= in)) {
            err << Language::tr("Invalid range: ") << text << Language::tr(" (expected start-end in seconds or m:s, e.g. 12.5-40 or 1:05-2:10)\n");
            return 2;
        }
        ranges << Range{in, out};
    }
    const QString codec = p.value("codec").toLower();
    if (codec == "proxy") base.codec = OutCodec::ProResProxy;
    else if (codec == "lt") base.codec = OutCodec::ProResLT;
    else if (codec == "422" || codec == "standard") base.codec = OutCodec::ProRes422;
    else if (codec == "hq") base.codec = OutCodec::ProResHQ;
    else if (codec == "h265" || codec == "hevc") base.codec = OutCodec::HEVC;
    else if (codec == "h264" || codec == "avc") base.codec = OutCodec::H264;
    else { err << Language::tr("Unknown codec: ") << codec << "\n"; return 2; }
    base.width = p.value("width").toInt();
    base.hevcBitrateMbps = p.value("bitrate").toInt();
    base.bitDepth = p.value("bit-depth").toInt();
    if (base.bitDepth != 8 && base.bitDepth != 10) { err << Language::tr("Bit depth must be 8 or 10\n"); return 2; }
    if (p.value("fps") != "source") {
        bool okFps = false;
        base.fps = p.value("fps").toDouble(&okFps);
        if (!okFps || base.fps <= 0) { err << Language::tr("Unknown frame rate: ") << p.value("fps") << "\n"; return 2; }
    }
    const QString audio = p.value("audio").toLower();
    if (audio == "copy") base.audio = AudioMode::Copy;
    else if (audio == "aac") base.audio = AudioMode::Aac128;
    else if (audio == "none") base.audio = AudioMode::None;
    else { err << Language::tr("Unknown audio mode: ") << audio << "\n"; return 2; }
    base.hwDecode = !p.isSet("no-hw");
    base.proresKs = p.isSet("prores-ks");
    const QString stab = p.value("stab").toLower();
    if (stab == "lock" || stab == "flowstate") base.stab.mode = StabMode::Lock;
    else if (stab == "follow" || stab == "direction") base.stab.mode = StabMode::Follow;
    else if (stab == "tilt") base.stab.mode = StabMode::Tilt;
    else if (stab == "vibration") base.stab.mode = StabMode::Vibration;
    else if (stab == "off") base.stab.mode = StabMode::Off;
    else { err << Language::tr("Unknown stabilization mode: ") << stab << "\n"; return 2; }
    base.stab.followSmoothSec = p.value("smooth").toDouble();
    base.stab.yawOffsetDeg = p.value("yaw").toDouble();
    base.stab.pitchOffsetDeg = p.value("pitch").toDouble();
    base.stab.rollOffsetDeg = p.value("roll").toDouble();
    base.stitch.blendDeg = p.value("blend").toDouble();
    base.stitch.matchExposure = p.isSet("exposure-match") && !p.isSet("no-exposure-match");
    if (p.value("readout") != "auto") base.stitch.readoutMs = p.value("readout").toDouble();
    base.stitch.aiFlow = !p.isSet("no-ai-flow");
    base.stitch.imageFusion = !p.isSet("no-fusion");
    base.stitch.adaptiveSeam = !p.isSet("no-adaptive-seam");
    if (p.isSet("flow-refine")) base.stitch.flowRefine = std::clamp(p.value("flow-refine").toInt(), 0, 4);
    base.stitch.aiFlowModel = p.value("ai-model");

    if (p.isSet("cap-sdk")) {
        const auto inputs = p.positionalArguments();
        const QString path = p.value("cap-sdk");
        if (inputs.size() != 1 || path.isEmpty() || QFileInfo(inputs.front()) == QFileInfo(path)) {
            err << Language::tr("Specify one INSV input and a separate TSV output file.\n");
            return 2;
        }
        QString message;
        if (!Exporter::writeSdkHeading(inputs.front(), path, base.stab.followSmoothSec, &message)) {
            err << message << "\n";
            return 1;
        }
        return 0;
    }
    if (p.isSet("info")) {
        for (const QString &in : p.positionalArguments()) {
            QString e;
            auto md = readInsvMetadata(in, &e);
            if (!md) { err << in << " : " << e << "\n"; continue; }
            err << in << Language::tr("\n  camera: ") << md->camera << " " << md->serial << " (" << md->firmware << ")\n"
                << "  calibration " << md->calibWidth << "x" << md->calibHeight << " : " << md->rawOffset << "\n";
            for (int i = 0; i < 2; ++i) {
                const auto &l = md->lens[i];
                err << Language::tr("  lens ") << i << " : xi=" << l.xi << " f=" << l.fx << "," << l.fy << " c=" << l.cx << "," << l.cy
                    << " rot=" << l.rot[0] << "," << l.rot[1] << "," << l.rot[2] << "\n";
            }
            err << Language::tr("  per-frame timestamps: ") << md->frameTimesUs.size() << "\n";
            err << Language::tr("  rolling shutter: ") << md->rollingShutterMs << Language::tr(" ms, gyro_timestamp: ") << md->gyroTimestampMs << " ms\n";
            err << Language::tr("  frames: ") << md->frameCount << Language::tr(", first at ") << md->firstFrameUs << " µs\n"
                << "  IMU : " << md->imu.size() << Language::tr(" samples");
            if (!md->imu.empty())
                err << Language::tr(" from ") << md->imu.front().tUs << Language::tr(" to ") << md->imu.back().tUs << " µs";
            err << "\n  gyro_calib : gyro " << md->gyroBias[0] << "," << md->gyroBias[1] << "," << md->gyroBias[2]
                << Language::tr("  accel ") << md->accBias[0] << "," << md->accBias[1] << "," << md->accBias[2] << "\n";
        }
        return 0;
    }
    QOffscreenSurface surface;
    surface.create();
    const QStringList inputs = p.positionalArguments();
    const QString out = p.value("output");
    int failures = 0;
    QList<ExportSettings> jobs; // exported together when --jobs > 1
    // --jobs auto: two exports at a time as soon as there are two (the fastest measured: 97 images/s
    // against 60 for one and 73 for three, 4K ProRes LT)
    const int planned = int(inputs.size()) * std::max(1, int(ranges.size()));
    const int parallel = p.value("jobs") == "auto" ? std::min(2, planned) : std::clamp(p.value("jobs").toInt(), 1, 8);
    // --assemble: the clips are written as hidden parts, then joined in one file
    const bool assemble = p.isSet("assemble") && planned > 1 && !p.isSet("preview");
    QStringList partFiles;
    QString assembled;
    const int parts = std::max(1, int(ranges.size()));
    for (const QString &in : inputs) for (int part = 0; part < parts; ++part) {
        ExportSettings s = base;
        s.input = in;
        QFileInfo fi(in);
        if (!out.isEmpty() && inputs.size() == 1 && !QFileInfo(out).isDir()) s.output = out;
        else {
            const QString dir = out.isEmpty() ? fi.absolutePath() : out;
            s.output = QDir(dir).filePath(fi.completeBaseName() + "_360." + codecExtension(s.codec));
        }
        if (!ranges.isEmpty()) {
            s.startSec = ranges[part].in;
            s.endSec = ranges[part].out;
            if (ranges.size() > 1 && !assemble) { // one file per part: _01, _02...
                const QFileInfo o(s.output);
                s.output = o.dir().filePath(QStringLiteral("%1_%2.%3").arg(o.completeBaseName())
                                                .arg(part + 1, 2, 10, QChar('0')).arg(o.suffix()));
            }
        }
        if (assemble) {
            const QFileInfo o(s.output);
            if (assembled.isEmpty()) assembled = s.output; // named after the first clip
            s.output = o.dir().filePath(QStringLiteral(".%1_partie%2.%3").arg(o.completeBaseName())
                                            .arg(partFiles.size() + 1, 2, 10, QChar('0')).arg(o.suffix()));
            partFiles << s.output;
        }
        if (p.isSet("preview")) {
            QString e;
            QImage img = Exporter::preview(&surface, s, p.value("preview").toDouble(), 1920, &e);
            QString png = QFileInfo(s.output).path() + "/" + QFileInfo(s.output).completeBaseName() + ".png";
            if (img.isNull() || !img.save(png)) { err << in << " : " << e << "\n"; ++failures; }
            else err << png << "\n";
            continue;
        }
        if (parallel > 1) { jobs << s; continue; }
        Exporter ex(&surface);
        QObject::connect(&ex, &Exporter::log, [&](const QString &m) { err << m << "\n"; err.flush(); });
        QObject::connect(&ex, &Exporter::progress, [&](int f, int t, double fps) {
            err << "\r" << f << "/" << t << "  " << QString::number(fps, 'f', 1) << Language::tr(" fps   ");
            err.flush();
        });
        err << in << " -> " << s.output << "\n";
        QString e;
        if (!ex.run(s, &e)) { err << Language::tr("\nError: ") << e << "\n"; ++failures; }
        else err << "\n";
    }
    if (!jobs.isEmpty()) {
        // --jobs: several exports at once, each in its own thread with its own renderer. The
        // offscreen surfaces must be created here, on the main thread.
        const int workers = std::min(parallel, int(jobs.size()));
        std::vector<std::unique_ptr<QOffscreenSurface>> surfaces;
        for (int i = 0; i < workers; ++i) {
            surfaces.push_back(std::make_unique<QOffscreenSurface>());
            surfaces.back()->create();
        }
        std::mutex io; // stderr and the counters below
        std::vector<int> done(size_t(jobs.size()), 0), total(size_t(jobs.size()), 0);
        int next = 0;
        QElapsedTimer clock;
        clock.start();
        std::vector<std::thread> threads;
        for (int w = 0; w < workers; ++w)
            threads.emplace_back([&, w] {
                for (;;) {
                    int i;
                    {
                        std::lock_guard lock(io);
                        if (next >= jobs.size()) return;
                        i = next++;
                        err << "[" << i + 1 << "] " << jobs[i].input << " -> " << jobs[i].output << "\n";
                        err.flush();
                    }
                    Exporter ex(surfaces[size_t(w)].get());
                    QObject::connect(&ex, &Exporter::log, [&, i](const QString &m) {
                        std::lock_guard lock(io);
                        err << "\n[" << i + 1 << "] " << m << "\n";
                        err.flush();
                    });
                    QObject::connect(&ex, &Exporter::progress, [&, i](int f, int t, double) {
                        std::lock_guard lock(io);
                        done[size_t(i)] = f;
                        total[size_t(i)] = t;
                        int sumDone = 0, sumTotal = 0;
                        for (size_t k = 0; k < done.size(); ++k) { sumDone += done[k]; sumTotal += total[k]; }
                        err << "\r" << sumDone << "/" << sumTotal << "  "
                            << QString::number(sumDone / std::max(0.001, clock.elapsed() / 1000.0), 'f', 1) << Language::tr(" fps combined   ");
                        err.flush();
                    });
                    QString e;
                    const bool ok = ex.run(jobs[i], &e);
                    std::lock_guard lock(io);
                    if (!ok) { err << "\n[" << i + 1 << Language::tr("] Error: ") << e << "\n"; ++failures; }
                    err.flush();
                }
            });
        for (auto &t : threads) t.join();
        err << "\n";
    }
    if (assemble) {
        QString e;
        if (!failures && !Exporter::concat(partFiles, assembled, &e)) { err << Language::tr("Joining: ") << e << "\n"; ++failures; }
        else if (!failures) err << Language::tr("Joined: ") << assembled << "\n";
        for (const QString &part : partFiles) QFile::remove(part);
    }
    return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
    {
        QSurfaceFormat fmt;
        fmt.setVersion(4, 5);
        fmt.setProfile(QSurfaceFormat::CoreProfile);
        fmt.setRenderableType(QSurfaceFormat::OpenGL);
        QSurfaceFormat::setDefaultFormat(fmt);
    }
    const bool headingOnly = std::any_of(argv + 1, argv + argc, [](const char *argument) {
        const std::string_view value(argument);
        return value == "--cap-sdk" || value.starts_with("--cap-sdk=");
    });
    std::unique_ptr<QCoreApplication> app;
    if (headingOnly) app = std::make_unique<QCoreApplication>(argc, argv);
    else app = std::make_unique<QApplication>(argc, argv);
    QApplication::setApplicationName("insv360");
    QApplication::setOrganizationName("insv360");

    Language language;
    QCommandLineParser p;
    p.setApplicationDescription(Language::tr("Stitch Insta360 X5 .insv footage into equirectangular 360° video.\n"
            "Run without a file to open the graphical interface."));
    p.addHelpOption();
    p.addPositionalArgument(Language::tr("files"), Language::tr(".insv files to export"), Language::tr("[file.insv...]"));
    p.addOption({{"o", "output"}, Language::tr("Output file or directory"), Language::tr("path")});
    p.addOption({{"c", "codec"}, Language::tr("proxy | lt | 422 | hq | h265 | h264 (default: lt)"), "codec", "lt"});
    p.addOption({{"w", "width"}, Language::tr("Output width (0 = match source)"), "px", "0"});
    p.addOption({"bitrate", Language::tr("H.264 / H.265 bitrate in Mb/s (default: 189, as in Studio at 8K)"), "mbps", "189"});
    p.addOption({"bit-depth", Language::tr("H.264 / H.265 bit depth: 8 or 10 (default: 8)"), "bits", "8"});
    p.addOption({"fps", Language::tr("Frame rate: source (default) or constant (24, 25, 29.97, 30, 50, 60…)"), Language::tr("fps"), "source"});
    p.addOption({"audio", Language::tr("copy: original track (default) | aac: AAC 128 kb/s as in Studio | none"), "mode", "copy"});
    p.addOption({"stab", Language::tr("flowstate | direction | tilt | vibration | off (default: direction)\n"
            "  flowstate: level horizon, fixed heading\n"
            "  direction: follow the camera with a smoothed heading\n"
            "  tilt: smooth camera orientation and retain tilt\n"
            "  vibration: short smoothing, as in Studio"),
                 "mode", "direction"});
    p.addOption({"smooth", Language::tr("Heading smoothing window in seconds for direction lock (Studio: 3)"), "s", "3"});
    p.addOption({"yaw", Language::tr("Yaw offset in degrees"), "deg", "0"});
    p.addOption({"pitch", Language::tr("Pitch offset in degrees"), "deg", "0"});
    p.addOption({"roll", Language::tr("Roll offset in degrees"), "deg", "0"});
    p.addOption({"blend", Language::tr("Seam blend width in degrees (Studio: 6)"), "deg", "6"});
    p.addOption({"readout", Language::tr("Rolling shutter sensor readout in ms (auto, 0 = off)"), "ms", "auto"});
    p.addOption({"exposure-match", Language::tr("Match exposure between the two lenses along the seam")});
    p.addOption({"no-exposure-match", Language::tr("Deprecated (default behavior)")});
    p.addOption({"no-ai-flow", Language::tr("Use a static seam without AI optical flow")});
    p.addOption({"flow-refine", Language::tr("Extra AI flow passes for nearby subjects (0 = one pass, default: 0)"), "n", "0"});
    p.addOption({"no-adaptive-seam", Language::tr("Keep the blend centered on the seam without narrowing it for nearby subjects")});
    p.addOption({"no-fusion", Language::tr("Disable image fusion (color matching between lenses along the seam)")});
    p.addOption({"ai-model", Language::tr("AI flow model file (.mnn)"), Language::tr("file")});
    p.addOption({"prores-ks", Language::tr("Use the prores_ks ProRes encoder (slower, finer bitrate control)")});
    p.addOption({"no-hw", Language::tr("Use software decoding only")});
    p.addOption({"info", Language::tr("Show calibration and gyroscope metadata and exit")});
    p.addOption({"cap-sdk", Language::tr("Write per-frame heading for a MediaSDK panorama exported with FlowState only"), Language::tr("file.tsv")});
    p.addOption({"preview", Language::tr("Write a single preview PNG at time t in seconds"), "t"});
    p.addOption({"jobs", Language::tr("Number of simultaneous exports: auto (default: two when possible) or a number from 1 to 8"), "n", "auto"});
    p.addOption({"assemble", Language::tr("Join exported videos or clips end to end without re-encoding")});
    p.addOption({"range", Language::tr("Export a range in seconds or m:s (12.5-40, 1:05-2:10, 90- to the end).\n"
            "Repeat to export one file per range (_01, _02…)."), Language::tr("start-end")});
    p.process(*app);

    if (headingOnly || !p.positionalArguments().isEmpty()) return runCli(p);

    MainWindow w(language);
    w.resize(1400, 820);
    w.show();
    if (const QString test = qEnvironmentVariable("INSV360_GUI_TEST"); !test.isEmpty())
        w.selfTest(test, qEnvironmentVariable("INSV360_GUI_TEST_DIR", QDir::tempPath()));
    return app->exec();
}
