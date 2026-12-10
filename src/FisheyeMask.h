#pragma once

#include <functional>
#include <utility>
#include <vector>

// Fisheye blend masks of Insta360 Studio for the X5, as built by
// TemplateBlenderImpl::calcFisheyeMaskONEX5AndProtector (Studio 6.0.8, blender version 7):
//
// - an 800 x 800 mask per lens, in that lens' image (normalized coordinates, any source size);
// - in the image rotated by 90 deg counter-clockwise: a filled circle (OpenCV cv::circle, 8-connected)
//   around the optical centre, of the radius of a direction at `limitDeg` from the optical axis;
// - "ErodeCircleMethord3": in the half of the rotated image towards the original bottom of the
//   fisheye, each row is cleared from the border inwards while the point lies outside a limit
//   radius that depends on the angle a = atan2(|dy|, |dx|) (degrees from the original vertical),
//   piecewise linear in squared radius between the control points (a, FOV) of the lens' curve
//   (the camera body);
// - rotated back, borders cleared, then cv::distanceTransform(DIST_L2, 5x5 mask), scaled by 1/15
//   and truncated at 1: a soft mask going from 0 at the limit to 1 at 15 mask pixels inside.
//
// Studio blends the two lenses with alpha' = a m0 / (a m0 + (1 - a) m1) ("AlphaRefine",
// RefineAlphaWithFishmask), m0 and m1 being each lens' mask at the point.
namespace FisheyeMask {

constexpr int kSize = 800;

struct Curve {
    std::vector<std::pair<float, float>> points; // (angle from the image vertical, FOV deg)
};

// X5 control points (blender version >= 7, no lens protector)
Curve x5Curve(int lens, bool altLens1 = false);

// squareRadius(fovDeg): squared radius, in mask pixels, of a direction at fovDeg from the axis
// cx, cy: optical centre in source pixels; srcW, srcH: source image size
std::vector<float> build(int lens, double cx, double cy, double srcW, double srcH,
                         const std::function<double(double)> &squareRadius, const Curve &curve,
                         float limitDeg);

// internals, exposed for tests
void fillCircle(std::vector<unsigned char> &img, int w, int h, int cx, int cy, int radius);
void distanceTransformL2Mask5(const std::vector<unsigned char> &src, int w, int h, std::vector<float> &dst);

} // namespace FisheyeMask
