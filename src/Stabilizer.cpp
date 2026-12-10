#include "Stabilizer.h"

#include <QFile>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>

namespace {

// IMU axes -> camera axes (camera: x right, y down, z = front lens axis).
// Determined on an X5 by matching gravity, gyro rotation and residual jitter
// against Insta360 Studio's stabilized export. Same mapping for gyro and accel.
Vec3 imuToCam(const float v[3]) { return {v[0], -v[2], v[1]}; }

// Legacy vertical (INSV360_GRAVITY_LEGACY=1; the default is gyrolib's filter, see prepare()):
// gravity is averaged over this time scale (gaussian sigma, zero phase). 10 s matches Insta360
// Studio's vertical best (0.25 deg median over a 16 min ride; 3 s: 2.4 deg, 20 s: 1.3 deg):
// shorter lets vibrations/accelerations tilt the horizon, longer lets gyro bias drift.
constexpr double kGravitySigmaSec = 10.0;

// debug: INSV360_TOFF_MS shifts the IMU clock relative to the frames
double debugTimeOffsetMs()
{
    static const double v = [] {
        bool ok;
        double t = qEnvironmentVariable("INSV360_TOFF_MS").toDouble(&ok);
        return ok ? t : 0.0;
    }();
    return v;
}

// gyrolib's stillness detector (ins::InertialStatistic(501, 50) of MediaSDK 3.1.1): running sums
// of the gyro rate; the camera is still when, over the last 501 samples, every component of the
// mean rate is under 0.03 rad/s and of the mean squared difference between consecutive
// 50-sample block means is under 5e-6. `mean` is the mean rate of the last still window.
struct StillStat {
    static constexpr int W = 501, S = 50;
    std::deque<Vec3> a, b; // cumulative sums: rates, squared block differences
    Vec3 mean{};
    static Vec3 add(const Vec3 &p, const Vec3 &q) { return {p.x + q.x, p.y + q.y, p.z + q.z}; }
    static Vec3 sub(const Vec3 &p, const Vec3 &q) { return {p.x - q.x, p.y - q.y, p.z - q.z}; }
    void process(const Vec3 &v)
    {
        a.push_back(a.empty() ? v : add(a.back(), v));
        if (int(a.size()) > 2 * S) {
            const size_t c = a.size();
            const Vec3 d = sub(add(a[c - 1 - 2 * S], a[c - 1]), add(a[c - 1 - S], a[c - 1 - S])) * (1.0 / (S + 1));
            const Vec3 d2{d.x * d.x, d.y * d.y, d.z * d.z};
            b.push_back(b.empty() ? d2 : add(b.back(), d2));
        }
        const double inf = std::numeric_limits<double>::infinity();
        Vec3 var{inf, inf, inf};
        if (int(b.size()) > W - 2 * S) {
            var = sub(b.back(), b.front()) * (1.0 / double(b.size() - 1));
            b.pop_front();
        }
        if (int(a.size()) > W) {
            const Vec3 m = sub(a.back(), a.front()) * (1.0 / double(a.size() - 1));
            a.pop_front();
            const double tm = 0.03, tv = 5e-6;
            if (std::abs(m.x) < tm && std::abs(m.y) < tm && std::abs(m.z) < tm &&
                std::abs(var.x) < tv && std::abs(var.y) < tv && std::abs(var.z) < tv)
                mean = m;
        }
    }
};

// Insta360 Studio's camera body frame, relative to our camera frame (front lens
// calibrated frame): measured on its unstabilized export, cam = kBody * out.
const Mat3 &bodyFrame()
{
    static const Mat3 m = [] {
        const double d2r = M_PI / 180.0;
        // (the trailing small rotation was refined after switching to the Rx*Ry*Rz lens convention)
        Mat3 m = Mat3::rotZ(-89.07 * d2r) * Mat3::rotY(-0.38 * d2r) * Mat3::rotX(-1.13 * d2r) *
                 Mat3::rotX(-0.21 * d2r) * Mat3::rotY(-0.25 * d2r) * Mat3::rotZ(0.06 * d2r);
        if (const QStringList f = qEnvironmentVariable("INSV360_BODYFIX").split(','); f.size() == 3) // debug
            m = m * Mat3::rotX(f[0].toDouble() * d2r) * Mat3::rotY(f[1].toDouble() * d2r) * Mat3::rotZ(f[2].toDouble() * d2r);
        return m;
    }();
    return m;
}


double headingOf(const Mat3 &worldFromCam, const Vec3 &axis, double *weight)
{
    Vec3 f = worldFromCam * axis;
    if (weight) *weight = std::hypot(f.x, f.z);
    return std::atan2(f.x, f.z);
}

double dot4(const Quat &a, const Quat &b) { return a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z; }
Quat neg(const Quat &a) { return {-a.w, -a.x, -a.y, -a.z}; }
Quat add(const Quat &a, const Quat &b) { return {a.w + b.w, a.x + b.x, a.y + b.y, a.z + b.z}; }
Quat sub(const Quat &a, const Quat &b) { return {a.w - b.w, a.x - b.x, a.y - b.y, a.z - b.z}; }

// in-place centred moving average (window 2r+1, clamped at the ends)
void boxBlur(std::vector<double> &v, int r)
{
    const size_t n = v.size();
    std::vector<double> c(n + 1, 0.0);
    for (size_t i = 0; i < n; ++i) c[i + 1] = c[i] + v[i];
    for (size_t i = 0; i < n; ++i) {
        size_t lo = i >= size_t(r) ? i - r : 0, hi = std::min(n, i + r + 1);
        v[i] = (c[hi] - c[lo]) / double(hi - lo);
    }
}

// gaussian approximation: three box blurs
void gaussBlur(std::vector<double> &v, double sigmaSamples)
{
    const int r = std::max(1, int(std::lround(std::sqrt(sigmaSamples * sigmaSamples + 1.0 / 3.0)))); // var of 3 boxes = r(r+1)
    for (int k = 0; k < 3; ++k) boxBlur(v, r);
}

} // namespace

Mat3 Stabilizer::leveledFrame()
{
    const double d2r = M_PI / 180.0;
    // Studio's levelled view differs from ours by a constant rotation on the camera side
    // (not on the world side: a constant camera rotation fits its flow_state_only export to
    // 0.04 deg, a constant world rotation only to 0.35 deg). It is absent from its unlevelled
    // modes (off, tilt, vibration), so it is the camera "up" Studio levels with, not the lens
    // geometry. Measured by feeding Studio's own quaternions (INSV360_STUDIOQ); it brings the
    // horizon from 1.25 deg to 0.07 deg (median) of Studio's.
    Vec3 rv{-0.29 * d2r, 0.69 * d2r, 0.97 * d2r};
    if (const QStringList f = qEnvironmentVariable("INSV360_LEVELFIX").split(','); f.size() == 3) // debug
        rv = {f[0].toDouble() * d2r, f[1].toDouble() * d2r, f[2].toDouble() * d2r};
    return Quat::fromAxisAngle(rv, rv.norm()).toMat();
}

bool Stabilizer::prepare(const InsvMetadata &md)
{
    m_t.clear();
    m_q.clear();
    m_w.clear();
    const auto &imu = md.imu;
    if (imu.size() < 100) return false;
    const size_t n = imu.size();

    // 1) pure gyro integration: high-frequency orientation, slowly drifting "gyro world"
    std::vector<Quat> qg(n);
    Quat q;
    m_t.reserve(n);
    m_w.reserve(n);
    // debug: INSV360_GYROBIAS = +1/-1 subtracts/adds gyro_calib[0..2] (IMU axes)
    bool okB;
    double biasSign = qEnvironmentVariable("INSV360_GYROBIAS").toDouble(&okB);
    if (!okB) biasSign = 0.0; // gyro_calib is NOT a bias Studio subtracts (checked on its cache)
    const bool legacyGravity = qEnvironmentVariableIntValue("INSV360_GRAVITY_LEGACY") == 1; // debug: gaussian vertical
    const float gb[3] = {float(biasSign * md.gyroBias[0]), float(biasSign * md.gyroBias[1]), float(biasSign * md.gyroBias[2])};
    // Gyro bias, as gyrolib estimates it (ins::InertialStatistic, read from its code): whenever
    // the camera has been still for 0.5 s, the mean rate of that half second becomes the bias
    // subtracted from then on. Without it the integral keeps turning while the camera rests
    // (0.2 deg/s on the X5 of the test rides), which the vertical filter follows without lag
    // in the middle of a clip but not near its end: 4 deg of tilt drift over the last 20 s of
    // a clip that ends with the camera parked. debug: INSV360_STILLBIAS=0 disables it
    StillStat still;
    const bool useStill = !legacyGravity && qEnvironmentVariable("INSV360_STILLBIAS", "1") != "0";
    if (useStill)
        for (size_t i = 0; i < std::min<size_t>(n, 2000); ++i) { // gyrolib primes it with 2000 samples
            const float gc[3] = {imu[i].gyr[0] - gb[0], imu[i].gyr[1] - gb[1], imu[i].gyr[2] - gb[2]};
            still.process(imuToCam(gc));
        }
    for (size_t i = 0; i < n; ++i) {
        const float gc[3] = {imu[i].gyr[0] - gb[0], imu[i].gyr[1] - gb[1], imu[i].gyr[2] - gb[2]};
        const Vec3 w = imuToCam(gc);
        if (i > 0) {
            // each step turns by the rate of the sample it starts from, as Insta360's gyrolib
            // does (the rate of the sample it ends on is 1 ms late: 0.06 deg in fast moves)
            Vec3 wp = legacyGravity ? w : m_w.back();
            if (useStill) {
                still.process(wp);
                wp = Vec3{wp.x - still.mean.x, wp.y - still.mean.y, wp.z - still.mean.z};
            }
            const double dt = (imu[i].tUs - imu[i - 1].tUs) * 1e-6;
            const double th = wp.norm() * dt;
            if (th > 0) q = q * Quat::fromAxisAngle(wp, th);
            q.normalize();
        }
        qg[i] = q;
        m_t.push_back(imu[i].tUs);
        m_w.push_back(w);
    }

    // 2) measured "up" (accelerometer) expressed in the gyro world, then low-passed without
    //    phase lag. The raw specific force is averaged as is: normalising each sample, or
    //    discarding samples whose |a| is far from 1 g, biases the direction under engine
    //    vibration (median error vs Insta360 Studio's vertical on a 16 min motorcycle ride:
    //    27 deg with gating + normalisation, ~2 deg with the raw average).
    std::vector<double> ux(n), uy(n), uz(n), wt(n);
    const bool legacyAcc = qEnvironmentVariableIntValue("INSV360_ACC_LEGACY") == 1; // debug
    for (size_t i = 0; i < n; ++i) {
        const Vec3 a = imuToCam(imu[i].acc);
        const double an = a.norm();
        double w = 1.0;
        Vec3 u = qg[i].toMat() * a;
        if (legacyAcc) {
            w = an > 0 ? std::clamp(1.0 - std::abs(an - 1.0) / 0.3, 0.0, 1.0) : 0.0;
            u = w > 0 ? qg[i].toMat() * (a * (w / an)) : Vec3{};
        }
        ux[i] = u.x; uy[i] = u.y; uz[i] = u.z; wt[i] = w;
    }
    const double rate = double(n - 1) / ((imu.back().tUs - imu.front().tUs) * 1e-6);
    double sigSec = kGravitySigmaSec;
    {
        bool ok;
        double v = qEnvironmentVariable("INSV360_GSIGMA").toDouble(&ok);
        if (ok && v > 0) sigSec = v;
    }
    const double sigma = sigSec * rate;
    if (legacyGravity) {
        gaussBlur(ux, sigma);
        gaussBlur(uy, sigma);
        gaussBlur(uz, sigma);
        gaussBlur(wt, sigma);
    } else {
        // Insta360's gyrolib (MediaSDK 3.1.1, GyroProcessImpl::inputGyroDataBatchWithBoxGravityFilter,
        // traced on an X5 clip: its filter input, output and orientations reproduced to 0.013 deg):
        //   a) the specific force in the gyro world, summed over a centred window of 10 s and
        //      normalised; within 5 s of an end, the window of the first / last full position,
        //   b) then a 2nd order Butterworth low-pass at 0.02 Hz, run forwards and backwards
        //      (zero phase; 6 samples of padding, steady-state initial conditions).
        const long N = long(n);
        const long h = std::min<long>(long(5.0 * rate), (N - 1) / 2);
        std::vector<double> *comp[3] = {&ux, &uy, &uz};
        std::vector<double> box[3];
        for (int k = 0; k < 3; ++k) {
            const std::vector<double> &v = *comp[k];
            std::vector<double> c(n + 1, 0.0);
            for (size_t i = 0; i < n; ++i) c[i + 1] = c[i] + v[i];
            box[k].resize(n);
            for (long i = 0; i < N; ++i) {
                const long j = std::clamp(i, h, N - 1 - h);
                box[k][size_t(i)] = c[size_t(j + h + 1)] - c[size_t(j - h)];
            }
        }
        for (size_t i = 0; i < n; ++i) {
            const double len = std::sqrt(box[0][i] * box[0][i] + box[1][i] * box[1][i] + box[2][i] * box[2][i]);
            for (int k = 0; k < 3; ++k) box[k][i] = len > 0 ? box[k][i] / len : 0.0;
        }
        const double wc = std::tan(M_PI * 0.02 / rate), kk = 1.0 + M_SQRT2 * wc + wc * wc;
        const double b[3] = {wc * wc / kk, 2.0 * wc * wc / kk, wc * wc / kk};
        const double a[3] = {1.0, 2.0 * (wc * wc - 1.0) / kk, (1.0 - M_SQRT2 * wc + wc * wc) / kk};
        // steady-state initial conditions of the direct form II transposed filter (lfilter_zi)
        const double det = (1.0 + a[1]) + a[2];
        const double r0 = b[1] - a[1] * b[0], r1 = b[2] - a[2] * b[0];
        const double zi0 = (r0 + r1) / det, zi1 = ((1.0 + a[1]) * r1 - a[2] * r0) / det;
        auto pass = [&](std::vector<double> &x) {
            double z0 = zi0 * x[0], z1 = zi1 * x[0];
            for (double &v : x) {
                const double y = b[0] * v + z0;
                z0 = b[1] * v - a[1] * y + z1;
                z1 = b[2] * v - a[2] * y;
                v = y;
            }
        };
        const size_t pad = std::min<size_t>(6, n - 1);
        // debug: INSV360_DUMPGRAV = file receiving the filter input, 3 doubles per sample
        if (const QString f = qEnvironmentVariable("INSV360_DUMPGRAV"); !f.isEmpty()) {
            QFile file(f);
            if (file.open(QIODevice::WriteOnly))
                for (size_t i = 0; i < n; ++i) {
                    const double r[3] = {box[0][i], box[1][i], box[2][i]};
                    file.write(reinterpret_cast<const char *>(r), sizeof r);
                }
        }
        for (int k = 0; k < 3; ++k) {
            std::vector<double> e(n + 2 * pad);
            for (size_t i = 0; i < pad; ++i) {
                e[i] = 2.0 * box[k][0] - box[k][pad - i];
                e[pad + n + i] = 2.0 * box[k][n - 1] - box[k][n - 2 - i];
            }
            std::copy(box[k].begin(), box[k].end(), e.begin() + long(pad));
            pass(e);
            std::reverse(e.begin(), e.end());
            pass(e);
            std::reverse(e.begin(), e.end());
            std::copy(e.begin() + long(pad), e.begin() + long(pad + n), comp[k]->begin());
        }
        std::fill(wt.begin(), wt.end(), 1.0);
    }

    // debug: INSV360_STUDIOQ = file of {t_us, w, x, y, z} doubles (Studio's fused orientation,
    // Studio body axes = ours rotated 180 deg about x, Studio world up = +x)
    if (const QString f = qEnvironmentVariable("INSV360_STUDIOQ"); !f.isEmpty()) {
        QFile file(f);
        if (file.open(QIODevice::ReadOnly)) {
            const QByteArray b = file.readAll();
            const double *v = reinterpret_cast<const double *>(b.constData());
            const size_t m = size_t(b.size()) / (5 * sizeof(double));
            m_t.clear(); m_q.clear(); m_w.clear();
            // Studio (decoded from its gyro cache): R = q.toMat(), world_from_body = R^T,
            // world up = +z, body s = (-c_z, -c_y, -c_x) of our camera axes c.
            // Ours: world up = (0,-1,0); Studio world x -> our -z, y -> our x, z -> our -y (heading
            // matched to its FlowState export).
            const Mat3 P{{0, 0, -1, 0, -1, 0, -1, 0, 0}};
            const Mat3 M{{0, 1, 0, 0, 0, -1, -1, 0, 0}};
            for (size_t i = 0; i < m; ++i) {
                const double *r = v + 5 * i;
                const Quat q{r[1], r[2], r[3], r[4]};
                m_t.push_back(int64_t(r[0]));
                m_q.push_back(Quat::fromMat(M * q.toMat().transposed() * P));
                m_w.push_back(Vec3{});
            }
            // angular velocity from the original IMU (for rolling shutter)
            for (size_t i = 0; i < m; ++i) {
                auto it = std::lower_bound(imu.begin(), imu.end(), m_t[i], [](const ImuSample &s, int64_t t) { return s.tUs < t; });
                if (it != imu.end()) m_w[i] = imuToCam(it->gyr);
            }
            return true;
        }
    }

    // 3) per sample, rotate the gyro world so that the estimated up is (0,-1,0)
    // The world is levelled by the shortest rotation that brings the measured up onto the
    // camera's long body axis (-x, the X5 is held upright), then turned so that this axis
    // becomes our world up (0,-1,0). This is how Insta360 Studio defines its world frame
    // (seen in its gyro cache): the initial heading is that of the camera, minimally levelled.
    // Levelling onto -y instead (a ~90 deg rotation for an upright camera) makes the heading
    // depend on small errors of the estimated up.
    m_q.resize(n);
    const bool legacy = qEnvironmentVariableIntValue("INSV360_UPAXIS") == 1; // debug
    const Vec3 worldUp = legacy ? Vec3{0, -1, 0} : Vec3{-1, 0, 0};
    const Quat toOurs = legacy ? Quat{} : Quat::fromAxisAngle(Vec3{0, 0, 1}, M_PI / 2);
    Vec3 lastUp = worldUp;
    auto shortest = [](const Vec3 &from, const Vec3 &to) {
        const Vec3 axis = from.cross(to);
        return axis.norm() > 1e-12 ? Quat::fromAxisAngle(axis, std::atan2(axis.norm(), from.dot(to))) : Quat{};
    };
    Vec3 up0{};
    Quat level0;
    for (size_t i = 0; i < n; ++i) {
        Vec3 up = wt[i] > 1e-6 ? Vec3{ux[i], uy[i], uz[i]} * (1.0 / wt[i]) : lastUp;
        if (up.norm() < 1e-6) up = lastUp;
        up = up * (1.0 / up.norm());
        lastUp = up;
        if (legacyGravity) {
            m_q[i] = toOurs * shortest(up, worldUp) * qg[i];
            continue;
        }
        // gyrolib levels the first sample by the shortest rotation, and every later one by the
        // shortest rotation of its vertical onto the first one's: levelling each sample on its
        // own (as above) lets the heading wander with the drift of the vertical (0.4 deg in 40 s)
        if (i == 0) { up0 = up; level0 = toOurs * shortest(up, worldUp); }
        m_q[i] = level0 * shortest(up, up0) * qg[i];
    }

    // 4) heading. The open-loop levelling above leaves the heading to the raw gyro integral,
    //    which drifted up to 44 deg from Studio's over a 16 min ride. Studio's fusion is closed
    //    loop: the accelerometer correction also constrains the heading whenever the camera
    //    leans (turns). A Mahony filter (kp = 0.05 rad/s per g, raw specific force, no bias
    //    integrator) run forwards and backwards and averaged (zero phase) follows Studio's
    //    heading within 3.3 deg max over the same ride. Its own vertical is less accurate
    //    (0.57 deg median vs 0.25), so only its heading is kept: each orientation is re-levelled
    //    onto the vertical of step 3 by the shortest body rotation.
    if (qEnvironmentVariableIntValue("INSV360_HEADING_LEGACY") != 1) {
        constexpr double kp = 0.05;
        auto conj = [](const Quat &a) { return Quat{a.w, -a.x, -a.y, -a.z}; };
        auto rot = [](const Quat &a, const Vec3 &v) { return a.toMat() * v; };
        const Vec3 up{0, -1, 0};
        auto step = [&](Quat q, size_t i, double dt, double sign) {
            const Vec3 g = imuToCam(imu[i].gyr) * sign;
            const Vec3 m = imuToCam(imu[i].acc);
            const Vec3 v = rot(conj(q), up);           // predicted up, body frame
            const Vec3 w = g + m.cross(v) * kp;
            const double th = w.norm() * dt;
            if (th > 0) q = q * Quat::fromAxisAngle(w, th);
            q.normalize();
            return q;
        };
        std::vector<Quat> fwd(n);
        fwd[0] = m_q[0];
        for (size_t i = 1; i < n; ++i)
            fwd[i] = step(fwd[i - 1], i, (imu[i].tUs - imu[i - 1].tUs) * 1e-6, 1.0);
        Quat b = fwd[n - 1];
        for (size_t i = n - 1; i-- > 0;) {
            b = step(b, i + 1, (imu[i + 1].tUs - imu[i].tUs) * 1e-6, -1.0);
            const Quat mid = Quat::slerp(fwd[i], b, 0.5);
            // re-level: body rotation C taking our up (from m_q) onto mid's up, q = mid * C
            const Vec3 uv = rot(conj(m_q[i]), up), uh = rot(conj(mid), up);
            const Vec3 ax = uv.cross(uh);
            const Quat C = ax.norm() > 1e-12 ? Quat::fromAxisAngle(ax, std::atan2(ax.norm(), uv.dot(uh))) : Quat{};
            fwd[i] = mid * C;
        }
        fwd[n - 1] = m_q[n - 1];
        for (size_t i = 0; i + 1 < n; ++i) { fwd[i].normalize(); m_q[i] = fwd[i]; }
    }
    // debug: INSV360_DUMPIMU = file receiving {t_us, gyro xyz, acc xyz} doubles (camera axes)
    if (const QString f = qEnvironmentVariable("INSV360_DUMPIMU"); !f.isEmpty()) {
        QFile file(f);
        if (file.open(QIODevice::WriteOnly)) {
            for (size_t i = 0; i < n; ++i) {
                const Vec3 g = imuToCam(imu[i].gyr), a = imuToCam(imu[i].acc);
                const double r[7] = {double(imu[i].tUs), g.x, g.y, g.z, a.x, a.y, a.z};
                file.write(reinterpret_cast<const char *>(r), sizeof r);
            }
        }
    }
    // debug: INSV360_DUMPQ = file receiving {t_us, w, x, y, z} doubles of our world_from_camera
    if (const QString f = qEnvironmentVariable("INSV360_DUMPQ"); !f.isEmpty()) {
        QFile file(f);
        if (file.open(QIODevice::WriteOnly)) {
            for (size_t i = 0; i < n; ++i) {
                const double r[5] = {double(m_t[i]), m_q[i].w, m_q[i].x, m_q[i].y, m_q[i].z};
                file.write(reinterpret_cast<const char *>(r), sizeof r);
            }
        }
    }
    return true;
}

Quat Stabilizer::orientationAt(int64_t t) const
{
    if (t <= m_t.front()) return m_q.front();
    if (t >= m_t.back()) return m_q.back();
    auto it = std::upper_bound(m_t.begin(), m_t.end(), t);
    size_t i = size_t(it - m_t.begin());
    double f = double(t - m_t[i - 1]) / double(m_t[i] - m_t[i - 1]);
    return Quat::slerp(m_q[i - 1], m_q[i], f);
}

// Insta360 Studio's map shader (SPIR-V in Studio.exe) gets 51 quaternions per frame spread over
// the readout and slerps between them at the sensor row of each pixel. A single mean angular
// velocity cannot follow vibrations within the ~21 ms readout and leaves a wobble.
std::vector<RsPath> Stabilizer::frameRsPaths(const std::vector<int64_t> &times, double readoutSec,
                                             const StabSettings &s) const
{
    std::vector<RsPath> out(times.size());
    for (auto &p : out) p.fill(Quat{});
    if (m_q.empty() || readoutSec <= 0) return out;
    const int64_t toff = int64_t((s.timeOffsetMs + debugTimeOffsetMs()) * 1000.0);
    auto conj = [](const Quat &a) { return Quat{a.w, -a.x, -a.y, -a.z}; };
    for (size_t k = 0; k < times.size(); ++k) {
        const int64_t tc = times[k] + toff;
        const Quat qcInv = conj(orientationAt(tc));
        for (int i = 0; i < kRsSamples; ++i) {
            const double f = double(i) / double(kRsSamples - 1) - 0.5;
            Quat q = qcInv * orientationAt(tc + int64_t(std::llround(f * readoutSec * 1e6)));
            q.normalize();
            if (q.w < 0) q = {-q.w, -q.x, -q.y, -q.z};
            out[k][size_t(i)] = q;
        }
    }
    return out;
}

std::vector<Mat3> Stabilizer::frameRotations(const std::vector<int64_t> &times, const StabSettings &s) const
{
    const double d2r = M_PI / 180.0;
    const Mat3 offset = Mat3::rotY(s.yawOffsetDeg * d2r) * Mat3::rotX(-s.pitchOffsetDeg * d2r) *
                        Mat3::rotZ(s.rollOffsetDeg * d2r);
    std::vector<Mat3> out(times.size());
    if (s.mode == StabMode::Off || m_q.empty()) {
        for (auto &m : out) m = bodyFrame() * offset;
        return out;
    }

    const int64_t toff = int64_t((s.timeOffsetMs + debugTimeOffsetMs()) * 1000.0);
    const Mat3 fix = leveledFrame();
    // Direction lock follows the forward axis expressed in the levelled camera frame.
    // Its horizontal projection changes with camera roll.
    const Vec3 forward{0, 0, 1};
    const Vec3 headingAxis = s.mode == StabMode::Follow ? fix * forward : forward;
    std::vector<Mat3> wfc(times.size());
    std::vector<double> heading(times.size()), weight(times.size());
    for (size_t k = 0; k < times.size(); ++k) {
        wfc[k] = orientationAt(times[k] + toff).toMat();
        heading[k] = headingOf(wfc[k], headingAxis, &weight[k]);
    }
    if (s.mode == StabMode::Tilt || s.mode == StabMode::Vibration) {
        // Insta360 Studio, decompiled (gyrolib FootageRotation3dFilter_FIR):
        //   "Récupération d'inclinaison" (stab type 23, 0x145c39bd0): the full camera orientation
        //     sampled per frame is averaged over a centred window of 2*floor(n/2)+1 frames,
        //     n = max(35, int(3 s / dt)) (0x145bf5980), then smoothed by 120 passes of
        //     q_i <- mean(q_i-1, q_i, q_i+1) (0x145bf7070). Each step is followed by a clamp of the
        //     deviation from the raw orientation, which only acts when the view would leave the
        //     image: never for a 360 output. Matches its export within 0.05 deg (median).
        //   "Réduction des vibrations" (stab type 24, 0x145c39480): no window average; up to 30
        //     of the same 3-tap passes, stopping once no orientation moves by 0.1 deg or more.
        // End points are kept. Quaternion means are sign-aligned normalised sums (equal to
        // Studio's Markley eigenvector mean for such close rotations).
        const long n = long(times.size());
        std::vector<Quat> q(times.size());
        for (long k = 0; k < n; ++k) {
            q[size_t(k)] = orientationAt(times[size_t(k)] + toff);
            if (k && dot4(q[size_t(k)], q[size_t(k - 1)]) < 0) q[size_t(k)] = neg(q[size_t(k)]);
        }
        std::vector<Quat> sm = q;
        if (s.mode == StabMode::Tilt && n > 2) {
            const double dt = 1e-6 * double(times.back() - times.front()) / double(n - 1);
            const int h = std::max(35, int(3.0 / dt)) / 2;
            std::vector<Quat> c(size_t(n) + 1, Quat{0, 0, 0, 0});
            for (long i = 0; i < n; ++i) c[size_t(i) + 1] = add(c[size_t(i)], q[size_t(i)]);
            for (long i = 0; i < n; ++i) {
                const long r = std::min<long>({h, i, n - 1 - i});
                Quat m = sub(c[size_t(i + r + 1)], c[size_t(i - r)]);
                m.normalize();
                sm[size_t(i)] = m;
            }
        }
        const int passes = s.mode == StabMode::Tilt ? 120 : 30;
        const double stopCos = std::cos(0.5 * 0.1 * M_PI / 180.0);
        std::vector<Quat> tmp(sm.size());
        for (int it = 0; it < passes && n > 2; ++it) {
            tmp = sm;
            double minDot = 1.0;
            for (long i = 1; i + 1 < n; ++i) {
                Quat m = add(add(tmp[size_t(i - 1)], tmp[size_t(i)]), tmp[size_t(i + 1)]);
                m.normalize();
                minDot = std::min(minDot, std::abs(dot4(m, tmp[size_t(i)])));
                sm[size_t(i)] = m;
            }
            if (s.mode == StabMode::Vibration && minDot > stopCos) break;
        }
        for (size_t k = 0; k < times.size(); ++k)
            // output -> smoothed body -> world -> current camera
            out[k] = wfc[k].transposed() * sm[k].toMat() * bodyFrame() * offset;
        return out;
    }

    // unwrap
    for (size_t k = 1; k < heading.size(); ++k) {
        double d = heading[k] - heading[k - 1];
        heading[k] -= std::round(d / (2 * M_PI)) * 2 * M_PI;
    }

    std::vector<double> yaw(times.size());
    if (s.mode == StabMode::Lock) {
        // Studio's FlowState view is its levelled world frame as is (heading 0 = the camera's
        // heading at the start of the IMU record, see prepare()); measured within ~1 deg over
        // a whole clip against its export.
        std::fill(yaw.begin(), yaw.end(), 0.0);
    } else {
        // Insta360 Studio's kZDirectional (decompiled, gyrolib FootageRotation3dFilter_FIR,
        // 0x145c3a800): the front-lens heading of each frame, unwrapped, is
        //   1) averaged over a centred window of 2*floor(n/2)+1 frames, n = max(35, int(3 s / dt))
        //      (Markley quaternion mean of the heading rotations, 0x145bf5980),
        //   2) then smoothed by 300 passes of q_i <- mean(q_i-1, q_i, q_i+1), end points fixed
        //      (0x145bf65f0 / 0x145bf4700).
        // Reproduces its export within 0.2 deg rms. followSmoothSec is the window (Studio: 3 s).
        const long nReal = long(times.size());
        const double dt = nReal > 1 ? 1e-6 * double(times.back() - times.front()) / double(nReal - 1) : 1.0 / 30;
        // debug: INSV360_YAWEXT="pre,post" (seconds) = also average over virtual frames before the
        // first and after the last one, as far as the IMU record goes. Tried as an explanation of
        // the remaining difference to Studio in the first and last 3 s (0.5 and 0.8 deg): it is
        // not one (heading std vs Studio 0.15 -> 0.22 deg with the 0.77 s of IMU before the first
        // frame, 1.1 deg with the 0.2 s after the last)
        std::vector<double> headX = heading;
        long preN = 0;
        if (const QStringList f = qEnvironmentVariable("INSV360_YAWEXT").split(','); f.size() == 2 && !m_t.empty()) {
            const int64_t dtUs = int64_t(std::llround(dt * 1e6));
            std::vector<double> before, after;
            for (long j = 1; j * dt <= f[0].toDouble(); ++j) {
                const int64_t t = times.front() + toff - j * dtUs;
                if (t < m_t.front()) break;
                before.push_back(headingOf(orientationAt(t).toMat(), headingAxis, nullptr));
            }
            for (long j = 1; j * dt <= f[1].toDouble(); ++j) {
                const int64_t t = times.back() + toff + j * dtUs;
                if (t > m_t.back()) break;
                after.push_back(headingOf(orientationAt(t).toMat(), headingAxis, nullptr));
            }
            preN = long(before.size());
            headX.assign(before.rbegin(), before.rend());
            headX.insert(headX.end(), heading.begin(), heading.end());
            headX.insert(headX.end(), after.begin(), after.end());
            for (size_t k = 1; k < headX.size(); ++k)
                headX[k] -= std::round((headX[k] - headX[k - 1]) / (2 * M_PI)) * 2 * M_PI;
        }
        std::vector<double> &yawOut = yaw;
        {
        const std::vector<double> &heading = headX; // (shadows: the series below may be the extended one)
        std::vector<double> yaw(headX.size());
        const long n = long(headX.size());
        const double winSec = s.followSmoothSec;
        const int h = std::max(35, int(winSec / dt)) / 2;
        // The Markley mean of rotations about one axis is the circular mean of their angles
        // (the direction of the summed unit vectors), not the mean of the unwrapped angles:
        // the two differ by degrees when the camera swings widely within the window (5.7 deg
        // on the test clip, where the arithmetic mean was used until 2026-12).
        // debug: INSV360_YAWMEAN_LEGACY=1 = arithmetic mean
        const bool arith = qEnvironmentVariableIntValue("INSV360_YAWMEAN_LEGACY") == 1;
        std::vector<double> c(size_t(n) + 1, 0.0), cc(size_t(n) + 1, 0.0), cs(size_t(n) + 1, 0.0);
        for (long i = 0; i < n; ++i) {
            c[size_t(i) + 1] = c[size_t(i)] + heading[size_t(i)];
            cc[size_t(i) + 1] = cc[size_t(i)] + std::cos(heading[size_t(i)]);
            cs[size_t(i) + 1] = cs[size_t(i)] + std::sin(heading[size_t(i)]);
        }
        // A brief jolt when recording starts or stops can dominate a one-sided mean.
        // Anchor only incomplete boundary windows to the median local heading.
        const long endHalf = std::clamp<long>(std::lround((4.0 / 30.0) / dt), 1, h);
        std::vector<double> boundary;
        for (long i = 0; i < n; ++i) {
            if (arith) {
                const long r = std::min<long>({h, i, n - 1 - i}); // shrinking symmetric window
                yaw[size_t(i)] = (c[size_t(i + r + 1)] - c[size_t(i - r)]) / double(2 * r + 1);
                continue;
            }
            const long r = std::min<long>(h, std::max<long>(endHalf, std::min<long>(i, n - 1 - i)));
            const size_t hi = size_t(std::min<long>(n - 1, i + r) + 1), lo = size_t(std::max<long>(0, i - r));
            double y = std::atan2(cs[hi] - cs[lo], cc[hi] - cc[lo]);
            if (i < endHalf || n - 1 - i < endHalf) {
                const double centre = heading[size_t(i)];
                boundary.clear();
                for (size_t j = lo; j < hi; ++j)
                    boundary.push_back(std::remainder(heading[j] - centre, 2 * M_PI));
                std::sort(boundary.begin(), boundary.end());
                y = centre + 0.5 * (boundary[(boundary.size() - 1) / 2] + boundary[boundary.size() / 2]);
            }
            // same turn as the heading it averages, then continuous from frame to frame
            const double ref = i == 0 ? heading[0] : yaw[size_t(i - 1)];
            y -= std::round((y - ref) / (2 * M_PI)) * 2 * M_PI;
            yaw[size_t(i)] = y;
        }
        std::vector<double> tmp(yaw.size());
        for (int it = 0; it < 300 && n > 2; ++it) {
            tmp = yaw;
            for (long i = 1; i + 1 < n; ++i)
                yaw[size_t(i)] = (tmp[size_t(i - 1)] + tmp[size_t(i)] + tmp[size_t(i + 1)]) / 3.0;
        }
        for (long k = 0; k < nReal; ++k) yawOut[size_t(k)] = yaw[size_t(preN + k)];
        }
    }

    // debug: INSV360_DUMPYAW = file receiving {t_us, camera heading, view yaw, heading weight} doubles per frame
    if (const QString f = qEnvironmentVariable("INSV360_DUMPYAW"); !f.isEmpty()) {
        QFile file(f);
        if (file.open(QIODevice::WriteOnly))
            for (size_t k = 0; k < times.size(); ++k) {
                const double r[4] = {double(times[k]), heading[k], yaw[k], weight[k]};
                file.write(reinterpret_cast<const char *>(r), sizeof r);
            }
    }

    // Residual boresight bias measured against the X5 direction-lock export.
    double yawBias = s.mode == StabMode::Follow ? -0.07 * d2r : 0.0;
    if (const QString f = qEnvironmentVariable("INSV360_YAWBIAS"); !f.isEmpty()) yawBias = f.toDouble() * d2r; // debug, degrees
    for (size_t k = 0; k < times.size(); ++k)
        out[k] = fix * wfc[k].transposed() * Mat3::rotY(yaw[k] + yawBias) * offset;
    return out;
}
