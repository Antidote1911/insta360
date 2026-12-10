#pragma once

#include <vector>

// Adaptive seam: where the two lenses still disagree after the flow (parallax of a close
// subject), blending them shows a ghost of both. The blend is then moved across the overlap to
// where they agree, and narrowed, so that such a subject is shown by one lens only. Where the
// lenses agree the seam stays on the seam circle with the full blend width (unchanged output).
//
// Input: disagreement of the two lenses (as rendered, flow included) on the seam strip sampled
// kScale times finer than the flow strips. Output per strip row: offset of the blend centre
// across the seam (degrees, strip theta) and blend width (degrees).
class SeamFinder {
public:
    static constexpr int kScale = 4;            // cost samples per strip pixel
    static constexpr int kStripW = 60, kStripH = 540;
    static constexpr int kCostW = kStripW * kScale, kCostH = kStripH * kScale;
    static constexpr double kDegPerPx = 400.0 / 540.0; // strip pixel
    static constexpr double kPhi0 = -200.0;

    struct Params {
        double blendDeg = 6.0;     // full blend width on the seam circle
        double minBlendDeg = 2.5;  // blend width of a displaced seam
        double maxShiftDeg = 6.3;  // furthest displacement of the blend centre
        double centerCost = 0.5;   // cost per degree of displacement (stay on the seam circle)
        double smoothCost = 3.0;   // cost per degree of change between neighbouring rows
        double holdCost = 1.0;     // cost per degree of change against the previous solution
        double gain = 0.25;        // per rendered frame: seam moves this fraction towards its target
        double nearLo = 0.5, nearHi = 0.9; // flow (strip pixels) from which a subject counts as close
        double agreeLo = 14.0, agreeHi = 28.0; // disagreement across the blend up to which it is narrowed
        double nearCost = 40.0;    // cost of crossing a close subject, added to its disagreement
    };

    // cost: kCostW x kCostH, row major, >= 0 where both lenses are valid, < 0 elsewhere.
    // flow: the AI flow of the strips (kStripW x kStripH x 4, strip pixels), or empty. Distant
    // scenery (small flow) has no parallax left to hide: there the seam is not moved, whatever
    // the disagreement (fine texture such as foliage never matches exactly). Without the flow
    // every disagreement counts, and the seam is held more firmly on the seam circle.
    void update(const std::vector<float> &cost, const std::vector<float> &flow, const Params &p);
    // one step of the displayed seam towards the target; out: kStripH x (shift, width)
    void step(const Params &p, std::vector<float> &out);
    void reset();
    bool valid() const { return !m_target.empty(); }

private:
    std::vector<double> m_target; // per unique row (360 deg), degrees
    std::vector<double> m_cur;
    std::vector<double> m_near, m_nearCur; // closeness of the scene per row, 0..1
};
