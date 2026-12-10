#include "StereoDepth.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace {
// Only the overlapping centre of the belt is observable in both objectives.
constexpr int first = 17, columns = 26, levels = 39;
constexpr int patchRadius = 5;
constexpr float stripDegrees = 400.f / StereoDepth::height;
using Energy = std::array<float, levels>;

struct Moments {
    float a = 0, b = 0, aa = 0, bb = 0, ab = 0, difference = 0;
    int count = 0;
    void add(const Moments &p) {
        a += p.a; b += p.b; aa += p.aa; bb += p.bb; ab += p.ab;
        difference += p.difference; count += p.count;
    }
    float score() const {
        if (count < (2 * patchRadius + 1) * 3) return .95f;
        const float va = aa - a*a/count, vb = bb - b*b/count;
        const float energy = std::sqrt(std::max(0.f, va*vb));
        const float contrast = std::sqrt(std::max(0.f, std::min(va,vb))/count);
        const float correlation = std::clamp((ab - a*b/count)/std::max(energy,1e-8f), -1.f, 1.f);
        return .48f * (1.f - std::min(1.f, contrast/.020f)*correlation) + .50f*difference/count;
    }
};

int index(int x, int y) { return (y*columns+x)*levels; }

// Semi-global matching. Path penalties keep disparity coherent through smooth skin
// and allow a discontinuity at the outline of a nearer object.
void trace(const std::vector<float> &cost, std::vector<float> &paths,
           int x, int y, int dx, int dy)
{
    Energy last{}, next{};
    float least = 0.f;
    for (; x >= 0 && x < columns && y >= 0 && y < StereoDepth::height; x += dx, y += dy) {
        const int base = index(x,y);
        float minimum = 1e9f;
        for (int k = 0; k < levels; ++k) {
            const float neighbor = std::min(k ? last[k-1] : 1e9f, k+1 < levels ? last[k+1] : 1e9f);
            const float penalty = std::min({last[k], neighbor+.014f, least+.16f}) - least;
            next[k] = cost[base+k] + penalty;
            minimum = std::min(minimum,next[k]);
            paths[base+k] += penalty;
        }
        last.swap(next);
        least = minimum;
    }
}
}

void StereoDepth::refine(const std::vector<float> &luma, std::vector<float> &flow,
                         float baselineSign, float frontSign, float rampDegrees)
{
    // Every sample in the five-row patch is vertically halfway between two luma rows.
    // Cache these averages, then reuse the horizontal moments where patches overlap.
    rows.resize((stripHeight-1)*stripWidth*2);
    for (size_t i = 0; i < rows.size(); ++i)
        rows[i] = .5f * (luma[i] + luma[i+stripWidth*2]);
    cost.resize(height*columns*levels);
    std::array<Moments, stripHeight-1> horizontal;
    for (int x = 0; x < columns; ++x) {
        const int column = first+x;
        const float theta = (column+.5f-width*.5f)*stripDegrees;
        const float weight = std::clamp(.5f+frontSign*theta/rampDegrees,0.f,1.f);
        for (int k = 0; k < levels; ++k) {
            // One slightly negative level absorbs subpixel error for distant objects.
            const int disparity = int(baselineSign)*(k-1);
            const float x0 = (column+.5f)*4-.5f - (1.f-weight)*disparity;
            const int lo = int(std::floor(x0));
            const float fraction = x0-lo;
            for (int y = 0; y < stripHeight-1; ++y) {
                Moments m;
                const float *left = rows.data()+2*(y*stripWidth+lo-patchRadius);
                const float *right = left + disparity*2+1;
                for (int j = 0; j <= 2*patchRadius; ++j) {
                    const float a = left[2*j] + fraction*(left[2*j+2]-left[2*j]);
                    const float b = right[2*j] + fraction*(right[2*j+2]-right[2*j]);
                    if (a < 0.f || b < 0.f) continue;
                    m.a += a; m.b += b; m.aa += a*a; m.bb += b*b; m.ab += a*b;
                    m.difference += std::min(.2f,std::abs(a-b)); ++m.count;
                }
                horizontal[y] = m;
            }
            for (int y = 0; y < height; ++y) {
                Moments patch;
                for (int j = std::max(0,2*y-2); j <= std::min(stripHeight-2,2*y+2); ++j)
                    patch.add(horizontal[j]);
                const int offset = 4*(y*width+column);
                const float prior = baselineSign*2.f*(flow[offset]-flow[offset+2]);
                const float guide = prior >= -1.f ? .023f*std::min(std::abs(k-1.f-prior)/5.f,1.f) : 0.f;
                cost[index(x,y)+k] = patch.score()+guide+.00015f*k;
            }
        }
    }
    paths = cost;
    for (int x = 0; x < columns; ++x) {
        trace(cost,paths,x,0,0,1);
        trace(cost,paths,x,height-1,0,-1);
    }
    for (int y = 0; y < height; ++y) {
        trace(cost,paths,0,y,1,0);
        trace(cost,paths,columns-1,y,-1,0);
    }
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < columns; ++x) {
            const float *energy = paths.data()+index(x,y);
            const int best = int(std::min_element(energy,energy+levels)-energy);
            float disparity = best-1.f;
            if (best > 0 && best+1 < levels) {
                const float curvature = energy[best-1]+energy[best+1]-2*energy[best];
                if (curvature > 1e-6f)
                    disparity += std::clamp(.5f*(energy[best-1]-energy[best+1])/curvature,-.5f,.5f);
            }
            const int offset = 4*(y*width+first+x);
            float alternative = 2.f;
            for (int k = 0; k < levels; ++k)
                if (std::abs(k-best)>4) alternative = std::min(alternative,energy[k]);
            const float prior = baselineSign*2.f*(flow[offset]-flow[offset+2]);
            const float confidence = prior < -1.f ? 1.f : std::clamp((alternative-energy[best])/.12f,0.f,1.f);
            const float shift = baselineSign*disparity*.25f;
            flow[offset] = std::lerp(flow[offset],shift,confidence);
            flow[offset+2] = std::lerp(flow[offset+2],-shift,confidence);
        }
    }
}

namespace {
float smooth(float low, float high, float value)
{
    const float t = std::clamp((value-low)/(high-low),0.f,1.f);
    return t*t*(3.f-2.f*t);
}
float horizontalDegrees(const float *f) { return .5f*stripDegrees*(f[0]-f[2]); }
}

bool StereoDepth::needsRecovery(const std::vector<float> &flow)
{
    // The X5's near correspondence has positive disparity. Subpixel calibration
    // residuals at infinity stay inside this tolerance.
    for (int y = 0; y < height; ++y)
        for (int x = 24; x <= 35; ++x)
            if (horizontalDegrees(&flow[4*(y*width+x)]) < -.15f) return true;
    return false;
}

void StereoDepth::recover(std::vector<float> &flow, const std::vector<float> &physical, float rampDegrees)
{
    // Repeated lines can produce a strong match on the wrong side of infinity.
    // Replace it only when the independent, positive stereo solution supports a nearer surface.
    constexpr int start = 23, stop = 36;
    recoveryMask.resize(size_t(width)*height);
    for (int y = 0; y < height; ++y) {
        float *mask = recoveryMask.data()+y*width;
        for (int x = 0; x < width; ++x) {
            const int at = 4*(y*width+std::clamp(x,start,stop));
            mask[x] = smooth(.15f,.55f,-horizontalDegrees(&flow[at]))*
                      smooth(.3f,1.5f,horizontalDegrees(&physical[at]));
        }
        std::array<float,stop-start+1> overlap;
        std::copy(mask+start,mask+stop+1,overlap.begin());
        std::sort(overlap.begin(),overlap.end());
        const float row = .5f*(overlap[6]+overlap[7]);
        for (int x = 0; x < width; ++x) mask[x] = std::max(mask[x],.95f*row);
    }
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float weight = 0.f;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i)
                    weight += recoveryMask[std::clamp(y+j,0,height-1)*width+std::clamp(x+i,0,width-1)];
            weight /= 9.f;
            if (weight <= 0.f) continue;
            const int from = 4*(y*width+std::clamp(x,start,stop)), at = 4*(y*width+x);
            const float theta = (x+.5f-.5f*width)*stripDegrees;
            const float ramp = std::clamp(.5f+theta/rampDegrees,0.f,1.f);
            const float flat = .5f + std::copysign(.5f,theta)*smooth(std::min(6.f,.25f*rampDegrees),.5f*rampDegrees,std::abs(theta));
            const float centre = std::lerp(ramp,flat,weight);
            for (int c = 0; c < 4; ++c) {
                const float f = std::lerp(flow[at+c],physical[from+c],weight);
                flow[at+c] = f*(c<2 ? centre/std::max(ramp,1e-4f) :
                                     (1.f-centre)/std::max(1.f-ramp,1e-4f));
            }
        }
    }
}
