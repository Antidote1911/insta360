#include "ImageFusion.h"

#include <QString>

#include <algorithm>
#include <cmath>

namespace {

constexpr int W = ImageFusion::kW, H = ImageFusion::kH;
constexpr int PAD = 6;              // round(W * 0.03), wrapped
constexpr int PW = W + 2 * PAD;     // 212
constexpr int R0A = 40, R0B = 51;   // lens 0 unknowns: pano rows 40..51
constexpr int R1A = 48, R1B = 59;   // lens 1 unknowns: pano rows 48..59
constexpr int NR = 12;              // rows per lens
constexpr int NV = 2 * NR * PW;     // unknowns per channel
constexpr double LAMBDA = 0.1;

inline int var(int lens, int localRow, int pc) { return (lens * NR + localRow) * PW + pc; }

struct Eq { int a, b; double ca, cb; double rhs; }; // ca x[a] + cb x[b] = rhs (b < 0: single term)

void rgbToYuv(const double *rgb, double *yuv)
{
    const double r = rgb[0], g = rgb[1], b = rgb[2];
    yuv[0] = 0.299 * r + 0.587 * g + 0.114 * b;
    yuv[1] = -0.168736 * r - 0.331264 * g + 0.5 * b + 128.0;
    yuv[2] = 0.5 * r - 0.418688 * g - 0.081312 * b + 128.0;
}

void yuvToRgb(const double *yuv, double *rgb)
{
    const double y = yuv[0], cb = yuv[1] - 128.0, cr = yuv[2] - 128.0;
    rgb[0] = y + 1.402 * cr;
    rgb[1] = y - 0.34414 * cb - 0.71414 * cr;
    rgb[2] = y + 1.772 * cb;
}

// smoothness equations of one lens (Studio's order: interior vertical then horizontal, last
// column vertical, last row horizontal; the order does not change the solution)
void smoothEqs(int lens, std::vector<Eq> &eqs)
{
    for (int r = 0; r < NR; ++r)
        for (int c = 0; c < PW; ++c) {
            if (r < NR - 1) eqs.push_back({var(lens, r, c), var(lens, r + 1, c), LAMBDA, -LAMBDA, 0.0});
            if (c < PW - 1) eqs.push_back({var(lens, r, c), var(lens, r, c + 1), LAMBDA, -LAMBDA, 0.0});
        }
}

// preconditioned conjugate gradients on A^T A x = A^T b (matrix-free)
void solve(const std::vector<Eq> &eqs, std::vector<double> &x, int maxIter, double tol)
{
    std::vector<double> diag(NV, 0.0), atb(NV, 0.0);
    for (const Eq &e : eqs) {
        diag[e.a] += e.ca * e.ca;
        atb[e.a] += e.ca * e.rhs;
        if (e.b >= 0) { diag[e.b] += e.cb * e.cb; atb[e.b] += e.cb * e.rhs; }
    }
    auto normalMul = [&](const std::vector<double> &v, std::vector<double> &out) {
        std::fill(out.begin(), out.end(), 0.0);
        for (const Eq &e : eqs) {
            const double av = e.ca * v[e.a] + (e.b >= 0 ? e.cb * v[e.b] : 0.0);
            out[e.a] += e.ca * av;
            if (e.b >= 0) out[e.b] += e.cb * av;
        }
    };
    std::vector<double> r(NV), z(NV), p(NV), q(NV);
    normalMul(x, q);
    double rhsNorm = 0.0;
    for (int i = 0; i < NV; ++i) { r[i] = atb[i] - q[i]; rhsNorm += atb[i] * atb[i]; }
    rhsNorm = std::sqrt(rhsNorm);
    if (rhsNorm == 0.0) { std::fill(x.begin(), x.end(), 0.0); return; }
    auto norm = [](const std::vector<double> &v) { double s = 0; for (double a : v) s += a * a; return std::sqrt(s); };
    if (norm(r) <= tol * rhsNorm) return;
    for (int i = 0; i < NV; ++i) { z[i] = diag[i] > 0 ? r[i] / diag[i] : 0.0; p[i] = z[i]; }
    double rz = 0.0;
    for (int i = 0; i < NV; ++i) rz += r[i] * z[i];
    for (int it = 0; it < maxIter; ++it) {
        normalMul(p, q);
        double pq = 0.0;
        for (int i = 0; i < NV; ++i) pq += p[i] * q[i];
        if (pq <= 0.0) break;
        const double alpha = rz / pq;
        for (int i = 0; i < NV; ++i) { x[i] += alpha * p[i]; r[i] -= alpha * q[i]; }
        if (norm(r) <= tol * rhsNorm) break;
        double rz2 = 0.0;
        for (int i = 0; i < NV; ++i) { z[i] = diag[i] > 0 ? r[i] / diag[i] : 0.0; rz2 += r[i] * z[i]; }
        const double beta = rz2 / rz;
        rz = rz2;
        for (int i = 0; i < NV; ++i) p[i] = z[i] + beta * p[i];
    }
}

// 11 x 3 box blur of rows [r0, r1] of a 100 x 200 x 3 map: wrap horizontally, reflect-101
// vertically inside the row range
void boxBlur(std::vector<float> &m, int r0, int r1)
{
    const std::vector<float> src = m;
    auto refl = [&](int r) {
        const int n = r1 - r0 + 1;
        int k = r - r0;
        if (n == 1) return r0;
        while (k < 0 || k >= n) k = k < 0 ? -k : 2 * (n - 1) - k;
        return r0 + k;
    };
    for (int r = r0; r <= r1; ++r)
        for (int c = 0; c < W; ++c)
            for (int ch = 0; ch < 3; ++ch) {
                double s = 0.0;
                for (int dr = -1; dr <= 1; ++dr)
                    for (int dc = -5; dc <= 5; ++dc)
                        s += src[(size_t(refl(r + dr)) * W + size_t((c + dc + W) % W)) * 3 + ch];
                m[(size_t(r) * W + c) * 3 + ch] = float(s / 33.0);
            }
}

} // namespace

void ImageFusion::update(const std::vector<float> &band, std::array<std::vector<float>, 2> &gains)
{
    // band colours, rounded to 8 bits like Studio's BGR band images; validity
    auto at = [&](int lens, int row, int col, int k) {
        return band[((size_t(lens) * kBandRows + row) * W + col) * 4 + k];
    };
    // original YUV of each lens on its unknown rows (band edge rows replicated outwards)
    auto bandRowOf = [](int panoRow) { return std::clamp(panoRow - kBandRow0, 0, kBandRows - 1); };
    auto origRgb = [&](int lens, int panoRow, int col, double *rgb) {
        const int br = bandRowOf(panoRow);
        for (int k = 0; k < 3; ++k) rgb[k] = std::clamp(std::round(double(at(lens, br, col, k))), 0.0, 255.0);
    };

    // weight map (bcv weight map, FUN_145d43d60): 3 x 3 x 3 patches of both lenses compared by
    // normalized cross-correlation; a patch with NCC > 0.96 and RMS difference < 80 adds one
    // to each of its pixels; a pixel's data equation is weighted 1 + 0.2 (m - 1), m > 0
    std::vector<int> wm(size_t(kBandRows) * W, 0);
    int nGood = 0, nSimilar = 0;
    for (int br = 1; br < kBandRows - 1; ++br)
        for (int col = 0; col < W; ++col) {
            double a[27], b[27];
            int n = 0;
            bool ok = true;
            for (int dr = -1; dr <= 1 && ok; ++dr)
                for (int dc = -1; dc <= 1; ++dc) {
                    const int cc = (col + dc + W) % W;
                    if (at(0, br + dr, cc, 3) < 0.5f || at(1, br + dr, cc, 3) < 0.5f) { ok = false; break; }
                    for (int k = 0; k < 3; ++k, ++n) {
                        a[n] = std::round(double(at(0, br + dr, cc, k)));
                        b[n] = std::round(double(at(1, br + dr, cc, k)));
                    }
                }
            if (!ok) continue;
            double ma = 0, mb = 0;
            for (int k = 0; k < 27; ++k) { ma += a[k]; mb += b[k]; }
            ma /= 27; mb /= 27;
            double sab = 0, saa = 0, sbb = 0, ssd = 0;
            for (int k = 0; k < 27; ++k) {
                sab += (a[k] - ma) * (b[k] - mb);
                saa += (a[k] - ma) * (a[k] - ma);
                sbb += (b[k] - mb) * (b[k] - mb);
                ssd += (a[k] - b[k]) * (a[k] - b[k]);
            }
            const double ncc = saa > 0 && sbb > 0 ? sab / std::sqrt(saa * sbb) : 0.0;
            if (ncc <= 0.96) continue;
            ++nGood;
            if (ssd / 27.0 >= 6400.0) continue;
            ++nSimilar;
            for (int dr = -1; dr <= 1; ++dr)
                for (int dc = -1; dc <= 1; ++dc) ++wm[size_t(br + dr) * W + size_t((col + dc + W) % W)];
        }
    // Studio's gate for the X5: data equations only when most well-correlated patches are similar
    const bool useData = nGood > 0 && double(nSimilar) / nGood > 0.5;

    const double sgn = qEnvironmentVariableIsSet("INSV360_FUSION_SIGN") ? qEnvironmentVariable("INSV360_FUSION_SIGN").toDouble() : 1.0; // debug
    // data equations per channel: w (x0 - x1) = w (YUV(lens 1) - YUV(lens 0))
    std::array<std::vector<Eq>, 3> eqs;
    for (auto &e : eqs) {
        e.reserve(size_t(NV) * 2 + size_t(PW) * kBandRows);
        smoothEqs(0, e);
        smoothEqs(1, e);
    }
    for (int br = 0; br < kBandRows; ++br) {
        const int pr = kBandRow0 + br;
        for (int pc = 0; pc < PW; ++pc) {
            const int col = ((pc - PAD) % W + W) % W;
            const int m = wm[size_t(br) * W + col];
            if (!useData || m == 0) continue;
            const double w = (m - 1) * 0.2 + 1.0;
            double c0[3], c1[3], y0[3], y1[3];
            origRgb(0, pr, col, c0);
            origRgb(1, pr, col, c1);
            rgbToYuv(c0, y0);
            rgbToYuv(c1, y1);
            for (int ch = 0; ch < 3; ++ch)
                eqs[ch].push_back({var(0, pr - R0A, pc), var(1, pr - R1A, pc), w, -w, w * sgn * (y1[ch] - y0[ch])});
        }
    }
    for (int ch = 0; ch < 3; ++ch) {
        if (!m_valid || m_x[ch].size() != size_t(NV)) m_x[ch].assign(NV, 0.0);
        solve(eqs[ch], m_x[ch], m_valid ? 1 : 100, 1e-4);
    }
    m_valid = true;
    std::array<std::vector<double>, 3> x;
    for (int ch = 0; ch < 3; ++ch) {
        x[ch] = m_x[ch];
        double mean = 0.0;
        for (double v : x[ch]) mean += v;
        mean /= NV;
        for (double &v : x[ch]) v -= mean;
    }
    // unpad: column c of the pano is padded column c + PAD; near the ends, linear crossfade with
    // the wrapped copy (c + PAD + W, or c + PAD - W)
    auto corrAt = [&](int ch, int lens, int localRow, int col) {
        const double a = x[ch][size_t(var(lens, localRow, col + PAD))];
        if (col < PAD) {
            const double t = double(col + 1) / (PAD + 1);
            return t * a + (1 - t) * x[ch][size_t(var(lens, localRow, col + PAD + W))];
        }
        if (col >= W - PAD) {
            const double t = double(W - col) / (PAD + 1);
            return t * a + (1 - t) * x[ch][size_t(var(lens, localRow, col + PAD - W))];
        }
        return a;
    };

    for (int lens = 0; lens < 2; ++lens) {
        std::vector<float> &g = gains[size_t(lens)];
        g.assign(size_t(H) * W * 3, 1.0f);
        const int ra = lens == 0 ? R0A : R1A, rb = lens == 0 ? R0B : R1B;
        for (int pr = ra; pr <= rb; ++pr)
            for (int col = 0; col < W; ++col) {
                double rgb[3], yuv[3], cy[3], crgb[3];
                origRgb(lens, pr, col, rgb);
                rgbToYuv(rgb, yuv);
                for (int ch = 0; ch < 3; ++ch) cy[ch] = yuv[ch] + corrAt(ch, lens, pr - ra, col);
                yuvToRgb(cy, crgb);
                for (int k = 0; k < 3; ++k) {
                    const double cc = std::clamp(std::round(crgb[k]), 0.0, 255.0);
                    g[(size_t(pr) * W + col) * 3 + k] = float((cc + 255.0) / (rgb[k] + 255.0));
                }
            }
        // beyond the seam centre, each lens keeps its last row on its own side
        auto copyRow = [&](int dst, int src) {
            std::copy_n(g.begin() + ptrdiff_t(size_t(src) * W * 3), W * 3, g.begin() + ptrdiff_t(size_t(dst) * W * 3));
        };
        if (lens == 0) { for (int r = 50; r <= 54; ++r) copyRow(r, 49); }
        else { for (int r = 45; r < 50; ++r) copyRow(r, 50); }
        auto setOne = [&](int r0, int r1) { std::fill(g.begin() + ptrdiff_t(size_t(r0) * W * 3), g.begin() + ptrdiff_t(size_t(r1 + 1) * W * 3), 1.0f); };
        if (lens == 0) setOne(35, 39); else setOne(60, 65);
        if (lens == 0) boxBlur(g, 35, 54); else boxBlur(g, 45, 64);
        constexpr int NF = 25; // fade to 1 towards the lens' own pole
        for (int i = 0; i < NF; ++i) {
            const float f = float(i) / NF;
            const int r = lens == 0 ? i : H - 1 - i;
            for (int k = 0; k < W * 3; ++k) {
                float &v = g[size_t(r) * W * 3 + k];
                v = f * v + 1.0f - f;
            }
        }
    }
}
