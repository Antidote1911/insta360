#include "FisheyeMask.h"

#include <algorithm>
#include <cmath>

namespace FisheyeMask {

Curve x5Curve(int lens, bool altLens1)
{
    // TemplateBlenderImpl::calcFisheyeMaskONEX5AndProtector, blender version >= 7
    if (lens == 0) return {{{0.f, 90.5f}, {11.f, 90.5f}, {17.f, 92.f}, {33.f, 95.f}}};
    if (!altLens1) return {{{0.f, 91.5f}, {10.f, 91.5f}, {15.f, 92.f}, {20.f, 93.f}, {27.f, 94.f}}};
    return {{{0.f, 90.5f}, {11.f, 90.5f}, {17.f, 90.5f}, {20.f, 91.5f}, {24.f, 92.f}, {28.f, 92.5f},
             {37.f, 93.f}, {45.f, 94.5f}, {53.5f, 95.5f}, {57.f, 96.5f}, {61.f, 97.f}}};
}

// cv::circle(img, center, radius, 255, FILLED, LINE_8): OpenCV's Circle() (imgproc/drawing.cpp)
void fillCircle(std::vector<unsigned char> &img, int w, int h, int cx, int cy, int radius)
{
    auto hline = [&](int y, int x1, int x2) {
        if (y < 0 || y >= h) return;
        x1 = std::max(x1, 0);
        x2 = std::min(x2, w - 1);
        for (int x = x1; x <= x2; ++x) img[size_t(y) * w + x] = 255;
    };
    int err = 0, dx = radius, dy = 0, plus = 1, minus = (radius << 1) - 1;
    while (dx >= dy) {
        const int y11 = cy - dy, y12 = cy + dy, y21 = cy - dx, y22 = cy + dx;
        const int x11 = cx - dx, x12 = cx + dx, x21 = cx - dy, x22 = cx + dy;
        // OpenCV fills [x11, x12] on rows y11 / y12 and [x21, x22] on rows y21 / y22
        if (x11 < w && x12 >= 0) {
            hline(y11, x11, x12);
            hline(y12, x11, x12);
        }
        if (x21 < w && x22 >= 0) {
            hline(y21, x21, x22);
            hline(y22, x21, x22);
        }
        dy++;
        err += plus;
        plus += 2;
        const int mask = (err <= 0) - 1;
        err -= minus & mask;
        dx += mask;
        minus -= mask & 2;
    }
}

// cv::distanceTransform(src, dst, DIST_L2, DIST_MASK_5): 5x5 chamfer (1, 1.4, 2.1969)
// (OpenCV >= 3: float accumulation; matches cv2 4.x/5.x exactly)
void distanceTransformL2Mask5(const std::vector<unsigned char> &src, int w, int h, std::vector<float> &dst)
{
    constexpr int B = 2;
    const float HV = 1.f, DIAG = 1.4f, LONG = 2.1969f;
    const float INIT = 8192.f; // OpenCV: init distance for the border
    const int tw = w + 2 * B, th = h + 2 * B;
    std::vector<float> t(size_t(tw) * th, INIT);
    auto T = [&](int y, int x) -> float & { return t[size_t(y + B) * tw + (x + B)]; };
    for (int i = 0; i < h; ++i)
        for (int j = 0; j < w; ++j) {
            if (!src[size_t(i) * w + j]) { T(i, j) = 0; continue; }
            float t0 = T(i - 2, j - 1) + LONG, v;
            if (t0 > (v = T(i - 2, j + 1) + LONG)) t0 = v;
            if (t0 > (v = T(i - 1, j - 2) + LONG)) t0 = v;
            if (t0 > (v = T(i - 1, j - 1) + DIAG)) t0 = v;
            if (t0 > (v = T(i - 1, j) + HV)) t0 = v;
            if (t0 > (v = T(i - 1, j + 1) + DIAG)) t0 = v;
            if (t0 > (v = T(i - 1, j + 2) + LONG)) t0 = v;
            if (t0 > (v = T(i, j - 1) + HV)) t0 = v;
            T(i, j) = t0;
        }
    dst.assign(size_t(w) * h, 0.f);
    for (int i = h - 1; i >= 0; --i)
        for (int j = w - 1; j >= 0; --j) {
            float t0 = T(i, j), v;
            if (t0 > HV) {
                if (t0 > (v = T(i + 2, j + 1) + LONG)) t0 = v;
                if (t0 > (v = T(i + 2, j - 1) + LONG)) t0 = v;
                if (t0 > (v = T(i + 1, j + 2) + LONG)) t0 = v;
                if (t0 > (v = T(i + 1, j + 1) + DIAG)) t0 = v;
                if (t0 > (v = T(i + 1, j) + HV)) t0 = v;
                if (t0 > (v = T(i + 1, j - 1) + DIAG)) t0 = v;
                if (t0 > (v = T(i + 1, j - 2) + LONG)) t0 = v;
                if (t0 > (v = T(i, j + 1) + HV)) t0 = v;
                T(i, j) = t0;
            }
            dst[size_t(i) * w + j] = t0;
        }
}

std::vector<float> build(int lens, double cx, double cy, double srcW, double srcH,
                         const std::function<double(double)> &squareRadius, const Curve &curve,
                         float limitDeg)
{
    (void)lens;
    const int N = kSize;
    const int rows = std::abs(srcH - srcW) < 0.5 ? N : int(float(srcH) / float(srcW) * float(N));
    const float s = float(N) / float(srcW);
    const float halfW = float(srcW);

    // control points: (angle, squared radius), then slopes
    const size_t n = curve.points.size();
    std::vector<float> px(n), py(n), slope(n > 0 ? n - 1 : 0);
    for (size_t k = 0; k < n; ++k) {
        px[k] = curve.points[k].first;
        py[k] = float(squareRadius(curve.points[k].second));
    }
    for (size_t k = 0; k + 1 < n; ++k) slope[k] = (py[k + 1] - py[k]) / (px[k + 1] - px[k]);

    // rotated (90 deg counter-clockwise) image: rotated(r, c) = original(y = c, x = cols - 1 - r)
    const int rw = rows, rh = N; // rotated width (cols) and height (rows)
    std::vector<unsigned char> rot(size_t(rw) * rh, 0);
    const float colC = float(int(float(cy))) * s;         // centre column in the rotated image
    const float rowC = float(int(halfW - float(cx))) * s; // centre row
    const float r2c = float(squareRadius(limitDeg));
    const float rc = std::sqrt(r2c);
    fillCircle(rot, rw, rh, int(colC), int(rowC), int(rc));

    // ErodeCircleMethord3 (default limit: the circle)
    const float lim0 = rc * rc;
    for (int r = 0; r < rh; ++r) {
        const float dy = float(r) - rowC;
        const float dy2 = dy * dy;
        for (int c = rw - 1; c > rw / 2; --c) {
            const float dx = float(c) - colC;
            const float d2 = dx * dx + dy2;
            const float a = float(double(std::atan2(std::fabs(dy), std::fabs(dx)) * 180.0f) / M_PI);
            float lim = lim0;
            for (size_t k = 0; k + 1 < n; ++k)
                if (px[k] <= a && a < px[k + 1]) lim = (a - px[k]) * slope[k] + py[k];
            if (d2 <= lim) break;
            rot[size_t(r) * rw + c] = 0;
        }
    }

    // rotate back (clockwise)
    std::vector<unsigned char> img(size_t(N) * rows, 0);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < N; ++x) img[size_t(y) * N + x] = rot[size_t(N - 1 - x) * rw + y];
    // borders
    for (int x = 0; x < N; ++x) img[x] = 0;
    for (int y = 0; y < rows; ++y) { img[size_t(y) * N] = 0; img[size_t(y) * N + N - 1] = 0; }

    std::vector<float> dist;
    distanceTransformL2Mask5(img, N, rows, dist);
    const float k = 0.0666666701436042786f; // 1/15 (as stored by Studio)
    for (float &v : dist) v = std::min(v * k, 1.0f);
    return dist;
}

} // namespace FisheyeMask
