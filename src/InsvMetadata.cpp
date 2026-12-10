#include "Language.h"
#include "InsvMetadata.h"

#include <QFile>
#include <QStringList>
#include <cmath>
#include <cstring>

namespace {

const char kMagic[] = "8db42d694ccc418790edff439fe026bf";
constexpr int kTailSize = 72; // 32 reserved + u32 size + u32 version + 32 magic

template <typename T> T rd(const uint8_t *p) { T v; std::memcpy(&v, p, sizeof(T)); return v; }

// --- minimal protobuf reader ------------------------------------------------
struct PbField {
    uint32_t num = 0;
    int wire = 0;
    uint64_t varint = 0;
    const uint8_t *data = nullptr;
    size_t len = 0;
};

bool readVarint(const uint8_t *&p, const uint8_t *end, uint64_t &out)
{
    out = 0;
    for (int shift = 0; shift < 64 && p < end; shift += 7) {
        uint8_t c = *p++;
        out |= uint64_t(c & 0x7f) << shift;
        if (!(c & 0x80)) return true;
    }
    return false;
}

std::vector<PbField> parsePb(const uint8_t *p, size_t n)
{
    std::vector<PbField> out;
    const uint8_t *end = p + n;
    while (p < end) {
        uint64_t key;
        if (!readVarint(p, end, key)) break;
        PbField f;
        f.num = uint32_t(key >> 3);
        f.wire = int(key & 7);
        switch (f.wire) {
        case 0: if (!readVarint(p, end, f.varint)) return out; break;
        case 1: if (end - p < 8) return out; f.data = p; f.len = 8; p += 8; break;
        case 5: if (end - p < 4) return out; f.data = p; f.len = 4; p += 4; break;
        case 2: {
            uint64_t l;
            if (!readVarint(p, end, l) || uint64_t(end - p) < l) return out;
            f.data = p; f.len = size_t(l); p += l;
            break;
        }
        default: return out; // groups / unknown: stop
        }
        out.push_back(f);
    }
    return out;
}

QString pbString(const PbField &f) { return QString::fromUtf8(reinterpret_cast<const char *>(f.data), int(f.len)); }

} // namespace

bool parseOffsetString(const QString &s, InsvMetadata &md)
{
    const QStringList t = s.split('_', Qt::SkipEmptyParts);
    // "2" + 2 lenses (+ trailing flags). Per lens:
    //   basic (19 tokens):    xi fx fy cx cy rx ry rz tx ty tz k1 k2 k3 p1 p2 W H type
    //   extended (27 tokens): xi fx fy cx cy rx ry rz tx ty tz k1..k5 p1 p2 s1..s4 taux tauy W H type
    if (t.isEmpty() || t[0] != "2") return false;
    int per = 0;
    if (t.size() >= 1 + 2 * 27) per = 27;
    else if (t.size() >= 1 + 2 * 19) per = 19;
    else return false;
    bool ok = true;
    auto num = [&](int i) { bool o; double v = t[i].toDouble(&o); ok = ok && o; return v; };

    int W = 0, H = 0;
    for (int l = 0; l < 2; ++l) {
        int b = 1 + l * per;
        LensCalib c;
        c.xi = num(b + 0);
        c.fx = num(b + 1); c.fy = num(b + 2);
        c.cx = num(b + 3); c.cy = num(b + 4);
        for (int i = 0; i < 3; ++i) c.rot[i] = num(b + 5 + i);
        for (int i = 0; i < 3; ++i) c.trans[i] = num(b + 8 + i);
        if (per == 19) {
            for (int i = 0; i < 3; ++i) c.k[i] = num(b + 11 + i);
            c.p[0] = num(b + 14); c.p[1] = num(b + 15);
        } else {
            for (int i = 0; i < 5; ++i) c.k[i] = num(b + 11 + i);
            c.p[0] = num(b + 16); c.p[1] = num(b + 17);
            // tokens 18..23: the six extra terms of Studio's lens model 6 (see LensCalib::ext)
            c.extended = true;
            for (int i = 0; i < 6; ++i) c.ext[i] = num(b + 18 + i);
        }
        W = int(num(b + per - 3)); H = int(num(b + per - 2));
        md.lens[l] = c;
    }
    if (!ok || W <= 0 || H <= 0 || md.lens[0].xi < 0.5) return false;
    md.calibWidth = W;
    md.calibHeight = H;
    // the second lens is expressed in side-by-side coordinates
    if (md.lens[1].cx > W / 2.0) md.lens[1].cx -= W / 2.0;
    md.rawOffset = s;
    return true;
}

std::optional<InsvMetadata> readInsvMetadata(const QString &path, QString *error)
{
    auto fail = [&](const QString &e) -> std::optional<InsvMetadata> {
        if (error) *error = e;
        return std::nullopt;
    };

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return fail(Language::tr("Could not open %1").arg(path));
    const qint64 fsize = f.size();
    if (fsize < kTailSize + 6) return fail(Language::tr("File is too small"));

    f.seek(fsize - kTailSize);
    QByteArray tail = f.read(kTailSize);
    if (std::memcmp(tail.constData() + 40, kMagic, 32) != 0)
        return fail(Language::tr("Insta360 trailer not found. Is this an original .insv file?"));

    const auto *tp = reinterpret_cast<const uint8_t *>(tail.constData());
    const uint32_t total = rd<uint32_t>(tp + 32);
    if (total < uint32_t(kTailSize) || qint64(total) > fsize) return fail(Language::tr("Invalid trailer size"));

    f.seek(fsize - total);
    const QByteArray trailer = f.read(total);
    if (trailer.size() != int(total)) return fail(Language::tr("Incomplete trailer read"));
    const auto *T = reinterpret_cast<const uint8_t *>(trailer.constData());

    // Records are stacked backwards: [body][u8 format][u8 type][u32 size] ... [tail].
    // Record type 0 is an index of 10-byte entries {u8 type, u8 format, u32 size, u32 offset}.
    // Types: 1 = info (protobuf), 2 = thumbnail, 3 = IMU, 4 = exposure.
    struct Rec { uint8_t type; uint32_t size; uint32_t off; };
    std::vector<Rec> recs;
    {
        size_t pos = total - kTailSize;
        uint8_t type = T[pos - 5];
        uint32_t sz = rd<uint32_t>(T + pos - 4);
        if (type == 0 && sz < pos) {
            const uint8_t *idx = T + pos - 6 - sz;
            for (size_t i = 0; i + 10 <= sz; i += 10) {
                Rec r{idx[i], rd<uint32_t>(idx + i + 2), rd<uint32_t>(idx + i + 6)};
                if (r.size && uint64_t(r.off) + r.size <= total) recs.push_back(r);
            }
        }
        // fallback: walk the chain backwards
        if (recs.empty()) {
            while (pos > 6) {
                uint8_t rtype = T[pos - 5];
                uint32_t rsz = rd<uint32_t>(T + pos - 4);
                if (rsz > pos - 6) break;
                recs.push_back({rtype, rsz, uint32_t(pos - 6 - rsz)});
                pos = pos - 6 - rsz;
            }
        }
    }
    auto find = [&](uint8_t type) -> const Rec * {
        for (auto &r : recs) if (r.type == type) return &r;
        return nullptr;
    };

    InsvMetadata md;
    md.path = path;

    // ---- type 1: protobuf with camera info and calibration
    const Rec *info = find(1);
    if (!info) return fail(Language::tr("Information record missing from trailer"));
    QString mei, meiAlt, meiExt;
    const bool dumpPb = qEnvironmentVariableIntValue("INSV360_DUMPPB") == 1; // debug
    for (const auto &fl : parsePb(T + info->off, info->size)) {
        if (dumpPb) {
            QString v;
            if (fl.wire == 0) v = QString::number(qulonglong(fl.varint));
            else if (fl.wire == 1) v = QString::number(rd<double>(fl.data), 'g', 9);
            else if (fl.wire == 2) {
                bool printable = true;
                for (size_t k = 0; k < fl.len && k < 200; ++k) if (fl.data[k] < 9 || fl.data[k] > 126) printable = false;
                v = printable ? QString::fromLatin1(reinterpret_cast<const char *>(fl.data), int(std::min<size_t>(fl.len, 200)))
                              : QString("bin %1: ").arg(fl.len) + QByteArray(reinterpret_cast<const char *>(fl.data), int(fl.len)).toHex();
            } else if (fl.wire == 5) v = QString::number(rd<float>(fl.data), 'g', 7);
            fprintf(stderr, "pb %d w%d %s\n", fl.num, fl.wire, qPrintable(v));
        }
        switch (fl.num) {
        case 1: if (fl.wire == 2) md.serial = pbString(fl); break;
        case 2: if (fl.wire == 2) md.camera = pbString(fl); break;
        case 3: if (fl.wire == 2) md.firmware = pbString(fl); break;
        case 68: if (fl.wire == 0) md.lensGuard = int(fl.varint); break;
        case 54: if (fl.wire == 2 && mei.isEmpty()) mei = pbString(fl); break;
        case 56: if (fl.wire == 2 && meiAlt.isEmpty()) meiAlt = pbString(fl); break;
        case 111: if (fl.wire == 2 && meiExt.isEmpty()) meiExt = pbString(fl); break;
        case 25: if (fl.wire == 1) md.rollingShutterMs = rd<double>(fl.data); break;
        case 28: if (fl.wire == 1) md.gyroTimestampMs = rd<double>(fl.data); break;
        case 136: if (fl.wire == 0) md.offsetVersion = int(fl.varint); break;
        case 31:
            if (fl.wire == 2 && fl.len >= 48) for (int a = 0; a < 3; ++a) {
                md.gyroBias[a] = rd<double>(fl.data + 8 * a);
                md.accBias[a] = rd<double>(fl.data + 24 + 8 * a);
            }
            break;
        case 27:
            if (fl.wire == 2) for (const auto &s : parsePb(fl.data, fl.len)) {
                if (s.wire != 0) continue;
                switch (s.num) {
                case 1: md.cropSrcW = int(s.varint); break;
                case 2: md.cropSrcH = int(s.varint); break;
                case 3: md.cropDstW = int(s.varint); break;
                case 4: md.cropDstH = int(s.varint); break;
                case 5: md.cropOffX = int(int32_t(s.varint)); break;
                case 6: md.cropOffY = int(int32_t(s.varint)); break;
                }
            }
            break;
        case 65:
            if (fl.wire == 2) for (const auto &s : parsePb(fl.data, fl.len)) {
                if (s.num == 1 && s.wire == 0 && s.varint) md.accRangeG = double(s.varint);
                if (s.num == 2 && s.wire == 0 && s.varint) md.gyroRangeDps = double(s.varint);
            }
            break;
        case 98:
            if (fl.wire == 2) for (const auto &s : parsePb(fl.data, fl.len)) {
                if (s.wire != 0) continue;
                if (s.num == 1) md.firstFrameUs = int64_t(s.varint);
                if (s.num == 2) md.lastFrameUs = int64_t(s.varint);
                if (s.num == 5) md.frameCount = int(s.varint);
            }
            break;
        default: break;
        }
    }
    // the extended model (13 distortion terms) is preferred when present;
    // INSV360_CALIB=basic forces the 5-term model
    const bool basicOnly = qEnvironmentVariable("INSV360_CALIB") == "basic";
    if (!(!basicOnly && parseOffsetString(meiExt, md)) && !parseOffsetString(mei, md) && !parseOffsetString(meiAlt, md))
        return fail(Language::tr("Lens calibration (model \"2_2.000000_…\") not found. This camera model may be unsupported."));

    // ---- type 3: IMU, 20-byte samples {u64 t_us, u16 acc[3], u16 gyr[3]} (offset binary)
    if (const Rec *g = find(3); g && g->size % 20 == 0) {
        const double accScale = md.accRangeG / 32768.0;
        const double gyrScale = md.gyroRangeDps / 32768.0 * M_PI / 180.0;
        const size_t n = g->size / 20;
        md.imu.reserve(n);
        const uint8_t *p = T + g->off;
        for (size_t i = 0; i < n; ++i, p += 20) {
            ImuSample s;
            s.tUs = int64_t(rd<uint64_t>(p));
            for (int a = 0; a < 3; ++a) {
                s.acc[a] = float((int(rd<uint16_t>(p + 8 + 2 * a)) - 32768) * accScale);
                s.gyr[a] = float((int(rd<uint16_t>(p + 14 + 2 * a)) - 32768) * gyrScale);
            }
            if (!md.imu.empty() && s.tUs <= md.imu.back().tUs) continue;
            md.imu.push_back(s);
        }
        // sanity: timestamps must advance by ~ms
        if (md.imu.size() > 10) {
            int64_t dt = (md.imu.back().tUs - md.imu.front().tUs) / int64_t(md.imu.size());
            if (dt <= 0 || dt > 100000) md.imu.clear();
        }
    }
    // The first file of a recording the camera split in two has no first-frame time. Its video
    // starts at the 24th entry of the per-frame record, as in every recording seen (X5: 7 clips;
    // checked on a split one against the first-frame time of its second file).
    if (md.firstFrameUs == 0)
        if (const Rec *e = find(4); e && e->size % 16 == 0 && e->size / 16 > 23) md.firstFrameUs = int64_t(rd<uint64_t>(T + e->off + 16 * 23));
    if (md.firstFrameUs == 0 && !md.imu.empty()) md.firstFrameUs = md.imu.front().tUs;

    // ---- type 4: per-frame exposure {u64 t_us, f64 exposure_s}; starts a few frames before the video
    if (const Rec *e = find(4); e && e->size % 16 == 0 && md.firstFrameUs) {
        const uint8_t *p = T + e->off;
        const size_t n = e->size / 16;
        bool started = false;
        for (size_t i = 0; i < n; ++i, p += 16) {
            const int64_t t = int64_t(rd<uint64_t>(p));
            if (!started) {
                if (t < md.firstFrameUs - 2000) continue;
                started = true;
            }
            if (!md.frameTimesUs.empty() && t <= md.frameTimesUs.back()) break;
            md.frameTimesUs.push_back(t);
            md.exposureSec.push_back(float(rd<double>(p + 8)));
        }
        // must start at the first frame
        if (md.frameTimesUs.empty() || std::abs(md.frameTimesUs.front() - md.firstFrameUs) > 2000) {
            md.frameTimesUs.clear();
            md.exposureSec.clear();
        }
    }
    return md;
}
