#include "Language.h"
#include "StitchRenderer.h"
#include "Stabilizer.h"
#include "FisheyeMask.h"
#include "ImageFusion.h"
#include "SeamFinder.h"
#include "StereoDepth.h"

#ifdef INSV360_HAVE_MNN
#include "AiFlow.h"
#endif

#include <QStringList>

#include <QFile>
#include <QOpenGLContext>
#include <QOpenGLFunctions_4_5_Core>
#include <QOpenGLVersionFunctionsFactory>
#include <QSurfaceFormat>

#include <algorithm>
#include <cmath>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

// Frames decoded by NVDEC can stay on the GPU: they are copied from CUDA memory straight into
// the OpenGL textures (CUDA / OpenGL interop), without the round trip through system memory.
// The few CUDA driver functions needed are loaded from libcuda.so.1 / nvcuda.dll (stable C interface), so
// that no CUDA or ffnvcodec header is needed to build.
namespace cuda {
using DevPtr = unsigned long long;
struct Memcpy2D { // CUDA_MEMCPY2D
    size_t srcXInBytes, srcY;
    unsigned srcMemoryType; const void *srcHost; DevPtr srcDevice; void *srcArray; size_t srcPitch;
    size_t dstXInBytes, dstY;
    unsigned dstMemoryType; void *dstHost; DevPtr dstDevice; void *dstArray; size_t dstPitch;
    size_t WidthInBytes, Height;
};
constexpr unsigned kMemDevice = 2, kMemArray = 3; // CU_MEMORYTYPE_DEVICE, CU_MEMORYTYPE_ARRAY
constexpr unsigned kWriteDiscard = 2;             // CU_GRAPHICS_REGISTER_FLAGS_WRITE_DISCARD
struct Api {
    int (*push)(void *ctx) = nullptr;
    int (*pop)(void **ctx) = nullptr;
    int (*registerImage)(void **resource, unsigned image, unsigned target, unsigned flags) = nullptr;
    int (*unregister)(void *resource) = nullptr;
    int (*map)(unsigned count, void **resources, void *stream) = nullptr;
    int (*unmap)(unsigned count, void **resources, void *stream) = nullptr;
    int (*mappedArray)(void **array, void *resource, unsigned index, unsigned level) = nullptr;
    int (*memcpy2D)(const Memcpy2D *copy) = nullptr;
    bool ok = false;
};
const Api &api()
{
    static const Api loaded = [] {
        Api a;
#ifdef _WIN32
        HMODULE lib = LoadLibraryA("nvcuda.dll");
        if (!lib) return a;
        auto sym = [&](const char *name) { return reinterpret_cast<void *>(GetProcAddress(lib, name)); };
#else
        void *lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_GLOBAL);
        if (!lib) return a;
        auto sym = [&](const char *name) { return dlsym(lib, name); };
#endif
        auto get = [&](auto &fn, const char *name) { fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(sym(name)); return fn != nullptr; };
        a.ok = get(a.push, "cuCtxPushCurrent_v2") & get(a.pop, "cuCtxPopCurrent_v2")
             & get(a.registerImage, "cuGraphicsGLRegisterImage") & get(a.unregister, "cuGraphicsUnregisterResource")
             & get(a.map, "cuGraphicsMapResources") & get(a.unmap, "cuGraphicsUnmapResources")
             & get(a.mappedArray, "cuGraphicsSubResourceGetMappedArray") & get(a.memcpy2D, "cuMemcpy2D_v2");
        return a;
    }();
    return loaded;
}
// AVCUDADeviceContext (libavutil/hwcontext_cuda.h) starts with the CUcontext
void *context(AVBufferRef *device)
{
    return *static_cast<void **>(reinterpret_cast<AVHWDeviceContext *>(device->data)->hwctx);
}
} // namespace cuda

namespace {

struct Proj {
    double xi, fx, fy, cx, cy, k1, k2, k3, p1, p2; // in source pixels
    Mat3 rot;                                    // lens_from_camera
    Vec3 pos;                                    // optical centre, camera frame (m)
    double k4 = 0, k5 = 0, s[4] = {0, 0, 0, 0};
    Mat3 tilt;
    bool model6 = false;     // Studio lens model 6 (offset_v6)
    double e[6] = {0, 0, 0, 0, 0, 0};
};

// lens distortion in normalized coordinates (same as the shader)
void distort(const Proj &p, double x, double y, double &xd, double &yd)
{
    const double r2 = x * x + y * y, r4 = r2 * r2;
    const double rad = 1 + p.k1 * r2 + p.k2 * r4 + p.k3 * r4 * r2 + p.k4 * r4 * r4 + p.k5 * r4 * r4 * r2;
    if (p.model6) {
        const double t1 = p.p1 + r2 * p.e[0], t2 = p.p2 + r2 * p.e[1];
        xd = x * rad + t1 * (r2 + 2 * x * x) + 2 * t2 * x * y + p.e[2] * r2 + p.e[4] * r4;
        yd = y * rad + t2 * (r2 + 2 * y * y) + 2 * t1 * x * y + p.e[3] * r2 + p.e[5] * r4;
    } else {
        xd = x * rad + 2 * p.p1 * x * y + p.p2 * (r2 + 2 * x * x);
        yd = y * rad + p.p1 * (r2 + 2 * y * y) + 2 * p.p2 * x * y;
    }
}

// project a camera-frame direction into a lens, returns false if out of image
bool projectCpu(const Proj &p, const Mat3 &viewRot, const Vec3 &dOut, double &u, double &v, double &cosT)
{
    Vec3 P = p.rot * (viewRot * dOut);
    double n = P.norm();
    P = P * (1.0 / n);
    cosT = P.z;
    double den = P.z + p.xi;
    double x = P.x / den, y = P.y / den;
    double xd, yd;
    distort(p, x, y, xd, yd);
    u = p.fx * xd + p.cx;
    v = p.fy * yd + p.cy;
    return true;
}

// pixel layout of a frame, also when it is still on the GPU
int swFormat(const AVFrame *f)
{
    if (f->format == AV_PIX_FMT_CUDA && f->hw_frames_ctx)
        return reinterpret_cast<AVHWFramesContext *>(f->hw_frames_ctx->data)->sw_format;
    return f->format;
}
bool isNv12Like(int fmt) { return fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_P010LE; }
bool is16bit(int fmt) { return fmt == AV_PIX_FMT_P010LE || fmt == AV_PIX_FMT_YUV420P10LE; }

double lumaAt(const AVFrame *f, double u, double v)
{
    int x = std::clamp(int(u), 0, f->width - 1), y = std::clamp(int(v), 0, f->height - 1);
    if (is16bit(f->format)) {
        uint16_t s = reinterpret_cast<const uint16_t *>(f->data[0] + size_t(y) * f->linesize[0])[x];
        return f->format == AV_PIX_FMT_P010LE ? s / 65535.0 : s / 1023.0;
    }
    return f->data[0][size_t(y) * f->linesize[0] + x] / 255.0;
}

} // namespace

// squared radius (in units of `scale` x source pixels) of the image of a direction at fovDeg
// from the optical axis, averaged over the azimuth (lens frame, no rotation)
double lensSquareRadius(const Proj &p, double fovDeg, double scale)
{
    const double th = fovDeg * M_PI / 180.0;
    double acc = 0;
    const int n = 72;
    for (int k = 0; k < n; ++k) {
        const double az = 2 * M_PI * k / n;
        const double X = std::sin(th) * std::cos(az), Y = std::sin(th) * std::sin(az), Z = std::cos(th);
        const double den = Z + p.xi;
        double xd, yd;
        distort(p, X / den, Y / den, xd, yd);
        const Vec3 tv = p.tilt * Vec3{xd, yd, 1.0};
        const double u = p.fx * tv.x / tv.z + p.cx, v = p.fy * tv.y / tv.z + p.cy;
        acc += ((u - p.cx) * (u - p.cx) + (v - p.cy) * (v - p.cy)) * scale * scale;
    }
    return acc / n;
}

struct StitchRenderer::Impl {
    QOpenGLContext ctx;
    QSurface *surface = nullptr;
    QOpenGLFunctions_4_5_Core *gl = nullptr;
    GLuint progs[2] = {0, 0}; // 16-bit, 8-bit output
    GLuint prog = 0;           // current
    GLenum outFmt = GL_R16UI;
    GLuint srcTex[2][3] = {}; // the set in use (owned by srcSets)
    int srcW = 0, srcH = 0, srcFmt = -1;
    // A pair of fisheye frames is first measured (seam flow, a few frames ahead) and rendered
    // later: its textures are kept in between, so that it is sent to the GPU only once.
    struct SrcSet {
        GLuint tex[2][3] = {};
        void *cudaRes[2][2] = {};     // textures registered with CUDA (frames kept on the GPU)
        int64_t pts = AV_NOPTS_VALUE; // frame held (with its buffer address); none: free
        const uint8_t *data = nullptr;
        uint64_t used = 0;
    };
    std::vector<SrcSet> srcSets;
    size_t srcCur = 0; // index of the set in use
    uint64_t srcClock = 0;
    AVBufferRef *cudaDevice = nullptr; // device the textures are registered with
    GLuint outTex[3] = {};
    int outW = 0, outH = 0, outCW = 0, outCH = 0;
    Proj proj[2];
    double gainEma = 1.0;
    bool gainInit = false;
    std::vector<uint16_t> tmp;
    GLuint stripTex = 0, flowTex = 0;
    GLuint stereoStrip = 0, stereoFlow = 0, cylinderStrip = 0;
    int stereoWidth = 0;
    bool x5 = false;
    bool bareX5 = false;
    StereoDepth depth;
    std::vector<float> stereoLuma, refinedFlow, cylinderFlow, cylinderInput;
    GLuint gridTex[2] = {0, 0}; // Studio 200 x 100 maps (uv, valid, alpha)
    GLuint maskTex[2] = {0, 0}; // Studio fisheye blend masks (800 x 800, R32F)
    GLuint bandTex = 0;          // image fusion band (200 x 8, RGBA32F)
    GLuint fusionTex[2] = {0, 0}; // image fusion gains (200 x 100, RGB32F)
    ImageFusion fusion;
    GLuint costTex = 0, seamTex = 0; // adaptive seam: lens disagreement (240 x 2160, R32F), seam (540 x 1, RG32F)
    SeamFinder seam;
    std::vector<float> costBuf, seamBuf;
    std::vector<float> bandBuf;
    int maskSrcW = 0, maskSrcH = 0;
    bool flowValid = false;
    int flowFrame = 0; // frames rendered since the last reset (SeamlessBlenderImpl +0x4e8)
    int aiState = 0; // 0 unknown, 1 ready, -1 unavailable
#ifdef INSV360_HAVE_MNN
    AiFlow ai;
#endif
    std::vector<float> stripBuf, flowBuf;

    GLint loc(const char *n) { return gl->glGetUniformLocation(prog, n); }

    void deleteSrc()
    {
        if (cudaDevice) {
            const auto &cu = cuda::api();
            void *dummy = nullptr;
            cu.push(cuda::context(cudaDevice));
            for (auto &s : srcSets)
                for (auto &l : s.cudaRes) for (void *res : l) if (res) cu.unregister(res);
            cu.pop(&dummy);
            av_buffer_unref(&cudaDevice);
        }
        for (auto &s : srcSets)
            for (auto &l : s.tex) gl->glDeleteTextures(3, l);
        srcSets.clear();
        for (auto &l : srcTex) for (auto &t : l) t = 0;
        srcFmt = -1;
    }
    void deleteOut()
    {
        gl->glDeleteTextures(3, outTex);
        for (auto &t : outTex) t = 0;
        outW = outH = 0;
    }

    GLuint makeTex(GLenum internal, int w, int h, bool linear)
    {
        GLuint t;
        gl->glCreateTextures(GL_TEXTURE_2D, 1, &t);
        gl->glTextureStorage2D(t, 1, internal, w, h);
        GLenum f = linear ? GL_LINEAR : GL_NEAREST;
        gl->glTextureParameteri(t, GL_TEXTURE_MIN_FILTER, f);
        gl->glTextureParameteri(t, GL_TEXTURE_MAG_FILTER, f);
        gl->glTextureParameteri(t, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTextureParameteri(t, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return t;
    }

    void ensureSrc(const AVFrame *f)
    {
        if (f->width == srcW && f->height == srcH && swFormat(f) == srcFmt) return;
        deleteSrc();
        srcW = f->width; srcH = f->height; srcFmt = swFormat(f);
    }

    // Makes the textures of this pair current. Returns true if they must be filled (upload()):
    // the pair is not the one a set already holds. lastUse: the pair is rendered now and will
    // not come back, its set is free again.
    bool selectSrc(const AVFrame *f0, size_t maxSets, bool lastUse)
    {
        SrcSet *set = nullptr;
        if (f0->pts != AV_NOPTS_VALUE)
            for (auto &s : srcSets)
                if (s.pts == f0->pts && s.data == f0->data[0]) set = &s;
        const bool fill = !set;
        if (!set && srcSets.size() < std::max<size_t>(1, maxSets)) {
            srcSets.emplace_back();
            set = &srcSets.back();
            const bool b16 = is16bit(srcFmt);
            for (auto &l : set->tex) {
                l[0] = makeTex(b16 ? GL_R16 : GL_R8, srcW, srcH, true);
                if (isNv12Like(srcFmt)) {
                    l[1] = makeTex(b16 ? GL_RG16 : GL_RG8, srcW / 2, srcH / 2, true);
                } else {
                    l[1] = makeTex(b16 ? GL_R16 : GL_R8, srcW / 2, srcH / 2, true);
                    l[2] = makeTex(b16 ? GL_R16 : GL_R8, srcW / 2, srcH / 2, true);
                }
            }
        }
        if (!set) { // a free set, else the one used longest ago
            for (auto &s : srcSets)
                if (!set || (s.pts == AV_NOPTS_VALUE && set->pts != AV_NOPTS_VALUE)
                    || ((s.pts == AV_NOPTS_VALUE) == (set->pts == AV_NOPTS_VALUE) && s.used < set->used))
                    set = &s;
        }
        set->pts = lastUse ? AV_NOPTS_VALUE : f0->pts;
        set->data = f0->data[0];
        set->used = ++srcClock;
        srcCur = size_t(set - srcSets.data());
        for (int l = 0; l < 2; ++l) for (int p = 0; p < 3; ++p) srcTex[l][p] = set->tex[l][p];
        return fill;
    }

    // Both lenses, frames still on the GPU (NV12 / P010 in CUDA memory) -> textures of the set in use
    bool uploadCuda(const AVFrame *f0, const AVFrame *f1)
    {
        const auto &cu = cuda::api();
        if (!cu.ok || !f0->hw_frames_ctx || !isNv12Like(srcFmt)) return false;
        AVBufferRef *device = reinterpret_cast<AVHWFramesContext *>(f0->hw_frames_ctx->data)->device_ref;
        if (cudaDevice && cudaDevice->data != device->data) return false; // one decoder device per renderer
        if (!cudaDevice) cudaDevice = av_buffer_ref(device);
        SrcSet &set = srcSets[srcCur];
        const AVFrame *frames[2] = {f0, f1};
        const size_t bpp = is16bit(srcFmt) ? 2 : 1;
        void *dummy = nullptr;
        if (cu.push(cuda::context(cudaDevice)) != 0) return false;
        bool ok = true;
        void *res[4];
        for (int l = 0; l < 2; ++l)
            for (int p = 0; p < 2; ++p) {
                if (!set.cudaRes[l][p])
                    ok = ok && cu.registerImage(&set.cudaRes[l][p], set.tex[l][p], GL_TEXTURE_2D, cuda::kWriteDiscard) == 0;
                res[l * 2 + p] = set.cudaRes[l][p];
            }
        if (ok && cu.map(4, res, nullptr) == 0) {
            for (int l = 0; l < 2; ++l)
                for (int p = 0; p < 2; ++p) {
                    void *array = nullptr;
                    cuda::Memcpy2D copy{};
                    copy.srcMemoryType = cuda::kMemDevice;
                    copy.srcDevice = cuda::DevPtr(reinterpret_cast<uintptr_t>(frames[l]->data[p]));
                    copy.srcPitch = size_t(frames[l]->linesize[p]);
                    copy.dstMemoryType = cuda::kMemArray;
                    // luma: width x 1 component; chroma: width / 2 x 2 components (interleaved)
                    copy.WidthInBytes = size_t(p ? (srcW / 2) * 2 : srcW) * bpp;
                    copy.Height = size_t(p ? srcH / 2 : srcH);
                    ok = ok && cu.mappedArray(&array, res[l * 2 + p], 0, 0) == 0;
                    copy.dstArray = array;
                    ok = ok && cu.memcpy2D(&copy) == 0;
                }
            ok = cu.unmap(4, res, nullptr) == 0 && ok;
        } else {
            ok = false;
        }
        cu.pop(&dummy);
        return ok;
    }

    void upload(int lens, const AVFrame *f)
    {
        const bool b16 = is16bit(f->format);
        const int bpp = b16 ? 2 : 1;
        const GLenum type = b16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[0] / bpp);
        gl->glTextureSubImage2D(srcTex[lens][0], 0, 0, 0, f->width, f->height, GL_RED, type, f->data[0]);
        if (isNv12Like(f->format)) {
            gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[1] / (2 * bpp));
            gl->glTextureSubImage2D(srcTex[lens][1], 0, 0, 0, f->width / 2, f->height / 2, GL_RG, type, f->data[1]);
        } else {
            for (int p = 1; p < 3; ++p) {
                gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, f->linesize[p] / bpp);
                gl->glTextureSubImage2D(srcTex[lens][p], 0, 0, 0, f->width / 2, f->height / 2, GL_RED, type, f->data[p]);
            }
        }
        gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }

    void ensureOut(int w, int h, int cw, int ch, GLenum fmt)
    {
        if (w == outW && h == outH && cw == outCW && ch == outCH && fmt == outFmt && outTex[0]) return;
        deleteOut();
        outW = w; outH = h; outCW = cw; outCH = ch; outFmt = fmt;
        outTex[0] = makeTex(fmt, w, h, false);
        outTex[1] = makeTex(fmt, cw, ch, false);
        outTex[2] = makeTex(fmt, cw, ch, false);
    }

    // Ratio of luma lens1/lens0 along the seam (lens1 is multiplied by 1/gain).
    double measureGain(const AVFrame *f0, const AVFrame *f1, const Mat3 &viewRot)
    {
        double s0 = 0, s1 = 0;
        int n = 0;
        // directions on the seam, expressed in camera frame -> pass identity view
        const Mat3 inv = viewRot.transposed();
        for (int i = 0; i < 720; ++i) {
            double a = i * 2 * M_PI / 720;
            for (double off : {-0.03, 0.0, 0.03}) {
                // circle at 90 deg from the front lens axis, in camera frame
                Vec3 dc{std::cos(a), std::sin(a), off};
                Vec3 dOut = inv * dc;
                double u0, v0, c0, u1, v1, c1;
                projectCpu(proj[0], viewRot, dOut, u0, v0, c0);
                projectCpu(proj[1], viewRot, dOut, u1, v1, c1);
                if (u0 < 0 || v0 < 0 || u0 >= srcW || v0 >= srcH) continue;
                if (u1 < 0 || v1 < 0 || u1 >= srcW || v1 >= srcH) continue;
                double l0 = lumaAt(f0, u0, v0), l1 = lumaAt(f1, u1, v1);
                if (l0 < 0.08 || l1 < 0.08 || l0 > 0.95 || l1 > 0.95) continue;
                s0 += l0; s1 += l1; ++n;
            }
        }
        if (n < 100 || s0 <= 0) return 1.0;
        return s1 / s0;
    }
};

StitchRenderer::StitchRenderer() : d(std::make_unique<Impl>()) {}

StitchRenderer::~StitchRenderer()
{
    if (d->gl && d->ctx.makeCurrent(d->surface)) {
        d->deleteSrc();
        d->deleteOut();
        d->gl->glDeleteTextures(1, &d->stripTex);
        d->gl->glDeleteTextures(1, &d->flowTex);
        d->gl->glDeleteTextures(1, &d->stereoStrip);
        d->gl->glDeleteTextures(1, &d->cylinderStrip);
        d->gl->glDeleteTextures(1, &d->stereoFlow);
        d->gl->glDeleteTextures(2, d->maskTex);
        d->gl->glDeleteTextures(2, d->gridTex);
        d->gl->glDeleteTextures(1, &d->bandTex);
        d->gl->glDeleteTextures(2, d->fusionTex);
        d->gl->glDeleteProgram(d->progs[0]);
        d->gl->glDeleteProgram(d->progs[1]);
        d->ctx.doneCurrent();
    }
}

bool StitchRenderer::init(QSurface *surface, QString *error)
{
    d->surface = surface;
    QSurfaceFormat fmt;
    fmt.setVersion(4, 5);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
        fmt.setRenderableType(QSurfaceFormat::OpenGL);
    d->ctx.setFormat(fmt);
    if (!d->ctx.create()) {
        if (error) *error = Language::tr("Could not create an OpenGL 4.5 context");
        return false;
    }
    if (!d->ctx.makeCurrent(surface)) {
        if (error) *error = Language::tr("Could not activate the OpenGL context on the offscreen surface");
        return false;
    }
    d->gl = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_4_5_Core>(&d->ctx);
    if (!d->gl || !d->gl->initializeOpenGLFunctions()) {
        if (error) *error = Language::tr("OpenGL 4.5 unavailable");
        return false;
    }
    QFile f(":/shaders/stitch.comp");
    if (!f.open(QIODevice::ReadOnly)) { if (error) *error = Language::tr("Shader not found"); return false; }
    QByteArray src = f.readAll();
    auto *gl = d->gl;
    // two variants: 16-bit (r16ui) and 8-bit (r8ui) output images
    for (int v = 0; v < 2; ++v) {
        QByteArray code = src;
        const int eol = code.indexOf('\n') + 1; // after #version
        code.insert(eol, v == 0 ? "#define OUT_FMT r16ui\n" : "#define OUT_FMT r8ui\n");
        GLuint sh = gl->glCreateShader(GL_COMPUTE_SHADER);
        const char *p = code.constData();
        gl->glShaderSource(sh, 1, &p, nullptr);
        gl->glCompileShader(sh);
        GLint ok = 0;
        gl->glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[4096];
            gl->glGetShaderInfoLog(sh, sizeof log, nullptr, log);
            if (error) *error = Language::tr("Shader compilation error:\n"
                    "%1").arg(log);
            gl->glDeleteShader(sh);
            return false;
        }
        GLuint prog = gl->glCreateProgram();
        gl->glAttachShader(prog, sh);
        gl->glLinkProgram(prog);
        gl->glDeleteShader(sh);
        gl->glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[4096];
            gl->glGetProgramInfoLog(prog, sizeof log, nullptr, log);
            if (error) *error = Language::tr("Shader linking error:\n"
                    "%1").arg(log);
            gl->glDeleteProgram(prog);
            return false;
        }
        d->progs[v] = prog;
    }
    return true;
}

void StitchRenderer::setCalibration(const InsvMetadata &md, int srcWidth, int srcHeight)
{
    d->x5 = md.camera.compare(QStringLiteral("Insta360 X5"), Qt::CaseInsensitive) == 0;
    d->bareX5 = d->x5 && md.lensGuard == 0;
    d->maskSrcW = d->maskSrcH = 0; // fisheye masks depend on the calibration
    // The video of each lens is a window (window_crop_info) of the calibration image, scaled.
    const double lensW = md.calibWidth / 2.0;
    double cropW = lensW, cropH = md.calibHeight, offX = 0, offY = 0;
    if (md.cropSrcW > 0 && md.cropDstW > 0 && md.cropDstH > 0) {
        const double k = lensW / md.cropSrcW; // metadata may be at another scale
        cropW = md.cropDstW * k;
        cropH = md.cropDstH * k;
        const int mode = qEnvironmentVariableIntValue("INSV360_CROPMODE"); // debug: 1 = top-left
        if (mode == 1) { offX = md.cropOffX * k; offY = md.cropOffY * k; }
        else {
            offX = (lensW - cropW) / 2.0 + md.cropOffX * k;
            offY = (md.calibHeight - cropH) / 2.0 + md.cropOffY * k;
        }
    }
    const double s = double(srcWidth) / cropW;
    const double sy = double(srcHeight) / cropH;
    const double off = offX, offYv = offY;
    const double d2r = M_PI / 180.0;
    for (int i = 0; i < 2; ++i) {
        const LensCalib &c = md.lens[i];
        // Insta360's renderer (MediaSDK 3.1.1 and Studio give the same picture) pairs each fisheye
        // image with the intrinsics and the ry angle of the *other* calibration entry, and builds
        // the lens rotation as q = Ry(ry - 90) Rz(-rx) Rx(180 - rz) (rear lens * Rz(180)).
        // Found by comparing unstabilised renders block by block (368 blocks away from the
        // seams, X5 8K): with the entries taken in file order the two lenses are off by a smooth
        // field of 1.2 px rms at 3840 (up to 3 px, of opposite sign in the two lenses, which
        // sweeps over the scene as the camera turns); with this pairing 0.18 px remains (the
        // noise of the measure), with no fitted correction at all.
        // debug: INSV360_LENSMODEL_LEGACY=1 restores the former pairing and its fitted fixes;
        // INSV360_SWAPINTR=0/1, INSV360_SWAPROT=<bit mask of rx ry rz>, INSV360_STUDIOROT=0/1/2
        const bool sdkLens = md.lens[0].extended && md.lens[1].extended && qEnvironmentVariableIntValue("INSV360_LENSMODEL_LEGACY") != 1;
        auto envOr = [](const char *n, int def) { return qEnvironmentVariableIsSet(n) ? qEnvironmentVariableIntValue(n) : def; };
        const int swapRot = envOr("INSV360_SWAPROT", sdkLens ? 2 : 0), studioRot = envOr("INSV360_STUDIOROT", sdkLens ? 1 : 0);
        const LensCalib &ci = md.lens[envOr("INSV360_SWAPINTR", sdkLens ? 1 : 0) >= 1 ? 1 - i : i];
        double rotv[3];
        for (int k = 0; k < 3; ++k) rotv[k] = ((swapRot >> k) & 1 ? md.lens[1 - i] : md.lens[i]).rot[k];
        Proj &p = d->proj[i];
        p.xi = ci.xi;
        p.fx = ci.fx * s; p.fy = ci.fy * sy;
        p.cx = (ci.cx - off) * s; p.cy = (ci.cy - offYv) * sy;
        if (d->x5 && cropW > 1 && cropH > 1 && qEnvironmentVariableIntValue("INSV360_CAPTEUR_CENTRES") > 0) {
            const double scaleX = cropW/(cropW-1.), scaleY = cropH/(cropH-1.);
            p.fx *= scaleX;
            p.fy *= scaleY;
            p.cx = .5*srcWidth + (p.cx - .5*srcWidth)*scaleX;
            p.cy = .5*srcHeight + (p.cy - .5*srcHeight)*scaleY;
            if (qEnvironmentVariableIntValue("INSV360_CAPTEUR_CENTRES") == 2) {
                p.cx += .5*(s-1.);
                p.cy += .5*(sy-1.);
            }
        }
        p.k1 = ci.k[0]; p.k2 = ci.k[1]; p.k3 = ci.k[2];
        p.p1 = ci.p[0]; p.p2 = ci.p[1];
        p.k4 = ci.k[3]; p.k5 = ci.k[4];
        for (int k = 0; k < 4; ++k) p.s[k] = ci.s[k];
        p.model6 = ci.extended && qEnvironmentVariable("INSV360_MODEL6", "1") != "0"; // debug: 0 = ignore the extra terms
        for (int k = 0; k < 6; ++k) p.e[k] = ci.ext[k];
        if (p.model6 && qEnvironmentVariable("INSV360_MODEL6") == "2") std::swap(p.p1, p.p2); // debug
        {
            // OpenCV tilted-sensor model (computeTiltProjectionMatrix)
            const double ctx = std::cos(ci.tau[0]), stx = std::sin(ci.tau[0]);
            const double cty = std::cos(ci.tau[1]), sty = std::sin(ci.tau[1]);
            const Mat3 rx{{1, 0, 0, 0, ctx, stx, 0, -stx, ctx}};
            const Mat3 ry{{cty, 0, -sty, 0, 1, 0, sty, 0, cty}};
            const Mat3 rxy = ry * rx;
            const Mat3 pz{{rxy(2, 2), 0, -rxy(0, 2), 0, rxy(2, 2), -rxy(1, 2), 0, 0, 1}};
            p.tilt = pz * rxy;
        }
        // Lens rotation = Rx(rx) * Ry(ry) * Rz(rz) (degrees); the rear lens uses (rx, -ry, -rz)
        // followed by a half turn about y. Chosen among all orders/sign combinations by
        // matching both hemispheres of Insta360 Studio's export: it removes a 0.8 deg
        // misalignment between the lenses at the seam.
        // debug: INSV360_ROTCONV="zyx,-1,-1,-1" = order, then rear-lens signs of rx ry rz
        QString order = "xyz";
        double sg3[3] = {1, -1, -1};
        if (const QStringList cv = qEnvironmentVariable("INSV360_ROTCONV").split(','); cv.size() == 4) {
            order = cv[0];
            for (int k = 0; k < 3; ++k) sg3[k] = cv[k + 1].toDouble();
        }
        Mat3 r;
        for (QChar ax : order) {
            const int k = ax.toLatin1() - 'x';
            const double ang = (i == 0 ? 1.0 : sg3[k]) * rotv[k] * d2r;
            r = r * (k == 0 ? Mat3::rotX(ang) : k == 1 ? Mat3::rotY(ang) : Mat3::rotZ(ang));
        }
        p.rot = i == 0 ? r : r * Mat3::rotY(M_PI);
        if (const QStringList m = qEnvironmentVariable("INSV360_LENSROT").split(','); m.size() == 18) { // debug
            Mat3 r9;
            for (int k = 0; k < 9; ++k) r9.m[k] = m[i * 9 + k].toDouble();
            p.rot = r9;
        }
        if (studioRot == 2) { // debug: lens image axes flipped
            Mat3 s = Mat3::rotY((rotv[1] - 90.0) * d2r) * Mat3::rotZ(-rotv[0] * d2r) * Mat3::rotX((180.0 - rotv[2]) * d2r);
            if (i == 1) s = s * Mat3::rotZ(M_PI);
            p.rot = Mat3::rotZ(M_PI) * s * Mat3{{0, 0, 1, 0, -1, 0, 1, 0, 0}};
        }
        if (studioRot == 1) {
            // Insta360 Studio (offset parser + FlowstateMapVulkan, read from its GPU parameters):
            // q = Ry(ry - 90) Rz(-rx) Rx(180 - rz), rear lens * Rz(180); map frame -> ours: Ry(90)
            Mat3 s = Mat3::rotY((rotv[1] - 90.0) * d2r) * Mat3::rotZ(-rotv[0] * d2r) * Mat3::rotX((180.0 - rotv[2]) * d2r);
            if (i == 1) s = s * Mat3::rotZ(M_PI);
            p.rot = s * Mat3::rotY(M_PI / 2);
        }
        // With Studio's lens model 6, both lenses agree with Studio's exports after one common
        // camera-side rotation of (0.19, 0.12, 0.02) deg (fitted on its unstabilized export:
        // (0.186, 0.101, 0.019); on its FlowState export fed with its own orientations:
        // (0.194, 0.132, 0.017), std 0.05). It brings the whole-image error from 8.3 to 6.8.
        // With the SDK pairing the common rotation is the first calibration entry's own angles,
        // (rx, ry, rz - 90) = (0.30, -0.23, 0.05) deg on the test camera: the gyro frame is tied
        // to that lens rather than to the rig. A free fit on Studio's FlowState + direction lock
        // export gives (0.26, -0.22, 0.07) deg; with the calibration angles the export is left
        // with 0.00 deg of mean pitch and 0.01 deg of roll (0.23 deg of pitch without).
        if (p.model6) {
            Vec3 w = sdkLens ? Vec3{md.lens[0].rot[0] * d2r, md.lens[0].rot[1] * d2r, (md.lens[0].rot[2] - 90.0) * d2r}
                             : Vec3{0.19 * d2r, 0.117 * d2r, 0.018 * d2r};
            if (const QStringList f = qEnvironmentVariable("INSV360_CAMFIX").split(','); f.size() == 3) // debug
                w = {f[0].toDouble() * d2r, f[1].toDouble() * d2r, f[2].toDouble() * d2r};
            if (w.norm() > 0) p.rot = p.rot * Quat::fromAxisAngle(w, w.norm()).toMat();
        }
        // The two lenses still disagree with Insta360's renders by a small rotation of one
        // against the other: (0.03, 0.07, 0.10) deg, measured away from the seams against
        // both Studio's export and MediaSDK 3.1.1 (stabilized and not). Half of it is applied to
        // each lens, which leaves (0.007, 0.006, 0.014) deg. (The SDK's own rotation formula,
        // INSV360_STUDIOROT=1, gets the 0.10 deg about the optical axis right but is 0.3 deg
        // off about the vertical: its renderer does something more that we have not found.)
        // debug: INSV360_LENSFIX="x0,y0,z0,x1,y1,z1" (deg), "0,0,0,0,0,0" disables it
        if (p.model6) {
            const double sgn = i == 0 ? 1.0 : -1.0;
            Vec3 w = sdkLens ? Vec3{} : Vec3{sgn * -0.0279 * d2r, sgn * -0.0203 * d2r, sgn * -0.0555 * d2r};
            if (const QStringList f = qEnvironmentVariable("INSV360_LENSFIX").split(','); f.size() == 6)
                w = {f[i * 3].toDouble() * d2r, f[i * 3 + 1].toDouble() * d2r, f[i * 3 + 2].toDouble() * d2r};
            if (w.norm() > 0) p.rot = p.rot * Quat::fromAxisAngle(w, w.norm()).toMat();
        }
    }
    // debug: INSV360_LENSANCHOR=1 turns both lenses so that the first one sits exactly at its
    // nominal orientation (rx = ry = 0, rz = 90)
    if (qEnvironmentVariableIntValue("INSV360_LENSANCHOR") >= 1) {
        const Mat3 n0 = Mat3::rotY(-90.0 * d2r) * Mat3::rotX(90.0 * d2r) * Mat3::rotY(M_PI / 2);
        const Mat3 c = qEnvironmentVariableIntValue("INSV360_LENSANCHOR") == 1 ? d->proj[0].rot.transposed() * n0 : n0.transposed() * d->proj[0].rot;
        for (int i = 0; i < 2; ++i) d->proj[i].rot = d->proj[i].rot * c;
    }
    // The calibration gives the second lens' translation relative to the first
    // (metres, camera frame); put the rig centre half-way between them.
    const Vec3 t{md.lens[1].trans[0], md.lens[1].trans[1], md.lens[1].trans[2]};
    double a0 = -0.5, a1 = 0.5;
    switch (qEnvironmentVariableIntValue("INSV360_ORIGIN")) { // debug
    case 1: a0 = 0; a1 = 1; break;
    case 2: a0 = 0; a1 = -1; break;
    case 3: a0 = 0.5; a1 = -0.5; break;
    case 4: a0 = a1 = qEnvironmentVariable("INSV360_ORIGIN_A", "0.76").toDouble(); break; // both lenses displaced alike
    default: break;
    }
    d->proj[0].pos = t * a0;
    d->proj[1].pos = t * a1;
    d->gainInit = false;
}

// Registers a small texture with the decoder's CUDA context: tells whether decoded frames can be
// handed over on the GPU (same GPU for NVDEC and OpenGL, interop available).
bool StitchRenderer::canTakeGpuFrames(AVBufferRef *cudaDevice)
{
    const auto &cu = cuda::api();
    if (!cu.ok || !cudaDevice || !d->gl || !d->ctx.makeCurrent(d->surface)) return false;
    void *resource = nullptr, *dummy = nullptr;
    const GLuint probe = d->makeTex(GL_R8, 16, 16, true);
    bool ok = cu.push(cuda::context(cudaDevice)) == 0;
    if (ok) {
        ok = cu.registerImage(&resource, probe, GL_TEXTURE_2D, cuda::kWriteDiscard) == 0;
        if (ok) cu.unregister(resource);
        cu.pop(&dummy);
    }
    d->gl->glDeleteTextures(1, &probe);
    return ok;
}

bool StitchRenderer::aiFlowReady(QString *error)
{
    if (!m_opt.aiFlow) return false;
    if (d->aiState == 1) return true;
    if (d->aiState == -1) return false;
#ifdef INSV360_HAVE_MNN
    if (d->ai.load(m_opt.aiFlowModel, error)) {
        d->aiState = 1;
        return true;
    }
#else
    if (error) *error = Language::tr("This build lacks MNN support for dynamic AI flow stitching");
#endif
    d->aiState = -1;
    return false;
}

void StitchRenderer::resetTemporal()
{
#ifdef INSV360_HAVE_MNN
    d->ai.reset();
#endif
    d->flowValid = false;
    d->flowFrame = 0;
    d->gainInit = false;
    d->fusion.reset();
    d->seam.reset();
}

bool StitchRenderer::depthAvailable() const
{
    const Vec3 baseline = d->proj[0].pos - d->proj[1].pos;
    return std::abs(baseline.z) > .001 && std::hypot(baseline.x, baseline.y) < .25 * std::abs(baseline.z)
        && m_opt.stitchDistM >= 100. && qEnvironmentVariable("INSV360_DEPTH", "1") != "0"
        && qEnvironmentVariable("INSV360_FLOWRAMP", "32").toFloat() > 0;
}

bool StitchRenderer::cylinderAvailable() const
{
    return m_opt.aiFlow && d->aiState == 1 && d->x5 && depthAvailable()
        && d->proj[0].pos.z > d->proj[1].pos.z && qEnvironmentVariable("INSV360_CYLINDER", "1") != "0";
}

int StitchRenderer::flowWindowRadius() const
{
    return cylinderAvailable() ? std::clamp(qEnvironmentVariable("INSV360_FLOW_RADIUS", "2").toInt(), 0, 6) : 0;
}

bool StitchRenderer::measureFlow(const AVFrame *f0, const AVFrame *f1, const Mat3 &viewRot, const RsPath &rs,
                                 Flow &flow, QString *error)
{
    if (!cylinderAvailable()) {
        if (error) *error = Language::tr("Cylindrical flow measurement unavailable");
        return false;
    }
    return process(f0, f1, viewRot, rs, nullptr, error, &flow, nullptr);
}

bool StitchRenderer::render(const AVFrame *f0, const AVFrame *f1, const Mat3 &viewRot, const RsPath &rs,
                            AVFrame *out, QString *error, const Flow *measured)
{
    if (!out || (measured && (!cylinderAvailable() || measured->size() != size_t(StereoDepth::width)*StereoDepth::height*4))) {
        if (error) *error = Language::tr("Invalid render or displacement field dimensions");
        return false;
    }
    return process(f0, f1, viewRot, rs, out, error, nullptr, measured);
}

bool StitchRenderer::process(const AVFrame *f0, const AVFrame *f1, const Mat3 &viewRot, const RsPath &rs,
                             AVFrame *out, QString *error, Flow *measurement, const Flow *measured)
{
    auto *gl = d->gl;
    if (!d->ctx.makeCurrent(d->surface)) {
        if (error) *error = Language::tr("Could not make the OpenGL context current");
        return false;
    }

    int bits = 8, csx = 2, csy = 2;
    switch (out ? out->format : AV_PIX_FMT_YUV444P) {
    case AV_PIX_FMT_YUV422P10LE: bits = 10; csx = 2; csy = 1; break;
    case AV_PIX_FMT_YUV420P10LE: bits = 10; csx = 2; csy = 2; break;
    case AV_PIX_FMT_YUV420P: bits = 8; csx = 2; csy = 2; break;
    case AV_PIX_FMT_YUV444P: bits = 8; csx = 1; csy = 1; break;
    default:
        if (error) *error = Language::tr("Unsupported output format");
        return false;
    }
    const int inFmt = swFormat(f0); // layout of the fisheye frames (which may still be on the GPU)
    if (f0->format != f1->format || inFmt != swFormat(f1) || f0->width != f1->width || f0->height != f1->height) {
        if (error) *error = Language::tr("The two fisheye streams have different formats");
        return false;
    }
    switch (inFmt) {
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P: case AV_PIX_FMT_NV12:
    case AV_PIX_FMT_YUV420P10LE: case AV_PIX_FMT_P010LE: break;
    default:
        if (error) *error = Language::tr("Unsupported input format: %1")
                                .arg(av_get_pix_fmt_name(AVPixelFormat(inFmt)));
        return false;
    }

    const int W = out ? out->width : 0, H = out ? out->height : 0;
    const int CW = (W + csx - 1) / csx, CH = (H + csy - 1) / csy;
    d->ensureSrc(f0);
    const GLenum outFmt = bits > 8 ? GL_R16UI : GL_R8UI;
    d->prog = d->progs[bits > 8 ? 0 : 1];
    if (out) d->ensureOut(W, H, CW, CH, outFmt);
    if (d->selectSrc(f0, size_t(flowWindowRadius()) + 2, out != nullptr)) {
        if (f0->format == AV_PIX_FMT_CUDA) {
            if (!d->uploadCuda(f0, f1)) {
                if (error) *error = Language::tr("Could not copy the decoded image to the renderer (CUDA / OpenGL)");
                return false;
            }
        } else {
            d->upload(0, f0);
            d->upload(1, f1);
        }
    }

    // exposure match between lenses (smoothed over time)
    float gain1 = 1.0f;
    if (out && m_opt.matchExposure && f0->format != AV_PIX_FMT_CUDA) { // measured on the CPU
        double g = d->measureGain(f0, f1, viewRot);
        g = std::clamp(g, 0.7, 1.4);
        d->gainEma = d->gainInit ? 0.9 * d->gainEma + 0.1 * g : g;
        d->gainInit = true;
        gain1 = float(1.0 / std::sqrt(d->gainEma)); // split correction between both lenses
    }

    gl->glUseProgram(d->prog);
    for (int l = 0; l < 2; ++l)
        for (int p = 0; p < 3; ++p)
            if (d->srcTex[l][p]) gl->glBindTextureUnit(l * 3 + p, d->srcTex[l][p]);
    if (out) for (int p = 0; p < 3; ++p)
        gl->glBindImageTexture(p, d->outTex[p], 0, GL_FALSE, 0, GL_WRITE_ONLY, outFmt);

    gl->glUniform2i(d->loc("outSize"), W, H);
    gl->glUniform2i(d->loc("chromaSub"), csx, csy);
    gl->glUniform1i(d->loc("outBits"), bits);
    gl->glUniform1i(d->loc("nv12"), isNv12Like(inFmt) ? 1 : 0);
    gl->glUniform1i(d->loc("fullRangeIn"), f0->color_range == AVCOL_RANGE_JPEG || inFmt == AV_PIX_FMT_YUVJ420P ? 1 : 0);
    gl->glUniform2f(d->loc("srcSize"), float(f0->width), float(f0->height));
    gl->glUniform1f(d->loc("cosMax"), float(std::cos(m_opt.maxThetaDeg * M_PI / 180.0)));
    Mat3 seamToCamera;
    const QString seamFrame = qEnvironmentVariable("INSV360_SEAM_FRAME", cylinderAvailable() ? "nominal" : "origine");
    const bool calibratedSeam = d->x5 && !seamFrame.isEmpty() && seamFrame != "origine";
    if (calibratedSeam) {
        seamToCamera = Stabilizer::leveledFrame();
        if (seamFrame == "observe") {
            const Vec3 v = Vec3{-.28,.69,.87} * (M_PI/180.);
            seamToCamera = Quat::fromAxisAngle(v, v.norm()).toMat();
        }
        if (seamFrame == "inverse") seamToCamera = seamToCamera.transposed();
    }
    float seamRotation[9];
    std::transform(seamToCamera.m,seamToCamera.m+9,seamRotation,[](double v){return float(v);});
    gl->glUniformMatrix3fv(d->loc("seamToCamera"),1,GL_TRUE,seamRotation);
    gl->glUniform1i(d->loc("gridInSeamFrame"), qEnvironmentVariable("INSV360_SEAM_GRID", calibratedSeam ? "1" : "0") == "1");
    gl->glUniform1f(d->loc("blendWidth"), float(m_opt.blendDeg * M_PI / 180.0));

    // 10-bit LE planar data is stored in the low bits of 16-bit words
    // (the R16 texture normalises by 65535); rescale in the gain.
    const float inScale = inFmt == AV_PIX_FMT_YUV420P10LE ? 65535.0f / 1023.0f : 1.0f;
    for (int i = 0; i < 2; ++i) {
        const Proj &p = d->proj[i];
        const Mat3 &m = p.rot;
        float mf[9];
        for (int k = 0; k < 9; ++k) mf[k] = float(m.m[k]);
        const std::string idx = "[" + std::to_string(i) + "]";
        gl->glUniformMatrix3fv(d->loc(("lensRot" + idx).c_str()), 1, GL_TRUE, mf);
        gl->glUniform4f(d->loc(("lensF" + idx).c_str()), float(p.fx), float(p.fy), float(p.cx), float(p.cy));
        gl->glUniform4f(d->loc(("lensK" + idx).c_str()), float(p.xi), float(p.k1), float(p.k2), float(p.k3));
        gl->glUniform2f(d->loc(("lensP" + idx).c_str()), float(p.p1), float(p.p2));
        gl->glUniform2f(d->loc(("lensK2" + idx).c_str()), float(p.k4), float(p.k5));
        gl->glUniform4f(d->loc(("lensS" + idx).c_str()), float(p.s[0]), float(p.s[1]), float(p.s[2]), float(p.s[3]));
        gl->glUniform1i(d->loc(("lensModel6" + idx).c_str()), p.model6 ? 1 : 0);
        gl->glUniform4f(d->loc(("lensE" + idx).c_str()), float(p.e[0]), float(p.e[1]), float(p.e[2]), float(p.e[3]));
        gl->glUniform2f(d->loc(("lensE2" + idx).c_str()), float(p.e[4]), float(p.e[5]));
        {
            float tf[9];
            for (int k = 0; k < 9; ++k) tf[k] = float(p.tilt.m[k]);
            gl->glUniformMatrix3fv(d->loc(("lensTilt" + idx).c_str()), 1, GL_TRUE, tf);
        }
        gl->glUniform3f(d->loc(("lensPos" + idx).c_str()), float(p.pos.x), float(p.pos.y), float(p.pos.z));
        const float g = i == 0 ? 1.0f / gain1 : gain1;
        gl->glUniform3f(d->loc(("lensGain" + idx).c_str()), g, 0.0f, 0.0f);
    }
    gl->glUniform1f(d->loc("inScale"), inScale);
    {
        float vf[9];
        for (int k = 0; k < 9; ++k) vf[k] = float(viewRot.m[k]);
        if (qEnvironmentVariableIsSet("INSV360_DUMPPROJ")) { // debug: projection parameters (JSON lines)
            auto m9 = [](const Mat3 &m) { QStringList l; for (double v : m.m) l << QString::number(v, 'g', 17); return l.join(','); };
            fprintf(stderr, "PROJ view [%s]\n", qPrintable(m9(viewRot)));
            for (int i = 0; i < 2; ++i) {
                const Proj &p = d->proj[i];
                fprintf(stderr, "PROJ lens%d rot [%s] pos [%.17g,%.17g,%.17g] f [%.17g,%.17g,%.17g,%.17g] k [%.17g,%.17g,%.17g,%.17g,%.17g,%.17g] p [%.17g,%.17g] e [%.17g,%.17g,%.17g,%.17g,%.17g,%.17g] m6 %d\n",
                        i, qPrintable(m9(p.rot)), p.pos.x, p.pos.y, p.pos.z, p.fx, p.fy, p.cx, p.cy, p.xi, p.k1, p.k2, p.k3, p.k4, p.k5,
                        p.p1, p.p2, p.e[0], p.e[1], p.e[2], p.e[3], p.e[4], p.e[5], int(p.model6));
            }
        }
        gl->glUniformMatrix3fv(d->loc("viewRot"), 1, GL_TRUE, vf);
        float qf[4 * kRsSamples];
        for (int k = 0; k < kRsSamples; ++k) {
            qf[4 * k] = float(rs[size_t(k)].x);
            qf[4 * k + 1] = float(rs[size_t(k)].y);
            qf[4 * k + 2] = float(rs[size_t(k)].z);
            qf[4 * k + 3] = float(rs[size_t(k)].w);
        }
        gl->glUniform4fv(d->loc("rsQ"), kRsSamples, qf);
        gl->glUniform1f(d->loc("rsReadout"), float(m_opt.readoutMs * 1e-3));
        gl->glUniform1i(d->loc("rsAxis"), m_opt.readoutAxis);
        gl->glUniform2i(d->loc("rsFlip"), qEnvironmentVariableIntValue("INSV360_RSFLIP0"), qEnvironmentVariableIntValue("INSV360_RSFLIP1")); // debug
        gl->glUniform1f(d->loc("stitchDist"), float(m_opt.stitchDistM < 0 ? std::min(-0.05, m_opt.stitchDistM) : std::max(0.05, m_opt.stitchDistM)));
        gl->glUniform1i(d->loc("lensOnly"), m_opt.lensOnly);
    }

    bool rampSet = false;
    const float rampEnv = qEnvironmentVariable("INSV360_FLOWRAMP").toFloat(&rampSet); // debug
    const float flowRamp = rampSet ? rampEnv : 32.f;
    // AI flow: line images of both lenses along the seam -> network -> flow texture
    const std::vector<float> emptyFlow;
    const std::vector<float> *seamFlow = &emptyFlow;
    bool useFlow = false;
    bool seamDue = true; // adaptive seam: measured on the frames the flow is computed on
#ifdef INSV360_HAVE_MNN
    const int flowFrame = measurement ? d->flowFrame : d->flowFrame++;
    const int interval = qEnvironmentVariable("INSV360_FLOW_INTERVAL").isEmpty() ? m_opt.flowInterval
                                                                                 : qEnvironmentVariableIntValue("INSV360_FLOW_INTERVAL"); // debug
    constexpr int sw = AiFlow::kStripW, sh = AiFlow::kStripH;
    static_assert(sw == StereoDepth::width && sh == StereoDepth::height);
    const int refinements = qEnvironmentVariableIsSet("INSV360_FLOW_REFINE")
        ? qEnvironmentVariableIntValue("INSV360_FLOW_REFINE") : m_opt.flowRefine;
    const Vec3 baseline = d->proj[0].pos - d->proj[1].pos;
    const bool depth = depthAvailable();
    useFlow = m_opt.aiFlow && d->aiState == 1;
    const bool cylinder = cylinderAvailable();
    const int stereoWidth = depth ? StereoDepth::stripWidth : 2*sw;
    const bool givenNeedsRecovery = measured && StereoDepth::needsRecovery(*measured);
    const bool directCylinder = cylinder && qEnvironmentVariable("INSV360_CYL_DIRECT", d->bareX5 ? "1" : "0") == "1";
    if (useFlow && !d->stereoFlow) d->stereoFlow = d->makeTex(GL_RGBA32F, sw, sh, true);
    auto projectStereoStrip = [&] {
        if (d->stereoWidth != stereoWidth) {
            gl->glDeleteTextures(1, &d->stereoStrip);
            d->stereoStrip = d->makeTex(GL_RG32F, stereoWidth, 2*sh, true);
            d->stereoWidth = stereoWidth;
        }
        gl->glBindImageTexture(3, d->stereoStrip, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RG32F);
        gl->glUniform1i(d->loc("pass"), 6);
        gl->glDispatchCompute((stereoWidth + 15) / 16, (2*sh + 15) / 16, 1);
        gl->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
        if (depth) {
            d->stereoLuma.resize(size_t(stereoWidth)*2*sh*2);
            gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
            gl->glGetTextureImage(d->stereoStrip, 0, GL_RG, GL_FLOAT,
                                  GLsizei(d->stereoLuma.size()*sizeof(float)), d->stereoLuma.data());
        }
    };
    if (useFlow && !measured && !directCylinder) projectStereoStrip();
    if (directCylinder && !measured) {
        if (!d->cylinderStrip) d->cylinderStrip = d->makeTex(GL_RGBA32F,60,1080,false);
        gl->glBindImageTexture(4,d->cylinderStrip,0,GL_FALSE,0,GL_WRITE_ONLY,GL_RGBA32F);
        gl->glUniform2f(d->loc("cylinderOrigin"),qEnvironmentVariable("INSV360_CYL_X", ".34").toFloat(), qEnvironmentVariable("INSV360_CYL_Y", ".24").toFloat());
        gl->glUniform1i(d->loc("cylinderPhoto"),qEnvironmentVariableIntValue("INSV360_CYL_PHOTO"));
        gl->glUniform1i(d->loc("cylinderAperture"),qEnvironmentVariable("INSV360_CYL_APERTURE", d->bareX5 ? "1" : "0").toInt());
        gl->glUniform1i(d->loc("cylinderSamples"),qEnvironmentVariable("INSV360_CYL_SAMPLES", "2").toInt());
        gl->glUniform1i(d->loc("pass"),8);
        gl->glDispatchCompute(4,68,1);
        gl->glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        d->cylinderInput.resize(60*1080*4);
        gl->glGetTextureImage(d->cylinderStrip,0,GL_RGBA,GL_FLOAT,GLsizei(d->cylinderInput.size()*sizeof(float)),d->cylinderInput.data());
    }
    if (cylinder && !measured && !d->ai.computeCylindrical(directCylinder ? d->cylinderInput : d->stereoLuma, refinements, d->cylinderFlow, error, directCylinder))
        return false;
    if (measurement) {
        measurement->swap(d->cylinderFlow);
        return true;
    }
    const bool recover = cylinder && (measured ? givenNeedsRecovery : StereoDepth::needsRecovery(d->cylinderFlow));
    if (recover && (directCylinder || measured)) projectStereoStrip();
    if (measured && recover) d->cylinderFlow = *measured;
    const bool needStripFlow = useFlow && (!cylinder || recover);
    const bool due = flowFrame % (std::max(interval, 0) + 1) == 0;
    if (needStripFlow && (!d->flowValid || due)) {
        if (!d->stripTex) {
            d->stripTex = d->makeTex(GL_RG32F, sw, 2 * sh, false);
            d->flowTex = d->makeTex(GL_RGBA32F, sw, sh, true);
        }
        gl->glBindImageTexture(3, d->stripTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RG32F);
        const size_t n = size_t(sw) * sh;
        std::vector<float> s0(n), s1(n), m0(n), m1(n);
        // line images of both lenses; refine: read through the flow found so far
        auto strips = [&](bool refine) {
            gl->glUniform1i(d->loc("stripFlow"), refine ? 1 : 0);
            gl->glUniform1i(d->loc("pass"), 2);
            gl->glDispatchCompute((sw + 15) / 16, (2 * sh + 15) / 16, 1);
            gl->glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
            d->stripBuf.resize(n * 4);
            gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
            gl->glGetTextureImage(d->stripTex, 0, GL_RG, GL_FLOAT, GLsizei(d->stripBuf.size() * sizeof(float)),
                                  d->stripBuf.data());
            for (size_t i = 0; i < n; ++i) {
                s0[i] = d->stripBuf[2 * i]; m0[i] = d->stripBuf[2 * i + 1];
                s1[i] = d->stripBuf[2 * (n + i)]; m1[i] = d->stripBuf[2 * (n + i) + 1];
            }
        };
        strips(false);
        if (const QString dump = qEnvironmentVariable("INSV360_DUMPSTRIPS"); !dump.isEmpty()) { // debug
            QFile f(dump);
            if (f.open(dump.endsWith(".all") ? QIODevice::Append : QIODevice::WriteOnly)) f.write(reinterpret_cast<const char *>(d->stripBuf.data()), qint64(d->stripBuf.size() * sizeof(float)));
        }
        QString err;
        bool ok = d->ai.compute(s0, s1, m0, m1, d->flowBuf, &err, false);
        // Refinement: the network finds only part of a large parallax (a close subject) in one
        // pass. The line images are read again through the flow found so far and what the
        // network still finds between them is added.
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        for (int it = 0; ok && it < refinements; ++it) {
            gl->glTextureSubImage2D(d->flowTex, 0, 0, 0, sw, sh, GL_RGBA, GL_FLOAT, d->flowBuf.data());
            gl->glBindTextureUnit(6, d->flowTex);
            strips(true);
            std::vector<float> more;
            ok = d->ai.compute(s0, s1, m0, m1, more, &err, false);
            if (ok) for (size_t i = 0; i < more.size(); ++i) d->flowBuf[i] += more[i];
        }
        gl->glUniform1i(d->loc("stripFlow"), 0);
        if (ok) {
            d->ai.smoothOverTime(d->flowBuf);
            gl->glTextureSubImage2D(d->flowTex, 0, 0, 0, sw, sh, GL_RGBA, GL_FLOAT, d->flowBuf.data());
            d->flowValid = true;
        } else {
            if (error) *error = err;
            return false;
        }
        if (const QString dump = qEnvironmentVariable("INSV360_DUMPFLOW"); !dump.isEmpty()) { // debug
            QFile f(dump);
            if (f.open(dump.endsWith(".all") ? QIODevice::Append : QIODevice::WriteOnly)) f.write(reinterpret_cast<const char *>(d->flowBuf.data()), qint64(d->flowBuf.size() * sizeof(float)));
        }
    }
    // A cached strip field comes only from adjacent frames. Recompute it when an
    // ambiguous surface first appears after a stretch of confident cylinder flow.
    if (!needStripFlow) d->flowValid = false;
    seamDue = !d->seam.valid() || due;
#endif
    // Studio's dynamic alpha (AlphaRefine): blend weight refined with each lens' fisheye mask
    const bool refine = m_opt.alphaRefine && qEnvironmentVariable("INSV360_REFINE", "1") != "0"; // debug: 0 = off
    if (refine && (d->maskSrcW != f0->width || d->maskSrcH != f0->height || !d->maskTex[0])) {
        const int N = FisheyeMask::kSize;
        const bool alt = qEnvironmentVariableIntValue("INSV360_MASK_ALT1") == 1; // debug: other lens-1 curve
        for (int i = 0; i < 2; ++i) {
            const Proj &p = d->proj[i];
            const double sc = double(N) / f0->width;
            auto r2 = [&](double fov) { return lensSquareRadius(p, fov, sc); };
            const FisheyeMask::Curve cv = FisheyeMask::x5Curve(i, alt);
            // circle at min(FOV/2 - 2, last angle of lens 0's curve) = 95 deg on the X5
            const float limit = FisheyeMask::x5Curve(0).points.back().second;
            const std::vector<float> m = FisheyeMask::build(i, p.cx, p.cy, f0->width, f0->height, r2, cv, limit);
            const int rows = int(m.size() / N);
            if (!d->maskTex[i]) d->maskTex[i] = d->makeTex(GL_R32F, N, rows, false);
            gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            gl->glTextureSubImage2D(d->maskTex[i], 0, 0, 0, N, rows, GL_RED, GL_FLOAT, m.data());
            if (const QString dump = qEnvironmentVariable("INSV360_DUMPMASK"); !dump.isEmpty()) { // debug
                QFile f(dump + QString::number(i) + ".f32");
                if (f.open(QIODevice::WriteOnly)) f.write(reinterpret_cast<const char *>(m.data()), qint64(m.size() * sizeof(float)));
            }
        }
        d->maskSrcW = f0->width;
        d->maskSrcH = f0->height;
    }
    if (refine) {
        gl->glBindTextureUnit(7, d->maskTex[0]);
        gl->glBindTextureUnit(8, d->maskTex[1]);
    }
    gl->glUniform1i(d->loc("alphaRefine"), refine ? 1 : 0);
    // Flow weight: Studio warps the whole band from 74 to 106 deg off each lens axis (its final
    // UV maps, captured during an export), not only the blend zone: each lens is displaced by
    // half the flow on the seam circle, decreasing linearly to nothing 16 deg into its own
    // side (measured on MediaSDK's unstabilised aistitch render against ours without flow:
    // 1.5-1.9 px at 3840 next to the seam, 0 at 15.5 deg). The network only sees the +-10 deg
    // where both lenses have a picture, so the flow is read within 3 deg of the seam circle
    // and held beyond (INSV360_FLOWCLAMP; reading it at the point itself, as before, limited
    // the usable ramp to 16 deg). Excess difference to Studio's export at the seams, luma
    // levels: 5.1 (ramp 16) -> 3.7 (ramp 32, held), MediaSDK itself 2.2.
    // INSV360_FLOWRAMP=<deg>, 0: blend weight.
    gl->glUniform1f(d->loc("flowRampDeg"), flowRamp);
    gl->glUniform1i(d->loc("aiFlow"), useFlow ? 1 : 0);
    {
        const QString fs = qEnvironmentVariable("INSV360_FLOWSCALE"); // debug
        gl->glUniform1f(d->loc("flowScale"), fs.isEmpty() ? 1.0f : fs.toFloat());
        gl->glUniform1i(d->loc("lumaCubic"), qEnvironmentVariableIntValue("INSV360_CUBIC")); // debug
        const QString fc = qEnvironmentVariable("INSV360_FLOWCLAMP"); // debug, degrees
        gl->glUniform1f(d->loc("flowClampDeg"), fc.isEmpty() ? 3.0f : fc.toFloat());
    }

#ifdef INSV360_HAVE_MNN
    if (useFlow) {
        if (needStripFlow) {
            gl->glBindTextureUnit(6, d->flowTex);
            gl->glBindTextureUnit(14, d->stereoStrip);
            gl->glBindImageTexture(4, d->stereoFlow, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
            gl->glUniform1i(d->loc("pass"), 7);
            gl->glDispatchCompute((sw + 15) / 16, (sh + 15) / 16, 1);
            gl->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
            if (depth) {
                d->refinedFlow.resize(size_t(sw)*sh*4);
                gl->glGetTextureImage(d->stereoFlow, 0, GL_RGBA, GL_FLOAT,
                                      GLsizei(d->refinedFlow.size()*sizeof(float)), d->refinedFlow.data());
                d->depth.refine(d->stereoLuma, d->refinedFlow, std::copysign(1.,baseline.z),
                                std::copysign(1.,d->proj[0].rot(2,2)), flowRamp);
                if (recover) d->depth.recover(d->cylinderFlow, d->refinedFlow, flowRamp);
            }
        }
        seamFlow = &d->flowBuf;
        if (depth) {
            const auto &result = cylinder ? (measured && !recover ? *measured : d->cylinderFlow) : d->refinedFlow;
            seamFlow = &result;
            gl->glTextureSubImage2D(d->stereoFlow, 0, 0, 0, sw, sh, GL_RGBA, GL_FLOAT, result.data());
            if (!qEnvironmentVariableIsSet("INSV360_FLOWCLAMP"))
                gl->glUniform1f(d->loc("flowClampDeg"), cylinder ? .5f*flowRamp : 6.f);
        }
        gl->glBindTextureUnit(6, d->stereoFlow);
    }
#endif

    // Adaptive seam (SeamFinder.h): disagreement of the two lenses around the seam, as rendered ->
    // blend centre and width per seam longitude
    const bool adapt = m_opt.adaptiveSeam && qEnvironmentVariable("INSV360_SEAM", "1") != "0"; // debug: 0 = off
    gl->glUniform1i(d->loc("seamAdapt"), 0);
    gl->glUniform1i(d->loc("seamVis"), qEnvironmentVariableIntValue("INSV360_SEAMVIS")); // debug
    if (adapt) {
        constexpr int CW = SeamFinder::kCostW, CH = SeamFinder::kCostH;
        if (!d->costTex) {
            d->costTex = d->makeTex(GL_R32F, CW, CH, false);
            d->seamTex = d->makeTex(GL_RG32F, SeamFinder::kStripH, 1, true);
        }
        SeamFinder::Params sp;
        sp.blendDeg = m_opt.blendDeg;
        if (seamDue) {
            gl->glBindImageTexture(7, d->costTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
            gl->glUniform1i(d->loc("pass"), 5);
            gl->glDispatchCompute((CW + 15) / 16, (CH + 15) / 16, 1);
            gl->glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
            d->costBuf.resize(size_t(CW) * CH);
            gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
            gl->glGetTextureImage(d->costTex, 0, GL_RED, GL_FLOAT, GLsizei(d->costBuf.size() * sizeof(float)), d->costBuf.data());
            d->seam.update(d->costBuf, *seamFlow, sp);
        }
        d->seam.step(sp, d->seamBuf);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        gl->glTextureSubImage2D(d->seamTex, 0, 0, 0, SeamFinder::kStripH, 1, GL_RG, GL_FLOAT, d->seamBuf.data());
        gl->glBindTextureUnit(13, d->seamTex);
        gl->glUniform1i(d->loc("seamAdapt"), 1);
        if (const QString dump = qEnvironmentVariable("INSV360_DUMPSEAM"); !dump.isEmpty() && seamDue) { // debug
            QFile f(dump);
            if (f.open(QIODevice::Append)) {
                f.write(reinterpret_cast<const char *>(d->costBuf.data()), qint64(d->costBuf.size() * sizeof(float)));
                f.write(reinterpret_cast<const char *>(d->seamBuf.data()), qint64(d->seamBuf.size() * sizeof(float)));
            }
        }
    }

    // Studio's image fusion: colour of each lens in the overlap band -> least-squares correction ->
    // per-lens RGB gain maps applied by the render pass
    const bool fuse = m_opt.imageFusion && qEnvironmentVariable("INSV360_FUSION", "1") != "0"; // debug: 0 = off
    if (fuse) {
        constexpr int BW = ImageFusion::kW, BH = 2 * ImageFusion::kBandRows;
        if (!d->bandTex) {
            d->bandTex = d->makeTex(GL_RGBA32F, BW, BH, false);
            for (auto &t : d->fusionTex) {
                t = d->makeTex(GL_RGB32F, ImageFusion::kW, ImageFusion::kH, true);
                gl->glTextureParameteri(t, GL_TEXTURE_WRAP_S, GL_REPEAT);
            }
        }
        gl->glUniform1i(d->loc("bandFlow"), qEnvironmentVariable("INSV360_BANDFLOW", "1") != "0" ? 1 : 0); // debug
        gl->glBindImageTexture(6, d->bandTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
        gl->glUniform1i(d->loc("pass"), 4);
        gl->glDispatchCompute((BW + 15) / 16, (BH + 15) / 16, 1);
        gl->glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        d->bandBuf.resize(size_t(BW) * BH * 4);
        gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
        gl->glGetTextureImage(d->bandTex, 0, GL_RGBA, GL_FLOAT, GLsizei(d->bandBuf.size() * sizeof(float)), d->bandBuf.data());
        std::array<std::vector<float>, 2> gains;
        d->fusion.update(d->bandBuf, gains);
        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        for (int i = 0; i < 2; ++i) {
            gl->glTextureSubImage2D(d->fusionTex[i], 0, 0, 0, ImageFusion::kW, ImageFusion::kH, GL_RGB, GL_FLOAT, gains[size_t(i)].data());
            gl->glBindTextureUnit(GLuint(11 + i), d->fusionTex[i]);
        }
        if (const QString dump = qEnvironmentVariable("INSV360_DUMPFUSION"); !dump.isEmpty()) { // debug
            QFile f(dump);
            if (f.open(QIODevice::Append)) {
                f.write(reinterpret_cast<const char *>(d->bandBuf.data()), qint64(d->bandBuf.size() * sizeof(float)));
                for (const auto &g : gains) f.write(reinterpret_cast<const char *>(g.data()), qint64(g.size() * sizeof(float)));
            }
        }
    }
    gl->glUniform1i(d->loc("fusion"), fuse ? 1 : 0);

    // Studio's 200 x 100 maps: geometry and alpha at the nodes, interpolated by the render pass
    const bool grid = qEnvironmentVariable("INSV360_GRID", "1") != "0"; // debug: 0 = per pixel
    gl->glUniform1i(d->loc("useGrid"), grid ? 1 : 0);
    if (grid) {
        constexpr int GW = 200, GH = 100;
        if (!d->gridTex[0])
            for (auto &t : d->gridTex) t = d->makeTex(GL_RGBA32F, GW, GH, false);
        gl->glUniform2i(d->loc("gridSize"), GW, GH);
        gl->glBindImageTexture(4, d->gridTex[0], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
        gl->glBindImageTexture(5, d->gridTex[1], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA32F);
        gl->glUniform1i(d->loc("pass"), 3);
        gl->glDispatchCompute((GW + 15) / 16, (GH + 15) / 16, 1);
        gl->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
        gl->glBindTextureUnit(9, d->gridTex[0]);
        gl->glBindTextureUnit(10, d->gridTex[1]);
        if (const QString dump = qEnvironmentVariable("INSV360_DUMPGRID"); !dump.isEmpty()) { // debug
            QFile f(dump);
            if (f.open(QIODevice::Append)) {
                float r[9];
                for (int k = 0; k < 9; ++k) r[k] = float(viewRot.m[k]);
                f.write(reinterpret_cast<const char *>(r), sizeof r);
                std::vector<float> buf(size_t(GW) * GH * 4);
                for (int i = 0; i < 2; ++i) {
                    gl->glGetTextureImage(d->gridTex[i], 0, GL_RGBA, GL_FLOAT, GLsizei(buf.size() * 4), buf.data());
                    f.write(reinterpret_cast<const char *>(buf.data()), qint64(buf.size() * 4));
                }
            }
        }
    }
    gl->glUniform1i(d->loc("pass"), 0);
    gl->glDispatchCompute((W + 15) / 16, (H + 15) / 16, 1);
    gl->glUniform1i(d->loc("pass"), 1);
    gl->glDispatchCompute((CW + 15) / 16, (CH + 15) / 16, 1);
    gl->glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT | GL_PIXEL_BUFFER_BARRIER_BIT);

    // read back straight into the AVFrame planes
    const GLenum type = bits > 8 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
    const int bpp = bits > 8 ? 2 : 1;
    gl->glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (int p = 0; p < 3; ++p) {
        const int w = p ? CW : W, h = p ? CH : H;
        gl->glPixelStorei(GL_PACK_ROW_LENGTH, out->linesize[p] / bpp);
        gl->glGetTextureImage(d->outTex[p], 0, GL_RED_INTEGER, type, out->linesize[p] * h, out->data[p]);
        (void)w;
    }
    gl->glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    GLenum err = gl->glGetError();
    if (err != GL_NO_ERROR) {
        if (error) *error = Language::tr("OpenGL error 0x%1").arg(err, 0, 16);
        return false;
    }
    return true;
}
