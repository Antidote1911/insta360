#pragma once

#include "InsvMetadata.h"
#include "Mat3.h"

#include <QString>
#include <memory>
#include <vector>

class QOpenGLContext;
class QSurface;
class QOpenGLFunctions_4_5_Core;
struct AVFrame;
struct AVBufferRef;

struct StitchOptions {
    double blendDeg = 6.0;      // full width of the seam blend (Studio: "dynamic stitch blend angle: 6 degree")
    double maxThetaDeg = 100.0; // lens field of view (half angle) considered valid
    bool matchExposure = false; // equalise brightness of both lenses along the seam (Studio does not)
    double readoutMs = -1;      // rolling shutter readout time, 0 = off, <0 = auto (resolved by Exporter)
    int readoutAxis = 0;        // 0: rows, 1: columns
    double stitchDistM = 1000.0; // distance at which the two lenses are aligned (parallax); Studio's
                                 // static geometry matches best with no parallax correction
    int lensOnly = -1;          // debug
    bool aiFlow = true;         // dynamic stitching with Studio's AI optical flow (if available)
    int flowInterval = 2;       // Studio: AI flow computed when frame % (interval + 1) == 0, kept otherwise
    bool alphaRefine = true;    // Studio's "dynamic alpha": blend weight refined with the X5 fisheye masks
    bool imageFusion = true;    // Studio's "image fusion": colour of both lenses evened out along the seam
    int flowRefine = 0;         // extra passes of the flow network on the line images read through the flow found so far
    bool adaptiveSeam = true;   // blend moved and narrowed where the lenses disagree (close subjects), SeamFinder.h
    QString aiFlowModel;        // empty: default location
};

// Dual fisheye -> equirectangular on the GPU (OpenGL 4.5 compute shader).
// All calls must happen on the thread that called init().
class StitchRenderer {
public:
    StitchRenderer();
    ~StitchRenderer();

    // surface: a created QOffscreenSurface (must be created on the GUI thread)
    bool init(QSurface *surface, QString *error);

    void setCalibration(const InsvMetadata &md, int srcWidth, int srcHeight);
    void setOptions(const StitchOptions &o) { m_opt = o; }
    // after init() + setOptions(): load the AI flow model if requested; false (with a message) if
    // it was requested but cannot be used, rendering then falls back to the static seam
    bool aiFlowReady(QString *error);
    // after init(): true if frames decoded by NVDEC (AV_PIX_FMT_CUDA, device cudaDevice) can be
    // given to render() / measureFlow() as they are, without a copy through system memory
    bool canTakeGpuFrames(AVBufferRef *cudaDevice);
    // start of a new clip or of a jump in time: no temporal smoothing with the previous flow
    void resetTemporal();

    // A centred window of independent cylindrical fields stabilises the X5 seam.
    // Analysis is stateless and does not advance exposure, fusion or adaptive seam.
    using Flow = std::vector<float>;
    int flowWindowRadius() const;
    bool measureFlow(const AVFrame *lens0, const AVFrame *lens1, const Mat3 &viewRot,
                     const RsPath &rs, Flow &flow, QString *error);

    // out must be allocated with its final size and one of: yuv422p10le,
    // yuv420p, yuv420p10le, yuv444p.
    // rs: camera orientation over the sensor readout of this frame, for rolling shutter
    bool render(const AVFrame *lens0, const AVFrame *lens1, const Mat3 &viewRot, const RsPath &rs,
                AVFrame *out, QString *error, const Flow *measured = nullptr);

private:
    bool process(const AVFrame *lens0, const AVFrame *lens1, const Mat3 &viewRot, const RsPath &rs,
                 AVFrame *out, QString *error, Flow *measurement, const Flow *measured);
    bool depthAvailable() const;
    bool cylinderAvailable() const;
    struct Impl;
    std::unique_ptr<Impl> d;
    StitchOptions m_opt;
};
