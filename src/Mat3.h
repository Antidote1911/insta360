#pragma once

#include <array>
#include <cmath>

// Minimal row-major 3x3 matrix / quaternion helpers.
struct Vec3 {
    double x = 0, y = 0, z = 0;
    Vec3 operator+(const Vec3 &o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3 &o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(double s) const { return {x * s, y * s, z * s}; }
    double dot(const Vec3 &o) const { return x * o.x + y * o.y + z * o.z; }
    Vec3 cross(const Vec3 &o) const { return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x}; }
    double norm() const { return std::sqrt(dot(*this)); }
};

struct Mat3 {
    double m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    double &operator()(int r, int c) { return m[r * 3 + c]; }
    double operator()(int r, int c) const { return m[r * 3 + c]; }
    Mat3 operator*(const Mat3 &o) const
    {
        Mat3 r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                r(i, j) = (*this)(i, 0) * o(0, j) + (*this)(i, 1) * o(1, j) + (*this)(i, 2) * o(2, j);
        return r;
    }
    Vec3 operator*(const Vec3 &v) const
    {
        return {m[0] * v.x + m[1] * v.y + m[2] * v.z, m[3] * v.x + m[4] * v.y + m[5] * v.z,
                m[6] * v.x + m[7] * v.y + m[8] * v.z};
    }
    Mat3 transposed() const
    {
        Mat3 r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) r(i, j) = (*this)(j, i);
        return r;
    }
    static Mat3 rotX(double a) { double c = std::cos(a), s = std::sin(a); return {{1, 0, 0, 0, c, -s, 0, s, c}}; }
    static Mat3 rotY(double a) { double c = std::cos(a), s = std::sin(a); return {{c, 0, s, 0, 1, 0, -s, 0, c}}; }
    static Mat3 rotZ(double a) { double c = std::cos(a), s = std::sin(a); return {{c, -s, 0, s, c, 0, 0, 0, 1}}; }
};

struct Quat {
    double w = 1, x = 0, y = 0, z = 0;
    Quat operator*(const Quat &b) const
    {
        return {w * b.w - x * b.x - y * b.y - z * b.z, w * b.x + x * b.w + y * b.z - z * b.y,
                w * b.y - x * b.z + y * b.w + z * b.x, w * b.z + x * b.y - y * b.x + z * b.w};
    }
    static Quat fromAxisAngle(const Vec3 &axis, double angle)
    {
        double n = axis.norm();
        if (n < 1e-15 || angle == 0) return {};
        double s = std::sin(angle / 2) / n;
        return {std::cos(angle / 2), axis.x * s, axis.y * s, axis.z * s};
    }
    void normalize()
    {
        double n = std::sqrt(w * w + x * x + y * y + z * z);
        w /= n; x /= n; y /= n; z /= n;
    }
    Mat3 toMat() const
    {
        return {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
                 2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
                 2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    }
    static Quat fromMat(const Mat3 &m)
    {
        Quat q;
        const double tr = m(0, 0) + m(1, 1) + m(2, 2);
        if (tr > 0) {
            const double s = 2 * std::sqrt(tr + 1);
            q = {s / 4, (m(2, 1) - m(1, 2)) / s, (m(0, 2) - m(2, 0)) / s, (m(1, 0) - m(0, 1)) / s};
        } else if (m(0, 0) > m(1, 1) && m(0, 0) > m(2, 2)) {
            const double s = 2 * std::sqrt(1 + m(0, 0) - m(1, 1) - m(2, 2));
            q = {(m(2, 1) - m(1, 2)) / s, s / 4, (m(0, 1) + m(1, 0)) / s, (m(0, 2) + m(2, 0)) / s};
        } else if (m(1, 1) > m(2, 2)) {
            const double s = 2 * std::sqrt(1 + m(1, 1) - m(0, 0) - m(2, 2));
            q = {(m(0, 2) - m(2, 0)) / s, (m(0, 1) + m(1, 0)) / s, s / 4, (m(1, 2) + m(2, 1)) / s};
        } else {
            const double s = 2 * std::sqrt(1 + m(2, 2) - m(0, 0) - m(1, 1));
            q = {(m(1, 0) - m(0, 1)) / s, (m(0, 2) + m(2, 0)) / s, (m(1, 2) + m(2, 1)) / s, s / 4};
        }
        q.normalize();
        return q;
    }
    static Quat slerp(Quat a, Quat b, double t)
    {
        double d = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
        if (d < 0) { b = {-b.w, -b.x, -b.y, -b.z}; d = -d; }
        if (d > 0.9995) {
            Quat r{a.w + t * (b.w - a.w), a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z)};
            r.normalize();
            return r;
        }
        double th = std::acos(d), s = std::sin(th);
        double wa = std::sin((1 - t) * th) / s, wb = std::sin(t * th) / s;
        return {wa * a.w + wb * b.w, wa * a.x + wb * b.x, wa * a.y + wb * b.y, wa * a.z + wb * b.z};
    }
};

// Rolling shutter path of one frame, as Insta360 Studio feeds its map shader: the camera
// orientation at kRsSamples instants spread over the sensor readout, relative to the
// orientation at the frame time (q_i maps camera-at-sample coords to camera-at-frame coords).
// Sample i is read at fraction i / (kRsSamples - 1) of the readout.
constexpr int kRsSamples = 51;
using RsPath = std::array<Quat, kRsSamples>;
