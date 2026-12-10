#include "SeamFinder.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {
constexpr double kInf = 1e9;
// rows of the strip covering one turn: the strip spans 400 deg, its ends overlap
const int kTurn = int(std::lround(360.0 / SeamFinder::kDegPerPx));               // 486
const int kRow0 = int(std::lround((-180.0 - SeamFinder::kPhi0) / SeamFinder::kDegPerPx)); // 27

double smoothstep(double a, double b, double x)
{
    const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
// blend width: full on the seam circle over distant scenery, narrow for a close subject (one
// lens shown rather than a ghost of both) and for a displaced seam
double widthFor(double shiftDeg, double nearness, const SeamFinder::Params &p)
{
    const double k = std::max(nearness, smoothstep(0.3, 3.0, std::abs(shiftDeg)));
    return p.blendDeg - (p.blendDeg - std::min(p.minBlendDeg, p.blendDeg)) * k;
}
}

void SeamFinder::reset()
{
    m_target.clear();
    m_cur.clear();
    m_near.clear();
    m_nearCur.clear();
}

void SeamFinder::update(const std::vector<float> &cost, const std::vector<float> &flow, const Params &pIn)
{
    Params p = pIn;
    if (cost.size() != size_t(kCostW) * kCostH) return;
    const int W = kCostW, R = kTurn;
    const double colDeg = kDegPerPx / kScale;

    // cost per unique strip row: mean over its kScale sub-rows, then a light blur (3 rows x 3 columns)
    std::vector<float> c(size_t(R) * W);
    for (int r = 0; r < R; ++r)
        for (int x = 0; x < W; ++x) {
            double s = 0;
            bool ok = true;
            for (int k = 0; k < kScale; ++k) {
                const float v = cost[size_t((kRow0 + r) * kScale + k) * W + x];
                if (v < 0) { ok = false; break; }
                s += v;
            }
            c[size_t(r) * W + x] = ok ? float(s / kScale) : -1.f;
        }
    std::vector<float> b(c.size());
    for (int r = 0; r < R; ++r)
        for (int x = 0; x < W; ++x) {
            if (c[size_t(r) * W + x] < 0) { b[size_t(r) * W + x] = -1.f; continue; }
            double s = 0;
            int n = 0;
            for (int dr = -1; dr <= 1; ++dr)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = x + dx;
                    if (xx < 0 || xx >= W) continue;
                    const float v = c[size_t((r + dr + R) % R) * W + xx];
                    if (v >= 0) { s += v; ++n; }
                }
            b[size_t(r) * W + x] = float(s / n);
        }

    const std::vector<float> raw = b; // disagreement as rendered, before the weighting below

    // Closeness of the scene, from the flow (parallax). The seam should cross what is far: there
    // the lenses can only disagree on fine texture, which a blend hides, while a close subject
    // is doubled. So the disagreement counts in proportion to the closeness of each point, plus
    // a constant for a close subject even where it happens to match (plain surfaces).
    // Per row: closeness over the middle of the strip (+-8 deg), for the blend width.
    std::vector<double> nearness(static_cast<size_t>(R), 1.0);
    if (flow.size() == size_t(kStripW) * kStripH * 4) {
        std::vector<double> g(size_t(R) * kStripW), m(static_cast<size_t>(R));
        for (int r = 0; r < R; ++r) {
            double mx = 0;
            for (int x = 0; x < kStripW; ++x) {
                const float *f = &flow[(size_t(kRow0 + r) * kStripW + size_t(x)) * 4];
                const double v = std::max(std::hypot(double(f[0]), double(f[1])), std::hypot(double(f[2]), double(f[3])));
                g[size_t(r) * kStripW + x] = smoothstep(p.nearLo, p.nearHi, v);
                if (std::abs(x - kStripW / 2) <= 11) mx = std::max(mx, v);
            }
            m[size_t(r)] = mx;
        }
        for (int r = 0; r < R; ++r) {
            double n = 0;
            for (int k = -3; k <= 3; ++k) n += smoothstep(p.nearLo, p.nearHi, m[size_t((r + k + R) % R)]);
            nearness[size_t(r)] = n / 7;
            for (int x = 0; x < W; ++x) {
                float &v = b[size_t(r) * W + x];
                if (v < 0) continue;
                // closeness at this cost column: linear between strip pixels
                const double fx = std::clamp((x + 0.5) / kScale - 0.5, 0.0, double(kStripW - 1));
                const int x0 = int(fx), x1 = std::min(x0 + 1, kStripW - 1);
                const double gg = g[size_t(r) * kStripW + x0] * (1 - (fx - x0)) + g[size_t(r) * kStripW + x1] * (fx - x0);
                v = float(gg * p.nearCost + gg * gg * double(v));
            }
        }
    } else {
        p.centerCost *= 6;
    }

    // candidate blend centres: every 2 cost columns
    const double stepDeg = 2 * colDeg;
    const int J = int(p.maxShiftDeg / stepDeg), NJ = 2 * J + 1;
    std::vector<double> shift(NJ), unary(size_t(R) * NJ);
    for (int j = 0; j < NJ; ++j) shift[size_t(j)] = (j - J) * stepDeg;
    // disagreement over a blend centred s degrees off the seam circle, on row r: the columns
    // inside the blend weighted by how much both lenses show, 4 a (1 - a); root mean square: a
    // ghost is a local disagreement (an eye, an edge). < 0: a lens does not cover the blend.
    auto bandCost = [&](const std::vector<float> &buf, int r, double s, double width) {
        const double xc = s / colDeg + 0.5 * W - 0.5, half = 0.5 * width; // column of the blend centre
        const int x0 = int(std::ceil(xc - half / colDeg)), x1 = int(std::floor(xc + half / colDeg));
        if (x0 < 0 || x1 >= W) return -1.0;
        double acc = 0, wsum = 0;
        for (int x = x0; x <= x1; ++x) {
            const float v = buf[size_t(r) * W + x];
            if (v < 0) return -1.0;
            const double a = std::clamp(0.5 + (x - xc) * colDeg / (2 * half), 0.0, 1.0);
            const double w = 4 * a * (1 - a) + 0.05;
            acc += w * double(v) * double(v);
            wsum += w;
        }
        return wsum > 0 ? std::sqrt(acc / wsum) : -1.0;
    };
    for (int j = 0; j < NJ; ++j) {
        const double s = shift[size_t(j)];
        for (int r = 0; r < R; ++r) {
            const double bc = bandCost(b, r, s, widthFor(s, nearness[size_t(r)], p));
            double u = bc >= 0 ? bc + p.centerCost * std::abs(s) : kInf;
            if (j == J && u >= kInf) u = 1e6; // the seam circle is always allowed
            if (u < kInf && m_target.size() == size_t(R)) u += p.holdCost * std::abs(s - m_target[size_t(r)]);
            unary[size_t(r) * NJ + j] = u;
        }
    }

    // dynamic programming along the seam, over two turns so that the ends agree
    const int L = 2 * R;
    std::vector<double> acc(size_t(L) * NJ);
    std::vector<signed char> from(size_t(L) * NJ);
    for (int j = 0; j < NJ; ++j) acc[size_t(j)] = unary[size_t(j)];
    const double trans = p.smoothCost * stepDeg;
    for (int l = 1; l < L; ++l)
        for (int j = 0; j < NJ; ++j) {
            double best = kInf * 10;
            int bd = 0;
            for (int dj = -1; dj <= 1; ++dj) {
                const int k = j + dj;
                if (k < 0 || k >= NJ) continue;
                const double v = acc[size_t(l - 1) * NJ + k] + (dj ? trans : 0.0);
                if (v < best) { best = v; bd = dj; }
            }
            acc[size_t(l) * NJ + j] = best + unary[size_t(l % R) * NJ + j];
            from[size_t(l) * NJ + j] = static_cast<signed char>(bd);
        }
    int j = int(std::min_element(acc.begin() + ptrdiff_t(size_t(L - 1) * NJ), acc.end()) - (acc.begin() + ptrdiff_t(size_t(L - 1) * NJ)));
    std::vector<double> path(static_cast<size_t>(L));
    for (int l = L - 1; l >= 0; --l) {
        path[size_t(l)] = shift[size_t(j)];
        j += from[size_t(l) * NJ + j];
    }
    // middle turn (rows R/2 .. R/2 + R), smoothed along the seam
    std::vector<double> t(static_cast<size_t>(R));
    for (int l = R / 2; l < R / 2 + R; ++l) t[size_t(l % R)] = path[size_t(l)];
    // A narrow blend is only better where the lenses agree across it. Where they cannot (a hand
    // on the camera: each lens sees another side of it), it would be a hard edge: there the
    // seam stays on the seam circle with the full blend, as without this.
    std::vector<double> q(static_cast<size_t>(R));
    for (int r = 0; r < R; ++r) {
        const double bc = bandCost(raw, r, t[size_t(r)], widthFor(t[size_t(r)], nearness[size_t(r)], p));
        q[size_t(r)] = bc >= 0 ? 1.0 - smoothstep(p.agreeLo, p.agreeHi, bc) : 0.0;
    }
    m_target.assign(size_t(R), 0.0);
    m_near.assign(size_t(R), 0.0);
    for (int r = 0; r < R; ++r) {
        double s = 0, qq = 1.0;
        for (int k = -2; k <= 2; ++k) s += t[size_t((r + k + R) % R)];
        for (int k = -4; k <= 4; ++k) qq = std::min(qq, q[size_t((r + k + R) % R)]);
        m_target[size_t(r)] = qq * s / 5;
        m_near[size_t(r)] = qq * nearness[size_t(r)];
    }
    if (m_cur.size() != size_t(R)) { m_cur = m_target; m_nearCur = m_near; }
}

void SeamFinder::step(const Params &p, std::vector<float> &out)
{
    out.assign(size_t(kStripH) * 2, 0.f);
    const int R = kTurn;
    if (m_cur.size() != size_t(R)) {
        for (int r = 0; r < kStripH; ++r) out[size_t(r) * 2 + 1] = float(p.blendDeg);
        return;
    }
    for (int r = 0; r < R; ++r) {
        m_cur[size_t(r)] += p.gain * (m_target[size_t(r)] - m_cur[size_t(r)]);
        m_nearCur[size_t(r)] += p.gain * (m_near[size_t(r)] - m_nearCur[size_t(r)]);
    }
    for (int r = 0; r < kStripH; ++r) {
        const size_t u = size_t(((r - kRow0) % R + R) % R);
        const double s = m_cur[u];
        out[size_t(r) * 2] = float(s);
        out[size_t(r) * 2 + 1] = float(widthFor(s, m_nearCur[u], p));
    }
}
