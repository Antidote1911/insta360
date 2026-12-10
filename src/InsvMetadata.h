#pragma once

#include <QString>
#include <array>
#include <cstdint>
#include <optional>
#include <vector>

// Lens calibration, "unified omnidirectional" (Mei) model as stored by
// Insta360 in the .insv trailer ("2_2.000000_fx_fy_cx_cy_rx_ry_rz_tx_ty_tz_k1_k2_k3_p1_p2_W_H_type").
// Pixel coordinates are expressed in the calibration image (W/2 x H per lens).
struct LensCalib {
    double xi = 2.0;
    double fx = 0, fy = 0, cx = 0, cy = 0;
    double rot[3] = {0, 0, 0};   // degrees
    double trans[3] = {0, 0, 0};
    double k[5] = {0, 0, 0, 0, 0}; // radial, polynomial in r^2 (r^2 .. r^10)
    double p[2] = {0, 0};          // tangential
    double s[4] = {0, 0, 0, 0};    // thin prism (extended model only)
    double tau[2] = {0, 0};        // sensor tilt, radians (extended model only)
    // extended (offset_v6) model, as Insta360 Studio applies it (its map shader, lens model 6):
    // tangential p1 + e0 r^2, p2 + e1 r^2, thin prism x += e2 r^2 + e4 r^4, y += e3 r^2 + e5 r^4
    bool extended = false;
    double ext[6] = {0, 0, 0, 0, 0, 0};
};

struct ImuSample {
    int64_t tUs;      // device clock, microseconds
    float acc[3];     // g
    float gyr[3];     // rad/s
};

struct InsvMetadata {
    QString path;
    QString camera;           // "Insta360 X5"
    QString serial;
    QString firmware;
    QString rawOffset;        // the calibration string that was used

    int calibWidth = 0;       // e.g. 10752 (both lenses side by side)
    int calibHeight = 0;      // e.g. 5376
    std::array<LensCalib, 2> lens;

    int64_t firstFrameUs = 0; // device clock timestamp of the first video frame
    int64_t lastFrameUs = 0;
    int frameCount = 0;

    std::vector<int64_t> frameTimesUs;   // per-frame timestamps (exposure record), device clock
    std::vector<float> exposureSec;      // per-frame exposure time
    std::vector<ImuSample> imu;
    double accRangeG = 32, gyroRangeDps = 2000;

    // field 27 window_crop_info: the video is a dst x dst window of the src x src
    // calibration image of each lens (X5: 5376 -> 5312)
    int cropSrcW = 0, cropSrcH = 0, cropDstW = 0, cropDstH = 0, cropOffX = 0, cropOffY = 0;
    double rollingShutterMs = 0;         // field 25 rolling_shutter_time
    double gyroTimestampMs = 0;          // field 28 gyro_timestamp
    double gyroBias[3] = {0, 0, 0};      // field 31 gyro_calib (IMU axes, rad/s)
    double accBias[3] = {0, 0, 0};       //   "   (IMU axes, g)
    int lensGuard = -1;                  // field 68, 0 = recorded without lens guards
    int offsetVersion = 0;               // field 136 capture_offset_version (4 = V6)

    bool hasCalib() const { return calibWidth > 0 && lens[0].fx > 0; }
};

// Parses the Insta360 trailer of an .insv file. Returns std::nullopt and fills
// error on failure.
std::optional<InsvMetadata> readInsvMetadata(const QString &path, QString *error = nullptr);

// Parses one "2_2.000000_..." Mei-model calibration string.
bool parseOffsetString(const QString &s, InsvMetadata &md);
