#include "Language.h"
#include <QtGlobal>
#include "AiFlow.h"
#include "StereoDepth.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFile>

#include <MNN/Interpreter.hpp>
#include <MNN/Tensor.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace {

constexpr int kNetW = 64, kNetH = 544; // network input (cols x rows)

// cv::resize, INTER_LINEAR, single channel; round8: 8-bit source/destination (OpenCV rounds)
void resizeLinear(const float *src, int sw, int sh, float *dst, int dw, int dh, bool round8,
                  int stride = 1, int offset = 0)
{
    const double fxs = double(sw) / dw, fys = double(sh) / dh;
    std::vector<int> x0(dw);
    std::vector<float> ax(dw);
    for (int x = 0; x < dw; ++x) {
        double f = (x + 0.5) * fxs - 0.5;
        int s = int(std::floor(f));
        f -= s;
        if (s < 0) { s = 0; f = 0; }
        if (s >= sw - 1) { s = sw - 1; f = 0; }
        x0[x] = s; ax[x] = float(f);
    }
    for (int y = 0; y < dh; ++y) {
        double f = (y + 0.5) * fys - 0.5;
        int s = int(std::floor(f));
        f -= s;
        if (s < 0) { s = 0; f = 0; }
        if (s >= sh - 1) { s = sh - 1; f = 0; }
        const int s1 = std::min(s + 1, sh - 1);
        const float ay = float(f);
        for (int x = 0; x < dw; ++x) {
            const int a = x0[x], b = std::min(a + 1, sw - 1);
            auto at = [&](int r, int c) { return src[(size_t(r) * sw + c) * stride + offset]; };
            const float top = at(s, a) * (1 - ax[x]) + at(s, b) * ax[x];
            const float bot = at(s1, a) * (1 - ax[x]) + at(s1, b) * ax[x];
            float v = top * (1 - ay) + bot * ay;
            if (round8) v = std::clamp(std::round(v), 0.0f, 255.0f);
            dst[size_t(y) * dw + x] = v;
        }
    }
}

// cv::GaussianBlur 5x5, sigma 0.8, BORDER_REFLECT_101, 8-bit result
void gaussian5(std::vector<float> &img, int w, int h)
{
    double k[5], sum = 0;
    for (int i = 0; i < 5; ++i) { k[i] = std::exp(-(i - 2) * (i - 2) / (2 * 0.8 * 0.8)); sum += k[i]; }
    for (double &v : k) v /= sum;
    auto refl = [](int i, int n) { if (i < 0) i = -i; if (i >= n) i = 2 * n - 2 - i; return i; };
    std::vector<double> tmp(img.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            double s = 0;
            for (int i = 0; i < 5; ++i) s += k[i] * img[size_t(y) * w + refl(x + i - 2, w)];
            tmp[size_t(y) * w + x] = s;
        }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            double s = 0;
            for (int i = 0; i < 5; ++i) s += k[i] * tmp[size_t(refl(y + i - 2, h)) * w + x];
            img[size_t(y) * w + x] = float(std::clamp(std::round(s), 0.0, 255.0));
        }
}

} // namespace

struct AiFlow::Impl {
    std::unique_ptr<MNN::Interpreter> net;
    MNN::Session *session = nullptr;
    std::vector<float> prev;
    struct Field {
        int w = 0, h = 0;
        std::array<std::vector<float>,2> values;
    };
    bool infer(const std::array<const std::vector<float> *,4> &inputs, Field &field, QString *error);
};

bool AiFlow::Impl::infer(const std::array<const std::vector<float> *,4> &inputs, Field &field, QString *error)
{
    constexpr size_t nn = size_t(kNetW) * kNetH;
    auto setInput = [&](const char *name, const std::vector<float> &v, int channels) {
        MNN::Tensor *t = net->getSessionInput(session, name);
        if (!t || v.size() != nn) return false;
        MNN::Tensor host(t, MNN::Tensor::CAFFE);
        const auto shape = host.shape();
        if (shape != std::vector<int>{1, channels, kNetH, kNetW} ||
            host.getType() != halide_type_of<float>()) return false;
        float *p = host.host<float>();
        for (int c = 0; c < channels; ++c) std::memcpy(p + size_t(c) * nn, v.data(), nn * sizeof(float));
        t->copyFromHostTensor(&host);
        return true;
    };
    if (!setInput("input_0", *inputs[0], 3) || !setInput("input_1", *inputs[1], 3) ||
        !setInput("mask_0", *inputs[2], 1) || !setInput("mask_1", *inputs[3], 1)) {
        if (error) *error = Language::tr("Incompatible AI flow model inputs");
        return false;
    }
    if (net->runSession(session) != MNN::NO_ERROR) {
        if (error) *error = Language::tr("AI flow inference failed");
        return false;
    }

    const char *names[2] = {"flow_f", "flow_b"};
    for (int k = 0; k < 2; ++k) {
        MNN::Tensor *t = net->getSessionOutput(session, names[k]);
        if (!t) { if (error) *error = Language::tr("AI flow model outputs not found"); return false; }
        MNN::Tensor host(t, MNN::Tensor::CAFFE);
        t->copyToHostTensor(&host);
        const auto shape = host.shape();
        if (shape.size() != 4 || shape[0] != 1 || shape[1] != 2 || shape[2] <= 0 || shape[3] <= 0 ||
            (k == 1 && (shape[2] != field.h || shape[3] != field.w))) {
            if (error) *error = Language::tr("Incompatible AI flow dimensions");
            return false;
        }
        field.h = shape[2]; field.w = shape[3];
        const float *p = host.host<float>();
        field.values[k].assign(p, p + 2 * size_t(field.h) * field.w);
    }
    return true;
}

AiFlow::AiFlow() : d(std::make_unique<Impl>()) {}

AiFlow::~AiFlow()
{
    if (d->net && d->session) d->net->releaseSession(d->session);
}

QString AiFlow::defaultModelPath()
{
    if (const QString env = qEnvironmentVariable("INSV360_AIFLOW_MODEL"); !env.isEmpty()) return env;
    const QString exeDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        exeDir + "/../share/insv360/aiflow_v4.mnn",
        exeDir + "/../models/aiflow_v4.mnn",
        exeDir + "/models/aiflow_v4.mnn",
        QStringLiteral(INSV360_SOURCE_DIR "/models/aiflow_v4.mnn"),
    };
    for (const QString &c : candidates)
        if (QFileInfo::exists(c)) return QDir::cleanPath(c);
    return {};
}

bool AiFlow::load(const QString &model, QString *error)
{
    const QString path = model.isEmpty() ? defaultModelPath() : model;
    if (path.isEmpty()) {
        if (error) *error = Language::tr("AI flow model not found (aiflow_v4.mnn)");
        return false;
    }
    d->net.reset(MNN::Interpreter::createFromFile(path.toLocal8Bit().constData()));
    if (!d->net) {
        if (error) *error = Language::tr("Could not load AI flow model: ") + path;
        return false;
    }
    MNN::ScheduleConfig cfg;
    cfg.type = MNN_FORWARD_CPU;
    cfg.numThread = 4;
    d->session = d->net->createSession(cfg);
    if (!d->session) {
        if (error) *error = Language::tr("Could not create MNN session");
        d->net.reset();
        return false;
    }
    d->prev.clear();
    return true;
}

bool AiFlow::isLoaded() const { return d->net && d->session; }

void AiFlow::smoothOverTime(std::vector<float> &flow)
{
    static const float wNew = qEnvironmentVariableIsSet("INSV360_FLOW_EMA") ? qEnvironmentVariable("INSV360_FLOW_EMA").toFloat() : 0.3f; // debug
    if (d->prev.size() == flow.size())
        for (size_t i = 0; i < flow.size(); ++i) flow[i] = wNew * flow[i] + (1.0f - wNew) * d->prev[i];
    d->prev = flow;
}

void AiFlow::reset() { d->prev.clear(); }

bool AiFlow::compute(const std::vector<float> &strip0, const std::vector<float> &strip1,
                     const std::vector<float> &mask0, const std::vector<float> &mask1,
                     std::vector<float> &flow, QString *error, bool smooth)
{
    if (!isLoaded()) { if (error) *error = Language::tr("AI flow model is not loaded"); return false; }
    const size_t n = size_t(kStripW) * kStripH;
    if (strip0.size() != n || strip1.size() != n || mask0.size() != n || mask1.size() != n) {
        if (error) *error = Language::tr("Unexpected seam strip size");
        return false;
    }
    std::vector<float> s[2] = {strip0, strip1};
    for (auto &v : s) {
        for (float &x : v) x = std::clamp(std::round(x), 0.0f, 255.0f); // 8-bit line images
        gaussian5(v, kStripW, kStripH);
    }
    const size_t nn = size_t(kNetW) * kNetH;
    std::vector<float> img[2] = {std::vector<float>(nn), std::vector<float>(nn)};
    std::vector<float> msk[2] = {std::vector<float>(nn), std::vector<float>(nn)};
    const std::vector<float> *m[2] = {&mask0, &mask1};
    for (int i = 0; i < 2; ++i) {
        resizeLinear(s[i].data(), kStripW, kStripH, img[i].data(), kNetW, kNetH, true);
        resizeLinear(m[i]->data(), kStripW, kStripH, msk[i].data(), kNetW, kNetH, false);
    }

    Impl::Field field;
    if (!d->infer({&img[0], &img[1], &msk[0], &msk[1]}, field, error)) return false;
    std::vector<float> out(n * 4);
    for (int k = 0; k < 2; ++k) {
        const int fw = field.w, fh = field.h;
        const float *p = field.values[k].data();
        // network pixels -> strip pixels
        const float sx = float(kStripW) / fw, sy = float(kStripH) / fh;
        std::vector<float> up(n);
        for (int c = 0; c < 2; ++c) {
            resizeLinear(p + size_t(c) * fw * fh, fw, fh, up.data(), kStripW, kStripH, false);
            const float sc = c == 0 ? sx : sy;
            for (size_t i = 0; i < n; ++i) out[i * 4 + k * 2 + c] = up[i] * sc;
        }
    }
    if (smooth) smoothOverTime(out);
    flow = std::move(out);
    return true;
}

namespace {
constexpr double degreesToRadians = M_PI / 180.0;
constexpr double cylinderStep = 400.0 / 1079.0;
constexpr double cylinderFocal = 1.0 / (cylinderStep * degreesToRadians);

struct BilinearSample {
    int index;
    float fx, fy;

    BilinearSample(double x, double y, int width, int height) {
        x = std::clamp(x, 0., double(width - 1));
        y = std::clamp(y, 0., double(height - 1));
        const int ix = std::min(int(x), width - 2), iy = std::min(int(y), height - 2);
        index = iy*width + ix;
        fx = float(x-ix); fy = float(y-iy);
    }
    float read(const float *pixels, int width, int channels) const {
        const float *p = pixels + index*channels;
        const float upper = std::lerp(p[0], p[channels], fx);
        const float lower = std::lerp(p[width*channels], p[(width+1)*channels], fx);
        return std::lerp(upper,lower,fy);
    }
};

const std::vector<BilinearSample> &cylinderInputMap()
{
    static const std::vector<BilinearSample> map = [] {
        std::vector<BilinearSample> result;
        result.reserve(4*kNetW*kNetH);
        for (int y = 0; y < kNetH; ++y)
            for (int x = 0; x < kNetW; ++x)
                for (int j = 0; j < 2; ++j)
                    for (int i = 0; i < 2; ++i) {
                        const double cx = (x + (i+.5)/2)*60/kNetW - 30.;
                        const double cy = (y + (j+.5)/2)*1080/kNetH - .5;
                        const double theta = std::atan(cx / cylinderFocal) / degreesToRadians;
                        const double phi = std::remainder(110. - cy*cylinderStep,360.);
                        result.emplace_back((StereoDepth::stripWidth-1)*.5 + theta*4/AiFlow::kDegPerPx,
                                            (phi-AiFlow::kPhi0)*2/AiFlow::kDegPerPx-.5,
                                            StereoDepth::stripWidth, StereoDepth::stripHeight);
                    }
        return result;
    }();
    return map;
}
}

bool AiFlow::computeCylindrical(const std::vector<float> &pair, int refinements, std::vector<float> &flow, QString *error, bool projected)
{
    const size_t count = projected ? size_t(60)*1080*4 : size_t(StereoDepth::stripWidth)*StereoDepth::stripHeight*2;
    if (!isLoaded() || pair.size() != count) {
        if (error) *error = Language::tr("Stereo strip unavailable for cylindrical flow");
        return false;
    }
    std::array<std::vector<float>,4> input;
    for (auto &v : input) v.resize(kNetW*kNetH);
    if (projected) {
        for (int c = 0; c < 4; ++c) {
            std::vector<float> strip(60*1080);
            for (size_t i = 0; i < strip.size(); ++i)
                strip[i] = std::round(255.f * std::clamp(pair[4*i+c],0.f,1.f));
            if (c < 2 && qEnvironmentVariable("INSV360_CYL_BLUR_OFF", "1") == "0")
                gaussian5(strip,60,1080);
            resizeLinear(strip.data(),60,1080,input[c].data(),kNetW,kNetH,true);
            if (c >= 2) for (float &v : input[c]) v /= 255.f;
        }
        const QString path = qEnvironmentVariable("INSV360_CAPTURE_CYLINDER");
        if (!path.isEmpty()) {
            QFile f(path);
            if (f.open(QIODevice::Append)) for (auto &v : input)
                f.write(reinterpret_cast<const char*>(v.data()),qint64(v.size()*sizeof(float)));
        }
    } else {
        const auto &map = cylinderInputMap();
        for (int i = 0; i < kNetW*kNetH; ++i) {
            for (int lens = 0; lens < 2; ++lens) {
                float sum = 0.f;
                int valid = 0;
                for (int s = 0; s < 4; ++s) {
                    const float y = map[4*i+s].read(pair.data()+1-lens, StereoDepth::stripWidth, 2);
                    if (y >= 0.f) { sum += y; ++valid; }
                }
                input[lens][i] = valid ? std::round(sum*255/valid) : 0.f;
                input[2+lens][i] = valid*.25f;
            }
        }
    }
    Impl::Field network;
    if (!d->infer({&input[0], &input[1], &input[2], &input[3]}, network, error)) return false;
    const int w = network.w, h = network.h;
    if (w < 2 || h < 2) {
        if (error) *error = Language::tr("Cylindrical field dimensions are too small");
        return false;
    }

    // The two predictions are expressed in different lenses. Keep the nearer
    // horizontal hypothesis at an occlusion and use opposite shifts on the two rays.
    // Vertical flow retains the lens-specific component of the scene motion.
    std::vector<float> field(size_t(w)*h*4);
    const float *forward = network.values[0].data(), *backward = network.values[1].data();
    const QString rule = qEnvironmentVariable("INSV360_CYL_RULE", "min");
    const bool midpoint = rule.startsWith("milieu");
    const QString combine = midpoint ? rule.mid(7) : rule;
    const QString capture = qEnvironmentVariable("INSV360_CAPTURE_PREDICTIONS");
    std::vector<float> predictions;
    if (!capture.isEmpty()) predictions.resize(field.size());
    for (int i = 0; i < w*h; ++i) {
        float fx = forward[i], fy = forward[w*h+i], bx = backward[i], by = backward[w*h+i];
        if (!predictions.empty()) {
            predictions[4*i] = fx; predictions[4*i+1] = fy;
            predictions[4*i+2] = bx; predictions[4*i+3] = by;
        }
        if (midpoint) {
            for (int it = 0; it < 3; ++it) {
                const BilinearSample p(i%w-.5*fx, i/w-.5*fy,w,h), q(i%w-.5*bx,i/w-.5*by,w,h);
                fx = p.read(forward,w,1); fy = p.read(forward+w*h,w,1);
                bx = q.read(backward,w,1); by = q.read(backward+w*h,w,1);
            }
        }
        const float near = std::min(fx, -bx);
        const float mean = (fx-bx)*.5f;
        float disparity = near;
        if (combine == "moy") disparity = mean;
        else if (combine == "mix") disparity = (near+mean)*.5f;
        else if (combine == "max") disparity = std::max(fx,-bx);
        else if (combine == "avant") disparity = fx;
        else if (combine == "arriere") disparity = -bx;
        if (combine != "indep") { fx = disparity; bx = -disparity; }
        field[4*i] = fx*(60.f/w);
        field[4*i+1] = fy*(1080.f/h);
        field[4*i+2] = bx*(60.f/w);
        field[4*i+3] = by*(1080.f/h);
    }
    if (!predictions.empty()) {
        QFile f(capture);
        if (!f.open(QIODevice::Append) ||
            f.write(reinterpret_cast<const char*>(predictions.data()),qint64(predictions.size()*sizeof(float))) != qint64(predictions.size()*sizeof(float))) {
            if (error) *error = f.errorString();
            return false;
        }
    }
    if (refinements > 0) {
        std::array<std::vector<float>,4> warped;
        for (auto &v : warped) v.resize(kNetW*kNetH);
        for (int pass = 0; pass < refinements; ++pass) {
            for (int y = 0; y < kNetH; ++y) {
                for (int x = 0; x < kNetW; ++x) {
                    const BilinearSample p((x+.5)*w/kNetW-.5, (y+.5)*h/kNetH-.5, w,h);
                    for (int lens = 0; lens < 2; ++lens) {
                        // Backward sampling puts the first input in the common view
                        // with the backward field, and the second with the forward field.
                        const float *f = field.data()+2*(1-lens);
                        const double sx = x + .5*p.read(f,w,4)*kNetW/60.;
                        const double sy = y + .5*p.read(f+1,w,4)*kNetH/1080.;
                        const BilinearSample q(sx,sy,kNetW,kNetH);
                        const int j = y*kNetW+x;
                        const bool inside = sx>=0 && sx<kNetW && sy>=0 && sy<kNetH;
                        warped[lens][j] = inside ? q.read(input[lens].data(),kNetW,1) : 0.f;
                        warped[2+lens][j] = inside ? q.read(input[2+lens].data(),kNetW,1) : 0.f;
                    }
                }
            }
            Impl::Field residual;
            if (!d->infer({&warped[0],&warped[1],&warped[2],&warped[3]},residual,error)) return false;
            const auto &f = residual.values[0], &b = residual.values[1];
            for (int i = 0; i < w*h; ++i) {
                // Both residuals refer to the current common view. Their signed
                // mean corrects overestimates and underestimates symmetrically.
                const float dx = .5f*(f[i]-b[i])*(60.f/w);
                field[4*i] += dx;
                field[4*i+2] -= dx;
                field[4*i+1] += f[w*h+i]*(1080.f/h);
                field[4*i+3] += b[w*h+i]*(1080.f/h);
            }
        }
    }
    flow.resize(size_t(kStripW)*kStripH*4);
    for (int x = 0; x < kStripW; ++x) {
        const double theta = (x+.5-kStripW*.5)*kDegPerPx;
        const double cx = std::tan(theta*degreesToRadians)*cylinderFocal;
        // The 60-column working interval is extended from its central 24 columns.
        const double nx = (std::clamp(cx,-11.5,11.5)+30)*w/60. - .5;
        for (int y = 0; y < kStripH; ++y) {
            const double phi = kPhi0 + (y+.5)*kDegPerPx;
            const double cy = 539.5 + std::remainder(-90.-phi,360.)/cylinderStep;
            const BilinearSample p(nx, (cy+.5)*h/1080.-.5, w, h);
            for (int lens = 0; lens < 2; ++lens) {
                const float *components = field.data()+2*lens;
                const double dx = p.read(components,w,4), dy = p.read(components+1,w,4);
                const size_t dst = 4*(size_t(y)*kStripW+x) + 2*(1-lens);
                flow[dst] = float((std::atan((cx+dx)/cylinderFocal)/degreesToRadians - theta)/kDegPerPx);
                flow[dst+1] = float(-dy*cylinderStep/kDegPerPx);
            }
        }
    }
    return true;
}
