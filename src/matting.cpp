// Person / character matting (see matting.hpp).
// Model: RobustVideoMatting ResNet-50 fp32 (Lin et al. 2021, GPL-3.0 weights, downloaded at runtime).
// Recurrent: the hidden state carries over between frames, so the matte is temporally stable.
// ~0.1 s per 768x432 frame on a desktop CPU.
#include "matting.hpp"
#include "tracker.hpp"
#include "media.hpp"
#include "util.hpp"
#include "onnxruntime_c_api.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace ve {

static const char* RVM_URL = "https://github.com/PeterL1n/RobustVideoMatting/releases/download/v1.0.0/rvm_resnet50_fp32.onnx";
static const int64_t RVM_SIZE = 107479165;
static std::string rvmPath() { return modelDir() + "\\rvm_resnet50.onnx"; }

static bool modelOk() {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(widen(rvmPath()).c_str(), GetFileExInfoStandard, &d)) return false;
    return ((int64_t)d.nFileSizeHigh << 32 | d.nFileSizeLow) == RVM_SIZE;
}

bool mattingAvailable(std::string* err) {
    bool ok = fileExists(modelDir() + "\\onnxruntime.dll") && modelOk();
    if (!ok && err) *err = "модель вырезания не установлена (vedit setup-cutout)";
    return ok;
}

bool installMatting(const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    if (!fileExists(modelDir() + "\\onnxruntime.dll")) {
        auto sub = [&](double f, const std::string& s) { return progress ? progress(f * 0.2, s) : true; };
        if (!installTracker(sub, err)) return false;
    }
    if (!modelOk()) {
        auto fn = [&](double f) { return progress ? progress(0.2 + 0.8 * f, "Загрузка модели вырезания (~100 МБ)") : true; };
        if (!downloadFile(RVM_URL, rvmPath(), fn, err)) return false;
        if (!modelOk()) { err = "модель вырезания загрузилась не полностью, попробуйте ещё раз"; return false; }
    }
    if (progress) progress(1, "Готово");
    return true;
}

// ---------------- matte storage ----------------
// frame = runs of (value byte, LEB128 count)
static void rleEncode(const uint8_t* a, size_t n, std::string& out) {
    size_t i = 0;
    while (i < n) {
        uint8_t v = a[i];
        size_t j = i + 1;
        while (j < n && a[j] == v) j++;
        out.push_back((char)v);
        size_t cnt = j - i;
        do { uint8_t b = cnt & 0x7F; cnt >>= 7; if (cnt) b |= 0x80; out.push_back((char)b); } while (cnt);
        i = j;
    }
}
static bool rleDecode(const char* p, size_t size, uint8_t* out, size_t n) {
    size_t o = 0, i = 0;
    while (i < size && o < n) {
        uint8_t v = (uint8_t)p[i++];
        size_t cnt = 0; int sh = 0;
        while (i < size) { uint8_t b = (uint8_t)p[i++]; cnt |= (size_t)(b & 0x7F) << sh; sh += 7; if (!(b & 0x80)) break; }
        cnt = std::min(cnt, n - o);
        memset(out + o, v, cnt);
        o += cnt;
    }
    return o == n;
}

int MatteIndex::indexAt(double t) const {
    if (frames.empty()) return -1;
    auto it = std::lower_bound(frames.begin(), frames.end(), t, [](const Fr& f, double v) { return f.t < v; });
    int i = (int)(it - frames.begin());
    int best = -1; double bd = 1e9;
    for (int k : {i - 1, i}) if (k >= 0 && k < (int)frames.size() && std::fabs(frames[k].t - t) < bd) { bd = std::fabs(frames[k].t - t); best = k; }
    return bd <= 1.5 / std::max(1.0, fps) ? best : -1;
}
bool MatteIndex::frameAt(double t, std::vector<uint8_t>& out) const {
    int i = indexAt(t);
    if (i < 0) return false;
    out.resize((size_t)w * h);
    return rleDecode(data.data() + frames[i].off, frames[i].size, out.data(), out.size());
}
double MatteIndex::coverage(double t0, double t1) const {
    if (t1 <= t0) return indexAt(t0) >= 0 ? 1 : 0;
    int n = std::max(1, (int)std::ceil((t1 - t0) * fps)), ok = 0;
    for (int i = 0; i < n; i++) ok += indexAt(t0 + (i + 0.5) / fps) >= 0;
    return (double)ok / n;
}

static std::string matteFile(const std::string& media) { return derivedPath(media, ".matte"); }

static std::shared_ptr<MatteIndex> readMatte(const std::string& file) {
    std::string s;
    if (!readFile(file, s) || s.size() < 28 || memcmp(s.data(), "VMAT", 4)) return nullptr;
    auto m = std::make_shared<MatteIndex>();
    const char* p = s.data() + 4;
    uint32_t ver, n; int32_t w, h; double fps;
    memcpy(&ver, p, 4); memcpy(&w, p + 4, 4); memcpy(&h, p + 8, 4); memcpy(&fps, p + 12, 8); memcpy(&n, p + 20, 4);
    if (ver != 1 || w <= 0 || h <= 0 || w > 8192 || h > 8192) return nullptr;
    size_t hdr = 28, idx = (size_t)n * 12;
    if (s.size() < hdr + idx) return nullptr;
    m->w = w; m->h = h; m->fps = fps;
    uint32_t off = 0;
    for (uint32_t i = 0; i < n; i++) {
        double t; uint32_t sz;
        memcpy(&t, s.data() + hdr + i * 12, 8); memcpy(&sz, s.data() + hdr + i * 12 + 8, 4);
        m->frames.push_back({t, off, sz});
        off += sz;
    }
    if (s.size() < hdr + idx + off) return nullptr;
    m->data = s.substr(hdr + idx, off);
    return m;
}
static bool writeMatte(const std::string& file, const MatteIndex& m) {
    std::string s = "VMAT";
    auto put = [&](const void* v, size_t n) { s.append((const char*)v, n); };
    uint32_t ver = 1, n = (uint32_t)m.frames.size(); int32_t w = m.w, h = m.h;
    put(&ver, 4); put(&w, 4); put(&h, 4); put(&m.fps, 8); put(&n, 4);
    for (auto& f : m.frames) { put(&f.t, 8); put(&f.size, 4); }
    for (auto& f : m.frames) s.append(m.data, f.off, f.size);
    return writeFileAtomic(file, s);
}

namespace {
struct CacheEntry { int64_t mtime = 0; double checked = 0; std::shared_ptr<const MatteIndex> m; };
std::mutex gMx;
std::map<std::string, CacheEntry> gCache;
}
std::shared_ptr<const MatteIndex> loadMatte(const std::string& media) {
    std::lock_guard<std::mutex> lk(gMx);
    auto& e = gCache[media];
    double now = nowSec();
    if (e.checked && now - e.checked < 0.5) return e.m;  // no file-system call per frame
    e.checked = now;
    std::string f = matteFile(media);
    int64_t mt = fileMTime(f);
    if (mt == 0) { e.m = nullptr; e.mtime = 0; return nullptr; }
    if (mt != e.mtime) { e.m = readMatte(f); e.mtime = mt; }
    return e.m;
}

// ---------------- analysis ----------------
namespace {
struct Rvm {
    HMODULE dll = nullptr;
    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtSession* sess = nullptr;
    OrtMemoryInfo* mem = nullptr;
    OrtValue* rec[4] = {nullptr, nullptr, nullptr, nullptr};
    float zero[4] = {0, 0, 0, 0};
    std::string error;
    bool check(OrtStatus* st) {
        if (!st) return true;
        error = api->GetErrorMessage(st);
        api->ReleaseStatus(st);
        return false;
    }
    bool init() {
        std::string dllPath = modelDir() + "\\onnxruntime.dll";
        dll = LoadLibraryExW(widen(dllPath).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!dll) { error = "не удалось загрузить onnxruntime.dll"; return false; }
        using GetBase = const OrtApiBase*(ORT_API_CALL*)(void);
        auto getBase = (GetBase)GetProcAddress(dll, "OrtGetApiBase");
        if (!getBase) { error = "onnxruntime.dll повреждён"; return false; }
        api = getBase()->GetApi(ORT_API_VERSION);
        if (!api) { error = "несовместимая версия onnxruntime.dll"; return false; }
        if (!check(api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "vedit-matte", &env))) return false;
        OrtSessionOptions* so = nullptr;
        if (!check(api->CreateSessionOptions(&so))) return false;
        api->SetIntraOpNumThreads(so, (int)std::max(1u, std::thread::hardware_concurrency()));
        api->SetSessionGraphOptimizationLevel(so, ORT_ENABLE_ALL);
        bool ok = check(api->CreateSession(env, widen(rvmPath()).c_str(), so, &sess));
        api->ReleaseSessionOptions(so);
        if (!ok) return false;
        if (!check(api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem))) return false;
        return reset();
    }
    bool reset() {
        for (auto*& r : rec) { if (r) api->ReleaseValue(r); r = nullptr; }
        int64_t sh[4] = {1, 1, 1, 1};
        for (int i = 0; i < 4; i++)
            if (!check(api->CreateTensorWithDataAsOrtValue(mem, &zero[i], 4, sh, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &rec[i]))) return false;
        return true;
    }
    // src: planar RGB 0..1, [3,h,w]; pha out: h*w
    bool run(std::vector<float>& src, int w, int h, float ratio, std::vector<float>& pha) {
        int64_t ss[4] = {1, 3, h, w}, rs[1] = {1};
        OrtValue* in[6] = {nullptr, rec[0], rec[1], rec[2], rec[3], nullptr};
        OrtValue* out[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
        bool ok = check(api->CreateTensorWithDataAsOrtValue(mem, src.data(), src.size() * 4, ss, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in[0])) &&
                  check(api->CreateTensorWithDataAsOrtValue(mem, &ratio, 4, rs, 1, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in[5]));
        const char* inNames[6] = {"src", "r1i", "r2i", "r3i", "r4i", "downsample_ratio"};
        const char* outNames[5] = {"pha", "r1o", "r2o", "r3o", "r4o"};
        if (ok) ok = check(api->Run(sess, nullptr, inNames, in, 6, outNames, 5, out));
        if (ok) {
            float* p;
            api->GetTensorMutableData(out[0], (void**)&p);
            pha.assign(p, p + (size_t)w * h);
            for (int i = 0; i < 4; i++) { api->ReleaseValue(rec[i]); rec[i] = out[i + 1]; out[i + 1] = nullptr; }
        }
        if (in[0]) api->ReleaseValue(in[0]);
        if (in[5]) api->ReleaseValue(in[5]);
        for (auto* v : out) if (v) api->ReleaseValue(v);
        return ok;
    }
    ~Rvm() {
        if (api) {
            for (auto* r : rec) if (r) api->ReleaseValue(r);
            if (mem) api->ReleaseMemoryInfo(mem);
            if (sess) api->ReleaseSession(sess);
            if (env) api->ReleaseEnv(env);
        }
    }
};
}  // namespace

bool analyzeMatte(const std::string& media, double t0, double t1,
                  const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    if (!mattingAvailable(&err)) return false;
    mediaInit();
    MediaInfo mi = probeMedia(media);
    if (!mi.ok || !mi.hasVideo || mi.isImage) { err = "вырезание работает только для видео"; return false; }
    double fps = mi.fps > 1 ? mi.fps : 30;
    t0 = std::clamp(t0, 0.0, mi.duration); t1 = std::clamp(t1, t0, mi.duration);
    int n = std::max(1, (int)std::ceil((t1 - t0) * fps - 1e-6));
    VideoDecoder dec;
    if (!dec.open(media, 768, 768, 0)) { err = "не удалось открыть видео"; return false; }
    Rvm rvm;
    if (progress && !progress(0, "Загрузка модели")) { err = "отменено"; return false; }
    if (!rvm.init()) { err = "модель вырезания: " + rvm.error; return false; }
    // network input: the decoded frame resized to multiples of 16
    int W = 0, H = 0;
    std::vector<float> src, pha;
    std::vector<uint8_t> a8;
    std::map<double, std::string> fresh;
    for (int i = 0; i < n; i++) {
        double t = std::min(t1, t0 + (i + 0.5) / fps);
        const Frame* f = dec.frameAt(t);
        if (!f || !f->valid()) break;
        if (!W) {
            double k = std::min(1.0, 768.0 / std::max(f->w, f->h));
            W = std::max(64, (int)std::lround(f->w * k / 16) * 16); H = std::max(64, (int)std::lround(f->h * k / 16) * 16);
            src.resize((size_t)3 * W * H);
        }
        float* R = src.data(); float* G = R + (size_t)W * H; float* B = G + (size_t)W * H;
        for (int y = 0; y < H; y++) {
            float fy = std::clamp((y + 0.5f) * f->h / H - 0.5f, 0.f, (float)f->h - 1.001f);
            int y0 = (int)fy; float ay = fy - y0;
            for (int x = 0; x < W; x++) {
                float fx = std::clamp((x + 0.5f) * f->w / W - 0.5f, 0.f, (float)f->w - 1.001f);
                int x0 = (int)fx; float ax = fx - x0;
                const uint32_t* p0 = f->px.data() + (size_t)y0 * f->w + x0; const uint32_t* p1 = p0 + f->w;
                float c[3];
                for (int ch = 0; ch < 3; ch++) {
                    int s = ch * 8;
                    c[ch] = ((p0[0] >> s & 255) * (1 - ax) + (p0[1] >> s & 255) * ax) * (1 - ay) + ((p1[0] >> s & 255) * (1 - ax) + (p1[1] >> s & 255) * ax) * ay;
                }
                size_t o = (size_t)y * W + x;
                R[o] = c[2] / 255.f; G[o] = c[1] / 255.f; B[o] = c[0] / 255.f;
            }
        }
        float ratio = (float)std::min(1.0, 384.0 / std::max(W, H));
        int reps = i == 0 ? 3 : 1;  // let the recurrent state settle on the first frame
        for (int r = 0; r < reps; r++)
            if (!rvm.run(src, W, H, ratio, pha)) { err = "модель вырезания: " + rvm.error; return false; }
        a8.resize(pha.size());
        for (size_t k = 0; k < pha.size(); k++) {
            int v = (int)std::lround(std::clamp(pha[k], 0.f, 1.f) * 255);
            a8[k] = (uint8_t)(v < 4 ? 0 : v > 251 ? 255 : v);
        }
        std::string enc;
        rleEncode(a8.data(), a8.size(), enc);
        fresh[t] = std::move(enc);
        if (progress && !progress((i + 1.0) / n, "Вырезание персонажа: кадр " + std::to_string(i + 1) + " из " + std::to_string(n))) { err = "отменено"; return false; }
    }
    if (fresh.empty()) { err = "не удалось прочитать кадры"; return false; }
    // merge with frames analysed before (other parts of the file)
    std::string file = matteFile(media);
    std::map<double, std::string> all;
    if (auto old = readMatte(file); old && old->w == W && old->h == H) {
        double lo = fresh.begin()->first - 0.5 / fps, hi = fresh.rbegin()->first + 0.5 / fps;
        for (auto& fr : old->frames) if (fr.t < lo || fr.t > hi) all[fr.t] = old->data.substr(fr.off, fr.size);
    }
    for (auto& [t, d] : fresh) all[t] = std::move(d);
    MatteIndex m;
    m.w = W; m.h = H; m.fps = fps;
    uint32_t off = 0;
    for (auto& [t, d] : all) { m.frames.push_back({t, off, (uint32_t)d.size()}); m.data += d; off += (uint32_t)d.size(); }
    if (!writeMatte(file, m)) { err = "не удалось сохранить маску"; return false; }
    { std::lock_guard<std::mutex> lk(gMx); gCache.erase(media); }
    return true;
}

}  // namespace ve
