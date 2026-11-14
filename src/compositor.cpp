#include "compositor.hpp"
#include "matting.hpp"
#include <windows.h>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <cmath>

namespace ve {

// ---------------- thread pool ----------------
struct ThreadPool::State {
    std::mutex m;
    std::condition_variable cv, doneCv;
    const std::function<void(int)>* fn = nullptr;
    // next work index, tagged with the job generation in the high 32 bits: a worker that wakes late for a
    // finished job can't take an index of the next job (and call a function that no longer exists)
    std::atomic<uint64_t> next{0};
    int count = 0, active = 0;
    uint64_t gen = 0;
    bool quit = false;
};

static bool claim(std::atomic<uint64_t>& next, uint32_t gen, int count, int& out) {
    uint64_t v = next.load();
    for (;;) {
        if ((uint32_t)(v >> 32) != gen || (int)(uint32_t)v >= count) return false;
        if (next.compare_exchange_weak(v, v + 1)) { out = (int)(uint32_t)v; return true; }
    }
}

ThreadPool::ThreadPool(int n) : st(new State) {
    if (n <= 0) n = (int)std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    for (int i = 0; i < n - 1; i++) {
        workers.emplace_back([this] {
            uint64_t seen = 0;
            for (;;) {
                std::unique_lock<std::mutex> lk(st->m);
                st->cv.wait(lk, [&] { return st->quit || st->gen != seen; });
                if (st->quit) return;
                seen = st->gen;
                auto* fn = st->fn; int count = st->count;
                st->active++;
                lk.unlock();
                for (int i; claim(st->next, (uint32_t)seen, count, i);) (*fn)(i);
                lk.lock();
                if (--st->active == 0) st->doneCv.notify_all();
            }
        });
    }
}
ThreadPool::~ThreadPool() {
    { std::lock_guard<std::mutex> lk(st->m); st->quit = true; }
    st->cv.notify_all();
    for (auto& w : workers) w.join();
    delete st;
}
void ThreadPool::parallelFor(int count, const std::function<void(int)>& fn) {
    if (count <= 0) return;
    if (workers.empty() || count == 1) { for (int i = 0; i < count; i++) fn(i); return; }
    uint32_t g;
    {
        std::lock_guard<std::mutex> lk(st->m);
        st->gen++; g = (uint32_t)st->gen;
        st->fn = &fn; st->count = count; st->next = (uint64_t)g << 32;
    }
    st->cv.notify_all();
    for (int i; claim(st->next, g, count, i);) fn(i);
    std::unique_lock<std::mutex> lk(st->m);
    st->doneCv.wait(lk, [&] { return st->active == 0; });  // every index is claimed; wait for those still running
}

// ---------------- sources ----------------
struct Renderer::Source {
    std::unique_ptr<VideoDecoder> vd;
    Frame img;
    int nw = 0, nh = 0;
    double fps = 30;
    bool failed = false;
    double lastUse = 0;
    std::map<int64_t, Frame> rev;  // reverse-playback chunk
    Frame sharp, bgSmall;          // per-frame scratch (sharpen, blurred background)
    std::shared_ptr<const MatteIndex> matte;  // cut-out matte and the decoded frame
    std::vector<uint8_t> matteBuf;
    int matteIdx = -1;
};

Renderer::Renderer(int w, int h, int threads) : maxW(w), maxH(h), pool(threads) {}
Renderer::~Renderer() = default;
void Renderer::clear() { sources.clear(); texts.clear(); }

void Renderer::trimIdle(double idle) {
    double now = nowSec();
    for (auto it = sources.begin(); it != sources.end();) {
        if (now - it->second->lastUse > idle) it = sources.erase(it); else ++it;
    }
    for (auto it = texts.begin(); it != texts.end();) {
        if (now - it->second.lastUse > idle) it = texts.erase(it); else ++it;
    }
}

Renderer::Source* Renderer::getSource(const Project& p, const Clip& c) {
    std::string path = p.mediaPath(c);
    std::string key = c.id + "|" + path;
    auto& s = sources[key];
    if (!s) {
        s = std::make_unique<Source>();
        MediaInfo mi = probeMedia(path);
        if (!mi.ok) s->failed = true;
        else if (c.type == ClipType::Image) {
            if (!loadImage(path, maxW, maxH, s->img, &s->nw, &s->nh)) s->failed = true;
        } else {
            s->nw = mi.width; s->nh = mi.height; s->fps = mi.fps > 1 ? mi.fps : 30;
            s->vd = std::make_unique<VideoDecoder>();
            if (!mi.hasVideo || !s->vd->open(path, maxW, maxH, decoderThreads, useProxies)) s->failed = true;
        }
    }
    s->lastUse = nowSec();
    return s->failed ? nullptr : s.get();
}

// ---------------- text ----------------
static void dilate(const std::vector<uint8_t>& src, std::vector<uint8_t>& dst, int w, int h, int r) {
    dst.assign(src.size(), 0);
    if (r <= 0) { dst = src; return; }
    std::vector<std::pair<int, int>> offs;
    for (int dy = -r; dy <= r; dy++) for (int dx = -r; dx <= r; dx++) if (dx * dx + dy * dy <= r * r + r) offs.push_back({dx, dy});
    // horizontal run-length optimisation skipped: text bitmaps are small and cached
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t v = src[(size_t)y * w + x];
            if (!v) continue;
            for (auto& o : offs) {
                int xx = x + o.first, yy = y + o.second;
                if ((unsigned)xx < (unsigned)w && (unsigned)yy < (unsigned)h) {
                    uint8_t& d = dst[(size_t)yy * w + xx];
                    if (d < v) d = v;
                }
            }
        }
}
static void boxBlur(std::vector<uint8_t>& m, int w, int h, int r) {
    if (r <= 0) return;
    std::vector<uint8_t> t(m.size());
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < h; y++) {
            int acc = 0;
            for (int x = -r; x <= r; x++) acc += m[(size_t)y * w + std::clamp(x, 0, w - 1)];
            for (int x = 0; x < w; x++) {
                t[(size_t)y * w + x] = (uint8_t)(acc / (2 * r + 1));
                acc += m[(size_t)y * w + std::min(x + r + 1, w - 1)] - m[(size_t)y * w + std::max(x - r, 0)];
            }
        }
        for (int x = 0; x < w; x++) {
            int acc = 0;
            for (int y = -r; y <= r; y++) acc += t[(size_t)std::clamp(y, 0, h - 1) * w + x];
            for (int y = 0; y < h; y++) {
                m[(size_t)y * w + x] = (uint8_t)(acc / (2 * r + 1));
                acc += t[(size_t)std::min(y + r + 1, h - 1) * w + x] - t[(size_t)std::max(y - r, 0) * w + x];
            }
        }
    }
}

static size_t codepointPrefix(const std::wstring& s, double frac) {
    size_t n = s.size();
    size_t k = (size_t)std::floor(n * frac + 1e-9);
    if (k < n && k > 0 && IS_HIGH_SURROGATE(s[k - 1])) k++;
    return std::min(k, n);
}

const Frame* Renderer::textBitmap(const Project& p, const Clip& c, double k, double reveal, int* nw, int* nh) {
    std::wstring text = widen(c.text);
    size_t shown = codepointPrefix(text, reveal);
    k = std::min(k, 4000.0 / std::max(1.0, c.size));  // rasterise at most ~4000 px glyphs; the blit scales it up
    char kb[512];
    snprintf(kb, sizeof kb, "%.4f|%zu|%s|%s|%.2f|%d%d%d|%08x%08x%08x|%.2f|%.3f|%d",
             k, shown, c.font.c_str(), c.align.c_str(), c.size, c.bold, c.italic, c.shadow,
             *(const uint32_t*)&c.color, *(const uint32_t*)&c.bg, *(const uint32_t*)&c.stroke, c.strokeWidth, c.maxWidth, p.settings.width);
    std::string key = std::string(kb) + "|" + c.text;
    TextEntry& te = texts[c.id];
    te.lastUse = nowSec();
    if (te.key == key && te.f.valid()) { *nw = (int)std::lround(te.f.w / k); *nh = (int)std::lround(te.f.h / k); return &te.f; }
    te.key = key;

    int px = std::max(4, (int)std::lround(c.size * k));
    int strokePx = std::min(48, (int)std::lround(c.strokeWidth * k));  // dilate cost grows with r^2
    bool hasBg = c.bg.a > 0;
    int padBg = hasBg ? (int)std::lround(px * 0.3) : 0;
    int shadowOff = c.shadow ? std::max(1, px / 14) : 0;
    int shadowBlur = c.shadow ? std::max(1, px / 20) : 0;
    int pad = std::max({padBg, strokePx + 2, 2}) + shadowOff + shadowBlur * 2;

    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = CreateFontW(-px, 0, 0, 0, c.bold ? FW_BOLD : FW_NORMAL, c.italic, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                             CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, widen(c.font).c_str());
    HGDIOBJ oldFont = SelectObject(dc, font);
    UINT align = c.align == "left" ? DT_LEFT : c.align == "right" ? DT_RIGHT : DT_CENTER;
    int wrapW = std::max(16, (int)(c.maxWidth * p.settings.width * k));
    RECT rc{0, 0, wrapW, 0};
    std::wstring measureText = text.empty() ? L" " : text;
    DrawTextW(dc, measureText.c_str(), (int)measureText.size(), &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | align);
    int tw = rc.right - rc.left, th = rc.bottom - rc.top;
    int W = tw + pad * 2, H = th + pad * 2;
    if (W <= 0 || H <= 0 || (int64_t)W * H > 64ll << 20) {  // absurd layout (huge text): skip instead of exhausting memory
        SelectObject(dc, oldFont); DeleteObject(font); DeleteDC(dc);
        te.key.clear(); te.f = {};
        return nullptr;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        SelectObject(dc, oldFont); DeleteObject(font); DeleteDC(dc);
        te.key.clear(); te.f = {};
        return nullptr;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    memset(bits, 0, (size_t)W * H * 4);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    RECT dr{pad, pad, pad + tw, pad + th};
    if (shown > 0) {
        // typewriter: draw prefix using the full-text layout box (left aligned so glyphs don't shift)
        UINT a2 = shown < text.size() ? DT_LEFT : align;
        DrawTextW(dc, text.c_str(), (int)shown, &dr, DT_WORDBREAK | DT_NOPREFIX | a2);
    }
    GdiFlush();
    std::vector<uint8_t> cov((size_t)W * H);
    const uint32_t* b = (const uint32_t*)bits;
    for (size_t i = 0; i < cov.size(); i++) cov[i] = (uint8_t)((b[i] >> 8) & 0xFF);
    SelectObject(dc, oldBmp); DeleteObject(bmp);
    SelectObject(dc, oldFont); DeleteObject(font);
    DeleteDC(dc);

    std::vector<uint8_t> strokeM, shadowM;
    if (strokePx > 0) dilate(cov, strokeM, W, H, strokePx);
    if (c.shadow) {
        const auto& base = strokePx > 0 ? strokeM : cov;
        shadowM.assign(base.size(), 0);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
            int sx = x - shadowOff, sy = y - shadowOff;
            if (sx >= 0 && sy >= 0) shadowM[(size_t)y * W + x] = base[(size_t)sy * W + sx];
        }
        boxBlur(shadowM, W, H, shadowBlur);
    }
    Frame& f = te.f;
    f.w = W; f.h = H;
    f.px.assign((size_t)W * H, 0);
    auto over = [](float* d, const RGBA& col, float a) {  // premultiplied float over
        float sa = a * col.a / 255.f;
        d[0] = col.r / 255.f * sa + d[0] * (1 - sa);
        d[1] = col.g / 255.f * sa + d[1] * (1 - sa);
        d[2] = col.b / 255.f * sa + d[2] * (1 - sa);
        d[3] = sa + d[3] * (1 - sa);
    };
    int bx0 = pad - padBg, by0 = pad - padBg, bx1 = pad + tw + padBg, by1 = pad + th + padBg;
    int rad = padBg;
    RGBA shadowCol{0, 0, 0, 170};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            float d[4] = {0, 0, 0, 0};
            size_t i = (size_t)y * W + x;
            if (hasBg && x >= bx0 && x < bx1 && y >= by0 && y < by1) {
                // rounded corners
                int cx = x < bx0 + rad ? bx0 + rad : x >= bx1 - rad ? bx1 - rad - 1 : x;
                int cy = y < by0 + rad ? by0 + rad : y >= by1 - rad ? by1 - rad - 1 : y;
                float dist = std::hypot((float)(x - cx), (float)(y - cy));
                float a = std::clamp(rad + 0.5f - dist, 0.f, 1.f);
                if (a > 0) over(d, c.bg, a);
            }
            if (c.shadow && shadowM[i]) over(d, shadowCol, shadowM[i] / 255.f);
            if (strokePx > 0 && strokeM[i]) over(d, c.stroke, strokeM[i] / 255.f);
            if (cov[i]) over(d, c.color, cov[i] / 255.f);
            f.px[i] = ((uint32_t)(d[3] * 255 + 0.5f) << 24) | ((uint32_t)(d[0] * 255 + 0.5f) << 16) |
                      ((uint32_t)(d[1] * 255 + 0.5f) << 8) | (uint32_t)(d[2] * 255 + 0.5f);
        }
    *nw = (int)std::lround(W / k); *nh = (int)std::lround(H / k);
    return &f;
}

// ---------------- colour pipeline ----------------
struct ColorMat { float m[3][3]; float off[3]; bool identity; };
static ColorMat buildColor(const Clip& c) {
    ColorMat cm{};
    float M[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    float O[3] = {0, 0, 0};
    auto mul = [&](const float A[3][3], const float ao[3]) {  // M = A * M ; O = A*O + ao
        float R[3][3], RO[3];
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) R[i][j] = A[i][0] * M[0][j] + A[i][1] * M[1][j] + A[i][2] * M[2][j];
            RO[i] = A[i][0] * O[0] + A[i][1] * O[1] + A[i][2] * O[2] + ao[i];
        }
        memcpy(M, R, sizeof R); memcpy(O, RO, sizeof RO);
    };
    const float z[3] = {0, 0, 0};
    auto satM = [&](float s) {
        const float lr = 0.2126f, lg = 0.7152f, lb = 0.0722f;
        float A[3][3] = {{lr + (1 - lr) * s, lg - lg * s, lb - lb * s},
                         {lr - lr * s, lg + (1 - lg) * s, lb - lb * s},
                         {lr - lr * s, lg - lg * s, lb + (1 - lb) * s}};
        mul(A, z);
    };
    auto diag = [&](float r, float g, float b) { float A[3][3] = {{r, 0, 0}, {0, g, 0}, {0, 0, b}}; mul(A, z); };
    auto contrastM = [&](float k) { float A[3][3] = {{k, 0, 0}, {0, k, 0}, {0, 0, k}}; float o[3] = {0.5f * (1 - k), 0.5f * (1 - k), 0.5f * (1 - k)}; mul(A, o); };
    const std::string& f = c.filter;
    if (f == "bw" || f == "mono" || f == "grayscale") satM(0);
    else if (f == "sepia" || f == "vintage") {
        float A[3][3] = {{.393f, .769f, .189f}, {.349f, .686f, .168f}, {.272f, .534f, .131f}};
        if (f == "vintage") {
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) A[i][j] = 0.5f * A[i][j] + (i == j ? 0.5f : 0);
            mul(A, z); contrastM(0.88f);
            float o[3] = {0.03f, 0.02f, 0.0f}; float I[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; mul(I, o);
        } else mul(A, z);
    } else if (f == "warm") diag(1.08f, 1.0f, 0.86f);
    else if (f == "cool") diag(0.88f, 1.0f, 1.1f);
    else if (f == "vivid") { satM(1.35f); contrastM(1.08f); }
    else if (f == "fade") { contrastM(0.8f); satM(0.8f); }
    else if (f == "dramatic") { contrastM(1.3f); satM(0.7f); }
    if (c.temperature != 0) { float t = (float)c.temperature; diag(1 + 0.18f * t, 1 + 0.03f * t, 1 - 0.2f * t); }
    if (c.tint != 0) { float t = (float)c.tint; diag(1 + 0.06f * t, 1 - 0.15f * t, 1 + 0.06f * t); }
    if (c.hue != 0) {  // rotate hue around the grey axis
        float a = (float)(c.hue * 3.14159265358979 / 180.0), cs = std::cos(a), sn = std::sin(a);
        const float k = 1.f / 3.f, sq = std::sqrt(1.f / 3.f);
        float A[3][3] = {{cs + (1 - cs) * k, k * (1 - cs) - sq * sn, k * (1 - cs) + sq * sn},
                         {k * (1 - cs) + sq * sn, cs + k * (1 - cs), k * (1 - cs) - sq * sn},
                         {k * (1 - cs) - sq * sn, k * (1 - cs) + sq * sn, cs + k * (1 - cs)}};
        mul(A, z);
    }
    if (c.saturation != 1) satM((float)c.saturation);
    if (c.contrast != 1) contrastM((float)c.contrast);
    if (c.brightness != 0) { float I[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; float o[3]; o[0] = o[1] = o[2] = (float)c.brightness * 0.5f; mul(I, o); }
    memcpy(cm.m, M, sizeof M); memcpy(cm.off, O, sizeof O);
    cm.identity = true;
    for (int i = 0; i < 3; i++) { if (std::fabs(O[i]) > 1e-4f) cm.identity = false; for (int j = 0; j < 3; j++) if (std::fabs(M[i][j] - (i == j)) > 1e-4f) cm.identity = false; }
    return cm;
}

void applyColorPreview(const std::string& filter, Frame& f) {
    Clip c; c.filter = filter;
    ColorMat cm = buildColor(c);
    if (cm.identity) return;
    for (auto& p : f.px) {
        float b = (float)(p & 255), g = (float)((p >> 8) & 255), r = (float)((p >> 16) & 255);
        float a = (float)(p >> 24);
        auto ch = [&](int i) { return (uint32_t)std::clamp(cm.m[i][0] * r + cm.m[i][1] * g + cm.m[i][2] * b + cm.off[i] * a, 0.f, 255.f); };
        p = (p & 0xFF000000u) | (ch(0) << 16) | (ch(1) << 8) | ch(2);
    }
}

// .cube 3D LUT (cached per file)
struct Lut3D { int n = 0; std::vector<float> rgb; };
static std::shared_ptr<Lut3D> loadCube(const std::string& path) {
    static std::mutex mx;
    static std::map<std::string, std::pair<int64_t, std::shared_ptr<Lut3D>>> cache;
    int64_t mt = fileMTime(path);
    std::lock_guard<std::mutex> lk(mx);
    auto it = cache.find(path);
    if (it != cache.end() && it->second.first == mt) return it->second.second;
    std::string text;
    std::shared_ptr<Lut3D> L;
    if (readFile(path, text)) {
        auto lut = std::make_shared<Lut3D>();
        size_t p = 0;
        while (p < text.size()) {
            size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
            std::string line = text.substr(p, e - p); p = e + 1;
            if (line.empty() || line[0] == '#') continue;
            if (line.rfind("LUT_3D_SIZE", 0) == 0) { lut->n = atoi(line.c_str() + 11); continue; }
            float r, g, b;
            if ((isdigit((unsigned char)line[0]) || line[0] == '-' || line[0] == '.') && sscanf(line.c_str(), "%f %f %f", &r, &g, &b) == 3) {
                lut->rgb.push_back(r); lut->rgb.push_back(g); lut->rgb.push_back(b);
            }
        }
        if (lut->n >= 2 && lut->rgb.size() == (size_t)lut->n * lut->n * lut->n * 3) L = lut;
    }
    cache[path] = {mt, L};
    return L;
}

static void monotoneCurve(std::vector<std::pair<double, double>> pts, float* out256) {
    if (pts.empty() || pts.front().first > 0) pts.insert(pts.begin(), {0.0, 0.0});
    if (pts.back().first < 1) pts.push_back({1.0, 1.0});
    size_t n = pts.size();
    std::vector<double> d(n - 1), m(n);
    for (size_t i = 0; i + 1 < n; i++) d[i] = (pts[i + 1].second - pts[i].second) / std::max(1e-6, pts[i + 1].first - pts[i].first);
    m[0] = d[0]; m[n - 1] = d[n - 2];
    for (size_t i = 1; i + 1 < n; i++) m[i] = (d[i - 1] * d[i] <= 0) ? 0 : (d[i - 1] + d[i]) / 2;
    for (size_t i = 0; i + 1 < n; i++) {
        if (d[i] == 0) { m[i] = m[i + 1] = 0; continue; }
        double a = m[i] / d[i], b = m[i + 1] / d[i], s = a * a + b * b;
        if (s > 9) { double t = 3 / std::sqrt(s); m[i] = t * a * d[i]; m[i + 1] = t * b * d[i]; }
    }
    for (int k = 0; k < 256; k++) {
        double x = k / 255.0;
        size_t i = 0; while (i + 2 < n && x > pts[i + 1].first) i++;
        double h = std::max(1e-6, pts[i + 1].first - pts[i].first), t = std::clamp((x - pts[i].first) / h, 0.0, 1.0);
        double t2 = t * t, t3 = t2 * t;
        double y = (2 * t3 - 3 * t2 + 1) * pts[i].second + (t3 - 2 * t2 + t) * h * m[i] + (-2 * t3 + 3 * t2) * pts[i + 1].second + (t3 - t2) * h * m[i + 1];
        out256[k] = (float)std::clamp(y, 0.0, 1.0) * 255.f;
    }
}

struct Pipe {
    ColorMat cm;
    bool has1d = false; float lut1d[256];
    std::shared_ptr<Lut3D> lut3; float lutMix = 1;
    float vignette = 0;
    bool chroma = false; float keyCb = 0, keyCr = 0, sim = 0.25f, smooth = 0.08f, spill = 0.6f; int keyCh = 1;
    int blend = 0;
    int mask = 0; float mx = 0.5f, my = 0.5f, mw = 0.6f, mh = 0.6f, mrot = 0, mfeather = 0.03f, mround = 0; bool minv = false;
    bool flipH = false, flipV = false;
    bool any() const { return !cm.identity || has1d || lut3 || vignette != 0 || chroma; }
};
static int blendCode(const std::string& b) {
    static const char* names[] = {"normal", "multiply", "screen", "overlay", "add", "lighten", "darken", "soft_light", "difference"};
    for (int i = 0; i < 9; i++) if (b == names[i]) return i;
    return 0;
}
static Pipe buildPipe(const Clip& c, const std::string& dir, bool colorOps) {
    Pipe P;
    P.cm = colorOps ? buildColor(c) : ColorMat{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {0, 0, 0}, true};
    if (colorOps && (c.shadows != 0 || c.highlights != 0 || !c.curve.empty())) {
        float cur[256];
        if (!c.curve.empty()) monotoneCurve(c.curve, cur); else for (int i = 0; i < 256; i++) cur[i] = (float)i;
        for (int i = 0; i < 256; i++) {
            double x = i / 255.0;
            x += c.shadows * 1.0125 * x * (1 - x) * (1 - x);
            x += c.highlights * 1.0125 * x * x * (1 - x);
            x = std::clamp(x, 0.0, 1.0);
            double k = x * 255; int a = (int)k; double f = k - a;
            P.lut1d[i] = (float)(cur[std::min(a, 255)] * (1 - f) + cur[std::min(a + 1, 255)] * f);
        }
        P.has1d = true;
    }
    if (colorOps && !c.lut.empty()) { P.lut3 = loadCube(resolvePath(dir, c.lut)); P.lutMix = (float)std::clamp(c.lutMix, 0.0, 1.0); }
    P.vignette = colorOps ? (float)c.vignette : 0.f;
    if (c.chroma) {
        P.chroma = true;
        float r = c.chromaColor.r / 255.f, g = c.chromaColor.g / 255.f, b = c.chromaColor.b / 255.f;
        P.keyCb = -0.1146f * r - 0.3854f * g + 0.5f * b; P.keyCr = 0.5f * r - 0.4542f * g - 0.0458f * b;
        P.sim = (float)c.chromaSim; P.smooth = (float)std::max(0.005, c.chromaSmooth); P.spill = (float)c.chromaSpill;
        P.keyCh = (g >= r && g >= b) ? 1 : (b >= r ? 2 : 0);
    }
    P.blend = blendCode(c.blend);
    if (!c.maskType.empty()) {
        P.mask = c.maskType == "rect" ? 1 : c.maskType == "circle" ? 2 : c.maskType == "line" ? 3 : c.maskType == "band" ? 4 : 0;
        P.mx = (float)c.maskX; P.my = (float)c.maskY; P.mw = (float)c.maskW; P.mh = (float)c.maskH;
        P.mrot = (float)(c.maskRot * 3.14159265358979 / 180.0); P.mfeather = (float)c.maskFeather; P.mround = (float)c.maskRound; P.minv = c.maskInvert;
    }
    P.flipH = c.flipH; P.flipV = c.flipV;
    return P;
}

// ---------------- shapes ----------------
static bool inPoly(const std::vector<std::pair<float, float>>& poly, float x, float y) {
    bool in = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        float xi = poly[i].first, yi = poly[i].second, xj = poly[j].first, yj = poly[j].second;
        if (((yi > y) != (yj > y)) && (x < (xj - xi) * (y - yi) / (yj - yi + 1e-12f) + xi)) in = !in;
    }
    return in;
}
static float roundBoxSD(float px, float py, float hw, float hh, float r) {
    float qx = std::fabs(px) - hw + r, qy = std::fabs(py) - hh + r;
    float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
}
static std::vector<std::pair<float, float>> shapePoly(const std::string& s) {
    std::vector<std::pair<float, float>> p;
    if (s == "triangle") p = {{0.5f, 0.04f}, {0.97f, 0.94f}, {0.03f, 0.94f}};
    else if (s == "star") for (int i = 0; i < 10; i++) { double a = -3.14159265358979 / 2 + i * 3.14159265358979 / 5, r = i % 2 ? 0.2 : 0.49; p.push_back({(float)(0.5 + r * std::cos(a)), (float)(0.53 + r * std::sin(a))}); }
    else if (s == "heart") for (int i = 0; i < 96; i++) { double t = i * 2 * 3.14159265358979 / 96; double x = 16 * std::pow(std::sin(t), 3), y = 13 * std::cos(t) - 5 * std::cos(2 * t) - 2 * std::cos(3 * t) - std::cos(4 * t); p.push_back({(float)(0.5 + x / 34), (float)(0.45 - y / 34)}); }
    else if (s == "arrow") p = {{0.0f, 0.38f}, {0.6f, 0.38f}, {0.6f, 0.14f}, {1.0f, 0.5f}, {0.6f, 0.86f}, {0.6f, 0.62f}, {0.0f, 0.62f}};
    else if (s == "check") p = {{0.04f, 0.55f}, {0.17f, 0.42f}, {0.38f, 0.63f}, {0.83f, 0.12f}, {0.96f, 0.25f}, {0.38f, 0.89f}};
    else if (s == "cross") {
        float t = 0.1f;
        std::vector<std::pair<float, float>> plus = {{-t, -0.5f}, {t, -0.5f}, {t, -t}, {0.5f, -t}, {0.5f, t}, {t, t}, {t, 0.5f}, {-t, 0.5f}, {-t, t}, {-0.5f, t}, {-0.5f, -t}, {-t, -t}};
        float c = std::cos(0.785398f), sn = std::sin(0.785398f);
        for (auto& q : plus) p.push_back({0.5f + (q.first * c - q.second * sn) * 1.25f, 0.5f + (q.first * sn + q.second * c) * 1.25f});
    }
    return p;
}

const Frame* Renderer::shapeBitmap(const Clip& c, double k, int* nw, int* nh) {
    k = std::min(k, 2048.0 / std::max({1.0, c.shapeW, c.shapeH}));  // cap the bitmap; the blit scales it to size
    char kb[256];
    snprintf(kb, sizeof kb, "%s|%.3f|%.1f|%.1f|%08x|%08x|%.2f", c.shape.c_str(), k, c.shapeW, c.shapeH, *(const uint32_t*)&c.fill, *(const uint32_t*)&c.stroke, c.strokeWidth);
    TextEntry& te = texts["shape:" + c.id];
    te.lastUse = nowSec();
    if (te.key == kb && te.f.valid()) { *nw = (int)std::lround(te.f.w / k); *nh = (int)std::lround(te.f.h / k); return &te.f; }
    te.key = kb;
    int sw = std::min(48, (int)std::lround(c.strokeWidth * k));
    int bw = std::max(2, (int)std::lround(c.shapeW * k)), bh = std::max(2, (int)std::lround(c.shapeH * k));
    int pad = sw + 2, W = bw + 2 * pad, H = bh + 2 * pad;
    std::vector<uint8_t> cov((size_t)W * H, 0);
    auto poly = shapePoly(c.shape);
    const int SS = 4;
    pool.parallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
            int hits = 0;
            for (int sy = 0; sy < SS; sy++) for (int sx = 0; sx < SS; sx++) {
                float u = (x - pad + (sx + 0.5f) / SS) / bw, v = (y - pad + (sy + 0.5f) / SS) / bh;
                bool in = false;
                const std::string& s = c.shape;
                if (s == "circle") in = (u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f) * ((float)bh * bh) / ((float)bh * bh) <= 0.25f;
                else if (s == "ring") { float d = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f)); in = d <= 0.5f && d >= 0.5f - std::max(0.04f, (float)(c.strokeWidth / std::max(1.0, c.shapeW)) * 0 + 0.08f); }
                else if (s == "line") in = u >= 0 && u <= 1 && std::fabs(v - 0.5f) <= 0.06f;
                else if (s == "bubble") {
                    in = roundBoxSD((u - 0.5f) * bw, (v - 0.38f) * bh, bw * 0.5f, bh * 0.38f, std::min(bw, bh) * 0.12f) <= 0;
                    if (!in) in = inPoly({{0.22f, 0.7f}, {0.4f, 0.7f}, {0.16f, 0.98f}}, u, v);
                } else if (s == "rect" || poly.empty()) in = roundBoxSD((u - 0.5f) * bw, (v - 0.5f) * bh, bw * 0.5f, bh * 0.5f, std::min(bw, bh) * 0.08f) <= 0;
                else in = inPoly(poly, u, v);
                hits += in;
            }
            cov[(size_t)y * W + x] = (uint8_t)(hits * 255 / (SS * SS));
        }
    });
    std::vector<uint8_t> st;
    if (sw > 0) dilate(cov, st, W, H, sw);
    Frame& f = te.f;
    f.w = W; f.h = H; f.px.assign((size_t)W * H, 0);
    auto over = [](float* d, const RGBA& col, float a) {
        float sa = a * col.a / 255.f;
        d[0] = col.r / 255.f * sa + d[0] * (1 - sa); d[1] = col.g / 255.f * sa + d[1] * (1 - sa);
        d[2] = col.b / 255.f * sa + d[2] * (1 - sa); d[3] = sa + d[3] * (1 - sa);
    };
    for (size_t i = 0; i < cov.size(); i++) {
        float d[4] = {0, 0, 0, 0};
        if (sw > 0 && st[i]) over(d, c.stroke, st[i] / 255.f);
        if (cov[i]) over(d, c.fill, cov[i] / 255.f);
        f.px[i] = ((uint32_t)(d[3] * 255 + 0.5f) << 24) | ((uint32_t)(d[0] * 255 + 0.5f) << 16) | ((uint32_t)(d[1] * 255 + 0.5f) << 8) | (uint32_t)(d[2] * 255 + 0.5f);
    }
    *nw = (int)std::lround(W / k); *nh = (int)std::lround(H / k);
    return &f;
}

// ---------------- layer blit ----------------
struct Blit {
    const Frame* src;
    double cx, cy, dw, dh, cosr, sinr;  // output px
    double u0, u1, v0, v1;              // source uv crop window
    double wl, wr, wt, wb;              // visible layer-uv window (wipes)
    float opacity;
    const Pipe* P;
    int shape = 0; float shapeP = 1;  // transition reveal shape (layer coordinates)
    // corner pin: hi maps an output pixel to layer uv (projective); mips = 1/2, 1/4... of src for minification
    bool persp = false;
    double hi[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    const std::vector<Frame>* mips = nullptr;
    float depthK = 0, lodRef = 0;  // depth blur: extra levels = depthK * (lod - lod at the nearest corner)
    // cut-out matte (alpha 0..255 over the whole source frame)
    const uint8_t* matte = nullptr;
    int mw = 0, mh = 0;
};

static inline void sampleBilinear(const Frame& f, float x, float y, float out[4]) {
    int w = f.w, h = f.h;
    x = std::clamp(x, 0.f, (float)(w - 1)); y = std::clamp(y, 0.f, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y;
    int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    float fx = x - x0, fy = y - y0;
    uint32_t a = f.px[(size_t)y0 * w + x0], b = f.px[(size_t)y0 * w + x1], c = f.px[(size_t)y1 * w + x0], d = f.px[(size_t)y1 * w + x1];
    float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
    for (int ch = 0; ch < 4; ch++) {
        int s = ch * 8;
        out[ch] = (((a >> s) & 255) * w00 + ((b >> s) & 255) * w10 + ((c >> s) & 255) * w01 + ((d >> s) & 255) * w11);
    }
}

static inline float smoothstep(float e0, float e1, float x) {
    float t = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3 - 2 * t);
}

static inline float maskCoverageCS(const Pipe& P, float a, float b, float dw, float dh, float cs, float sn) {
    // point in layer pixels relative to the mask centre, rotated into mask space
    float px = (a - P.mx) * dw, py = (b - P.my) * dh;
    float qx = px * cs + py * sn, qy = -px * sn + py * cs;
    float hw = std::max(0.5f, P.mw * dw * 0.5f), hh = std::max(0.5f, P.mh * dh * 0.5f);
    float fe = std::max(1.f, P.mfeather * std::min(dw, dh));
    float sd;
    if (P.mask == 1) sd = roundBoxSD(qx, qy, hw, hh, P.mround * std::min(hw, hh));
    else if (P.mask == 2) { float l = std::sqrt((qx / hw) * (qx / hw) + (qy / hh) * (qy / hh)); sd = (l - 1) * std::min(hw, hh); }
    else if (P.mask == 3) sd = qy;
    else sd = std::fabs(qy) - hh;
    float cov = 1 - smoothstep(-fe * 0.5f, fe * 0.5f, sd);
    return P.minv ? 1 - cov : cov;
}
static inline float maskCoverage(const Pipe& P, float a, float b, float dw, float dh) {
    return maskCoverageCS(P, a, b, dw, dh, std::cos(P.mrot), std::sin(P.mrot));
}

static inline float blendCh(int mode, float d, float s) {  // d,s in 0..1
    switch (mode) {
        case 1: return d * s;
        case 2: return 1 - (1 - d) * (1 - s);
        case 3: return d < 0.5f ? 2 * d * s : 1 - 2 * (1 - d) * (1 - s);
        case 4: return std::min(1.f, d + s);
        case 5: return std::max(d, s);
        case 6: return std::min(d, s);
        case 7: return (1 - 2 * s) * d * d + 2 * s * d;
        case 8: return std::fabs(d - s);
        default: return s;
    }
}

// colour grading of one unpremultiplied pixel (0..255); u,v = position in the layer (vignette)
static inline void colorPixel(const Pipe& P, float& r, float& g, float& bb, float a, float b) {
    const Lut3D* L3 = P.lut3.get();
    if (!P.cm.identity) {
        float r2 = P.cm.m[0][0] * r + P.cm.m[0][1] * g + P.cm.m[0][2] * bb + P.cm.off[0] * 255;
        float g2 = P.cm.m[1][0] * r + P.cm.m[1][1] * g + P.cm.m[1][2] * bb + P.cm.off[1] * 255;
        float b2 = P.cm.m[2][0] * r + P.cm.m[2][1] * g + P.cm.m[2][2] * bb + P.cm.off[2] * 255;
        r = std::clamp(r2, 0.f, 255.f); g = std::clamp(g2, 0.f, 255.f); bb = std::clamp(b2, 0.f, 255.f);
    }
    if (P.has1d) {
        auto L = [&](float v) { float k = std::clamp(v, 0.f, 255.f); int i = (int)k; float f = k - i; return P.lut1d[i] * (1 - f) + P.lut1d[std::min(i + 1, 255)] * f; };
        r = L(r); g = L(g); bb = L(bb);
    }
    if (L3) {
        int n = L3->n; float fr = r / 255 * (n - 1), fg = g / 255 * (n - 1), fb = bb / 255 * (n - 1);
        int ir = std::min((int)fr, n - 2), ig = std::min((int)fg, n - 2), ib = std::min((int)fb, n - 2);
        float tr = fr - ir, tg = fg - ig, tb = fb - ib;
        float res[3] = {0, 0, 0};
        for (int k = 0; k < 8; k++) {
            int dr = k & 1, dg = (k >> 1) & 1, db = (k >> 2) & 1;
            float w = (dr ? tr : 1 - tr) * (dg ? tg : 1 - tg) * (db ? tb : 1 - tb);
            size_t idx = (((size_t)(ib + db) * n + (ig + dg)) * n + (ir + dr)) * 3;  // .cube: red fastest
            res[0] += w * L3->rgb[idx]; res[1] += w * L3->rgb[idx + 1]; res[2] += w * L3->rgb[idx + 2];
        }
        float m = P.lutMix;
        r = r * (1 - m) + std::clamp(res[0], 0.f, 1.f) * 255 * m;
        g = g * (1 - m) + std::clamp(res[1], 0.f, 1.f) * 255 * m;
        bb = bb * (1 - m) + std::clamp(res[2], 0.f, 1.f) * 255 * m;
    }
    if (P.vignette != 0) {
        float rr = std::sqrt((a - 0.5f) * (a - 0.5f) + (b - 0.5f) * (b - 0.5f));
        float v = smoothstep(0.25f, 0.75f, rr) * P.vignette;
        if (v > 0) { r *= 1 - v; g *= 1 - v; bb *= 1 - v; }
        else { r += (255 - r) * -v; g += (255 - g) * -v; bb += (255 - bb) * -v; }
    }
}

// trilinear sample: level 0 = the frame itself, then the mip chain
static inline void sampleLod(const Frame& S, const std::vector<Frame>& mips, float su, float sv, float lod, float out[4]) {
    int nl = (int)mips.size();
    lod = std::min(lod, (float)nl);
    int l0 = (int)lod; float f = lod - l0;
    const Frame& A0 = l0 == 0 ? S : mips[l0 - 1];
    sampleBilinear(A0, su * A0.w - 0.5f, sv * A0.h - 0.5f, out);
    if (f > 0.01f && l0 < nl) {
        const Frame& A1 = mips[l0];
        float o2[4];
        sampleBilinear(A1, su * A1.w - 0.5f, sv * A1.h - 0.5f, o2);
        for (int c = 0; c < 4; c++) out[c] += (o2[c] - out[c]) * f;
    }
}
static void buildMips(const Frame& S, std::vector<Frame>& mips) {
    int n = 0;
    for (int w = S.w, h = S.h; std::min(w, h) >= 8 && n < 8; w = (w + 1) / 2, h = (h + 1) / 2) n++;
    mips.resize(std::max(0, n - 1));
    const Frame* prev = &S;
    for (auto& m : mips) {
        m.w = std::max(1, prev->w / 2); m.h = std::max(1, prev->h / 2);
        m.px.resize((size_t)m.w * m.h);
        for (int y = 0; y < m.h; y++) {
            const uint32_t* r0 = prev->px.data() + (size_t)std::min(prev->h - 1, y * 2) * prev->w;
            const uint32_t* r1 = prev->px.data() + (size_t)std::min(prev->h - 1, y * 2 + 1) * prev->w;
            for (int x = 0; x < m.w; x++) {
                int xa = std::min(prev->w - 1, x * 2), xb = std::min(prev->w - 1, x * 2 + 1);
                uint32_t a = r0[xa], b = r0[xb], c = r1[xa], d = r1[xb], o = 0;
                for (int s = 0; s < 32; s += 8) o |= ((((a >> s) & 255) + ((b >> s) & 255) + ((c >> s) & 255) + ((d >> s) & 255) + 2) >> 2) << s;
                m.px[(size_t)y * m.w + x] = o;
            }
        }
        prev = &m;
    }
}

// Projective map of the unit square (0,0)(1,0)(1,1)(0,1) onto quad P (Heckbert), returned inverted:
// output pixel -> layer uv. False for degenerate / self-intersecting quads.
static bool pinHomography(const double P[8], double hi[9]) {
    double x0 = P[0], y0 = P[1], x1 = P[2], y1 = P[3], x2 = P[4], y2 = P[5], x3 = P[6], y3 = P[7];
    double dx1 = x1 - x2, dx2 = x3 - x2, dx3 = x0 - x1 + x2 - x3, dy1 = y1 - y2, dy2 = y3 - y2, dy3 = y0 - y1 + y2 - y3;
    double den = dx1 * dy2 - dx2 * dy1;
    if (std::fabs(den) < 1e-9) return false;
    double g = (dx3 * dy2 - dx2 * dy3) / den, h = (dx1 * dy3 - dx3 * dy1) / den;
    double m[9] = {x1 - x0 + g * x1, x3 - x0 + h * x3, x0, y1 - y0 + g * y1, y3 - y0 + h * y3, y0, g, h, 1};
    // the quad must be convex with w > 0 inside: check the centre and the corners map consistently
    double inv[9] = {m[4] * m[8] - m[5] * m[7], m[2] * m[7] - m[1] * m[8], m[1] * m[5] - m[2] * m[4],
                     m[5] * m[6] - m[3] * m[8], m[0] * m[8] - m[2] * m[6], m[2] * m[3] - m[0] * m[5],
                     m[3] * m[7] - m[4] * m[6], m[1] * m[6] - m[0] * m[7], m[0] * m[4] - m[1] * m[3]};
    double det = m[0] * inv[0] + m[1] * inv[3] + m[2] * inv[6];
    if (std::fabs(det) < 1e-12) return false;
    for (int i = 0; i < 9; i++) hi[i] = inv[i] / det;
    // sign: w must be positive at the quad centre (else flip the whole matrix — same map)
    double cx = (x0 + x1 + x2 + x3) / 4, cy = (y0 + y1 + y2 + y3) / 4;
    if (hi[6] * cx + hi[7] * cy + hi[8] < 0) for (int i = 0; i < 9; i++) hi[i] = -hi[i];
    // every corner must also have w > 0 (a non-convex quad wraps through infinity)
    for (int i = 0; i < 4; i++) if (hi[6] * P[i * 2] + hi[7] * P[i * 2 + 1] + hi[8] <= 0) return false;
    return true;
}

static void blitRows(const Blit& B, Frame& out, int y0, int y1, int x0, int x1) {
    const Frame& S = *B.src;
    const Pipe& P = *B.P;
    float sw = (float)S.w, sh = (float)S.h;
    float idw = (float)(1.0 / B.dw), idh = (float)(1.0 / B.dh);
    float cr = (float)B.cosr, sr = (float)B.sinr;
    float du = (float)(B.u1 - B.u0), dv = (float)(B.v1 - B.v0);
    float wl = (float)B.wl, wr = (float)B.wr, wt = (float)B.wt, wb = (float)B.wb;
    float dwf = (float)B.dw, dhf = (float)B.dh;
    bool colorAny = P.any();
    const Lut3D* L3 = P.lut3.get();
    for (int y = y0; y < y1; y++) {
        uint32_t* row = out.px.data() + (size_t)y * out.w;
        float dy = y + 0.5f - (float)B.cy;
        for (int x = x0; x < x1; x++) {
            float a, b, ca, cb, lod = 0;
            if (!B.persp) {
                float dx = x + 0.5f - (float)B.cx;
                float lx = dx * cr + dy * sr, ly = -dx * sr + dy * cr;
                a = lx * idw + 0.5f; b = ly * idh + 0.5f;
                ca = std::min(a - wl, wr - a) * dwf + 0.5f;
                cb = std::min(b - wt, wb - b) * dhf + 0.5f;
            } else {
                // projective: uv = H^-1 * pixel; derivatives give the anti-aliased edge and the mip level
                float px = x + 0.5f, py = y + 0.5f;
                float wq = (float)(B.hi[6] * px + B.hi[7] * py + B.hi[8]);
                if (wq <= 1e-9f) continue;
                float iw = 1.f / wq;
                a = (float)(B.hi[0] * px + B.hi[1] * py + B.hi[2]) * iw;
                b = (float)(B.hi[3] * px + B.hi[4] * py + B.hi[5]) * iw;
                float dax = ((float)B.hi[0] - a * (float)B.hi[6]) * iw, day = ((float)B.hi[1] - a * (float)B.hi[7]) * iw;
                float dbx = ((float)B.hi[3] - b * (float)B.hi[6]) * iw, dby = ((float)B.hi[4] - b * (float)B.hi[7]) * iw;
                float la = std::sqrt(dax * dax + day * day), lb = std::sqrt(dbx * dbx + dby * dby);
                ca = std::min(a - wl, wr - a) / std::max(la, 1e-7f) + 0.5f;
                cb = std::min(b - wt, wb - b) / std::max(lb, 1e-7f) + 0.5f;
                if (B.mips) {
                    float fx = std::hypot(dax * sw * du, dbx * sh * dv), fy = std::hypot(day * sw * du, dby * sh * dv);
                    float l = std::log2(std::max({fx, fy, 1e-6f}));
                    lod = std::max(0.f, l + B.depthK * std::max(0.f, l - B.lodRef));
                }
            }
            if (ca <= 0 || cb <= 0) continue;
            float cov = std::min(ca, 1.f) * std::min(cb, 1.f);
            if (P.mask) { cov *= maskCoverage(P, a, b, dwf, dhf); if (cov <= 0.002f) continue; }
            if (B.shape) { cov *= transitionCoverage(B.shape, a, b, B.shapeP, dwf / dhf); if (cov <= 0.002f) continue; }
            float sa_ = P.flipH ? 1 - a : a, sb_ = P.flipV ? 1 - b : b;
            float s[4];
            float su = (float)(B.u0 + sa_ * du), sv = (float)(B.v0 + sb_ * dv);
            if (lod > 0.02f) sampleLod(S, *B.mips, su, sv, lod, s);
            else sampleBilinear(S, su * sw - 0.5f, sv * sh - 0.5f, s);
            if (B.matte) {  // cut-out: keep only the person
                float mx = std::clamp(su * B.mw - 0.5f, 0.f, (float)B.mw - 1.001f), my = std::clamp(sv * B.mh - 0.5f, 0.f, (float)B.mh - 1.001f);
                int ix = (int)mx, iy = (int)my; float fx = mx - ix, fy = my - iy;
                const uint8_t* m0 = B.matte + (size_t)iy * B.mw + ix; const uint8_t* m1 = m0 + B.mw;
                float m = ((m0[0] * (1 - fx) + m0[1] * fx) * (1 - fy) + (m1[0] * (1 - fx) + m1[1] * fx) * fy) / 255.f;
                if (m <= 0.004f) continue;
                for (int c = 0; c < 4; c++) s[c] *= m;
            }
            float sb = s[0], sg = s[1], srr = s[2], sa = s[3];
            if (sa <= 0.5f) continue;
            if (colorAny) {
                float inv = 255.f / sa;  // unpremultiply
                float r = srr * inv, g = sg * inv, bb = sb * inv;
                if (P.chroma) {
                    float rn = r / 255, gn = g / 255, bn = bb / 255;
                    float cbv = -0.1146f * rn - 0.3854f * gn + 0.5f * bn, crv = 0.5f * rn - 0.4542f * gn - 0.0458f * bn;
                    float dist = std::sqrt((cbv - P.keyCb) * (cbv - P.keyCb) + (crv - P.keyCr) * (crv - P.keyCr));
                    float k = smoothstep(P.sim, P.sim + P.smooth, dist);
                    sa *= k;
                    if (sa <= 0.5f) continue;
                    // spill suppression on the key channel
                    float* ch[3] = {&r, &g, &bb};
                    float o1 = *ch[(P.keyCh + 1) % 3], o2 = *ch[(P.keyCh + 2) % 3];
                    float lim = std::max(o1, o2);
                    if (*ch[P.keyCh] > lim) *ch[P.keyCh] -= (*ch[P.keyCh] - lim) * P.spill;
                }
                colorPixel(P, r, g, bb, a, b);
                float k = sa / 255.f;  // re-premultiply
                srr = r * k; sg = g * k; sb = bb * k;
            }
            float f = cov * B.opacity;
            uint32_t d = row[x];
            float db_ = (float)(d & 255), dg = (float)((d >> 8) & 255), dr = (float)((d >> 16) & 255), da = (float)(d >> 24);
            if (P.blend) {
                // blend unpremultiplied source colour with the destination, then mix by source alpha
                float ia = sa > 0 ? 1.f / sa : 0;
                float rs = srr * ia, gs = sg * ia, bs = sb * ia;
                float rB = blendCh(P.blend, dr / 255, rs) * 255, gB = blendCh(P.blend, dg / 255, gs) * 255, bB = blendCh(P.blend, db_ / 255, bs) * 255;
                float al = sa / 255.f * f;
                uint32_t orr = (uint32_t)std::min(255.f, dr + (rB - dr) * al + 0.5f);
                uint32_t og = (uint32_t)std::min(255.f, dg + (gB - dg) * al + 0.5f);
                uint32_t ob = (uint32_t)std::min(255.f, db_ + (bB - db_) * al + 0.5f);
                uint32_t oa = (uint32_t)std::min(255.f, da + (255 - da) * al + 0.5f);
                row[x] = (oa << 24) | (orr << 16) | (og << 8) | ob;
                continue;
            }
            float inv = 1.f - sa * f * (1.f / 255.f);
            uint32_t ob = (uint32_t)std::min(255.f, sb * f + db_ * inv + 0.5f);
            uint32_t og = (uint32_t)std::min(255.f, sg * f + dg * inv + 0.5f);
            uint32_t orr = (uint32_t)std::min(255.f, srr * f + dr * inv + 0.5f);
            uint32_t oa = (uint32_t)std::min(255.f, sa * f + da * inv + 0.5f);
            row[x] = (oa << 24) | (orr << 16) | (og << 8) | ob;
        }
    }
}

// ---------------- helpers: blur / sharpen / small copies ----------------
static void downscaleBox(const Frame& src, Frame& dst, int w) {
    w = std::max(4, std::min(w, src.w));
    int h = std::max(4, src.h * w / src.w);
    dst.w = w; dst.h = h; dst.px.resize((size_t)w * h);
    for (int y = 0; y < h; y++) {
        int sy0 = y * src.h / h, sy1 = std::max(sy0 + 1, (y + 1) * src.h / h);
        for (int x = 0; x < w; x++) {
            int sx0 = x * src.w / w, sx1 = std::max(sx0 + 1, (x + 1) * src.w / w);
            uint32_t acc[4] = {0, 0, 0, 0}; int n = 0;
            for (int yy = sy0; yy < sy1; yy += std::max(1, (sy1 - sy0) / 4))
                for (int xx = sx0; xx < sx1; xx += std::max(1, (sx1 - sx0) / 4)) {
                    uint32_t p = src.px[(size_t)yy * src.w + xx];
                    for (int c = 0; c < 4; c++) acc[c] += (p >> (c * 8)) & 255;
                    n++;
                }
            dst.px[(size_t)y * w + x] = (acc[0] / n) | ((acc[1] / n) << 8) | ((acc[2] / n) << 16) | ((acc[3] / n) << 24);
        }
    }
}
static void boxBlurFrame(Frame& f, int r, int passes = 3) {
    if (r <= 0) return;
    std::vector<uint32_t> tmp(f.px.size());
    auto pass = [&](const std::vector<uint32_t>& in, std::vector<uint32_t>& out, bool horiz) {
        int W = f.w, H = f.h, n = horiz ? W : H, lines = horiz ? H : W;
        for (int l = 0; l < lines; l++) {
            uint32_t acc[4] = {0, 0, 0, 0};
            auto at = [&](int i) -> uint32_t { i = std::clamp(i, 0, n - 1); return horiz ? in[(size_t)l * W + i] : in[(size_t)i * W + l]; };
            for (int i = -r; i <= r; i++) { uint32_t p = at(i); for (int c = 0; c < 4; c++) acc[c] += (p >> (c * 8)) & 255; }
            for (int i = 0; i < n; i++) {
                uint32_t v = 0;
                for (int c = 0; c < 4; c++) v |= (acc[c] / (2 * r + 1)) << (c * 8);
                if (horiz) out[(size_t)l * W + i] = v; else out[(size_t)i * W + l] = v;
                uint32_t pa = at(i + r + 1), pr = at(i - r);
                for (int c = 0; c < 4; c++) acc[c] += ((pa >> (c * 8)) & 255) - ((pr >> (c * 8)) & 255);
            }
        }
    };
    for (int k = 0; k < passes; k++) { pass(f.px, tmp, true); pass(tmp, f.px, false); }
}
static void sharpenFrame(const Frame& src, Frame& dst, float amount, ThreadPool& pool) {
    dst.w = src.w; dst.h = src.h; dst.px.resize(src.px.size());
    int W = src.w, H = src.h;
    pool.parallelFor(H, [&](int y) {
        for (int x = 0; x < W; x++) {
            uint32_t c = src.px[(size_t)y * W + x];
            if (x == 0 || y == 0 || x == W - 1 || y == H - 1) { dst.px[(size_t)y * W + x] = c; continue; }
            uint32_t v = c & 0xFF000000u;
            for (int ch = 0; ch < 3; ch++) {
                int s = ch * 8;
                int ctr = (c >> s) & 255;
                int sum = ((src.px[(size_t)(y - 1) * W + x] >> s) & 255) + ((src.px[(size_t)(y + 1) * W + x] >> s) & 255) +
                          ((src.px[(size_t)y * W + x - 1] >> s) & 255) + ((src.px[(size_t)y * W + x + 1] >> s) & 255);
                int val = (int)(ctr + amount * (ctr * 4 - sum) * 0.5f);
                v |= (uint32_t)std::clamp(val, 0, 255) << s;
            }
            dst.px[(size_t)y * W + x] = v;
        }
    });
}

// ---------------- effect layers (adjustment layers) ----------------
static inline float hash1(double x) { double s = std::sin(x * 12.9898 + 78.233) * 43758.5453; return (float)(s - std::floor(s)); }
static inline float noise1(double t) { double i = std::floor(t); float f = (float)(t - i); float a = hash1(i), b = hash1(i + 1); float u = f * f * (3 - 2 * f); return (a + (b - a) * u) * 2 - 1; }

static void sampleCanvas(const std::vector<uint32_t>& src, int W, int H, float x, float y, uint32_t& out) {
    x = std::clamp(x, 0.f, (float)W - 1.001f); y = std::clamp(y, 0.f, (float)H - 1.001f);
    int x0 = (int)x, y0 = (int)y; float fx = x - x0, fy = y - y0;
    uint32_t a = src[(size_t)y0 * W + x0], b = src[(size_t)y0 * W + x0 + 1], c = src[(size_t)(y0 + 1) * W + x0], d = src[(size_t)(y0 + 1) * W + x0 + 1];
    uint32_t v = 0;
    for (int ch = 0; ch < 4; ch++) {
        int s = ch * 8;
        float r = ((a >> s) & 255) * (1 - fx) * (1 - fy) + ((b >> s) & 255) * fx * (1 - fy) + ((c >> s) & 255) * (1 - fx) * fy + ((d >> s) & 255) * fx * fy;
        v |= (uint32_t)(r + 0.5f) << s;
    }
    out = v;
}

// Where timeline time T sits relative to the music: time since the last (selected) beat, the beat
// interval and the beat index. every: 1 each beat, 2/4 every 2nd/4th, 0.5 also on the off-beats.
static bool beatPhase(const Timeline& tl, double T, double every, double& since, double& interval, long long& idx) {
    const auto& B = tl.beats;
    if (B.empty()) return false;
    long long i = (long long)(std::upper_bound(B.begin(), B.end(), T) - B.begin()) - 1;
    double per = tl.beatPeriod > 0.05 ? tl.beatPeriod : 0.5;
    if (i < 0) { since = T - (B[0] - per * std::max(1.0, every)); interval = per * std::max(1.0, every); idx = -1; return since >= 0; }
    if (every >= 2) {
        long long k = (long long)every;
        long long j = i - (i % k);
        double next = j + k < (long long)B.size() ? B[(size_t)(j + k)] : B[(size_t)j] + per * k;
        since = T - B[(size_t)j]; interval = next - B[(size_t)j]; idx = j / k;
        return true;
    }
    double next = i + 1 < (long long)B.size() ? B[(size_t)i + 1] : B[(size_t)i] + per;
    since = T - B[(size_t)i]; interval = next - B[(size_t)i]; idx = i;
    if (every < 1) {  // off-beats too
        double half = interval / 2;
        idx = i * 2;
        if (since >= half) { since -= half; idx++; }
        interval = half;
    }
    return true;
}

// Effect with an area mask: run it on the whole frame, then keep the effect only inside the mask
// (canvas coordinates, same shapes and feathering as clip masks).
void Renderer::applyEffect(const Clip& c, double lt, double strength, Frame& out, const Timeline& tl, double T) {
    if (c.maskType.empty()) { applyEffectFull(c, lt, strength, out, tl, T); return; }
    Pipe M;
    M.mask = c.maskType == "rect" ? 1 : c.maskType == "circle" ? 2 : c.maskType == "line" ? 3 : c.maskType == "band" ? 4 : 0;
    if (!M.mask) { applyEffectFull(c, lt, strength, out, tl, T); return; }
    M.mx = (float)c.maskX; M.my = (float)c.maskY; M.mw = (float)c.maskW; M.mh = (float)c.maskH;
    M.mrot = (float)(c.maskRot * 3.14159265358979 / 180.0); M.mfeather = (float)c.maskFeather; M.mround = (float)c.maskRound; M.minv = c.maskInvert;
    fxKeep.w = out.w; fxKeep.h = out.h; fxKeep.px = out.px;  // reuses the buffer's capacity
    applyEffectFull(c, lt, strength, out, tl, T);
    int W = out.w, H = out.h;
    float fw = (float)W, fh = (float)H;
    float cs = std::cos(M.mrot), sn = std::sin(M.mrot);
    pool.parallelFor(H, [&](int y) {
        uint32_t* o = out.px.data() + (size_t)y * W;
        const uint32_t* k = fxKeep.px.data() + (size_t)y * W;
        float b = (y + 0.5f) / fh;
        for (int x = 0; x < W; x++) {
            float cov = maskCoverageCS(M, (x + 0.5f) / fw, b, fw, fh, cs, sn);
            if (cov >= 0.999f) continue;
            if (cov <= 0.001f) { o[x] = k[x]; continue; }
            uint32_t p = o[x], q = k[x], r = 0;
            for (int s = 0; s < 32; s += 8) {
                float v = ((q >> s) & 255) + (((p >> s) & 255) - (float)((q >> s) & 255)) * cov;
                r |= (uint32_t)std::clamp(v + 0.5f, 0.f, 255.f) << s;
            }
            o[x] = r;
        }
    });
}

void Renderer::applyEffectFull(const Clip& c, double lt, double strength, Frame& out, const Timeline& tl, double T) {
    int W = out.w, H = out.h;
    float I = (float)std::clamp(c.fxIntensity * strength, 0.0, 2.0);
    if (I <= 0.001f) return;
    // beat sync: env = 1 on the beat, decays within a fraction of the interval
    double bSince = 0, bInt = 0.5; long long bIdx = 0;
    bool beat = c.beatSync && c.effect != "filter" && beatPhase(tl, T, c.beatEvery, bSince, bInt, bIdx);
    float env = beat ? (float)std::exp(-bSince / std::max(0.04, 0.2 * std::min(bInt, 1.0))) : 1.f;
    if (c.effect == "filter") {  // filter / colour strip: grade everything below it, mixed by intensity
        Pipe P = buildPipe(c, fxDir, true);
        if (!P.any()) return;
        float mixA = std::min(1.f, I);
        pool.parallelFor(H, [&](int y) {
            uint32_t* row = out.px.data() + (size_t)y * W;
            for (int x = 0; x < W; x++) {
                uint32_t p = row[x];
                float al = (float)(p >> 24);
                if (al < 0.5f) continue;
                float inv = 255.f / al;
                float r0 = ((p >> 16) & 255) * inv, g0 = ((p >> 8) & 255) * inv, b0 = (p & 255) * inv;
                float r = r0, g = g0, bb = b0;
                colorPixel(P, r, g, bb, (x + 0.5f) / W, (y + 0.5f) / H);
                float k = al / 255.f;
                r = (r0 + (r - r0) * mixA) * k; g = (g0 + (g - g0) * mixA) * k; bb = (b0 + (bb - b0) * mixA) * k;
                row[x] = (p & 0xFF000000u) | ((uint32_t)std::clamp(r + 0.5f, 0.f, 255.f) << 16) | ((uint32_t)std::clamp(g + 0.5f, 0.f, 255.f) << 8) | (uint32_t)std::clamp(bb + 0.5f, 0.f, 255.f);
            }
        });
        return;
    }
    double t = lt * std::max(0.05, c.fxSpeed);
    const std::string& e = c.effect;
    fxTmp = out.px;  // copy of the current canvas
    auto transform = [&](float scale, float ox, float oy, float rot) {
        float cs = std::cos(rot), sn = std::sin(rot), cx = W / 2.f, cy = H / 2.f;
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                float dx = (x + 0.5f - cx - ox) / scale, dy = (y + 0.5f - cy - oy) / scale;
                float sx = dx * cs + dy * sn + cx - 0.5f, sy = -dx * sn + dy * cs + cy - 0.5f;
                sampleCanvas(fxTmp, W, H, sx, sy, out.px[(size_t)y * W + x]);
            }
        });
    };
    if (beat && (e == "blur" || e == "pixelate" || e == "invert" || e == "vhs" || e == "zoom_blur" || e == "motion_blur" || e == "swirl" ||
                 e == "fisheye" || e == "wave" || e == "whiteout")) { I *= env; if (I <= 0.01f) return; }
    if (beat && (e == "grain" || e == "vignette" || e == "light_leak" || e == "crt" || e == "old_film")) I *= 0.35f + 0.65f * env;
    // pixel helpers (premultiplied ARGB; colour channels kept <= alpha)
    auto pack = [](uint32_t a, float r, float g, float b) {
        float A = (float)a;
        return (a << 24) | ((uint32_t)std::clamp(r + 0.5f, 0.f, A) << 16) | ((uint32_t)std::clamp(g + 0.5f, 0.f, A) << 8) | (uint32_t)std::clamp(b + 0.5f, 0.f, A);
    };
    auto warp = [&](auto&& fn) {  // out(x,y) = canvas sampled at fn(x,y)
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                float sx, sy;
                fn((float)x + 0.5f, (float)y + 0.5f, sx, sy);
                sampleCanvas(fxTmp, W, H, sx - 0.5f, sy - 0.5f, out.px[(size_t)y * W + x]);
            }
        });
    };
    if (e == "shake") {
        float A = I * 0.03f * W * (beat ? 0.15f + 0.85f * env : 1.f);
        transform(1 + 0.07f * I, A * noise1(t * 9), A * noise1(t * 9 + 57), 0.03f * I * noise1(t * 7 + 13));
    } else if (e == "zoom_pulse") {
        double ph = t * 2 - std::floor(t * 2);
        float pulse = beat ? env : (float)std::max(0.0, 1 - ph * 3);
        if (beat && pulse < 0.01f) return;
        transform(1 + 0.12f * I * pulse * pulse, 0, 0, 0);
    } else if (e == "blur") {
        int target = std::max(8, (int)(W / (1 + I * 12)));
        Frame small, src; src.w = W; src.h = H; src.px.swap(fxTmp);
        downscaleBox(src, small, target);
        boxBlurFrame(small, std::max(1, (int)(I * 3)), 2);
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                float fx = (x + 0.5f) * small.w / W - 0.5f, fy = (y + 0.5f) * small.h / H - 0.5f;
                sampleCanvas(small.px, small.w, small.h, fx, fy, out.px[(size_t)y * W + x]);
            }
        });
        src.px.swap(fxTmp);
    } else if (e == "rgb_split" || e == "glitch" || e == "vhs") {
        float shift = (e == "vhs" ? 0.006f : 0.012f) * I * W * (beat && e == "rgb_split" ? 0.1f + 0.9f * env : 1.f);
        uint32_t seed = beat ? (uint32_t)(bIdx * 7 + (long long)std::floor(bSince / 0.04)) : (uint32_t)std::floor(t / 0.08);
        bool glitchOn = e != "glitch" || (beat ? env > 0.3f : hash1(seed * 1.7) < 0.35 + 0.5 * I);
        if (e == "glitch" && !glitchOn) return;
        std::vector<int> rowShift(H, 0);
        if (e == "glitch") {
            int bands = 3 + (int)(hash1(seed) * 6);
            for (int k = 0; k < bands; k++) {
                int y0 = (int)(hash1(seed * 3.1 + k) * H), h = (int)(hash1(seed * 5.3 + k) * H * 0.08) + 2;
                int sh = (int)((hash1(seed * 7.7 + k) * 2 - 1) * 0.08 * W * I);
                for (int y = y0; y < std::min(H, y0 + h); y++) rowShift[y] = sh;
            }
        }
        pool.parallelFor(H, [&](int y) {
            int rs = rowShift[y];
            float jit = e == "vhs" ? 2.f * I * noise1(y * 0.05 + t * 30) : 0.f;
            for (int x = 0; x < W; x++) {
                uint32_t pr, pg, pb;
                sampleCanvas(fxTmp, W, H, x - rs - shift + jit, (float)y, pr);
                sampleCanvas(fxTmp, W, H, x - rs + jit, (float)y, pg);
                sampleCanvas(fxTmp, W, H, x - rs + shift + jit, (float)y, pb);
                uint32_t v = (pg & 0xFF00FF00u) | (pr & 0x00FF0000u) | (pb & 0x000000FFu);
                if (e == "vhs") {
                    float dark = (y & 1) ? 1 - 0.18f * I : 1.f;
                    float n = (hash1(x * 0.37 + y * 1.13 + t * 91) - 0.5f) * 40 * I;
                    uint32_t o = v & 0xFF000000u;
                    for (int ch = 0; ch < 3; ch++) { float cv = ((v >> (ch * 8)) & 255) * dark + n; o |= (uint32_t)std::clamp(cv, 0.f, 255.f) << (ch * 8); }
                    v = o;
                }
                out.px[(size_t)y * W + x] = v;
            }
        });
    } else if (e == "flash") {
        double ph = t - std::floor(t);
        float a = beat ? (float)(I * std::pow(env, 1.5f)) : (float)(I * std::max(0.0, 1 - ph * 4));
        if (a <= 0) return;
        for (auto& p : out.px) {
            uint32_t o = p & 0xFF000000u;
            for (int ch = 0; ch < 3; ch++) { float v = ((p >> (ch * 8)) & 255); o |= (uint32_t)(v + (255 - v) * a) << (ch * 8); }
            p = o;
        }
    } else if (e == "pixelate") {
        int bs = std::max(2, (int)(I * 0.04f * W));
        pool.parallelFor((H + bs - 1) / bs, [&](int by) {
            for (int bx = 0; bx * bs < W; bx++) {
                int cx = std::min(W - 1, bx * bs + bs / 2), cy = std::min(H - 1, by * bs + bs / 2);
                uint32_t v = fxTmp[(size_t)cy * W + cx];
                for (int y = by * bs; y < std::min(H, (by + 1) * bs); y++) for (int x = bx * bs; x < std::min(W, (bx + 1) * bs); x++) out.px[(size_t)y * W + x] = v;
            }
        });
    } else if (e == "letterbox") {
        int bar = (int)(H * 0.12f * std::min(1.f, I) * 1.0f);
        for (int y = 0; y < bar; y++) { std::fill(out.px.begin() + (size_t)y * W, out.px.begin() + (size_t)(y + 1) * W, 0xFF000000u); std::fill(out.px.begin() + (size_t)(H - 1 - y) * W, out.px.begin() + (size_t)(H - y) * W, 0xFF000000u); }
    } else if (e == "invert") {
        float a = std::min(1.f, I);
        for (auto& p : out.px) {
            uint32_t o = p & 0xFF000000u;
            for (int ch = 0; ch < 3; ch++) { float v = ((p >> (ch * 8)) & 255); o |= (uint32_t)(v + (255 - 2 * v) * a) << (ch * 8); }
            p = o;
        }
    } else if (e == "grain") {
        uint32_t seed = (uint32_t)(t * 24);
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                uint32_t& p = out.px[(size_t)y * W + x];
                float n = (hash1(x * 0.731 + y * 1.379 + seed * 17.13) - 0.5f) * 60 * I;
                uint32_t o = p & 0xFF000000u;
                for (int ch = 0; ch < 3; ch++) o |= (uint32_t)std::clamp(((p >> (ch * 8)) & 255) + n, 0.f, 255.f) << (ch * 8);
                p = o;
            }
        });
    } else if (e == "vignette") {
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                float u = (x + 0.5f) / W - 0.5f, v = (y + 0.5f) / H - 0.5f;
                float k = 1 - smoothstep(0.25f, 0.75f, std::sqrt(u * u + v * v)) * std::min(1.f, I);
                uint32_t& p = out.px[(size_t)y * W + x];
                uint32_t o = p & 0xFF000000u;
                for (int ch = 0; ch < 3; ch++) o |= (uint32_t)(((p >> (ch * 8)) & 255) * k) << (ch * 8);
                p = o;
            }
        });
    } else if (e == "mirror") {
        for (int y = 0; y < H; y++) for (int x = W / 2; x < W; x++) out.px[(size_t)y * W + x] = fxTmp[(size_t)y * W + (W - 1 - x)];
    } else if (e == "whiteout") {  // towards white (flash transitions)
        float a = std::min(1.f, I);
        for (auto& p : out.px) {
            uint32_t al = p >> 24;
            float r = (float)((p >> 16) & 255), g = (float)((p >> 8) & 255), b = (float)(p & 255);
            p = pack(al, r + (al - r) * a, g + (al - g) * a, b + (al - b) * a);
        }
    } else if (e == "zoom_blur") {  // radial blur towards the centre
        const int N = 12;
        float k = 0.16f * I;
        float cx = W / 2.f, cy = H / 2.f;
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                float dx = x + 0.5f - cx, dy = y + 0.5f - cy, acc[4] = {0, 0, 0, 0};
                for (int i = 0; i < N; i++) {
                    float s = 1 - k * i / (N - 1);
                    uint32_t v;
                    sampleCanvas(fxTmp, W, H, cx + dx * s - 0.5f, cy + dy * s - 0.5f, v);
                    for (int ch = 0; ch < 4; ch++) acc[ch] += (float)((v >> (ch * 8)) & 255);
                }
                uint32_t o = 0;
                for (int ch = 0; ch < 4; ch++) o |= (uint32_t)(acc[ch] / N + 0.5f) << (ch * 8);
                out.px[(size_t)y * W + x] = o;
            }
        });
    } else if (e == "motion_blur") {  // horizontal smear (two box passes)
        int r = std::max(1, (int)(0.035f * W * I));
        pool.parallelFor(H, [&](int y) {
            std::vector<uint32_t> buf(W);
            auto box = [&](const uint32_t* src, uint32_t* dst) {
                uint32_t s[4] = {0, 0, 0, 0};
                auto at = [&](int x) { return src[std::clamp(x, 0, W - 1)]; };
                for (int x = -r; x <= r; x++) { uint32_t v = at(x); for (int ch = 0; ch < 4; ch++) s[ch] += (v >> (ch * 8)) & 255; }
                uint32_t n = 2 * r + 1;
                for (int x = 0; x < W; x++) {
                    uint32_t o = 0;
                    for (int ch = 0; ch < 4; ch++) o |= (s[ch] / n) << (ch * 8);
                    dst[x] = o;
                    uint32_t add = at(x + r + 1), sub = at(x - r);
                    for (int ch = 0; ch < 4; ch++) s[ch] += ((add >> (ch * 8)) & 255) - ((sub >> (ch * 8)) & 255);
                }
            };
            box(fxTmp.data() + (size_t)y * W, buf.data());
            box(buf.data(), out.px.data() + (size_t)y * W);
        });
    } else if (e == "wave") {
        float A = 0.018f * W * I;
        float ph = (float)(t * 3);
        warp([&](float x, float y, float& sx, float& sy) {
            sx = x + A * std::sin(y / H * 18.85f + ph);
            sy = y + A * 0.5f * std::sin(x / W * 12.57f + ph * 0.8f);
        });
    } else if (e == "fisheye") {
        float k = 0.5f * std::min(1.5f, I);
        float cx = W / 2.f, cy = H / 2.f, R = std::sqrt(cx * cx + cy * cy);
        warp([&](float x, float y, float& sx, float& sy) {
            float nx = (x - cx) / R, ny = (y - cy) / R, r2 = nx * nx + ny * ny;
            float f = 1 - k + k * r2;
            sx = cx + nx * f * R; sy = cy + ny * f * R;
        });
    } else if (e == "swirl") {
        float cx = W / 2.f, cy = H / 2.f, R = 0.75f * std::sqrt(cx * cx + cy * cy);
        float ang = I * 3.f * (1 + 0.15f * std::sin((float)t * 1.5f));
        warp([&](float x, float y, float& sx, float& sy) {
            float dx = x - cx, dy = y - cy, r = std::sqrt(dx * dx + dy * dy);
            if (r >= R) { sx = x; sy = y; return; }
            float f = 1 - r / R, a = ang * f * f, cs = std::cos(a), sn = std::sin(a);
            sx = cx + dx * cs - dy * sn; sy = cy + dx * sn + dy * cs;
        });
    } else if (e == "kaleido") {
        int n = 4 + 2 * (int)std::lround(std::min(2.f, I) * 2);
        float seg = 6.2831853f / n, rot = (float)t * 0.3f;
        float cx = W / 2.f, cy = H / 2.f;
        warp([&](float x, float y, float& sx, float& sy) {
            float dx = x - cx, dy = y - cy, r = std::sqrt(dx * dx + dy * dy);
            float a = std::atan2(dy, dx) + rot;
            a = a - seg * std::floor(a / seg);
            if (a > seg / 2) a = seg - a;
            sx = cx + r * std::cos(a); sy = cy + r * std::sin(a);
        });
    } else if (e == "grid") {  // the frame repeated 2x2 (3x3 when strong)
        int n = I > 0.9f ? 3 : 2;
        warp([&](float x, float y, float& sx, float& sy) {
            sx = std::fmod(x * n, (float)W); sy = std::fmod(y * n, (float)H);
        });
    } else if (e == "strobe") {
        bool dark;
        if (beat) dark = env < 0.5f;
        else { double ph = t * 6 - std::floor(t * 6); dark = ph >= 0.5; }
        if (!dark) return;
        float k = 1 - 0.85f * std::min(1.f, I);
        for (auto& p : out.px) p = pack(p >> 24, ((p >> 16) & 255) * k, ((p >> 8) & 255) * k, (p & 255) * k);
    } else if (e == "old_film") {  // sepia, flicker, grain, vignette and scratches
        float a = std::min(1.f, I);
        float flick = 1 + 0.07f * I * noise1(t * 14) + 0.04f * I * noise1(t * 37 + 5);
        uint32_t seed = (uint32_t)(t * 18);
        int nScr = (int)(hash1(seed * 2.3) * 3.99f * a);
        float scrX[4];
        for (int k = 0; k < nScr; k++) scrX[k] = hash1(seed * 4.1 + k * 9.7) * W;
        float scrW = std::max(1.f, W / 900.f);
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                uint32_t& p = out.px[(size_t)y * W + x];
                uint32_t al = p >> 24;
                float r = (float)((p >> 16) & 255), g = (float)((p >> 8) & 255), b = (float)(p & 255);
                float l = 0.299f * r + 0.587f * g + 0.114f * b;
                float sr = l * 1.07f + 12, sg = l * 0.93f + 4, sb = l * 0.72f;
                r += (sr - r) * a; g += (sg - g) * a; b += (sb - b) * a;
                float u = (x + 0.5f) / W - 0.5f, v = (y + 0.5f) / H - 0.5f;
                float k = flick * (1 - smoothstep(0.3f, 0.8f, std::sqrt(u * u + v * v)) * 0.6f * a);
                float n = (hash1(x * 0.731 + y * 1.379 + seed * 17.13) - 0.5f) * 36 * a;
                r = r * k + n; g = g * k + n; b = b * k + n;
                for (int s = 0; s < nScr; s++) if (std::fabs(x - scrX[s]) < scrW) { r = r * 0.5f + 110; g = g * 0.5f + 100; b = b * 0.5f + 85; }
                p = pack(al, r, g, b);
            }
        });
    } else if (e == "crt") {  // scanlines + RGB stripe mask
        float a = std::min(1.f, I);
        int pitch = std::max(2, H / 270);
        pool.parallelFor(H, [&](int y) {
            float line = (y % (pitch + 1)) == pitch ? 1 - 0.55f * a : 1.f;
            for (int x = 0; x < W; x++) {
                uint32_t& p = out.px[(size_t)y * W + x];
                int col = (x / std::max(1, pitch / 2 + 1)) % 3;
                float m[3] = {1 - 0.18f * a, 1 - 0.18f * a, 1 - 0.18f * a};
                m[col] = 1 + 0.12f * a;
                float u = (x + 0.5f) / W - 0.5f, v = (y + 0.5f) / H - 0.5f;
                float k = line * (1 - smoothstep(0.35f, 0.75f, std::sqrt(u * u + v * v)) * 0.5f * a);
                p = pack(p >> 24, ((p >> 16) & 255) * m[0] * k, ((p >> 8) & 255) * m[1] * k, (p & 255) * m[2] * k);
            }
        });
    } else if (e == "snow" || e == "rain") {
        bool snow = e == "snow";
        int N = (int)((snow ? 260 : 420) * std::min(2.f, I));
        float sc = W / 1280.f;
        for (int i = 0; i < N; i++) {
            float h1 = hash1(i * 1.37 + 0.5), h2 = hash1(i * 2.71 + 3.1), h3 = hash1(i * 5.13 + 7.7);
            if (snow) {
                float rad = (1.5f + 4.f * h3 * h3) * sc;
                float spd = 0.05f + 0.12f * h3;
                float fy = (float)(h2 + t * spd);
                float py = (fy - std::floor(fy)) * (H + 8 * rad) - 4 * rad;
                float px = h1 * W + std::sin((float)t * (0.8f + h2) + h1 * 40) * 0.015f * W;
                float al = 0.55f + 0.4f * h3;
                int x0 = std::max(0, (int)(px - rad - 1)), x1 = std::min(W - 1, (int)(px + rad + 1));
                int y0 = std::max(0, (int)(py - rad - 1)), y1 = std::min(H - 1, (int)(py + rad + 1));
                for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
                    float d = std::sqrt((x + 0.5f - px) * (x + 0.5f - px) + (y + 0.5f - py) * (y + 0.5f - py));
                    float cov = std::clamp(rad - d + 0.5f, 0.f, 1.f) * al;
                    if (cov <= 0) continue;
                    uint32_t& p = out.px[(size_t)y * W + x];
                    uint32_t A = p >> 24;
                    float r = (float)((p >> 16) & 255), g = (float)((p >> 8) & 255), b = (float)(p & 255);
                    p = pack(A, r + (A - r) * cov, g + (A - g) * cov, b + (A - b) * cov);
                }
            } else {
                float len = (0.03f + 0.04f * h3) * H, spd = 1.4f + 1.2f * h3;
                float fy = (float)(h2 + t * spd);
                float py = (fy - std::floor(fy)) * (H + len) - len;
                float px = h1 * (W + 0.2f * H) - 0.1f * H;
                float al = 0.3f + 0.35f * h3;
                int steps = (int)len;
                for (int s = 0; s < steps; s++) {
                    float f = (float)s / std::max(1, steps);
                    int x = (int)(px + 0.18f * len * f), y = (int)(py + len * f);
                    if (x < 0 || x >= W || y < 0 || y >= H) continue;
                    uint32_t& p = out.px[(size_t)y * W + x];
                    uint32_t A = p >> 24;
                    float cov = al * f;
                    float r = (float)((p >> 16) & 255), g = (float)((p >> 8) & 255), b = (float)(p & 255);
                    p = pack(A, r + (A * 0.85f - r) * cov, g + (A * 0.9f - g) * cov, b + (A - b) * cov);
                }
            }
        }
    } else if (e == "light_leak") {  // warm light drifting over the frame (screen blend)
        float a = std::min(1.5f, I) * 0.8f;
        float tt = (float)t;
        struct Blob { float x, y, r, cr, cg, cb; } bl[3] = {
            {0.15f + 0.25f * std::sin(tt * 0.45f), 0.2f + 0.2f * std::sin(tt * 0.31f + 1), 0.55f, 1.f, 0.55f, 0.15f},
            {0.85f + 0.2f * std::sin(tt * 0.37f + 2), 0.75f + 0.2f * std::sin(tt * 0.5f), 0.5f, 1.f, 0.25f, 0.45f},
            {0.5f + 0.4f * std::sin(tt * 0.23f + 4), 0.5f + 0.3f * std::sin(tt * 0.41f + 3), 0.35f, 1.f, 0.85f, 0.55f}};
        float asp = (float)W / H;
        pool.parallelFor(H, [&](int y) {
            float v = (y + 0.5f) / H;
            for (int x = 0; x < W; x++) {
                float u = (x + 0.5f) / W;
                float lr = 0, lg = 0, lb = 0;
                for (auto& B : bl) {
                    float dx = (u - B.x) * asp, dy = v - B.y, g = std::exp(-(dx * dx + dy * dy) / (B.r * B.r));
                    lr += B.cr * g; lg += B.cg * g; lb += B.cb * g;
                }
                uint32_t& p = out.px[(size_t)y * W + x];
                uint32_t A = p >> 24;
                float r = (float)((p >> 16) & 255), gg = (float)((p >> 8) & 255), b = (float)(p & 255);
                lr = std::min(1.f, lr * a); lg = std::min(1.f, lg * a); lb = std::min(1.f, lb * a);
                p = pack(A, r + (A - r) * lr, gg + (A - gg) * lg, b + (A - b) * lb);
            }
        });
    } else if (e == "sketch") {  // pencil drawing from the edges
        float a = std::min(1.f, I);
        auto lum = [&](int x, int y) {
            uint32_t p = fxTmp[(size_t)std::clamp(y, 0, H - 1) * W + std::clamp(x, 0, W - 1)];
            return 0.299f * ((p >> 16) & 255) + 0.587f * ((p >> 8) & 255) + 0.114f * (p & 255);
        };
        float gain = 2.2f + 2.f * I;
        pool.parallelFor(H, [&](int y) {
            for (int x = 0; x < W; x++) {
                float gx = lum(x + 1, y - 1) + 2 * lum(x + 1, y) + lum(x + 1, y + 1) - lum(x - 1, y - 1) - 2 * lum(x - 1, y) - lum(x - 1, y + 1);
                float gy = lum(x - 1, y + 1) + 2 * lum(x, y + 1) + lum(x + 1, y + 1) - lum(x - 1, y - 1) - 2 * lum(x, y - 1) - lum(x + 1, y - 1);
                float ed = std::min(1.f, std::sqrt(gx * gx + gy * gy) / 1020.f * gain);
                float pencil = 250 * (1 - ed) * (0.85f + 0.15f * lum(x, y) / 255);
                uint32_t& p = out.px[(size_t)y * W + x];
                uint32_t A = p >> 24;
                float r = (float)((p >> 16) & 255), g = (float)((p >> 8) & 255), b = (float)(p & 255);
                float pr = pencil * A / 255.f;
                p = pack(A, r + (pr - r) * a, g + (pr - g) * a, b + (pr * 0.97f - b) * a);
            }
        });
    } else if (e == "halftone") {  // comic-style colour dots
        int s = std::max(4, (int)(W * 0.006f * (1 + 2 * std::min(2.f, I))));
        pool.parallelFor((H + s - 1) / s, [&](int by) {
            for (int bx = 0; bx * s < W; bx++) {
                int cx = std::min(W - 1, bx * s + s / 2), cy = std::min(H - 1, by * s + s / 2);
                uint32_t v = fxTmp[(size_t)cy * W + cx];
                uint32_t A = v >> 24;
                float r = (float)((v >> 16) & 255), g = (float)((v >> 8) & 255), b = (float)(v & 255);
                float l = (0.299f * r + 0.587f * g + 0.114f * b) / std::max(1.f, (float)A);
                float rad = s * 0.5f * 1.25f * std::sqrt(std::clamp(l, 0.f, 1.f)) + 0.3f;
                for (int y = by * s; y < std::min(H, (by + 1) * s); y++) for (int x = bx * s; x < std::min(W, (bx + 1) * s); x++) {
                    float d = std::sqrt((x + 0.5f - cx - 0.5f) * (x + 0.5f - cx - 0.5f) + (y + 0.5f - cy - 0.5f) * (y + 0.5f - cy - 0.5f));
                    float cov = std::clamp(rad - d + 0.5f, 0.f, 1.f);
                    float k = 0.2f + 0.8f * cov;
                    float boost = 1.25f;
                    out.px[(size_t)y * W + x] = pack(A, r * k * boost, g * k * boost, b * k * boost);
                }
            }
        });
    }
}

// ---------------- frames from sources (reverse playback, sharpen) ----------------
const Frame* Renderer::sourceFrame(Source* src, const Clip& c, double srcTime) {
    if (c.type == ClipType::Image) return &src->img;
    const Frame* f = nullptr;
    if (c.reverse && !c.freeze) {
        // playing backwards: decode a short chunk forward once, then serve it in reverse
        double fps = src->fps > 1 ? src->fps : 30;
        int64_t k = (int64_t)std::floor(srcTime * fps);
        auto it = src->rev.find(k);
        if (it == src->rev.end()) {
            src->rev.clear();
            const int N = 12;
            for (int64_t j = std::max<int64_t>(0, k - N + 1); j <= k; j++) {
                const Frame* fr = src->vd->frameAt((j + 0.5) / fps);
                if (fr) src->rev[j] = *fr;
            }
            it = src->rev.find(k);
            if (it == src->rev.end()) { f = src->vd->frameAt(srcTime); }
        }
        if (!f && it != src->rev.end()) f = &it->second;
    } else f = src->vd->frameAt(srcTime);
    if (f && c.sharpen > 0.01) {
        sharpenFrame(*f, src->sharp, (float)c.sharpen, pool);
        f = &src->sharp;
    }
    return f;
}

void Renderer::render(const Project& p, const Timeline& tl, double t, Frame& out, int outW, int outH) {
    mediaInit();
    out.w = outW; out.h = outH;
    out.px.resize((size_t)outW * outH);
    const RGBA& bg = p.settings.background;
    uint32_t bgc = transparent ? 0u : ((uint32_t)bg.a << 24) | ((uint32_t)(bg.r * bg.a / 255) << 16) | ((uint32_t)(bg.g * bg.a / 255) << 8) | (uint32_t)(bg.b * bg.a / 255);
    std::fill(out.px.begin(), out.px.end(), bgc);
    fxDir = p.dir;
    double W = p.settings.width, H = p.settings.height;
    double kx = outW / W, ky = outH / H;
    Frame solid; solid.w = solid.h = 2; solid.px.resize(4);
    boxes.clear();

    for (const Layer& L : tl.visual) {
        if (t < L.start || t >= L.end) continue;
        const Clip& c = *L.clip;
        LayerState s = Timeline::eval(L, t);
        if (c.type == ClipType::Effect) {  // adjustment layer: process everything drawn so far
            applyEffect(c, t - c.start, s.opacity, out, tl, t);
            continue;
        }
        if (s.opacity <= 0.002 || s.scale <= 0 || (s.shape && s.shapeP <= 0)) continue;
        const Frame* f = nullptr;
        double nw = 0, nh = 0;
        std::string fit = c.fit;
        Source* srcp = nullptr;
        if (c.type == ClipType::Text) {
            if (c.text.empty() || s.reveal <= 0) continue;
            int iw, ih;
            f = textBitmap(p, c, kx, s.reveal, &iw, &ih);
            if (!f) continue;
            nw = iw; nh = ih; fit = "none";
        } else if (c.type == ClipType::Shape) {
            int iw, ih;
            f = shapeBitmap(c, kx, &iw, &ih);
            nw = iw; nh = ih; fit = "none";
        } else if (c.type == ClipType::Color) {
            uint32_t a = c.fill.a;
            uint32_t col = (a << 24) | ((c.fill.r * a / 255) << 16) | ((c.fill.g * a / 255) << 8) | (c.fill.b * a / 255);
            std::fill(solid.px.begin(), solid.px.end(), col);
            f = &solid; nw = W; nh = H; fit = "stretch";
        } else {
            srcp = getSource(p, c);
            if (!srcp) continue;
            f = sourceFrame(srcp, c, s.srcTime);
            if (!f || !f->valid()) continue;
            nw = srcp->nw > 0 ? srcp->nw : f->w; nh = srcp->nh > 0 ? srcp->nh : f->h;
        }
        double cl = std::clamp(c.cropL, 0.0, 0.95), cr = std::clamp(c.cropR, 0.0, 0.95);
        double ct = std::clamp(c.cropT, 0.0, 0.95), cb = std::clamp(c.cropB, 0.0, 0.95);
        if (cl + cr > 0.98) cr = 0.98 - cl;
        if (ct + cb > 0.98) cb = 0.98 - ct;
        double cw = nw * (1 - cl - cr), ch = nh * (1 - ct - cb);
        double sx = 1, sy = 1;
        if (fit == "cover" || fit == "fill") sx = sy = std::max(W / cw, H / ch);
        else if (fit == "stretch") { sx = W / cw; sy = H / ch; }
        else if (fit == "none") sx = sy = 1;
        else sx = sy = std::min(W / cw, H / ch);
        bool colorOps = !(c.type == ClipType::Text || c.type == ClipType::Color || c.type == ClipType::Shape);
        Pipe pipe = buildPipe(c, p.dir, colorOps);
        // cut-out: only frames analysed by `vedit cutout` are shown (an un-analysed copy would hide the sticker)
        const uint8_t* matte = nullptr;
        int mw = 0, mh = 0;
        if (c.cutout && srcp && c.type == ClipType::Video) {
            auto mi = loadMatte(p.mediaPath(c));
            int idx = mi ? mi->indexAt(s.srcTime) : -1;
            if (idx < 0) continue;
            if (mi != srcp->matte || idx != srcp->matteIdx) {
                if (!mi->frameAt(s.srcTime, srcp->matteBuf)) continue;
                srcp->matte = mi; srcp->matteIdx = idx;
            }
            matte = srcp->matteBuf.data(); mw = mi->w; mh = mi->h;
        }
        // background fill for this clip (blurred copy / colour) under it
        if (!c.bgFill.empty() && !c.pin.on && !c.cutout && (c.type == ClipType::Video || c.type == ClipType::Image)) {
            if (c.bgFill == "color") {
                uint32_t a = (uint32_t)(c.bgColor.a * s.opacity);
                uint32_t col = (a << 24) | ((c.bgColor.r * a / 255) << 16) | ((c.bgColor.g * a / 255) << 8) | (c.bgColor.b * a / 255);
                for (auto& px : out.px) {
                    float ia = 1 - a / 255.f;
                    uint32_t o = 0;
                    for (int chn = 0; chn < 4; chn++) o |= (uint32_t)(((col >> (chn * 8)) & 255) + ((px >> (chn * 8)) & 255) * ia) << (chn * 8);
                    px = o;
                }
            } else if (srcp) {
                downscaleBox(*f, srcp->bgSmall, 48 + (int)(64 * (1 - std::clamp(c.bgBlur, 0.0, 1.0))));
                boxBlurFrame(srcp->bgSmall, 1 + (int)(std::clamp(c.bgBlur, 0.0, 1.0) * 4), 2);
                Blit Bb;
                Bb.src = &srcp->bgSmall;
                double cover = std::max(W / cw, H / ch) * 1.05;
                Bb.dw = cw * cover * kx; Bb.dh = ch * cover * ky; Bb.cx = W / 2 * kx; Bb.cy = H / 2 * ky;
                Bb.cosr = 1; Bb.sinr = 0; Bb.u0 = cl; Bb.u1 = 1 - cr; Bb.v0 = ct; Bb.v1 = 1 - cb;
                Bb.wl = 0; Bb.wr = 1; Bb.wt = 0; Bb.wb = 1; Bb.opacity = (float)s.opacity;
                Bb.shape = s.shape; Bb.shapeP = (float)s.shapeP;
                Pipe bp = pipe; bp.mask = 0; bp.blend = 0; bp.chroma = false;
                Bb.P = &bp;
                pool.parallelFor(std::max(1, outH / 32), [&](int i) {
                    int a = i * 32, b2 = std::min(outH, a + 32);
                    blitRows(Bb, out, a, b2, 0, outW);
                });
            }
        }
        Blit B;
        B.src = f;
        B.dw = cw * sx * s.scale * kx; B.dh = ch * sy * s.scale * ky;
        B.cx = s.x * W * kx; B.cy = s.y * H * ky;
        double rad = s.rotation * 3.14159265358979 / 180.0;
        B.cosr = std::cos(rad); B.sinr = std::sin(rad);
        B.u0 = cl; B.u1 = 1 - cr; B.v0 = ct; B.v1 = 1 - cb;
        B.wl = s.wipeL; B.wr = s.wipeR; B.wt = s.wipeT; B.wb = s.wipeB;
        B.matte = matte; B.mw = mw; B.mh = mh;
        double bx0, bx1, by0, by1;  // output-pixel bounds of the layer
        if (c.pin.on) {
            double q[8];
            c.pin.at(std::clamp(t - c.start, 0.0, c.duration), q);
            double P[8];
            for (int i = 0; i < 4; i++) { P[i * 2] = q[i * 2] * W * kx; P[i * 2 + 1] = q[i * 2 + 1] * H * ky; }
            if (!pinHomography(P, B.hi)) continue;  // degenerate quad
            B.persp = true;
            auto len = [&](int i, int j) { return std::hypot(P[j * 2] - P[i * 2], P[j * 2 + 1] - P[i * 2 + 1]); };
            B.dw = (len(0, 1) + len(3, 2)) / 2; B.dh = (len(0, 3) + len(1, 2)) / 2;
            bx0 = std::min({P[0], P[2], P[4], P[6]}); bx1 = std::max({P[0], P[2], P[4], P[6]});
            by0 = std::min({P[1], P[3], P[5], P[7]}); by1 = std::max({P[1], P[3], P[5], P[7]});
            boxes[c.id] = {(bx0 + bx1) / 2, (by0 + by1) / 2, bx1 - bx0, by1 - by0, 0};
            buildMips(*f, pinMips);
            B.mips = &pinMips;
            B.depthK = (float)(4 * std::clamp(c.pin.depthBlur, 0.0, 1.0));
            {   // source-pixel footprint at the corners: the smallest one is the nearest part of the "floor"
                double du = B.u1 - B.u0, dv = B.v1 - B.v0, lmin = 1e9;
                for (int i = 0; i < 4; i++) {
                    double cx = P[i * 2] + (P[((i + 2) % 4) * 2] - P[i * 2]) * 0.02, cy = P[i * 2 + 1] + (P[((i + 2) % 4) * 2 + 1] - P[i * 2 + 1]) * 0.02;
                    double w = B.hi[6] * cx + B.hi[7] * cy + B.hi[8];
                    if (w <= 0) continue;
                    double a = (B.hi[0] * cx + B.hi[1] * cy + B.hi[2]) / w, b = (B.hi[3] * cx + B.hi[4] * cy + B.hi[5]) / w;
                    double dax = (B.hi[0] - a * B.hi[6]) / w, day = (B.hi[1] - a * B.hi[7]) / w, dbx = (B.hi[3] - b * B.hi[6]) / w, dby = (B.hi[4] - b * B.hi[7]) / w;
                    double fx = std::hypot(dax * f->w * du, dbx * f->h * dv), fy = std::hypot(day * f->w * du, dby * f->h * dv);
                    lmin = std::min(lmin, std::log2(std::max({fx, fy, 1e-6})));
                }
                B.lodRef = (float)(lmin < 1e8 ? lmin : 0);
            }
        } else {
            boxes[c.id] = {B.cx, B.cy, B.dw, B.dh, s.rotation};
            double hx = B.dw / 2, hy = B.dh / 2;
            double ex = std::fabs(hx * B.cosr) + std::fabs(hy * B.sinr), ey = std::fabs(hx * B.sinr) + std::fabs(hy * B.cosr);
            bx0 = B.cx - ex; bx1 = B.cx + ex; by0 = B.cy - ey; by1 = B.cy + ey;
        }
        if (B.wl >= B.wr || B.wt >= B.wb || B.dw < 0.5 || B.dh < 0.5) continue;
        B.opacity = (float)s.opacity;
        B.P = &pipe;
        B.shape = s.shape; B.shapeP = (float)s.shapeP;
        // clamp in double before converting: huge scales/offsets must not overflow int
        int x0 = (int)std::clamp(std::floor(bx0 - 1), 0.0, (double)outW), x1 = (int)std::clamp(std::ceil(bx1 + 1), 0.0, (double)outW);
        int y0 = (int)std::clamp(std::floor(by0 - 1), 0.0, (double)outH), y1 = (int)std::clamp(std::ceil(by1 + 1), 0.0, (double)outH);
        if (x0 >= x1 || y0 >= y1) continue;
        int rows = y1 - y0;
        int chunk = std::max(8, rows / (pool.size() * 4));
        int nChunks = (rows + chunk - 1) / chunk;
        pool.parallelFor(nChunks, [&](int i) {
            int a = y0 + i * chunk, b = std::min(y1, a + chunk);
            blitRows(B, out, a, b, x0, x1);
        });
    }
}

}  // namespace ve
