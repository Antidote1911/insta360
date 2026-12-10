#pragma once

#include <array>
#include <vector>

// Insta360 Studio's "image fusion" (arvrender StitchFusion -> bcv::ImageFusionMGPCpu::GetColorRatioMap,
// Studio 6.0.8), which evens out the colour of both lenses along the seam:
//
// - input: each lens' colour (8-bit RGB) in the overlap band, 200 columns around the seam
//   (1.8 deg each) x 4 rows (pano rows 48..51 of a 100 x 200 equirectangular "seam pano" whose
//   equator is the seam, lens 0 on top: colatitudes 87.3, 89.1, 90.9, 92.7 deg from lens 0);
// - a YUV (JPEG full-range) correction field per lens and channel, on pano rows 40..51 (lens 0)
//   and 48..59 (lens 1), 212 columns (6 wrapped columns of padding on each side), is the least
//   squares solution of: lambda (x[r][c] - x[r+1][c]) = 0 and lambda (x[r][c] - x[r][c+1]) = 0
//   inside each lens (lambda 0.1), and w (x0 - x1) = w (YUV1 - YUV0) at each band pixel seen by
//   both lenses, w = 1 + 0.2 (m - 1) where m counts the 3 x 3 patches covering the pixel whose
//   normalized cross-correlation between the lenses exceeds 0.96 and whose RMS difference is
//   below 80 (pixels with m = 0 have no data equation; with no such patch, or when they are
//   not the majority of the well-correlated patches, the correction is zero);
//   solved by conjugate gradients on the normal equations (Jacobi preconditioner,
//   tolerance 1e-4, 100 iterations on the first frame, then 1 iteration per frame starting
//   from the previous solution), then made zero-mean;
// - per-channel gain = (corrected RGB + 255) / (original RGB + 255), propagated beyond the band
//   (lens 0 rows 50..54 take row 49, lens 1 rows 45..49 take row 50), reset to 1 on rows 35..39
//   (lens 0) and 60..65 (lens 1), box-blurred 11 x 3 (wrapping horizontally) on rows 35..54 /
//   45..64, and faded to 1 over 25 rows towards each lens' pole;
// - the render applies c' = clamp((c + 1) g - 1) to each lens' RGB colour (0..1).
//
// Checked against the fusion maps captured from a Studio export (GL upload of leftFusionMap /
// rightFusionMap): same range (0.98..1.02), same rows; and against Studio videos, where it
// lowers the colour difference at the seam (1.04 -> 0.96 and 1.53 -> 1.46 on two passages).
// Studio's exact per-node values are not reproduced (correlation ~0.2): its band is read from
// its own warped maps, which differ from ours by the residual geometric error.
//
// The gain maps are 100 x 200 (rows = colatitude from lens 0, 1.8 deg; columns = longitude
// around the seam, 1.8 deg), RGB float, one per lens.
class ImageFusion {
public:
    static constexpr int kW = 200, kH = 100, kBandRows = 4, kBandRow0 = 48;

    void reset() { m_valid = false; }

    // band: for each lens (0, 1), kBandRows x kW texels of (R, G, B, valid) with RGB in 0..255
    // gains: two kH x kW x 3 maps
    void update(const std::vector<float> &band, std::array<std::vector<float>, 2> &gains);

private:
    bool m_valid = false;
    std::array<std::vector<double>, 3> m_x; // previous solution per YUV channel
};
