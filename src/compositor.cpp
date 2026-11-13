#include "compositor.hpp"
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
    std::atomic<int> next{0};
    int count = 0, active = 0;
    uint64_t gen = 0;
    bool quit = false;
};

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
                for (int i; (i = st->next.fetch_add(1)) < count;) (*fn)(i);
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
    {
        std::lock_guard<std::mutex> lk(st->m);
        st->fn = &fn; st->count = count; st->next = 0; st->gen++;
    }
    st->cv.notify_all();
    for (int i; (i = st->next.fetch_add(1)) < count;) fn(i);
    std::unique_lock<std::mutex> lk(st->m);
    st->doneCv.wait(lk, [&] { return st->active == 0 && st->next.load() >= count; });
}

// ---------------- sources ----------------
struct Renderer::Source {
    std::unique_ptr<VideoDecoder> vd;
    Frame img;
    int nw = 0, nh = 0;
    bool failed = false;
    double lastUse = 0;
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
            s->nw = mi.width; s->nh = mi.height;
            s->vd = std::make_unique<VideoDecoder>();
            if (!mi.hasVideo || !s->vd->open(path, maxW, maxH, decoderThreads)) s->failed = true;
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
    int strokePx = (int)std::lround(c.strokeWidth * k);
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
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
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

// ---------------- colour matrix ----------------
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
        if (f == "vintage") {  // blend 50% sepia, lift blacks
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) A[i][j] = 0.5f * A[i][j] + (i == j ? 0.5f : 0);
            mul(A, z); contrastM(0.88f);
            float o[3] = {0.03f, 0.02f, 0.0f}; float I[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; mul(I, o);
        } else mul(A, z);
    } else if (f == "warm") diag(1.08f, 1.0f, 0.86f);
    else if (f == "cool") diag(0.88f, 1.0f, 1.1f);
    else if (f == "vivid") { satM(1.35f); contrastM(1.08f); }
    else if (f == "fade") { contrastM(0.8f); satM(0.8f); }
    else if (f == "dramatic") { contrastM(1.3f); satM(0.7f); }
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

// ---------------- layer blit ----------------
struct Blit {
    const Frame* src;
    double cx, cy, dw, dh, cosr, sinr;  // output px
    double u0, u1, v0, v1;              // source uv crop window
    double wl, wr, wt, wb;              // visible layer-uv window (wipes)
    float opacity;
    ColorMat cm;
};

static inline uint32_t sampleBilinear(const Frame& f, float x, float y, float out[4]) {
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
    return 0;
}

static void blitRows(const Blit& B, Frame& out, int y0, int y1, int x0, int x1) {
    const Frame& S = *B.src;
    float sw = (float)S.w, sh = (float)S.h;
    float idw = (float)(1.0 / B.dw), idh = (float)(1.0 / B.dh);
    float cr = (float)B.cosr, sr = (float)B.sinr;
    float du = (float)(B.u1 - B.u0), dv = (float)(B.v1 - B.v0);
    float wl = (float)B.wl, wr = (float)B.wr, wt = (float)B.wt, wb = (float)B.wb;
    float dwf = (float)B.dw, dhf = (float)B.dh;
    bool fullWin = wl <= 0 && wr >= 1 && wt <= 0 && wb >= 1;
    for (int y = y0; y < y1; y++) {
        uint32_t* row = out.px.data() + (size_t)y * out.w;
        float dy = y + 0.5f - (float)B.cy;
        for (int x = x0; x < x1; x++) {
            float dx = x + 0.5f - (float)B.cx;
            float lx = dx * cr + dy * sr, ly = -dx * sr + dy * cr;
            float a = lx * idw + 0.5f, b = ly * idh + 0.5f;
            // edge coverage (anti-aliased borders) in output pixels
            float ca = std::min(a - wl, wr - a) * dwf + 0.5f;
            float cb = std::min(b - wt, wb - b) * dhf + 0.5f;
            if (ca <= 0 || cb <= 0) continue;
            float cov = std::min(ca, 1.f) * std::min(cb, 1.f);
            (void)fullWin;
            float s[4];
            sampleBilinear(S, (float)(B.u0 + a * du) * sw - 0.5f, (float)(B.v0 + b * dv) * sh - 0.5f, s);
            float f = cov * B.opacity;
            float sb = s[0], sg = s[1], srr = s[2], sa = s[3];
            if (!B.cm.identity) {
                float r = B.cm.m[0][0] * srr + B.cm.m[0][1] * sg + B.cm.m[0][2] * sb + B.cm.off[0] * sa;
                float g = B.cm.m[1][0] * srr + B.cm.m[1][1] * sg + B.cm.m[1][2] * sb + B.cm.off[1] * sa;
                float bb = B.cm.m[2][0] * srr + B.cm.m[2][1] * sg + B.cm.m[2][2] * sb + B.cm.off[2] * sa;
                srr = std::clamp(r, 0.f, sa); sg = std::clamp(g, 0.f, sa); sb = std::clamp(bb, 0.f, sa);
            }
            float inv = 1.f - sa * f * (1.f / 255.f);
            uint32_t d = row[x];
            float db = (float)(d & 255), dg = (float)((d >> 8) & 255), dr = (float)((d >> 16) & 255), da = (float)(d >> 24);
            uint32_t ob = (uint32_t)std::min(255.f, sb * f + db * inv + 0.5f);
            uint32_t og = (uint32_t)std::min(255.f, sg * f + dg * inv + 0.5f);
            uint32_t orr = (uint32_t)std::min(255.f, srr * f + dr * inv + 0.5f);
            uint32_t oa = (uint32_t)std::min(255.f, sa * f + da * inv + 0.5f);
            row[x] = (oa << 24) | (orr << 16) | (og << 8) | ob;
        }
    }
}

void Renderer::render(const Project& p, const Timeline& tl, double t, Frame& out, int outW, int outH) {
    mediaInit();
    out.w = outW; out.h = outH;
    out.px.resize((size_t)outW * outH);
    const RGBA& bg = p.settings.background;
    uint32_t bgc = ((uint32_t)bg.a << 24) | ((uint32_t)(bg.r * bg.a / 255) << 16) | ((uint32_t)(bg.g * bg.a / 255) << 8) | (uint32_t)(bg.b * bg.a / 255);
    std::fill(out.px.begin(), out.px.end(), bgc);
    double W = p.settings.width, H = p.settings.height;
    double kx = outW / W, ky = outH / H;
    Frame solid; solid.w = solid.h = 2; solid.px.resize(4);
    boxes.clear();

    for (const Layer& L : tl.visual) {
        if (t < L.start || t >= L.end) continue;
        const Clip& c = *L.clip;
        LayerState s = Timeline::eval(L, t);
        if (s.opacity <= 0.002 || s.scale <= 0) continue;
        const Frame* f = nullptr;
        double nw = 0, nh = 0;
        std::string fit = c.fit;
        if (c.type == ClipType::Text) {
            if (c.text.empty() || s.reveal <= 0) continue;
            int iw, ih;
            f = textBitmap(p, c, kx, s.reveal, &iw, &ih);
            nw = iw; nh = ih; fit = "none";
        } else if (c.type == ClipType::Color) {
            uint32_t a = c.fill.a;
            uint32_t col = (a << 24) | ((c.fill.r * a / 255) << 16) | ((c.fill.g * a / 255) << 8) | (c.fill.b * a / 255);
            std::fill(solid.px.begin(), solid.px.end(), col);
            f = &solid; nw = W; nh = H; fit = "stretch";
        } else {
            Source* src = getSource(p, c);
            if (!src) continue;
            if (c.type == ClipType::Image) f = &src->img;
            else f = src->vd->frameAt(s.srcTime);
            if (!f || !f->valid()) continue;
            nw = src->nw > 0 ? src->nw : f->w; nh = src->nh > 0 ? src->nh : f->h;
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
        Blit B;
        B.src = f;
        B.dw = cw * sx * s.scale * kx; B.dh = ch * sy * s.scale * ky;
        B.cx = s.x * W * kx; B.cy = s.y * H * ky;
        double rad = s.rotation * 3.14159265358979 / 180.0;
        B.cosr = std::cos(rad); B.sinr = std::sin(rad);
        B.u0 = cl; B.u1 = 1 - cr; B.v0 = ct; B.v1 = 1 - cb;
        B.wl = s.wipeL; B.wr = s.wipeR; B.wt = s.wipeT; B.wb = s.wipeB;
        boxes[c.id] = {B.cx, B.cy, B.dw, B.dh, s.rotation};
        if (B.wl >= B.wr || B.wt >= B.wb || B.dw < 0.5 || B.dh < 0.5) continue;
        B.opacity = (float)s.opacity;
        B.cm = (c.type == ClipType::Text || c.type == ClipType::Color) ? ColorMat{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {0, 0, 0}, true} : buildColor(c);
        // bounding box of rotated rect
        double hx = B.dw / 2, hy = B.dh / 2;
        double ex = std::fabs(hx * B.cosr) + std::fabs(hy * B.sinr), ey = std::fabs(hx * B.sinr) + std::fabs(hy * B.cosr);
        int x0 = std::max(0, (int)std::floor(B.cx - ex - 1)), x1 = std::min(outW, (int)std::ceil(B.cx + ex + 1));
        int y0 = std::max(0, (int)std::floor(B.cy - ey - 1)), y1 = std::min(outH, (int)std::ceil(B.cy + ey + 1));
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
