#pragma once

#include <vector>

// Refine dual-fisheye flow using correspondence along the physical camera baseline.
// The luma strip is 4x finer across the seam and 2x finer along it than the flow.
class StereoDepth {
public:
    static constexpr int width = 60, height = 540;
    static constexpr int stripWidth = width * 4, stripHeight = height * 2;

    void refine(const std::vector<float> &luma, std::vector<float> &flow,
                float baselineSign, float frontSign, float rampDegrees);
    static bool needsRecovery(const std::vector<float> &flow);
    void recover(std::vector<float> &flow, const std::vector<float> &physical, float rampDegrees);
private:
    std::vector<float> rows, cost, paths, recoveryMask;
};
