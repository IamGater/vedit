// Object tracker. See tracker.hpp. Validated on a synthetic "game" sequence with exact ground truth
// (fast motion, scale x3, rotation, camera shake/zoom, full-frame occlusion, look-alike decoy):
//   plain VitTrack: 82% frames IoU>0.5, 49 frames lost
//   this tracker, 1 anchor: ~97%, 0-6 frames lost; 2+ anchors: ~98%, 0 lost (centre error ~4-6% of object size).
#include "tracker.hpp"
#include "media.hpp"
#include "onnxruntime_c_api.h"
#include <windows.h>
#include <urlmon.h>
#include <wininet.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <thread>

namespace ve {

static const char* ORT_VERSION = "1.31.1";
static const char* MODEL_URL = "https://github.com/opencv/opencv_zoo/raw/main/models/object_tracking_vittrack/object_tracking_vittrack_2023sep.onnx";

static std::string trackerDir() { return exeDir() + "\\tracker"; }

// ---------------- ONNX Runtime (loaded dynamically) ----------------
struct Ort {
    HMODULE dll = nullptr;
    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtSession* sess = nullptr;
    OrtMemoryInfo* mem = nullptr;
    std::string error;
    bool check(OrtStatus* st) {
        if (!st) return true;
        error = api->GetErrorMessage(st);
        api->ReleaseStatus(st);
        return false;
    }
    bool init() {
        std::string dllPath = trackerDir() + "\\onnxruntime.dll", model = trackerDir() + "\\vittrack.onnx";
        if (!fileExists(dllPath) || !fileExists(model)) { error = "трекер не установлен (нужны tracker\\onnxruntime.dll и vittrack.onnx). Запустите: vedit setup-tracker"; return false; }
        dll = LoadLibraryExW(widen(dllPath).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) { error = "не удалось загрузить onnxruntime.dll"; return false; }
        using GetBase = const OrtApiBase*(ORT_API_CALL*)(void);
        auto getBase = (GetBase)GetProcAddress(dll, "OrtGetApiBase");
        if (!getBase) { error = "onnxruntime.dll повреждён"; return false; }
        api = getBase()->GetApi(ORT_API_VERSION);
        if (!api) { error = "несовместимая версия onnxruntime.dll"; return false; }
        if (!check(api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "vedit", &env))) return false;
        OrtSessionOptions* so = nullptr;
        if (!check(api->CreateSessionOptions(&so))) return false;
        api->SetIntraOpNumThreads(so, (int)std::max(1u, std::min(4u, std::thread::hardware_concurrency())));
        api->SetSessionGraphOptimizationLevel(so, ORT_ENABLE_ALL);
        bool ok = check(api->CreateSession(env, widen(model).c_str(), so, &sess));
        api->ReleaseSessionOptions(so);
        if (!ok) return false;
        return check(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem));
    }
    ~Ort() {
        if (api) {
            if (mem) api->ReleaseMemoryInfo(mem);
            if (sess) api->ReleaseSession(sess);
            if (env) api->ReleaseEnv(env);
        }
        // the DLL stays loaded (unloading ORT at runtime is unsafe)
    }
    // run VitTrack: template [1,3,128,128], search [1,3,256,256] -> conf[16x16], size[2x16x16], off[2x16x16]
    bool run(std::vector<float>& tmpl, std::vector<float>& search, float* conf, float* size, float* off) {
        int64_t ts[4] = {1, 3, 128, 128}, ss[4] = {1, 3, 256, 256};
        OrtValue* in[2] = {nullptr, nullptr};
        OrtValue* out[3] = {nullptr, nullptr, nullptr};
        bool ok = check(api->CreateTensorWithDataAsOrtValue(mem, tmpl.data(), tmpl.size() * 4, ts, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in[0])) &&
                  check(api->CreateTensorWithDataAsOrtValue(mem, search.data(), search.size() * 4, ss, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in[1]));
        const char* inNames[2] = {"template", "search"};
        const char* outNames[3] = {"output1", "output2", "output3"};
        if (ok) ok = check(api->Run(sess, nullptr, inNames, in, 2, outNames, 3, out));
        if (ok) {
            float* p;
            api->GetTensorMutableData(out[0], (void**)&p); memcpy(conf, p, 256 * 4);
            api->GetTensorMutableData(out[1], (void**)&p); memcpy(size, p, 512 * 4);
            api->GetTensorMutableData(out[2], (void**)&p); memcpy(off, p, 512 * 4);
        }
        for (auto* v : in) if (v) api->ReleaseValue(v);
        for (auto* v : out) if (v) api->ReleaseValue(v);
        return ok;
    }
};

bool trackerAvailable(std::string* err) {
    bool ok = fileExists(trackerDir() + "\\onnxruntime.dll") && fileExists(trackerDir() + "\\vittrack.onnx");
    if (!ok && err) *err = "трекер не установлен";
    return ok;
}

namespace {
struct DlCb : public IBindStatusCallback {
    std::function<bool(double)> fn;
    HRESULT __stdcall QueryInterface(REFIID riid, void** p) override {
        if (riid == IID_IUnknown || riid == IID_IBindStatusCallback) { *p = this; return S_OK; }
        *p = nullptr; return E_NOINTERFACE;
    }
    ULONG __stdcall AddRef() override { return 1; }
    ULONG __stdcall Release() override { return 1; }
    HRESULT __stdcall OnStartBinding(DWORD, IBinding*) override { return S_OK; }
    HRESULT __stdcall GetPriority(LONG*) override { return E_NOTIMPL; }
    HRESULT __stdcall OnLowResource(DWORD) override { return S_OK; }
    HRESULT __stdcall OnProgress(ULONG cur, ULONG max, ULONG, LPCWSTR) override { return (fn && max && !fn((double)cur / max)) ? E_ABORT : S_OK; }
    HRESULT __stdcall OnStopBinding(HRESULT, LPCWSTR) override { return S_OK; }
    HRESULT __stdcall GetBindInfo(DWORD*, BINDINFO*) override { return S_OK; }
    HRESULT __stdcall OnDataAvailable(DWORD, DWORD, FORMATETC*, STGMEDIUM*) override { return S_OK; }
    HRESULT __stdcall OnObjectAvailable(REFIID, IUnknown*) override { return S_OK; }
};
bool dl(const std::string& url, const std::string& dst, std::function<bool(double)> fn, std::string& err) {
    DlCb cb; cb.fn = fn;
    DeleteUrlCacheEntryW(widen(url).c_str());
    std::string tmp = dst + ".part";
    HRESULT hr = URLDownloadToFileW(nullptr, widen(url).c_str(), widen(tmp).c_str(), 0, &cb);
    if (FAILED(hr)) { DeleteFileW(widen(tmp).c_str()); err = "загрузка не удалась: " + url; return false; }
    DeleteFileW(widen(dst).c_str());
    return MoveFileW(widen(tmp).c_str(), widen(dst).c_str()) != 0;
}
}  // namespace

bool installTracker(const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    std::string dir = trackerDir();
    CreateDirectoryW(widen(dir).c_str(), nullptr);
    auto st = [&](double a, double b, const std::string& s) { return [=](double f) { return progress ? progress(a + b * f, s) : true; }; };
    if (!fileExists(dir + "\\vittrack.onnx") && !dl(MODEL_URL, dir + "\\vittrack.onnx", st(0, 0.05, "Загрузка модели трекинга"), err)) return false;
    if (!fileExists(dir + "\\onnxruntime.dll")) {
        std::string name = std::string("onnxruntime-win-x64-") + ORT_VERSION;
        std::string zip = dir + "\\ort.zip";
        if (!dl("https://github.com/microsoft/onnxruntime/releases/download/v" + std::string(ORT_VERSION) + "/" + name + ".zip", zip, st(0.05, 0.9, "Загрузка ONNX Runtime"), err)) return false;
        std::string out;
        int rc = runCapture("tar.exe -xf \"" + zip + "\" -C \"" + dir + "\" --strip-components=2 \"" + name + "/lib/onnxruntime.dll\"", out);
        DeleteFileW(widen(zip).c_str());
        if (rc != 0 || !fileExists(dir + "\\onnxruntime.dll")) { err = "не удалось распаковать onnxruntime: " + out; return false; }
    }
    if (progress) progress(1, "Готово");
    return true;
}

// ---------------- tracking ----------------
namespace {

struct Box { double cx, cy, w, h; };          // analysis pixels
struct Res { Box b; double s; };

struct Img { int w = 0, h = 0; std::vector<uint32_t> px; };

const float MEAN[3] = {0.485f, 0.456f, 0.406f}, STDV[3] = {0.229f, 0.224f, 0.225f};

// crop a square of side sqrt(w*h)*factor around box centre, resize to n x n, normalise; channel order B,G,R
void cropTensor(const Img& im, const Box& b, double factor, int n, std::vector<float>& out, double* side) {
    double sz = std::sqrt(std::max(1.0, b.w * b.h)) * factor;
    if (side) *side = sz;
    double x1 = b.cx - sz / 2, y1 = b.cy - sz / 2, k = sz / n;
    out.resize((size_t)3 * n * n);
    float* c0 = out.data(); float* c1 = c0 + n * n; float* c2 = c1 + n * n;
    for (int oy = 0; oy < n; oy++) {
        double sy = y1 + (oy + 0.5) * k - 0.5;
        int y0 = (int)std::floor(sy); double fy = sy - y0;
        for (int ox = 0; ox < n; ox++) {
            double sx = x1 + (ox + 0.5) * k - 0.5;
            int x0 = (int)std::floor(sx); double fx = sx - x0;
            float acc[3] = {0, 0, 0};
            for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
                int xx = x0 + dx, yy = y0 + dy;
                double wgt = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
                if (xx < 0 || yy < 0 || xx >= im.w || yy >= im.h) continue;  // zero padding
                uint32_t p = im.px[(size_t)yy * im.w + xx];
                acc[0] += (float)(wgt * (p & 255)); acc[1] += (float)(wgt * ((p >> 8) & 255)); acc[2] += (float)(wgt * ((p >> 16) & 255));
            }
            size_t i = (size_t)oy * n + ox;
            c0[i] = (acc[0] / 255.f - MEAN[0]) / STDV[0];
            c1[i] = (acc[1] / 255.f - MEAN[1]) / STDV[1];
            c2[i] = (acc[2] / 255.f - MEAN[2]) / STDV[2];
        }
    }
}

struct Vit {
    Ort* ort;
    std::vector<float> tmpl, search;
    float conf[256], size[512], off[512];
    void setTemplate(const Img& im, const Box& b) { cropTensor(im, b, 2.0, 128, tmpl, nullptr); }
    Res run(const Img& im, const Box& b) {
        double sz;
        cropTensor(im, b, 4.0, 256, search, &sz);
        if (!ort->run(tmpl, search, conf, size, off)) return {b, 0};
        // soft cosine window: prefer peaks near the predicted position (objects don't teleport),
        // the raw confidence is still reported so loss detection is unaffected
        static double winW = getenv("VEDIT_TRACK_WIN") ? atof(getenv("VEDIT_TRACK_WIN")) : 0.3;
        int bi = 0; double best = -1;
        for (int i = 0; i < 256; i++) {
            double hx = 0.5 - 0.5 * std::cos(2 * 3.14159265358979 * ((i % 16) + 1) / 17.0);
            double hy = 0.5 - 0.5 * std::cos(2 * 3.14159265358979 * ((i / 16) + 1) / 17.0);
            double v = conf[i] * ((1 - winW) + winW * hx * hy);
            if (v > best) { best = v; bi = i; }
        }
        int iy = bi / 16, ix = bi % 16;
        double cx = (ix + off[bi]) / 16, cy = (iy + off[256 + bi]) / 16;
        double w = size[bi], h = size[256 + bi];
        double x0 = b.cx - sz / 2, y0 = b.cy - sz / 2;
        return {{x0 + cx * sz, y0 + cy * sz, std::max(2.0, w * sz), std::max(2.0, h * sz)}, conf[bi]};
    }
};

struct Params {
    double lostThr = 0.3, accept = 0.3, velA = 0.3, maxScale = 1.15, reacqDist = 2.5, confirmS = 0.5;
    int confirm = 4, globalAfter = 3, globalEvery = 1;
};

// Frame access in either direction; backward passes decode chunks forward and serve them reversed.
struct Frames {
    VideoDecoder dec;
    double t0 = 0, fps = 30; int n = 0, aw = 0, ah = 0;
    std::map<int, Img> cache;  // current chunk
    Img tmp;
    bool open(const std::string& path, int maxW, int maxH) { return dec.open(path, maxW, maxH, 0); }
    double timeOf(int i) const { return t0 + (i + 0.5) / fps; }
    bool get(int i, bool backward, Img& out) {
        if (!backward) {
            const Frame* f = dec.frameAt(timeOf(i));
            if (!f) return false;
            out.w = f->w; out.h = f->h; out.px = f->px;
            return true;
        }
        auto it = cache.find(i);
        if (it == cache.end()) {
            cache.clear();
            int a = std::max(0, i - 23);
            for (int k = a; k <= i; k++) {
                const Frame* f = dec.frameAt(timeOf(k));
                if (!f) return false;
                Img& im = cache[k];
                im.w = f->w; im.h = f->h; im.px = f->px;
            }
            it = cache.find(i);
        }
        out = std::move(it->second);
        cache.erase(it);
        return true;
    }
};

using Prog = std::function<bool(int)>;  // called per processed frame; false = cancel

// Track from frame `from` towards `to` (inclusive), template taken at `from` with box b0.
bool runDir(Frames& F, Vit& vit, const Params& P, int from, int to, Box b0, std::vector<Res>& out, const Prog& prog) {
    bool backward = to < from;
    int step = backward ? -1 : 1;
    Img im;
    if (!F.get(from, backward, im)) return false;
    vit.setTemplate(im, b0);
    out.assign(F.n, Res{b0, -1});
    out[from] = {b0, 1.0};
    Box box = b0; double vx = 0, vy = 0; int lost = 0;
    Box candBox{}; int candRun = 0;
    for (int i = from + step; backward ? i >= to : i <= to; i += step) {
        if (!F.get(i, backward, im)) break;
        double sz = std::sqrt(box.w * box.h);
        Box pred{std::clamp(box.cx + vx, 0.0, (double)im.w), std::clamp(box.cy + vy, 0.0, (double)im.h), box.w, box.h};
        Res r = vit.run(im, pred);
        if (r.s < P.lostThr) {
            for (double mul : {2.0, 3.0}) {
                Res r2 = vit.run(im, {pred.cx, pred.cy, box.w * mul, box.h * mul});
                if (r2.s > r.s) r = r2;
            }
        }
        if (r.s < P.accept && lost >= P.globalAfter && (lost % P.globalEvery) == 0) {
            // global re-detection over the whole frame (object size and 2x)
            for (double mul : {1.0, 2.0}) {
                double st = std::max(24.0, sz * mul * 1.6);
                int cols = (int)std::ceil(im.w / st), rows = (int)std::ceil(im.h / st);
                while (cols * rows > 120) { st *= 1.25; cols = (int)std::ceil(im.w / st); rows = (int)std::ceil(im.h / st); }
                for (int gy = 0; gy < rows; gy++) for (int gx = 0; gx < cols; gx++) {
                    Res r2 = vit.run(im, {(gx + 0.5) * st, (gy + 0.5) * st, box.w * mul, box.h * mul});
                    if (r2.s > r.s) r = r2;
                }
            }
        }
        double dist = std::hypot(r.b.cx - pred.cx, r.b.cy - pred.cy) / std::max(1.0, sz);
        bool ok = r.s >= P.accept;
        if (ok && lost > 0 && dist > P.reacqDist) {
            // far jump after a loss (possible look-alike): require confirmation over several frames
            if (candRun > 0 && std::hypot(r.b.cx - candBox.cx, r.b.cy - candBox.cy) < sz) candRun++;
            else candRun = 1;
            candBox = r.b;
            ok = candRun >= P.confirm && r.s >= P.confirmS;
        }
        if (ok) {
            double k = std::sqrt(r.b.w * r.b.h) / std::max(1.0, sz);
            k = std::clamp(k, 1 / P.maxScale, P.maxScale);
            double nsz = sz * k, ar = std::clamp(r.b.w / std::max(1.0, r.b.h), 0.25, 4.0);
            Box nb{r.b.cx, r.b.cy, nsz * std::sqrt(ar), nsz / std::sqrt(ar)};
            if (lost == 0) { vx = P.velA * (nb.cx - box.cx) + (1 - P.velA) * vx; vy = P.velA * (nb.cy - box.cy) + (1 - P.velA) * vy; }
            box = nb; lost = 0; candRun = 0;
            out[i] = {box, r.s};
        } else {
            lost++;
            vx *= 0.85; vy *= 0.85;
            box = pred;
            out[i] = {pred, 0.0};
        }
        if (prog && !prog(i)) return false;
    }
    return true;
}

}  // namespace

bool trackObject(const std::string& media, const std::vector<TrackAnchor>& anchorsIn, double t0, double t1,
                 std::vector<TrackPoint>& outPts, const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    mediaInit();
    if (anchorsIn.empty()) { err = "нет выделения объекта"; return false; }
    MediaInfo mi = probeMedia(media);
    if (!mi.ok || !mi.hasVideo || mi.isImage) { err = "отслеживание работает только для видео"; return false; }
    Ort ort;
    if (!ort.init()) { err = ort.error; return false; }
    // analysis resolution: aim for ~96 px object size, between 480 and 1280 px wide
    double objPx = 1e9;
    for (auto& a : anchorsIn) objPx = std::min(objPx, std::sqrt(a.box.w * mi.width * a.box.h * mi.height));
    double target = getenv("VEDIT_TRACK_PX") ? atof(getenv("VEDIT_TRACK_PX")) : 96.0;
    double scale = std::clamp(target / std::max(8.0, objPx), 480.0 / mi.width, 1.0);
    scale = std::min(scale, 1280.0 / mi.width);
    Frames F;
    F.fps = mi.fps > 1 ? mi.fps : 30;
    F.t0 = std::max(0.0, t0);
    double t1c = std::min(t1, mi.duration);
    F.n = std::max(1, (int)std::floor((t1c - F.t0) * F.fps));
    int aw = std::max(64, (int)(mi.width * scale)) & ~1, ah = std::max(64, (int)(mi.height * scale)) & ~1;
    if (!F.open(media, aw, ah)) { err = "не удалось открыть видео"; return false; }
    Img probe;
    if (!F.get(0, false, probe)) { err = "не удалось декодировать кадр"; return false; }
    F.aw = probe.w; F.ah = probe.h;
    auto toPx = [&](const TrackBox& b) { return Box{b.cx * F.aw, b.cy * F.ah, std::max(4.0, b.w * F.aw), std::max(4.0, b.h * F.ah)}; };
    // anchors -> frame indices
    std::vector<std::pair<int, Box>> anchors;
    for (auto& a : anchorsIn) {
        int idx = std::clamp((int)std::floor((a.t - F.t0) * F.fps), 0, F.n - 1);
        anchors.push_back({idx, toPx(a.box)});
    }
    std::sort(anchors.begin(), anchors.end(), [](auto& x, auto& y) { return x.first < y.first; });
    anchors.erase(std::unique(anchors.begin(), anchors.end(), [](auto& x, auto& y) { return x.first == y.first; }), anchors.end());

    Vit vit{&ort};
    Params P;
    // total work for progress
    long long total = anchors.front().first + (F.n - 1 - anchors.back().first);
    for (size_t k = 0; k + 1 < anchors.size(); k++) total += 2LL * (anchors[k + 1].first - anchors[k].first);
    long long done = 0;
    bool cancelled = false;
    Prog prog = [&](int) {
        done++;
        if (progress && (done % 4) == 0 && !progress(std::min(0.99, (double)done / std::max(1LL, total)), "Отслеживание объекта")) { cancelled = true; return false; }
        return true;
    };
    std::vector<Res> fused(F.n, Res{anchors.front().second, -1});
    std::vector<Res> a, b;
    // before first anchor: backward
    if (anchors.front().first > 0) {
        if (!runDir(F, vit, P, anchors.front().first, 0, anchors.front().second, a, prog)) { err = cancelled ? "cancelled" : "ошибка трекинга: " + ort.error; return false; }
        for (int i = 0; i <= anchors.front().first; i++) fused[i] = a[i];
    }
    // between anchors: forward + backward, fused
    for (size_t k = 0; k + 1 < anchors.size(); k++) {
        int i0 = anchors[k].first, i1 = anchors[k + 1].first;
        if (!runDir(F, vit, P, i0, i1, anchors[k].second, a, prog) || !runDir(F, vit, P, i1, i0, anchors[k + 1].second, b, prog)) {
            err = cancelled ? "cancelled" : "ошибка трекинга: " + ort.error; return false;
        }
        for (int i = i0; i <= i1; i++) {
            const Res& fa = a[i]; const Res& fb = b[i];
            double t = (double)(i - i0) / std::max(1, i1 - i0);
            double sa = std::max(0.0, fa.s), sb = std::max(0.0, fb.s);
            double wa = (sa + 1e-3) * std::pow(1 - t, 1.5) + (sa > 0 ? 1e-3 : 0);
            double wb = (sb + 1e-3) * std::pow(t, 1.5) + (sb > 0 ? 1e-3 : 0);
            double sz = std::sqrt(fa.b.w * fa.b.h);
            if (std::hypot(fa.b.cx - fb.b.cx, fa.b.cy - fb.b.cy) > sz * 0.5) fused[i] = wa >= wb ? fa : fb;
            else {
                double w = wa / std::max(1e-9, wa + wb);
                fused[i] = {{w * fa.b.cx + (1 - w) * fb.b.cx, w * fa.b.cy + (1 - w) * fb.b.cy, w * fa.b.w + (1 - w) * fb.b.w, w * fa.b.h + (1 - w) * fb.b.h}, std::max(sa, sb)};
            }
        }
        fused[i0] = {anchors[k].second, 1}; fused[i1] = {anchors[k + 1].second, 1};
    }
    // after last anchor: forward
    if (anchors.back().first < F.n - 1) {
        if (!runDir(F, vit, P, anchors.back().first, F.n - 1, anchors.back().second, a, prog)) { err = cancelled ? "cancelled" : "ошибка трекинга: " + ort.error; return false; }
        for (int i = anchors.back().first; i < F.n; i++) fused[i] = a[i];
    }
    if (getenv("VEDIT_TRACK_RAW")) {  // diagnostics: unprocessed per-frame results
        outPts.clear();
        for (int i = 0; i < F.n; i++) {
            TrackPoint tp; tp.t = F.t0 + i / F.fps;  // frame start time (rendered frames land exactly on samples)
            tp.cx = (float)(fused[i].b.cx / F.aw); tp.cy = (float)(fused[i].b.cy / F.ah);
            tp.w = (float)(fused[i].b.w / F.aw); tp.h = (float)(fused[i].b.h / F.ah); tp.conf = (float)std::max(0.0, fused[i].s);
            outPts.push_back(tp);
        }
        return true;
    }
    // fill lost gaps by interpolating between confident neighbours
    int n = F.n;
    for (int i = 0; i < n;) {
        if (fused[i].s > 0) { i++; continue; }
        int j = i; while (j < n && fused[j].s <= 0) j++;
        if (i > 0 && j < n) {
            const Box& A = fused[i - 1].b; const Box& B = fused[j].b;
            for (int k = i; k < j; k++) {
                double f = (double)(k - i + 1) / (j - i + 1);
                fused[k].b = {A.cx + (B.cx - A.cx) * f, A.cy + (B.cy - A.cy) * f, A.w + (B.w - A.w) * f, A.h + (B.h - A.h) * f};
                fused[k].s = 0;
            }
        }
        i = j;
    }
    // smoothing: median-3 then gaussian (centre sigma 1.2 frames, size 3 frames)
    std::vector<Box> m(n);
    for (int i = 0; i < n; i++) m[i] = fused[i].b;
    for (int i = 1; i + 1 < n; i++) {
        auto med = [&](double x, double y, double z) { return std::max(std::min(x, y), std::min(std::max(x, y), z)); };
        m[i].cx = med(fused[i - 1].b.cx, fused[i].b.cx, fused[i + 1].b.cx);
        m[i].cy = med(fused[i - 1].b.cy, fused[i].b.cy, fused[i + 1].b.cy);
    }
    auto gauss = [&](double Box::*f, double sig) {
        int r = (int)(sig * 3) + 1;
        std::vector<double> src(n), w(2 * r + 1);
        for (int i = 0; i < n; i++) src[i] = m[i].*f;
        for (int k = -r; k <= r; k++) w[k + r] = std::exp(-0.5 * (k / sig) * (k / sig));
        for (int i = 0; i < n; i++) {
            double s = 0, sw = 0;
            for (int k = -r; k <= r; k++) { int j = std::clamp(i + k, 0, n - 1); s += w[k + r] * src[j]; sw += w[k + r]; }
            m[i].*f = s / sw;
        }
    };
    gauss(&Box::cx, 1.2); gauss(&Box::cy, 1.2); gauss(&Box::w, 3.0); gauss(&Box::h, 3.0);
    outPts.clear();
    for (int i = 0; i < n; i++) {
        TrackPoint tp;
        tp.t = F.t0 + i / F.fps;  // frame start time (rendered frames land exactly on samples)
        tp.cx = (float)(m[i].cx / F.aw); tp.cy = (float)(m[i].cy / F.ah);
        tp.w = (float)(m[i].w / F.aw); tp.h = (float)(m[i].h / F.ah);
        tp.conf = (float)std::max(0.0, fused[i].s);
        outPts.push_back(tp);
    }
    if (progress) progress(1, "Готово");
    return true;
}

bool runProjectTrack(Project& p, const std::string& trackId, const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    ObjTrack* o = p.findObjTrack(trackId);
    if (!o) { err = "нет трекера '" + trackId + "'"; return false; }
    const Clip* c = p.findClip(o->clip);
    std::string src = c ? c->src : o->src;
    // the source range covers every clip of this media (the tracked clip may have been split or cut)
    double s0 = 1e18, s1 = -1e18;
    for (auto& t : p.tracks) for (auto& x : t.clips) {
        if (x.type != ClipType::Video || (x.id != o->clip && (src.empty() || x.src != src))) continue;
        if (!c) c = &x;
        s0 = std::min({s0, x.sourceAt(0), x.sourceAt(x.duration)});
        s1 = std::max({s1, x.sourceAt(0), x.sourceAt(x.duration)});
    }
    if (!c || c->type != ClipType::Video) { err = "клип трекера не найден или не видео"; return false; }
    std::vector<TrackPoint> pts;
    if (!trackObject(p.mediaPath(*c), o->anchors, s0, s1, pts, progress, err)) return false;
    o = p.findObjTrack(trackId);
    o->pts = std::move(pts);
    o->src = c->src;
    return true;
}

}  // namespace ve
