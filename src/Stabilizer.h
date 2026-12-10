#pragma once

#include "InsvMetadata.h"
#include "Mat3.h"

#include <vector>

// Modes measured against Insta360 Studio exports of the same clip:
//   Lock   = "Stabilisation FlowState" alone
//   Follow = FlowState + "Verrouillage de direction" (Studio kZDirectional: the view follows
//            the smoothed camera heading)
//   Tilt      = FlowState + "Récupération d'inclinaison" (Studio stab type 23) and
//   Vibration = FlowState + "Réduction des vibrations" (type 24): no horizon levelling,
//               the camera orientation is only smoothed (see frameRotations)
//   Off    = no stabilization (camera body frame)
enum class StabMode {
    Off,
    Follow,
    Lock,
    Tilt,
    Vibration,
};

struct StabSettings {
    StabMode mode = StabMode::Follow; // default: the reference test export (FlowState + direction lock)
    double followSmoothSec = 3.0;  // heading averaging window in Follow mode (Studio: 3 s)
    double yawOffsetDeg = 0;      // extra view rotation
    double pitchOffsetDeg = 0;
    double rollOffsetDeg = 0;
    double timeOffsetMs = 0;      // gyro vs. frame time offset
};

class Stabilizer {
public:
    static Mat3 leveledFrame();
    // Integrates the IMU of the clip. Returns false if there is no usable IMU data.
    bool prepare(const InsvMetadata &md);
    bool hasImu() const { return !m_q.empty(); }

    // Computes, for each frame time (device clock, microseconds), the rotation
    // that maps an output (equirectangular) direction to the camera frame.
    std::vector<Mat3> frameRotations(const std::vector<int64_t> &frameTimesUs, const StabSettings &s) const;

    // Rolling shutter: for each frame, the camera orientation over the readout (readoutSec,
    // centred on the frame time), sampled from the unfiltered 1 kHz IMU orientation.
    std::vector<RsPath> frameRsPaths(const std::vector<int64_t> &frameTimesUs, double readoutSec,
                                     const StabSettings &s) const;

private:
    Quat orientationAt(int64_t tUs) const; // world_from_camera
    std::vector<int64_t> m_t;
    std::vector<Vec3> m_w;                 // angular velocity, camera frame
    std::vector<Quat> m_q;
};
