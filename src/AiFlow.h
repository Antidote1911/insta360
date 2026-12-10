#pragma once

#include <QString>
#include <memory>
#include <vector>

// Optical flow between the two lenses along the seam, with the network Insta360 Studio uses for
// the X5 ("AIFLOW", bva::flow::MNNAIFlowV2, model version 4), run with MNN.
//
// Studio's pipeline, as read in its code (Studio 6.0.8):
// - a "line image" per lens: luminance (8 bits) sampled along the seam on a strip of
//   kStripW x kStripH pixels, 0.7407 deg per pixel (400 deg of seam over 540 rows,
//   +-22 deg across the seam over 60 columns);
// - Gaussian blur 5x5, sigma 0.8, on both strips (OpticalFlow::calc);
// - resize to the network size 64 x 544 (bilinear); network input = luminance 0..255
//   replicated on 3 channels, masks 0..1;
// - outputs flow_f (lens 0 -> lens 1) and flow_b (lens 1 -> lens 0) at 1/4 of the input size,
//   in pixels of that grid; resized back to the strip and scaled to strip pixels;
// - temporal smoothing: flow = 0.3 * new + 0.7 * previous.
class AiFlow {
public:
    static constexpr int kStripW = 60;      // across the seam
    static constexpr int kStripH = 540;     // along the seam
    static constexpr double kDegPerPx = 400.0 / 540.0;
    static constexpr double kPhi0 = -200.0; // seam longitude of the first row (degrees)

    AiFlow();
    ~AiFlow();

    // model: path of the decrypted .mnn file; empty = default location
    bool load(const QString &model, QString *error);
    bool isLoaded() const;
    static QString defaultModelPath();

    // strips: kStripW x kStripH, row major, luminance 0..255; masks 0..1.
    // flow: kStripW x kStripH x 4 floats (fx, fy, bx, by) in strip pixels, smoothed over time.
    // smooth = false: the raw flow of these strips, without the temporal smoothing (refinement
    // passes); smoothOverTime() then applies it to the final flow.
    bool compute(const std::vector<float> &strip0, const std::vector<float> &strip1,
                 const std::vector<float> &mask0, const std::vector<float> &mask1,
                 std::vector<float> &flow, QString *error, bool smooth = true);
    // Current-frame X5 flow on the cylindrical overlap, in the same angular grid.
    bool computeCylindrical(const std::vector<float> &lumaPair, int refinements, std::vector<float> &flow, QString *error, bool projected = false);
    void smoothOverTime(std::vector<float> &flow);
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
