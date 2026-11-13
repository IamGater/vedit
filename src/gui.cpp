// VEdit Studio — native Win32/GDI editor UI (dark, CapCut-like). Low RAM: no GPU stack, preview decoded
// at preview resolution, decoders closed when idle. Immediate-mode drawing into one back buffer.
#include "export.hpp"
#include "audio.hpp"
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <thread>
#include <functional>
#include <algorithm>
#include <cmath>
#include <set>
#include <deque>

using namespace ve;

// ======================= theme =======================
namespace C {
const uint32_t bg = 0x0b0b0e, panel = 0x16161b, panel2 = 0x1e1e25, panel3 = 0x272730, panel4 = 0x32323d,
               border = 0x2a2a33, text = 0xececf1, text2 = 0xa0a0ab, text3 = 0x6c6c78, accent = 0x22d3ee,
               accentHi = 0x67e8f9, accentText = 0x04252b, danger = 0xff5c63, kf = 0xfbbf24,
               cVideo = 0x1f6f7a, cImage = 0x5a4796, cAudio = 0x23744a, cText = 0x9a5b1c, cColor = 0x4a4a58;
}
static COLORREF cref(uint32_t c) { return RGB((c >> 16) & 255, (c >> 8) & 255, c & 255); }
static uint32_t mix(uint32_t a, uint32_t b, float t) {
    auto ch = [&](int s) { return (uint32_t)(((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t + 0.5f) << s; };
    return ch(16) | ch(8) | ch(0);
}

// ======================= graphics =======================
struct Gfx {
    HDC dc = nullptr; HBITMAP bmp = nullptr; HGDIOBJ old = nullptr;
    uint32_t* px = nullptr; int w = 0, h = 0;
    RECT clip{};
    std::vector<RECT> stack;
    void resize(int W, int H) {
        W = std::max(W, 1); H = std::max(H, 1);
        if (W == w && H == h && dc) return;
        if (!dc) dc = CreateCompatibleDC(nullptr);
        if (bmp) { SelectObject(dc, old); DeleteObject(bmp); }
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
        old = SelectObject(dc, bmp);
        w = W; h = H; clip = {0, 0, w, h};
        SetBkMode(dc, TRANSPARENT);
    }
    void applyClip() { HRGN rg = CreateRectRgnIndirect(&clip); SelectClipRgn(dc, rg); DeleteObject(rg); }
    void push(RECT r) { stack.push_back(clip); IntersectRect(&clip, &clip, &r); applyClip(); }
    void pop() { clip = stack.back(); stack.pop_back(); applyClip(); }
    void reset() { stack.clear(); clip = {0, 0, w, h}; applyClip(); }
    static inline uint32_t bl(uint32_t d, uint32_t s, float a) {
        if (a >= 0.999f) return s;
        uint32_t ia = (uint32_t)(a * 256);
        uint32_t rb = ((s & 0xFF00FF) * ia + (d & 0xFF00FF) * (256 - ia)) >> 8;
        uint32_t g = ((s & 0x00FF00) * ia + (d & 0x00FF00) * (256 - ia)) >> 8;
        return (rb & 0xFF00FF) | (g & 0x00FF00);
    }
    void fill(RECT r, uint32_t c, float a = 1) {
        GdiFlush();
        RECT q; if (!IntersectRect(&q, &r, &clip)) return;
        for (int y = q.top; y < q.bottom; y++) {
            uint32_t* row = px + (size_t)y * w;
            if (a >= 0.999f) std::fill(row + q.left, row + q.right, c);
            else for (int x = q.left; x < q.right; x++) row[x] = bl(row[x], c, a);
        }
    }
    // anti-aliased rounded rect; ring>0 draws an outline of that thickness
    void round(RECT r, float rad, uint32_t c, float a = 1, float ring = 0) {
        GdiFlush();
        RECT q; if (!IntersectRect(&q, &r, &clip)) return;
        rad = std::min({rad, (r.right - r.left) / 2.f, (r.bottom - r.top) / 2.f});
        float L = (float)r.left, T = (float)r.top, R = (float)r.right, B = (float)r.bottom;
        auto cov = [&](float x, float y, float inset, float rr) {
            float l = L + inset, t = T + inset, ri = R - inset, b = B - inset;
            float dx = std::max({l + rr - x, 0.f, x - (ri - rr)});
            float dy = std::max({t + rr - y, 0.f, y - (b - rr)});
            if (rr <= 0) return std::clamp(std::min({x - l, ri - x, y - t, b - y}) + 0.5f, 0.f, 1.f);
            float d = (dx > 0 || dy > 0) ? std::sqrt(dx * dx + dy * dy) : 0;
            float edge = std::min({x - l, ri - x, y - t, b - y});
            float v = (dx > 0 && dy > 0) ? rr - d + 0.5f : edge + 0.5f;
            return std::clamp(v, 0.f, 1.f);
        };
        int irad = (int)std::ceil(rad) + 1;
        for (int y = q.top; y < q.bottom; y++) {
            uint32_t* row = px + (size_t)y * w;
            float fy = y + 0.5f;
            bool cornerRow = y < r.top + irad || y >= r.bottom - irad;
            for (int x = q.left; x < q.right; x++) {
                bool edgeCol = x < r.left + irad || x >= r.right - irad;
                if (!ring && !cornerRow && !edgeCol) {  // interior span fast path
                    int xe = std::min((int)q.right, (int)r.right - irad);
                    if (a >= 0.999f) std::fill(row + x, row + xe, c);
                    else for (int k = x; k < xe; k++) row[k] = bl(row[k], c, a);
                    x = xe - 1;
                    continue;
                }
                float fx = x + 0.5f;
                float v = cov(fx, fy, 0, rad);
                if (ring > 0) v -= cov(fx, fy, ring, std::max(0.f, rad - ring));
                if (v > 0.003f) row[x] = bl(row[x], c, v * a);
            }
        }
    }
    void text(RECT r, const std::wstring& t, HFONT f, uint32_t c, UINT fmt = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
        SelectObject(dc, f);
        SetTextColor(dc, cref(c));
        DrawTextW(dc, t.c_str(), (int)t.size(), &r, fmt | DT_NOPREFIX | ((fmt & DT_WORDBREAK) ? 0 : DT_END_ELLIPSIS));
    }
    int textW(const std::wstring& t, HFONT f) {
        SelectObject(dc, f);
        SIZE s; GetTextExtentPoint32W(dc, t.c_str(), (int)t.size(), &s);
        return s.cx;
    }
    void image(const Frame& f, int x0, int y0) {
        GdiFlush();
        RECT r{x0, y0, x0 + f.w, y0 + f.h}, q;
        if (!IntersectRect(&q, &r, &clip)) return;
        for (int y = q.top; y < q.bottom; y++)
            memcpy(px + (size_t)y * w + q.left, f.px.data() + (size_t)(y - y0) * f.w + (q.left - x0), (q.right - q.left) * 4);
    }
};

// ======================= icons (Segoe Fluent / MDL2) =======================
namespace I {
const wchar_t *play = L"", *pause = L"", *undo = L"", *redo = L"", *cut = L"", *del = L"",
              *add = L"", *video = L"", *photo = L"", *music = L"", *font = L"", *share = L"",
              *open = L"", *newdoc = L"", *zoomIn = L"", *zoomOut = L"", *vol = L"", *mute = L"",
              *eye = L"", *hide = L"", *copy = L"", *prev = L"", *next = L"", *close = L"",
              *fit = L"", *diamond = L"", *color = L"", *magic = L"", *settings = L"", *folder = L"";
}

// ======================= app state =======================
enum Region { RTop, RLeft, RRight, RCenter, RTimeline, ROverlay, RCount };
enum EvType { EvDown, EvDrag, EvUp, EvDbl };
struct MouseEv { EvType type; int x, y; bool ctrl, shift; };
struct Hit { RECT r; std::function<void(const MouseEv&)> fn; size_t id; HCURSOR cur; };

struct Snapshot { Project p; Timeline tl; };

struct Toast { std::wstring text; double until = 0; bool error = false; };

struct App {
    HWND hwnd = nullptr, edit = nullptr;
    float s = 1;
    Gfx g;
    HFONT fUI{}, fUIb{}, fSmall{}, fTitle{}, fIcon{}, fIconS{}, fIconL{}, fMono{}, fEdit{};
    HBRUSH editBrush{};
    int W = 0, H = 0;
    RECT rc[RCount]{};
    std::vector<Hit> hits[RCount];
    unsigned dirty = 0xFF;
    size_t hoverId = 0;
    std::function<void(const MouseEv&)> active;
    POINT mouse{};

    Project proj;
    std::string committed;
    std::vector<std::string> undo, redo;
    int64_t savedMTime = 0;
    std::string selId;
    double playhead = 0;
    bool playing = false;
    double pxPerSec = 60, scrollT = 0;
    int scrollY = 0, propScroll = 0, propContentH = 0, leftScroll = 0;
    int leftTab = 0;
    Toast toast;

    // rendering thread
    std::mutex snapMx; std::shared_ptr<Snapshot> snap;
    std::thread rthread; std::mutex rmx; std::condition_variable rcv;
    bool rWant = false, rQuit = false;
    int pvW = 0, pvH = 0;
    std::mutex fmx; Frame pending; double pendingT = 0; bool hasPending = false;
    std::map<std::string, Renderer::Box> pendingBoxes, boxes;
    Frame shown;
    // playback
    AudioOut audio; bool audioOk = false;
    double playStartT = 0, playStartClock = 0;
    std::atomic<double> audioPos{0};
    AudioMixer mixer;
    // export
    std::thread exThread; std::atomic<bool> exporting{false}, exCancel{false};
    std::atomic<double> exProg{0};
    std::string exResult; bool exDone = false, exOk = false;
    bool exportPanel = false;
    int exRes = 1080, exQuality = 1; std::string exFormat = "mp4";
    // timeline interaction
    struct Drag {
        int mode = 0;  // 1 move, 2 trimL, 3 trimR, 4 scrub, 5 media-drop, 6 preview-move, 7 preview-scale
        std::string id; double t0 = 0, origStart = 0, origIn = 0, origDur = 0; int mx = 0, my = 0;
        int targetRow = -1; bool newTrack = false; double ghostStart = 0; bool moved = false;
        std::string mediaPath; double ox = 0, oy = 0, oscale = 1, odist = 1;
    } drag;
    std::string editClipId;  // text clip currently bound to the edit box
    bool editSync = false;
} A;

static int S(float v) { return (int)std::lround(v * A.s); }
static size_t hid(const std::string& k) { return std::hash<std::string>()(k); }
static void invalidate(unsigned mask) { A.dirty |= mask; InvalidateRect(A.hwnd, nullptr, FALSE); }
static void toast(const std::wstring& t, bool err = false) { A.toast = {t, nowSec() + (err ? 4.0 : 2.5), err}; invalidate(1 << RCenter); SetTimer(A.hwnd, 3, 300, nullptr); }
static std::wstring W(const std::string& s) { return widen(s); }

// ---------- project state ----------
static void publishSnapshot() {
    auto sn = std::make_shared<Snapshot>();
    sn->p = A.proj;
    sn->tl = Timeline::build(sn->p);
    { std::lock_guard<std::mutex> lk(A.snapMx); A.snap = sn; }
}
static std::shared_ptr<Snapshot> getSnap() { std::lock_guard<std::mutex> lk(A.snapMx); return A.snap; }
static void requestRender() {
    { std::lock_guard<std::mutex> lk(A.rmx); A.rWant = true; }
    A.rcv.notify_one();
}
// live change (during drags): refresh preview, no undo entry yet
static void changed(unsigned mask = 0xFF) { publishSnapshot(); requestRender(); invalidate(mask); }
static void saveNow() {
    if (A.proj.path.empty()) return;
    if (A.proj.save()) A.savedMTime = fileMTime(A.proj.path);
}
// discrete edit finished: push undo, autosave
static void commit() {
    std::string j = A.proj.toJson().dump(0);
    if (j == A.committed) { changed(); return; }
    A.undo.push_back(A.committed);
    if (A.undo.size() > 300) A.undo.erase(A.undo.begin());
    A.redo.clear();
    A.committed = j;
    saveNow();
    changed();
}
static bool restore(const std::string& j) {
    Json js; std::string err;
    if (!Json::parse(j, js, &err)) return false;
    Project p; p.path = A.proj.path; p.dir = A.proj.dir;
    if (!p.fromJson(js, err)) return false;
    A.proj = std::move(p);
    if (!A.proj.findClip(A.selId)) A.selId.clear();
    A.committed = j;
    saveNow();
    changed();
    return true;
}
static void doUndo() { if (A.undo.empty()) return; A.redo.push_back(A.committed); std::string j = A.undo.back(); A.undo.pop_back(); restore(j); toast(L"Отменено"); }
static void doRedo() { if (A.redo.empty()) return; A.undo.push_back(A.committed); std::string j = A.redo.back(); A.redo.pop_back(); restore(j); toast(L"Повторено"); }

static std::string documentsDir() {
    PWSTR p = nullptr; std::string d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p))) { d = narrow(p); CoTaskMemFree(p); }
    if (d.empty()) d = tempDir();
    d += "\\VEdit";
    CreateDirectoryW(widen(d).c_str(), nullptr);
    return d;
}
static void updateTitle() {
    writeFileAtomic(documentsDir() + "/last-project.txt", A.proj.path);
    std::wstring t = L"VEdit Studio — " + W(fileName(A.proj.path));
    SetWindowTextW(A.hwnd, t.c_str());
}
static void loadProject(const std::string& path, bool isNew) {
    std::string err;
    Project p;
    if (isNew) {
        p.path = absPath(path); p.dir = dirOf(p.path);
        Track v; v.id = "V1"; p.tracks.push_back(v);
        Track a; a.id = "A1"; a.audio = true; p.tracks.push_back(a);
        p.save();
    } else if (!p.load(path, err)) { toast(L"Ошибка открытия: " + W(err), true); return; }
    A.proj = std::move(p);
    A.committed = A.proj.toJson().dump(0);
    A.undo.clear(); A.redo.clear();
    A.selId.clear(); A.playhead = 0; A.scrollT = 0; A.scrollY = 0;
    A.savedMTime = fileMTime(A.proj.path);
    updateTitle();
    changed();
}
static void newProject() {
    SYSTEMTIME st; GetLocalTime(&st);
    char b[64]; snprintf(b, sizeof b, "\\project-%04d%02d%02d-%02d%02d%02d.json", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    loadProject(documentsDir() + b, true);
}

// ---------- playback ----------
static double clockNow() {
    if (!A.playing) return A.playhead;
    double el = A.audioOk ? A.audio.playedSeconds() : nowSec() - A.playStartClock;
    return A.playStartT + el;
}
static void stopPlayback() {
    if (!A.playing) return;
    A.playhead = clockNow();
    A.playing = false;
    A.audio.stop();
    A.mixer.clear();
    requestRender();
    invalidate(0xFF);
}
static void startPlayback() {
    double dur = getSnap()->tl.duration;
    if (dur <= 0) return;
    if (A.playhead >= dur - 0.05) A.playhead = 0;
    A.playStartT = A.playhead;
    A.playStartClock = nowSec();
    A.audioPos = A.playhead;
    A.playing = true;
    int rate = A.proj.settings.sampleRate;
    A.audioOk = A.audio.start(rate, [rate](float* out, int n) {
        auto sn = getSnap();
        double t = A.audioPos.load();
        A.mixer.mix(sn->p, sn->tl, t, out, n, rate);
        A.audioPos = t + (double)n / rate;
    });
    requestRender();
    invalidate(0xFF);
}
static void togglePlay() { if (A.playing) stopPlayback(); else startPlayback(); }
static double frameSnap(double t) { double f = A.proj.settings.fps; return std::round(t * f) / f; }
static void seek(double t) {
    if (A.playing) stopPlayback();
    A.playhead = std::max(0.0, frameSnap(t));
    requestRender();
    invalidate((1 << RTimeline) | (1 << RCenter) | (1 << RRight));
}

static void renderLoop() {
    mediaInit();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    Renderer r(1280, 720, std::min(4, (int)std::thread::hardware_concurrency()));
    r.decoderThreads = 2;
    Frame buf;
    double lastTrim = nowSec();
    while (true) {
        int w, h; bool play;
        {
            std::unique_lock<std::mutex> lk(A.rmx);
            A.rcv.wait_for(lk, std::chrono::milliseconds(A.playing ? 1 : 2000), [] { return A.rQuit || A.rWant || A.playing; });
            if (A.rQuit) break;
            if (!A.rWant && !A.playing) { if (nowSec() - lastTrim > 3) { r.trimIdle(6); lastTrim = nowSec(); } continue; }
            A.rWant = false;
            w = A.pvW; h = A.pvH; play = A.playing;
        }
        if (w < 8 || h < 8) continue;
        auto sn = getSnap();
        if (!sn) continue;
        double t0 = nowSec();
        double t = play ? clockNow() : A.playhead;
        r.render(sn->p, sn->tl, t, buf, w, h);
        {
            std::lock_guard<std::mutex> lk(A.fmx);
            std::swap(buf, A.pending);
            A.pendingBoxes = r.boxes;
            A.pendingT = t; A.hasPending = true;
        }
        PostMessageW(A.hwnd, WM_APP + 1, 0, 0);
        if (nowSec() - lastTrim > 0.25) { r.trimIdle(play ? 0.6 : 8); lastTrim = nowSec(); }
        if (play) {
            double frame = 1.0 / std::min(60.0, sn->p.settings.fps);
            double left = frame - (nowSec() - t0);
            if (left > 0.002) Sleep((DWORD)(left * 1000));
        }
    }
}

// ======================= timeline thumbnails & waveforms (background worker) =======================
struct MediaCache {
    std::mutex m; std::condition_variable cv; std::thread th; bool quit = false;
    struct Req { std::string path; double t; int h; bool wave; };
    std::deque<Req> q;
    std::set<std::string> pending;
    std::map<std::string, std::pair<Frame, uint64_t>> thumbs;   // key -> frame, last use tick
    std::map<std::string, std::vector<float>> waves;            // path -> peaks @ 50/s
    uint64_t tick = 0;
    static std::string key(const std::string& p, double t, int h) { char b[48]; snprintf(b, sizeof b, "|%.2f|%d", t, h); return p + b; }

    const Frame* thumb(const std::string& path, double t, int h) {
        std::lock_guard<std::mutex> lk(m);
        std::string k = key(path, t, h);
        auto it = thumbs.find(k);
        if (it != thumbs.end()) { it->second.second = ++tick; return &it->second.first; }
        if (!pending.count(k) && q.size() < 400) { pending.insert(k); q.push_back({path, t, h, false}); cv.notify_one(); }
        return nullptr;
    }
    const std::vector<float>* wave(const std::string& path) {
        std::lock_guard<std::mutex> lk(m);
        auto it = waves.find(path);
        if (it != waves.end()) return &it->second;
        std::string k = path + "|wave";
        if (!pending.count(k)) { pending.insert(k); q.push_front({path, 0, 0, true}); cv.notify_one(); }
        return nullptr;
    }
    void run() {
        mediaInit();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::unique_ptr<VideoDecoder> dec; std::string decPath; int decH = 0;
        for (;;) {
            Req r;
            {
                std::unique_lock<std::mutex> lk(m);
                if (q.empty()) { dec.reset(); decPath.clear(); }  // release decoder RAM while idle
                cv.wait(lk, [&] { return quit || !q.empty(); });
                if (quit) return;
                // nearest-first for the current decoder: prefer same file to avoid reopening
                auto best = q.begin();
                for (auto it = q.begin(); it != q.end(); ++it) if (it->wave) { best = it; break; } else if (it->path == decPath) { best = it; break; }
                r = *best; q.erase(best);
            }
            if (r.wave) {
                std::vector<float> peaks;
                AudioDecoder ad;
                MediaInfo mi = probeMedia(r.path);
                if (mi.ok && mi.hasAudio && ad.open(r.path)) {
                    const int per = 50, chunk = 4800;
                    std::vector<float> buf(chunk * 2);
                    double rate = 48000;
                    int64_t total = (int64_t)(mi.duration * rate);
                    int spp = (int)(rate / per);
                    float pk = 0; int cnt = 0;
                    for (int64_t i = 0; i < total && !quit; i += chunk) {
                        int n = (int)std::min<int64_t>(chunk, total - i);
                        ad.read(i / rate, 1.0 / rate, buf.data(), n);
                        for (int k = 0; k < n; k++) {
                            pk = std::max(pk, std::max(std::fabs(buf[2 * k]), std::fabs(buf[2 * k + 1])));
                            if (++cnt == spp) { peaks.push_back(pk); pk = 0; cnt = 0; }
                        }
                    }
                }
                std::lock_guard<std::mutex> lk(m);
                waves[r.path] = std::move(peaks);
                pending.erase(r.path + "|wave");
            } else {
                Frame out;
                MediaInfo mi = probeMedia(r.path);
                if (mi.ok && mi.isImage) {
                    loadImage(r.path, r.h * 4, r.h, out);
                } else if (mi.ok && mi.hasVideo) {
                    if (decPath != r.path || decH != r.h) {
                        dec = std::make_unique<VideoDecoder>();
                        int w = std::max(2, r.h * mi.width / std::max(1, mi.height));
                        if (!dec->open(r.path, w, r.h, 1)) dec.reset();
                        decPath = r.path; decH = r.h;
                    }
                    if (dec) if (const Frame* f = dec->frameAt(r.t)) out = *f;
                }
                std::lock_guard<std::mutex> lk(m);
                std::string k = key(r.path, r.t, r.h);
                pending.erase(k);
                thumbs[k] = {std::move(out), ++tick};
                if (thumbs.size() > 260) {  // LRU trim: keep RAM to a few MB
                    std::vector<std::pair<uint64_t, std::string>> v;
                    for (auto& [kk, val] : thumbs) v.push_back({val.second, kk});
                    std::sort(v.begin(), v.end());
                    for (size_t i = 0; i < v.size() - 200; i++) thumbs.erase(v[i].second);
                }
            }
            PostMessageW(A.hwnd, WM_APP + 3, 0, 0);
        }
    }
    void start() { th = std::thread([this] { run(); }); }
    void stop() { { std::lock_guard<std::mutex> lk(m); quit = true; } cv.notify_all(); if (th.joinable()) th.join(); }
} MC;

static void drawClipMedia(const Clip& cl, RECT cr, int rowH, bool off) {
    if (A.playing) {}  // thumbnails are cached; drawing them is cheap
    std::string path = cl.src.empty() ? std::string() : A.proj.mediaPath(cl);
    if ((cl.type == ClipType::Video || cl.type == ClipType::Image) && rowH > S(40)) {
        int th = rowH - S(4);
        MediaInfo mi = probeMedia(path);
        if (!mi.ok || mi.height <= 0) return;
        int tw = std::max(S(20), th * mi.width / mi.height);
        double secPerTile = tw / A.pxPerSec;
        // quantise sample times so the cache stays stable while scrolling
        double q = secPerTile > 2 ? std::round(secPerTile) : secPerTile > 0.5 ? 0.5 : 0.25;
        RECT clip = A.g.clip;
        int xStart = std::max((int)cr.left, (int)clip.left) - (int)cr.left;
        int i0 = std::max(0, xStart / tw);
        for (int i = i0;; i++) {
            int x = cr.left + i * tw;
            if (x >= cr.right || x >= clip.right) break;
            double local = (i * tw + tw / 2.0) / A.pxPerSec;
            double t = cl.type == ClipType::Image ? 0 : cl.in + std::min(local, cl.duration) * cl.speed;
            t = std::round(t / q) * q;
            if (const Frame* f = MC.thumb(path, t, th)) if (f->valid()) A.g.image(*f, x, cr.top + S(2));
            if (cl.type == ClipType::Image && x + tw >= cr.right) break;
        }
        A.g.fill({cr.left, cr.top, cr.right, cr.top + S(24)}, 0x000000, 0.45f);
        if (off) A.g.fill(cr, C::panel, 0.55f);
    } else if (cl.type == ClipType::Audio || (cl.type == ClipType::Video && rowH <= S(40))) {
        const std::vector<float>* pk = MC.wave(path);
        if (!pk || pk->empty()) return;
        int mid = (cr.top + cr.bottom) / 2 + S(4), amp = (cr.bottom - cr.top) / 2 - S(6);
        uint32_t wc = mix(cl.type == ClipType::Audio ? C::cAudio : C::cVideo, 0xffffff, 0.35f);
        for (int x = std::max(cr.left, A.g.clip.left); x < std::min(cr.right, A.g.clip.right); x++) {
            double local = (x - cr.left) / A.pxPerSec;
            double t = cl.in + local * cl.speed;
            size_t k = (size_t)(t * 50);
            if (k >= pk->size()) break;
            double g = cl.mute ? 0 : std::min(1.0, cl.volume);
            int a = std::max(1, (int)((*pk)[k] * amp * std::sqrt(g) * 1.6));
            a = std::min(a, amp);
            A.g.fill({x, mid - a, x + 1, mid + a}, wc, 0.8f);
        }
    }
}

// ======================= widgets =======================
static void addHit(Region rg, RECT r, size_t id, std::function<void(const MouseEv&)> fn, HCURSOR cur = nullptr) {
    RECT q; if (!IntersectRect(&q, &r, &A.g.clip)) return;
    A.hits[rg].push_back({q, std::move(fn), id, cur});
}
static bool hovered(size_t id) { return A.hoverId == id; }
static bool inRect(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

// style: 0 = subtle, 1 = accent, 2 = ghost (no bg), 3 = selected chip
static void button(Region rg, RECT r, const std::wstring& label, const wchar_t* icon, int style, std::function<void()> fn, const std::string& key = {}) {
    size_t id = hid(std::to_string(rg) + "b" + (key.empty() ? narrow(label) + (icon ? narrow(icon) : "") : key));
    bool hv = hovered(id);
    uint32_t bgc = style == 1 ? (hv ? C::accentHi : C::accent) : style == 3 ? mix(C::panel3, C::accent, 0.22f) : style == 2 ? (hv ? C::panel3 : 0) : (hv ? C::panel4 : C::panel3);
    if (style != 2 || hv) A.g.round(r, (float)S(7), bgc);
    if (style == 3) A.g.round(r, (float)S(7), C::accent, 0.9f, (float)S(1.2f));
    uint32_t fg = style == 1 ? C::accentText : style == 3 ? C::accentHi : C::text;
    int cw = 0;
    int iw = icon ? S(16) : 0;
    int gap = icon && !label.empty() ? S(7) : 0;
    int tw = label.empty() ? 0 : A.g.textW(label, style == 1 ? A.fUIb : A.fUI);
    cw = iw + gap + tw;
    int x = (r.left + r.right - cw) / 2;
    if (icon) A.g.text({x, r.top, x + iw + S(2), r.bottom}, icon, A.fIcon, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (!label.empty()) A.g.text({x + iw + gap, r.top, r.right, r.bottom}, label, style == 1 ? A.fUIb : A.fUI, fg);
    addHit(rg, r, id, [fn](const MouseEv& e) { if (e.type == EvUp) fn(); });
}

static std::wstring fmtVal(double v, int mode) {
    wchar_t b[32];
    if (mode == 1) swprintf(b, 32, L"%d%%", (int)std::lround(v * 100));
    else if (mode == 2) swprintf(b, 32, L"%.1fs", v);
    else if (mode == 3) swprintf(b, 32, L"%d°", (int)std::lround(v));
    else if (mode == 4) swprintf(b, 32, L"%.2fx", v);
    else if (mode == 5) swprintf(b, 32, L"%+d", (int)std::lround(v * 100));
    else if (mode == 6) swprintf(b, 32, L"%+d", (int)std::lround((v - 0.5) * 100));
    else swprintf(b, 32, L"%d", (int)std::lround(v));
    return b;
}

// Slider row: label, value, track. set(v, final). kf: -1 none, 0 not keyed, 1 keyed (animated), 2 key at playhead
static void slider(Region rg, RECT r, const std::wstring& label, double v, double lo, double hi, int fmode, double def,
                   std::function<void(double, bool)> set, int kf = -1, std::function<void()> kfToggle = nullptr) {
    size_t id = hid(std::to_string(rg) + "s" + narrow(label));
    int kfW = kf >= 0 ? S(22) : 0;
    A.g.text({r.left, r.top, r.right - S(60) - kfW, r.top + S(18)}, label, A.fSmall, C::text2);
    A.g.text({r.left, r.top, r.right - kfW, r.top + S(18)}, fmtVal(v, fmode), A.fSmall, hovered(id) ? C::text : C::text2, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    if (kf >= 0) {
        RECT kr{r.right - S(18), r.top, r.right, r.top + S(18)};
        size_t kid = hid(std::to_string(rg) + "k" + narrow(label));
        uint32_t kc = kf == 2 ? C::kf : kf == 1 ? mix(C::kf, C::panel, 0.45f) : (hovered(kid) ? C::text2 : C::text3);
        A.g.text(kr, L"◆", A.fUI, kc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        addHit(rg, kr, kid, [kfToggle](const MouseEv& e) { if (e.type == EvUp && kfToggle) kfToggle(); });
    }
    RECT tr{r.left, r.top + S(24), r.right - kfW, r.top + S(28)};
    A.g.round(tr, (float)S(2), C::panel4);
    double f = std::clamp((v - lo) / (hi - lo), 0.0, 1.0);
    int fx = tr.left + (int)((tr.right - tr.left) * f);
    A.g.round({tr.left, tr.top, fx, tr.bottom}, (float)S(2), C::accent);
    int kr = hovered(id) ? S(7) : S(6);
    A.g.round({fx - kr, (tr.top + tr.bottom) / 2 - kr, fx + kr, (tr.top + tr.bottom) / 2 + kr}, (float)kr, 0xffffff);
    RECT hr{r.left - S(4), r.top + S(14), r.right - kfW + S(4), r.top + S(38)};
    int x0 = tr.left, x1 = tr.right;
    addHit(rg, hr, id, [=](const MouseEv& e) {
        if (e.type == EvDbl) { set(def, true); return; }
        double nf = std::clamp((double)(e.x - x0) / std::max(1, x1 - x0), 0.0, 1.0);
        double nv = lo + nf * (hi - lo);
        if (e.type == EvDown || e.type == EvDrag) set(nv, false);
        else if (e.type == EvUp) set(nv, true);
    }, LoadCursor(nullptr, IDC_HAND));
}

// chips; returns height used
static int chips(Region rg, int x, int y, int w, const std::vector<std::pair<std::string, std::wstring>>& opts,
                 const std::string& cur, std::function<void(const std::string&)> pick, const std::string& key) {
    int cx = x, cy = y, ch = S(26), gap = S(6);
    for (auto& [val, lab] : opts) {
        int cw = A.g.textW(lab, A.fUI) + S(20);
        if (cx + cw > x + w && cx > x) { cx = x; cy += ch + gap; }
        RECT r{cx, cy, cx + cw, cy + ch};
        std::string v = val;
        button(rg, r, lab, nullptr, val == cur ? 3 : 0, [pick, v] { pick(v); }, key + ":" + val);
        cx += cw + gap;
    }
    return cy + ch - y;
}

static const std::vector<uint32_t> SWATCHES = {0xffffff, 0x000000, 0xff3b30, 0xff9f0a, 0xffd60a, 0x34c759, 0x22d3ee, 0x0a84ff, 0xbf5af2, 0xff375f};
static int swatches(Region rg, int x, int y, int w, const RGBA& cur, bool allowNone, std::function<void(RGBA)> pick, const std::string& key) {
    int sz = S(22), gap = S(7), cx = x, cy = y;
    std::vector<int64_t> list;
    if (allowNone) list.push_back(-1);
    for (auto c : SWATCHES) list.push_back(c);
    for (auto c : list) {
        if (cx + sz > x + w) { cx = x; cy += sz + gap; }
        RECT r{cx, cy, cx + sz, cy + sz};
        bool sel = c < 0 ? cur.a == 0 : (cur.a > 0 && (((uint32_t)cur.r << 16) | ((uint32_t)cur.g << 8) | cur.b) == (uint32_t)c);
        size_t id = hid(key + std::to_string(c));
        if (c < 0) {
            A.g.round(r, sz / 2.f, C::panel4);
            A.g.text(r, I::close, A.fIconS, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else A.g.round(r, sz / 2.f, (uint32_t)c);
        if (sel || hovered(id)) A.g.round({r.left - S(3), r.top - S(3), r.right + S(3), r.bottom + S(3)}, sz / 2.f + S(3), sel ? C::accent : C::text3, 1, (float)S(1.6f));
        RGBA rc; if (c < 0) rc = {0, 0, 0, 0}; else rc = {uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c), 255};
        RGBA keep = cur;
        addHit(rg, r, id, [pick, rc, keep](const MouseEv& e) {
            if (e.type != EvUp) return;
            RGBA v = rc;
            if (v.a && keep.a && keep.a < 255) v.a = keep.a;  // keep translucency of backgrounds
            pick(v);
        });
        cx += sz + gap;
    }
    return cy + sz - y;
}

static void toggle(Region rg, RECT r, const std::wstring& label, bool on, std::function<void(bool)> set) {
    size_t id = hid(std::to_string(rg) + "t" + narrow(label));
    A.g.text({r.left, r.top, r.right - S(44), r.bottom}, label, A.fUI, C::text);
    RECT sw{r.right - S(36), (r.top + r.bottom) / 2 - S(10), r.right, (r.top + r.bottom) / 2 + S(10)};
    A.g.round(sw, (float)S(10), on ? C::accent : (hovered(id) ? C::panel4 : C::panel3));
    int kx = on ? sw.right - S(18) : sw.left + S(2);
    A.g.round({kx, sw.top + S(2), kx + S(16), sw.bottom - S(2)}, (float)S(8), on ? 0xffffff : C::text2);
    addHit(rg, r, id, [set, on](const MouseEv& e) { if (e.type == EvUp) set(!on); });
}

static void sectionTitle(int x, int& y, int w, const std::wstring& t) {
    y += S(6);
    A.g.text({x, y, x + w, y + S(20)}, t, A.fUIb, C::text);
    y += S(26);
}

// ======================= helpers on clips =======================
static Clip* sel() { return A.selId.empty() ? nullptr : A.proj.findClip(A.selId); }
static double localT(const Clip& c) { return std::clamp(A.playhead - c.start, 0.0, c.duration); }
static int keyIndex(const Anim& a, double t) {
    for (size_t i = 0; i < a.keys.size(); i++) if (std::fabs(a.keys[i].t - t) < 0.5 / 30) return (int)i;
    return -1;
}
static void animSet(Anim& a, double t, double v) {
    if (!a.animated()) { a.base = v; return; }
    int k = keyIndex(a, t);
    if (k >= 0) a.keys[k].v = v;
    else { a.keys.push_back({t, v, Ease::InOut}); std::sort(a.keys.begin(), a.keys.end(), [](const Key& x, const Key& y) { return x.t < y.t; }); }
}
static void animToggle(Anim& a, double t) {
    double v = a.at(t);
    int k = keyIndex(a, t);
    if (k >= 0) { a.keys.erase(a.keys.begin() + k); if (a.keys.empty()) a.base = v; }
    else { a.keys.push_back({t, v, Ease::InOut}); std::sort(a.keys.begin(), a.keys.end(), [](const Key& x, const Key& y) { return x.t < y.t; }); }
}
static int kfState(const Anim& a, double t) { return !a.animated() ? 0 : keyIndex(a, t) >= 0 ? 2 : 1; }
static std::wstring clipName(const Clip& c) {
    if (c.type == ClipType::Text) { std::wstring t = W(c.text); std::replace(t.begin(), t.end(), L'\n', L' '); return t.empty() ? L"Текст" : t; }
    if (c.type == ClipType::Color) return L"Цвет";
    return W(fileName(c.src));
}
static uint32_t clipColor(const Clip& c) {
    switch (c.type) { case ClipType::Image: return C::cImage; case ClipType::Audio: return C::cAudio; case ClipType::Text: return C::cText; case ClipType::Color: return C::cColor; default: return C::cVideo; }
}
static const wchar_t* clipIcon(ClipType t) {
    switch (t) { case ClipType::Image: return I::photo; case ClipType::Audio: return I::music; case ClipType::Text: return I::font; case ClipType::Color: return I::color; default: return I::video; }
}

// ======================= actions =======================
static void addMediaAt(const std::string& path, const std::string& trackId, double start) {
    std::string err;
    std::string id = ops::addMedia(A.proj, path, trackId, start, 0, 0, err);
    if (id.empty()) {
        // overlap: fall back to a new track on top / append
        if (start >= 0) id = ops::addMedia(A.proj, path, A.proj.newTrackId(guessTypeFromPath(path) == ClipType::Audio), start, 0, 0, err);
        if (id.empty()) { toast(W(err), true); return; }
    }
    A.selId = id;
    commit();
}
static void importDialog() {
    std::vector<wchar_t> buf(32768, 0);
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd;
    of.lpstrFilter = L"Медиа\0*.mp4;*.mov;*.mkv;*.avi;*.wmv;*.m4v;*.webm;*.mp3;*.wav;*.m4a;*.aac;*.flac;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.webp;*.tif;*.tiff\0Все файлы\0*.*\0";
    of.lpstrFile = buf.data(); of.nMaxFile = (DWORD)buf.size();
    of.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST;
    if (!GetOpenFileNameW(&of)) return;
    std::wstring dir = buf.data();
    std::vector<std::string> files;
    const wchar_t* p = buf.data() + dir.size() + 1;
    if (!*p) files.push_back(narrow(dir));
    else for (; *p; p += wcslen(p) + 1) files.push_back(narrow(dir + L"\\" + p));
    int bad = 0;
    for (auto& f : files) {
        MediaInfo mi = probeMedia(f);
        if (!mi.ok) { bad++; continue; }
        A.proj.addToBin(f);
    }
    if (bad) toast(L"Не удалось открыть файлов: " + std::to_wstring(bad) + L" (используйте MP4/MOV/MP3/WAV/PNG/JPG)", true);
    A.leftTab = 0;
    commit();
}
static void openDialog() {
    wchar_t buf[MAX_PATH] = {0};
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd; of.lpstrFilter = L"Проект VEdit (*.json)\0*.json\0"; of.lpstrFile = buf; of.nMaxFile = MAX_PATH;
    of.Flags = OFN_FILEMUSTEXIST;
    if (GetOpenFileNameW(&of)) { stopPlayback(); loadProject(narrow(buf), false); }
}
static void splitAtPlayhead() {
    std::string err, nid;
    Clip* c = sel();
    std::string id;
    if (c && A.playhead > c->start && A.playhead < c->end()) id = c->id;
    else {  // first clip under playhead on the main visual track, then any track
        for (auto& t : A.proj.tracks) {
            for (auto& x : t.clips) if (A.playhead > x.start + 0.01 && A.playhead < x.end() - 0.01) { id = x.id; break; }
            if (!id.empty()) break;
        }
    }
    if (id.empty()) { toast(L"Под курсором нет клипа", true); return; }
    if (!ops::split(A.proj, id, A.playhead, &nid, err)) { toast(W(err), true); return; }
    A.selId = nid;
    commit();
}
static void deleteSelected(bool ripple) {
    if (A.selId.empty()) return;
    std::string err;
    ops::remove(A.proj, A.selId, ripple, err);
    A.selId.clear();
    commit();
}
static void duplicateSelected() {
    Clip* c = sel();
    if (!c) return;
    int ti; A.proj.findClip(c->id, &ti);
    Clip d = *c;
    d.id = A.proj.newClipId();
    d.start = c->end();
    d.transition = {};
    Track& t = A.proj.tracks[ti];
    for (auto& x : t.clips) if (x.start >= d.start - 1e-6) x.start += d.duration;  // ripple
    t.clips.push_back(d);
    A.proj.sortClips();
    A.selId = d.id;
    commit();
}
static void addTextPreset(int k) {
    std::string err;
    double start = A.playhead;
    std::string id = ops::addText(A.proj, k == 0 ? "Заголовок" : k == 1 ? "Подзаголовок" : k == 2 ? "Нижняя треть" : k == 3 ? "Субтитры к видео" : k == 4 ? "НЕОН" : "Печатная машинка", "", start, 3, err);
    if (id.empty()) { toast(W(err), true); return; }
    Json f = Json::object();
    switch (k) {
        case 0: f["size"] = 130; f["y"] = 0.5; f["anim_in"] = "pop"; f["anim_out"] = "fade"; f["shadow"] = true; break;
        case 1: f["size"] = 64; f["y"] = 0.62; f["bold"] = false; f["anim_in"] = "slide_up"; f["anim_out"] = "fade"; break;
        case 2: f["size"] = 52; f["y"] = 0.84; f["bg"] = "#000000b3"; f["anim_in"] = "slide_right"; f["anim_out"] = "fade"; break;
        case 3: f["size"] = 56; f["y"] = 0.9; f["stroke"] = "#000000"; f["stroke_width"] = 5; break;
        case 4: f["size"] = 120; f["y"] = 0.5; f["color"] = "#22d3ee"; f["stroke"] = "#0e3a44"; f["stroke_width"] = 6; f["shadow"] = true; f["anim_in"] = "zoom_out"; f["font"] = "Impact"; f["bold"] = false; break;
        default: f["size"] = 70; f["y"] = 0.5; f["font"] = "Consolas"; f["anim_in"] = Json::object(); f["anim_in"]["type"] = "typewriter"; f["anim_in"]["duration"] = 1.5; break;
    }
    ops::patch(A.proj, id, f, err);
    A.selId = id;
    commit();
    if (A.edit) { SetFocus(A.edit); SendMessageW(A.edit, EM_SETSEL, 0, -1); }
}

// ======================= export =======================
static void startExport() {
    std::wstring ext = W(A.exFormat);
    wchar_t buf[MAX_PATH];
    std::wstring base = W(fileName(A.proj.path));
    size_t dot = base.rfind(L'.'); if (dot != std::wstring::npos) base = base.substr(0, dot);
    wcsncpy(buf, (base + L"." + ext).c_str(), MAX_PATH);
    std::wstring filter = A.exFormat == "mp4" ? L"MP4\0*.mp4\0" : A.exFormat == "webm" ? L"WebM\0*.webm\0" : A.exFormat == "gif" ? L"GIF\0*.gif\0" : L"MP3\0*.mp3\0";
    filter += std::wstring(L"\0", 1);
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd; of.lpstrFilter = filter.c_str(); of.lpstrFile = buf; of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = ext.c_str(); of.Flags = OFN_OVERWRITEPROMPT;
    if (!GetSaveFileNameW(&of)) return;
    stopPlayback();
    ExportOptions o;
    o.out = narrow(buf);
    int ph = A.proj.settings.height, pw = A.proj.settings.width;
    int shortSide = std::min(pw, ph);
    if (A.exRes > 0 && A.exRes != shortSide) {
        double k = (double)A.exRes / shortSide;
        o.width = ((int)std::lround(pw * k)) & ~1;
        o.height = ((int)std::lround(ph * k)) & ~1;
    }
    o.crf = A.exQuality == 0 ? 24 : A.exQuality == 1 ? 20 : 16;
    o.preset = A.exQuality == 2 ? "slow" : A.exQuality == 0 ? "veryfast" : "medium";
    if (A.exThread.joinable()) A.exThread.join();
    A.exporting = true; A.exCancel = false; A.exProg = 0; A.exDone = false;
    auto sn = getSnap();
    A.exThread = std::thread([o, sn] {
        mediaInit();
        std::string err;
        bool ok = exportProject(sn->p, o, [](double f) { A.exProg = f; PostMessageW(A.hwnd, WM_APP + 2, 0, 0); return !A.exCancel.load(); }, err);
        A.exOk = ok;
        A.exResult = ok ? o.out : err;
        A.exDone = true;
        A.exporting = false;
        PostMessageW(A.hwnd, WM_APP + 2, 1, 0);
    });
    invalidate(0xFF);
}

// ======================= drawing: regions =======================
static void layout() {
    int w = A.W, h = A.H;
    int topH = S(52);
    int tlH = std::clamp((int)(h * 0.42), S(230), std::max(S(230), h - S(330)));
    int leftW = S(268), rightW = S(304);
    A.rc[RTop] = {0, 0, w, topH};
    A.rc[RLeft] = {0, topH, leftW, h - tlH};
    A.rc[RRight] = {w - rightW, topH, w, h - tlH};
    A.rc[RCenter] = {leftW, topH, w - rightW, h - tlH};
    A.rc[RTimeline] = {0, h - tlH, w, h};
    A.rc[ROverlay] = {0, 0, w, h};
}
static RECT card(Region r) {
    RECT c = A.rc[r];
    int m = S(4);
    c.left += r == RLeft || r == RTimeline ? S(8) : m; c.right -= r == RRight || r == RTimeline ? S(8) : m;
    c.top += r == RTop ? 0 : m; c.bottom -= r == RTimeline ? S(8) : m;
    return c;
}

static void drawTop() {
    RECT r = A.rc[RTop];
    A.g.fill(r, C::bg);
    // logo
    int x = S(16), cy = (r.top + r.bottom) / 2;
    A.g.round({x, cy - S(13), x + S(26), cy + S(13)}, (float)S(8), C::accent);
    A.g.text({x, cy - S(13), x + S(26), cy + S(13)}, I::play, A.fIconS, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    A.g.text({x + S(34), r.top, x + S(130), r.bottom}, L"VEdit", A.fTitle, C::text);
    x += S(104);
    button(RTop, {x, cy - S(16), x + S(32), cy + S(16)}, L"", I::newdoc, 2, [] { stopPlayback(); newProject(); }, "new");
    x += S(36);
    button(RTop, {x, cy - S(16), x + S(32), cy + S(16)}, L"", I::open, 2, [] { openDialog(); }, "open");
    x += S(44);
    std::wstring name = W(fileName(A.proj.path));
    A.g.text({x, r.top, A.W / 2 + S(150), r.bottom}, name, A.fUI, C::text2);
    int rx = A.W - S(16);
    RECT ex{rx - S(124), cy - S(17), rx, cy + S(17)};
    button(RTop, ex, L"Экспорт", I::share, 1, [] { A.exportPanel = true; invalidate(0xFF); }, "export");
    rx = ex.left - S(14);
    button(RTop, {rx - S(34), cy - S(16), rx, cy + S(16)}, L"", I::redo, 2, [] { doRedo(); }, "redo");
    rx -= S(38);
    button(RTop, {rx - S(34), cy - S(16), rx, cy + S(16)}, L"", I::undo, 2, [] { doUndo(); }, "undo");
}

void dropMediaOnTimeline(const std::string& path, int mx, int my);
static void drawLeft() {
    A.g.fill(A.rc[RLeft], C::bg);
    RECT c = card(RLeft);
    A.g.round(c, (float)S(12), C::panel);
    int x = c.left + S(12), w = c.right - c.left - S(24), y = c.top + S(12);
    // tabs
    const wchar_t* tabs[] = {L"Медиа", L"Текст"};
    const wchar_t* ticons[] = {I::video, I::font};
    int tw = w / 2;
    A.g.round({x, y, x + w, y + S(34)}, (float)S(9), C::panel2);
    for (int i = 0; i < 2; i++) {
        RECT tr{x + i * tw + S(3), y + S(3), x + (i + 1) * tw - S(3), y + S(31)};
        if (A.leftTab == i) A.g.round(tr, (float)S(7), C::panel4);
        uint32_t fg = A.leftTab == i ? C::text : C::text2;
        int iw = S(18), lw = A.g.textW(tabs[i], A.fUI), cx = (tr.left + tr.right - iw - S(6) - lw) / 2;
        A.g.text({cx, tr.top, cx + iw, tr.bottom}, ticons[i], A.fIconS, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        A.g.text({cx + iw + S(6), tr.top, tr.right, tr.bottom}, tabs[i], A.fUI, fg);
        int k = i;
        addHit(RLeft, tr, hid("tab" + std::to_string(i)), [k](const MouseEv& e) { if (e.type == EvDown) { A.leftTab = k; A.leftScroll = 0; invalidate(1 << RLeft); } });
    }
    y += S(46);
    if (A.leftTab == 0) {
        RECT ib{x, y, x + w, y + S(64)};
        size_t id = hid("import");
        A.g.round(ib, (float)S(10), hovered(id) ? C::panel3 : C::panel2);
        A.g.round(ib, (float)S(10), hovered(id) ? C::accent : C::border, 1, (float)S(1.2f));
        A.g.text({ib.left, ib.top + S(8), ib.right, ib.top + S(34)}, I::add, A.fIconL, C::accent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        A.g.text({ib.left, ib.top + S(34), ib.right, ib.bottom - S(6)}, L"Импорт  ·  или перетащите файлы", A.fSmall, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        addHit(RLeft, ib, id, [](const MouseEv& e) { if (e.type == EvUp) importDialog(); });
        y += S(76);
        // collect media: bin + used in clips
        std::vector<std::string> items = A.proj.media;
        for (auto& t : A.proj.tracks) for (auto& cl : t.clips) if (!cl.src.empty() && std::find(items.begin(), items.end(), cl.src) == items.end()) items.push_back(cl.src);
        if (items.empty()) {
            A.g.text({x, y + S(10), x + w, y + S(80)}, L"Здесь появятся ваши видео,\nфото и музыка", A.fSmall, C::text3, DT_CENTER | DT_WORDBREAK);
        }
        RECT listR{c.left, y, c.right, c.bottom - S(6)};
        A.g.push(listR);
        int iy = y - A.leftScroll;
        for (auto& m : items) {
            RECT ir{x, iy, x + w, iy + S(50)};
            size_t mid = hid("media" + m);
            std::string full = resolvePath(A.proj.dir, m);
            MediaInfo mi = probeMedia(full);
            ClipType ty = mi.isImage ? ClipType::Image : mi.hasVideo ? ClipType::Video : ClipType::Audio;
            if (hovered(mid)) A.g.round(ir, (float)S(8), C::panel2);
            RECT th{ir.left + S(4), ir.top + S(5), ir.left + S(60), ir.bottom - S(5)};
            A.g.round(th, (float)S(6), mi.ok ? mix(ty == ClipType::Audio ? C::cAudio : ty == ClipType::Image ? C::cImage : C::cVideo, C::panel, 0.25f) : C::danger);
            A.g.text(th, clipIcon(ty), A.fIcon, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            A.g.text({th.right + S(10), ir.top + S(6), ir.right - S(4), ir.top + S(26)}, W(fileName(m)), A.fUI, C::text);
            std::wstring sub = !mi.ok ? L"не поддерживается" : mi.isImage ? (std::to_wstring(mi.width) + L"×" + std::to_wstring(mi.height)) : W(fmtTime(mi.duration, false)) + (mi.hasVideo ? L"  ·  " + std::to_wstring(mi.width) + L"×" + std::to_wstring(mi.height) : L"");
            A.g.text({th.right + S(10), ir.top + S(26), ir.right - S(4), ir.bottom - S(4)}, sub, A.fSmall, C::text3);
            if (hovered(mid)) {
                RECT ab{ir.right - S(30), ir.top + S(11), ir.right - S(4), ir.bottom - S(11)};
                A.g.round(ab, (float)S(6), C::accent);
                A.g.text(ab, I::add, A.fIconS, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            int abx = ir.right - S(30);
            addHit(RLeft, ir, mid, [m, full, abx](const MouseEv& e) {
                if (e.type == EvDown) { A.drag = {}; A.drag.mode = 5; A.drag.mediaPath = m; A.drag.mx = e.x; A.drag.my = e.y; }
                else if (e.type == EvDrag) {
                    if (std::abs(e.x - A.drag.mx) + std::abs(e.y - A.drag.my) > S(6)) A.drag.moved = true;
                    invalidate((1 << RTimeline) | (1 << ROverlay));
                } else if (e.type == EvUp || e.type == EvDbl) {
                    bool dropped = false;
                    if (A.drag.moved && inRect(A.rc[RTimeline], e.x, e.y)) {
                        dropMediaOnTimeline(m, e.x, e.y); dropped = true;
                    }
                    if (!dropped && (e.type == EvDbl || (!A.drag.moved && e.x >= abx))) {
                        MediaInfo mi2 = probeMedia(full);
                        addMediaAt(m, "", -1);
                        (void)mi2;
                    }
                    A.drag = {};
                    invalidate(0xFF);
                }
            });
            iy += S(54);
        }
        A.g.pop();
    } else {
        struct P { const wchar_t* name; const wchar_t* sample; uint32_t col; int size; const wchar_t* font; bool box; };
        P presets[] = {{L"Заголовок", L"Aa", 0xffffff, 22, L"Segoe UI", false}, {L"Подзаголовок", L"Aa", 0xd4d4d8, 16, L"Segoe UI", false},
                       {L"Нижняя треть", L"Aa", 0xffffff, 15, L"Segoe UI", true}, {L"Субтитры", L"Aa", 0xffffff, 16, L"Segoe UI", false},
                       {L"Неон", L"AA", 0x22d3ee, 20, L"Impact", false}, {L"Печатная машинка", L"A_", 0xffffff, 16, L"Consolas", false}};
        A.g.text({x, y, x + w, y + S(18)}, L"Добавить текст в позицию курсора", A.fSmall, C::text3);
        y += S(26);
        int cw = (w - S(8)) / 2, chh = S(78);
        for (int i = 0; i < 6; i++) {
            int col = i % 2, row = i / 2;
            RECT pr{x + col * (cw + S(8)), y + row * (chh + S(8)), x + col * (cw + S(8)) + cw, y + row * (chh + S(8)) + chh};
            size_t id = hid("tp" + std::to_string(i));
            A.g.round(pr, (float)S(10), hovered(id) ? C::panel3 : C::panel2);
            if (hovered(id)) A.g.round(pr, (float)S(10), C::accent, 1, (float)S(1.2f));
            HFONT f = CreateFontW(-S((float)presets[i].size + 6), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, presets[i].font);
            RECT sr{pr.left, pr.top + S(8), pr.right, pr.top + S(50)};
            if (presets[i].box) A.g.round({(sr.left + sr.right) / 2 - S(24), sr.top + S(8), (sr.left + sr.right) / 2 + S(24), sr.bottom - S(6)}, (float)S(5), 0x000000, 0.8f);
            A.g.text(sr, presets[i].sample, f, presets[i].col, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DeleteObject(f);
            A.g.text({pr.left, pr.bottom - S(26), pr.right, pr.bottom - S(6)}, presets[i].name, A.fSmall, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            int k = i;
            addHit(RLeft, pr, id, [k](const MouseEv& e) { if (e.type == EvUp) addTextPreset(k); });
        }
    }
}

static RECT previewRect() {
    RECT c = card(RCenter);
    RECT area{c.left + S(16), c.top + S(16), c.right - S(16), c.bottom - S(56)};
    double aw = area.right - area.left, ah = area.bottom - area.top;
    double ar = (double)A.proj.settings.width / A.proj.settings.height;
    double w = aw, h = aw / ar;
    if (h > ah) { h = ah; w = ah * ar; }
    int pw = std::max(16, (int)w) & ~1, ph = std::max(16, (int)h) & ~1;
    int x = (int)(area.left + (aw - pw) / 2), y = (int)(area.top + (ah - ph) / 2);
    return {x, y, x + pw, y + ph};
}

static bool boxContains(const Renderer::Box& b, double px, double py, double* lx = nullptr, double* ly = nullptr) {
    double rad = b.rot * 3.14159265358979 / 180.0;
    double dx = px - b.cx, dy = py - b.cy;
    double x = dx * std::cos(rad) + dy * std::sin(rad), y = -dx * std::sin(rad) + dy * std::cos(rad);
    if (lx) *lx = x;
    if (ly) *ly = y;
    return std::fabs(x) <= b.w / 2 && std::fabs(y) <= b.h / 2;
}

static void drawCenter() {
    A.g.fill(A.rc[RCenter], C::bg);
    RECT c = card(RCenter);
    A.g.round(c, (float)S(12), C::panel);
    RECT pr = previewRect();
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    if (pw != A.pvW || ph != A.pvH) { { std::lock_guard<std::mutex> lk(A.rmx); A.pvW = pw; A.pvH = ph; } requestRender(); }
    A.g.fill(pr, 0x000000);
    if (A.shown.w == pw && A.shown.h == ph) A.g.image(A.shown, pr.left, pr.top);
    else if (A.shown.valid()) {  // during resize: nearest-neighbour stretch
        GdiFlush();
        RECT q; IntersectRect(&q, &pr, &A.g.clip);
        for (int y = q.top; y < q.bottom; y++) {
            int sy = (y - pr.top) * A.shown.h / ph;
            for (int x = q.left; x < q.right; x++) A.g.px[(size_t)y * A.g.w + x] = A.shown.px[(size_t)sy * A.shown.w + (x - pr.left) * A.shown.w / pw];
        }
    }
    // selection box on canvas
    Clip* sc = sel();
    if (sc && isVisual(sc->type) && !A.playing) {
        auto it = A.boxes.find(sc->id);
        if (it != A.boxes.end() && A.playhead >= sc->start && A.playhead < sc->end()) {
            const auto& b = it->second;
            double rad = b.rot * 3.14159265358979 / 180.0, cs = std::cos(rad), sn = std::sin(rad);
            POINT pts[5];
            double hx[4] = {-b.w / 2, b.w / 2, b.w / 2, -b.w / 2}, hy[4] = {-b.h / 2, -b.h / 2, b.h / 2, b.h / 2};
            for (int i = 0; i < 4; i++) pts[i] = {pr.left + (LONG)(b.cx + hx[i] * cs - hy[i] * sn), pr.top + (LONG)(b.cy + hx[i] * sn + hy[i] * cs)};
            pts[4] = pts[0];
            A.g.push(pr);
            HPEN pen = CreatePen(PS_SOLID, std::max(1, S(1.5f)), cref(C::accent));
            HGDIOBJ op = SelectObject(A.g.dc, pen);
            Polyline(A.g.dc, pts, 5);
            SelectObject(A.g.dc, op); DeleteObject(pen);
            for (int i = 0; i < 4; i++) A.g.round({pts[i].x - S(5), pts[i].y - S(5), pts[i].x + S(5), pts[i].y + S(5)}, (float)S(5), 0xffffff);
            A.g.pop();
        }
    }
    // canvas interaction: select / move / scale clips directly
    addHit(RCenter, pr, hid("canvas"), [pr](const MouseEv& e) {
        double px = e.x - pr.left, py = e.y - pr.top;
        Clip* c = nullptr;
        if (e.type == EvDown) {
            if (A.playing) stopPlayback();
            A.drag = {};
            // scale handle of current selection?
            Clip* s0 = sel();
            if (s0 && A.boxes.count(s0->id)) {
                auto& b = A.boxes[s0->id];
                double lx, ly;
                boxContains(b, px, py, &lx, &ly);
                if (std::fabs(std::fabs(lx) - b.w / 2) < S(10) && std::fabs(std::fabs(ly) - b.h / 2) < S(10)) {
                    double lt = localT(*s0);
                    A.drag.mode = 7; A.drag.id = s0->id; A.drag.oscale = s0->scale.at(lt);
                    A.drag.odist = std::max(4.0, std::hypot(px - b.cx, py - b.cy));
                    return;
                }
            }
            // topmost layer under cursor
            auto sn = getSnap();
            for (auto it = sn->tl.visual.rbegin(); it != sn->tl.visual.rend(); ++it) {
                auto bi = A.boxes.find(it->clip->id);
                if (bi == A.boxes.end() || A.playhead < it->start || A.playhead >= it->end) continue;
                if (boxContains(bi->second, px, py)) { c = A.proj.findClip(it->clip->id); break; }
            }
            if (!c) { A.selId.clear(); invalidate(0xFF); return; }
            A.selId = c->id;
            double lt = localT(*c);
            A.drag.mode = 6; A.drag.id = c->id; A.drag.mx = e.x; A.drag.my = e.y;
            A.drag.ox = c->x.at(lt); A.drag.oy = c->y.at(lt);
            invalidate(0xFF);
        } else if (e.type == EvDrag && (A.drag.mode == 6 || A.drag.mode == 7)) {
            c = A.proj.findClip(A.drag.id);
            if (!c) return;
            double lt = localT(*c);
            if (A.drag.mode == 6) {
                double nx = A.drag.ox + (double)(e.x - A.drag.mx) / (pr.right - pr.left);
                double ny = A.drag.oy + (double)(e.y - A.drag.my) / (pr.bottom - pr.top);
                if (std::fabs(nx - 0.5) < 0.012) nx = 0.5;  // centre snap
                if (std::fabs(ny - 0.5) < 0.012) ny = 0.5;
                animSet(c->x, lt, nx); animSet(c->y, lt, ny);
            } else {
                auto& b = A.boxes[c->id];
                double d = std::hypot(px - b.cx, py - b.cy);
                animSet(c->scale, lt, std::clamp(A.drag.oscale * d / A.drag.odist, 0.02, 20.0));
            }
            changed((1 << RRight) | (1 << RCenter));
        } else if (e.type == EvUp && (A.drag.mode == 6 || A.drag.mode == 7)) {
            A.drag = {};
            commit();
        }
    }, LoadCursor(nullptr, IDC_SIZEALL));

    // transport bar
    int ty = c.bottom - S(46);
    int cx = (c.left + c.right) / 2;
    double dur = getSnap() ? getSnap()->tl.duration : 0;
    std::wstring tc = W(fmtTime(A.playing ? clockNow() : A.playhead));
    A.g.text({c.left + S(20), ty, cx - S(70), ty + S(36)}, tc, A.fMono, C::text);
    int tcw = A.g.textW(tc, A.fMono);
    A.g.text({c.left + S(20) + tcw, ty, cx - S(70), ty + S(36)}, L"  /  " + W(fmtTime(dur)), A.fMono, C::text3);
    button(RCenter, {cx - S(62), ty + S(2), cx - S(30), ty + S(34)}, L"", I::prev, 2, [] { seek(0); }, "home");
    RECT pb{cx - S(20), ty, cx + S(20), ty + S(36)};
    size_t pid = hid("playbtn");
    A.g.round(pb, (float)S(18), hovered(pid) ? 0xffffff : C::text);
    A.g.text(pb, A.playing ? I::pause : I::play, A.fIcon, C::bg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    addHit(RCenter, pb, pid, [](const MouseEv& e) { if (e.type == EvUp) togglePlay(); });
    button(RCenter, {cx + S(30), ty + S(2), cx + S(62), ty + S(34)}, L"", I::next, 2, [dur] { seek(dur); }, "end");
    std::wstring info = std::to_wstring(A.proj.settings.width) + L"×" + std::to_wstring(A.proj.settings.height) + L"  ·  " + W(fmtNum(A.proj.settings.fps)) + L" fps";
    A.g.text({cx + S(70), ty, c.right - S(20), ty + S(36)}, info, A.fSmall, C::text3, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    // toast
    if (!A.toast.text.empty() && nowSec() < A.toast.until) {
        int tw = std::min(A.g.textW(A.toast.text, A.fUI) + S(36), (int)(c.right - c.left - S(40)));
        RECT tr{cx - tw / 2, pr.bottom - S(54), cx + tw / 2, pr.bottom - S(16)};
        A.g.round(tr, (float)S(10), A.toast.error ? 0x3a1517 : 0x14262a, 0.96f);
        A.g.round(tr, (float)S(10), A.toast.error ? C::danger : C::accent, 0.8f, (float)S(1));
        A.g.text(tr, A.toast.text, A.fUI, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

// ---------- right panel: properties ----------
static void syncEdit(const Clip* c, RECT r) {
    if (!A.edit) return;
    bool modal = A.exportPanel || A.exporting || A.exDone;
    if (!c || c->type != ClipType::Text || modal) { if (IsWindowVisible(A.edit)) ShowWindow(A.edit, SW_HIDE); A.editClipId.clear(); return; }
    if (A.editClipId != c->id) {
        A.editSync = true;
        std::wstring t = W(c->text);
        std::wstring crlf;
        for (wchar_t ch : t) { if (ch == L'\n') crlf += L"\r\n"; else crlf += ch; }
        SetWindowTextW(A.edit, crlf.c_str());
        A.editSync = false;
        A.editClipId = c->id;
    }
    RECT cur; GetWindowRect(A.edit, &cur); MapWindowPoints(nullptr, A.hwnd, (POINT*)&cur, 2);
    if (memcmp(&cur, &r, sizeof r) || !IsWindowVisible(A.edit)) {
        SetWindowPos(A.edit, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    }
}

static void drawRight() {
    A.g.fill(A.rc[RRight], C::bg);
    RECT c = card(RRight);
    A.g.round(c, (float)S(12), C::panel);
    int x = c.left + S(16), w = c.right - c.left - S(32);
    Clip* cl = sel();
    // header
    int y = c.top + S(14);
    if (cl) {
        RECT ic{x, y, x + S(30), y + S(30)};
        A.g.round(ic, (float)S(8), clipColor(*cl));
        A.g.text(ic, clipIcon(cl->type), A.fIconS, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        A.g.text({x + S(40), y, x + w - S(30), y + S(16)}, clipName(*cl), A.fUIb, C::text);
        A.g.text({x + S(40), y + S(16), x + w - S(30), y + S(32)}, W(fmtNum(cl->start) + "s – " + fmtNum(cl->end()) + "s   ·   " + cl->id), A.fSmall, C::text3);
        button(RRight, {x + w - S(28), y + S(2), x + w, y + S(30)}, L"", I::close, 2, [] { A.selId.clear(); invalidate(0xFF); }, "desel");
    } else {
        A.g.text({x, y, x + w, y + S(30)}, L"Проект", A.fTitle, C::text);
    }
    y += S(44);
    A.g.fill({c.left, y - S(6), c.right, y - S(5)}, C::border);
    RECT body{c.left, y, c.right, c.bottom - S(8)};
    A.g.push(body);
    y -= A.propScroll;
    int y0 = y;
    Region R = RRight;

    if (!cl) {
        syncEdit(nullptr, {});
        Settings& st = A.proj.settings;
        sectionTitle(x, y, w, L"Формат");
        std::string ar = st.width * 9 == st.height * 16 ? "16:9" : st.width * 16 == st.height * 9 ? "9:16" : st.width == st.height ? "1:1" : st.width * 5 == st.height * 4 ? "4:5" : st.width * 3 == st.height * 4 ? "4:3" : "";
        y += chips(R, x, y, w, {{"16:9", L"16:9  YouTube"}, {"9:16", L"9:16  Shorts / TikTok"}, {"1:1", L"1:1"}, {"4:5", L"4:5"}, {"4:3", L"4:3"}}, ar, [](const std::string& v) {
            Settings& s = A.proj.settings;
            int sh = std::min(s.width, s.height);
            if (v == "16:9") { s.width = sh * 16 / 9; s.height = sh; }
            else if (v == "9:16") { s.width = sh; s.height = sh * 16 / 9; }
            else if (v == "1:1") { s.width = s.height = sh; }
            else if (v == "4:5") { s.width = sh; s.height = sh * 5 / 4; }
            else if (v == "4:3") { s.width = sh * 4 / 3; s.height = sh; }
            s.width &= ~1; s.height &= ~1;
            commit();
        }, "ar") + S(14);
        sectionTitle(x, y, w, L"Разрешение");
        int sh = std::min(st.width, st.height);
        y += chips(R, x, y, w, {{"720", L"720p"}, {"1080", L"1080p"}, {"1440", L"2K"}, {"2160", L"4K"}}, std::to_string(sh), [](const std::string& v) {
            Settings& s = A.proj.settings;
            int nsh = atoi(v.c_str()), osh = std::min(s.width, s.height);
            s.width = (int)((long long)s.width * nsh / osh) & ~1; s.height = (int)((long long)s.height * nsh / osh) & ~1;
            commit();
        }, "res") + S(14);
        sectionTitle(x, y, w, L"Частота кадров");
        y += chips(R, x, y, w, {{"24", L"24"}, {"25", L"25"}, {"30", L"30"}, {"50", L"50"}, {"60", L"60"}}, fmtNum(st.fps), [](const std::string& v) { A.proj.settings.fps = atof(v.c_str()); commit(); }, "fps") + S(14);
        sectionTitle(x, y, w, L"Фон");
        y += swatches(R, x, y, w, st.background, false, [](RGBA c) { A.proj.settings.background = c; commit(); }, "bgsw") + S(18);
        A.g.round({x, y, x + w, y + S(120)}, (float)S(10), C::panel2);
        A.g.text({x + S(12), y + S(10), x + w - S(12), y + S(112)},
                 L"Подсказка: этим проектом может управлять любая терминальная нейросеть через vedit.exe — изменения появляются здесь сразу.\n\nПробел — воспроизведение, S — разрезать, Del — удалить, Ctrl+Z — отмена.",
                 A.fSmall, C::text3, DT_WORDBREAK);
        y += S(130);
    } else {
        double lt = localT(*cl);
        std::string id = cl->id;
        auto C2 = [id]() { return A.proj.findClip(id); };
        auto liveOrCommit = [](bool fin) { if (fin) commit(); else changed((1 << RRight) | (1 << RCenter) | (1 << RTimeline)); };
        auto animSlider = [&](const std::wstring& label, Anim Clip::*field, double lo, double hi, int mode, double def, double mul = 1) {
            Anim& a = cl->*field;
            slider(R, {x, y, x + w, y + S(40)}, label, a.at(lt) * mul, lo * mul, hi * mul, mode, def * mul,
                   [C2, field, mul, liveOrCommit](double v, bool fin) { Clip* c = C2(); if (!c) return; animSet(c->*field, localT(*c), v / mul); liveOrCommit(fin); },
                   kfState(a, lt), [C2, field] { Clip* c = C2(); if (!c) return; animToggle(c->*field, localT(*c)); commit(); });
            y += S(44);
        };
        if (cl->type == ClipType::Text) {
            sectionTitle(x, y, w, L"Текст");
            RECT er{x, y, x + w, y + S(76)};
            A.g.round({er.left - S(1), er.top - S(1), er.right + S(1), er.bottom + S(1)}, (float)S(8), C::panel3);
            RECT inner{er.left + S(8), er.top + S(6), er.right - S(8), er.bottom - S(6)};
            RECT vis; IntersectRect(&vis, &inner, &body);
            if (vis.bottom - vis.top < S(20)) syncEdit(nullptr, {}); else syncEdit(cl, inner);
            y += S(88);
            y += chips(R, x, y, w, {{"Segoe UI", L"Segoe UI"}, {"Arial", L"Arial"}, {"Impact", L"Impact"}, {"Georgia", L"Georgia"}, {"Consolas", L"Consolas"}, {"Comic Sans MS", L"Comic"}}, cl->font,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->font = v; commit(); } }, "font") + S(12);
            slider(R, {x, y, x + w, y + S(40)}, L"Размер", cl->size, 12, 300, 0, 80, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->size = v; liveOrCommit(f); } });
            y += S(46);
            A.g.text({x, y, x + w, y + S(18)}, L"Цвет", A.fSmall, C::text2); y += S(22);
            y += swatches(R, x, y, w, cl->color, false, [C2](RGBA v) { if (Clip* c = C2()) { c->color = v; commit(); } }, "tcol") + S(12);
            A.g.text({x, y, x + w, y + S(18)}, L"Фон", A.fSmall, C::text2); y += S(22);
            RGBA bgv = cl->bg; if (bgv.a == 255) bgv.a = 255;
            y += swatches(R, x, y, w, cl->bg, true, [C2](RGBA v) { if (Clip* c = C2()) { if (v.a == 255 && c->bg.a == 0) v.a = 0xb3; c->bg = v; commit(); } }, "tbg") + S(12);
            slider(R, {x, y, x + w, y + S(40)}, L"Обводка", cl->strokeWidth, 0, 20, 0, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->strokeWidth = std::round(v); liveOrCommit(f); } });
            y += S(46);
            if (cl->strokeWidth > 0) { y += swatches(R, x, y, w, cl->stroke, false, [C2](RGBA v) { if (Clip* c = C2()) { c->stroke = v; commit(); } }, "tstr") + S(12); }
            toggle(R, {x, y, x + w, y + S(30)}, L"Жирный", cl->bold, [C2](bool v) { if (Clip* c = C2()) { c->bold = v; commit(); } }); y += S(34);
            toggle(R, {x, y, x + w, y + S(30)}, L"Тень", cl->shadow, [C2](bool v) { if (Clip* c = C2()) { c->shadow = v; commit(); } }); y += S(38);
            y += chips(R, x, y, w, {{"left", L"Слева"}, {"center", L"По центру"}, {"right", L"Справа"}}, cl->align,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->align = v; commit(); } }, "align") + S(8);
        } else syncEdit(nullptr, {});

        if (cl->type == ClipType::Color) {
            sectionTitle(x, y, w, L"Заливка");
            y += swatches(R, x, y, w, cl->fill, false, [C2](RGBA v) { if (Clip* c = C2()) { c->fill = v; commit(); } }, "fill") + S(12);
        }
        if (isVisual(cl->type)) {
            sectionTitle(x, y, w, L"Трансформация");
            animSlider(L"Масштаб", &Clip::scale, 0.05, 4, 1, 1);
            animSlider(L"Позиция X", &Clip::x, -0.5, 1.5, 6, 0.5);
            animSlider(L"Позиция Y", &Clip::y, -0.5, 1.5, 6, 0.5);
            animSlider(L"Поворот", &Clip::rotation, -180, 180, 3, 0);
            animSlider(L"Непрозрачность", &Clip::opacity, 0, 1, 1, 1);
            if (cl->type == ClipType::Video || cl->type == ClipType::Image) {
                y += chips(R, x, y, w, {{"contain", L"Вписать"}, {"cover", L"Заполнить"}, {"stretch", L"Растянуть"}}, cl->fit,
                           [C2](const std::string& v) { if (Clip* c = C2()) { c->fit = v; commit(); } }, "fit") + S(10);
            }
        }
        if (cl->type == ClipType::Video || cl->type == ClipType::Audio) {
            sectionTitle(x, y, w, L"Аудио");
            Anim& va = cl->vol;
            double vv = va.animated() ? va.at(lt) : cl->volume;
            slider(R, {x, y, x + w, y + S(40)}, L"Громкость", vv, 0, 2, 1, 1,
                   [C2, liveOrCommit](double v, bool f) { Clip* c = C2(); if (!c) return; if (c->vol.animated()) animSet(c->vol, localT(*c), v); else { c->volume = v; c->vol.base = v; } liveOrCommit(f); },
                   kfState(va, lt), [C2] { Clip* c = C2(); if (!c) return; if (!c->vol.animated()) c->vol.base = c->volume; animToggle(c->vol, localT(*c)); commit(); });
            y += S(46);
            toggle(R, {x, y, x + w, y + S(30)}, L"Без звука", cl->mute, [C2](bool v) { if (Clip* c = C2()) { c->mute = v; commit(); } });
            y += S(38);
            sectionTitle(x, y, w, L"Скорость");
            slider(R, {x, y, x + w, y + S(40)}, L"Скорость", cl->speed, 0.25, 4, 4, 1, [C2, liveOrCommit](double v, bool f) {
                Clip* c = C2(); if (!c) return;
                v = std::round(v * 20) / 20;
                if (v < 0.05) v = 0.05;
                double nd = c->duration * c->speed / v;
                int ti; A.proj.findClip(c->id, &ti);
                for (auto& o : A.proj.tracks[ti].clips) if (o.id != c->id && o.start >= c->end() - 1e-3) { nd = std::min(nd, o.start - c->start); break; }
                c->duration = std::max(0.05, nd); c->speed = v;
                liveOrCommit(f);
            });
            y += S(46);
        }
        sectionTitle(x, y, w, L"Плавность");
        slider(R, {x, y, x + w, y + S(40)}, L"Появление (fade in)", cl->fadeIn, 0, std::min(5.0, cl->duration / 2), 2, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fadeIn = std::round(v * 10) / 10; liveOrCommit(f); } });
        y += S(44);
        slider(R, {x, y, x + w, y + S(40)}, L"Исчезание (fade out)", cl->fadeOut, 0, std::min(5.0, cl->duration / 2), 2, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fadeOut = std::round(v * 10) / 10; liveOrCommit(f); } });
        y += S(48);
        if (cl->type == ClipType::Video || cl->type == ClipType::Image) {
            sectionTitle(x, y, w, L"Цвет");
            y += chips(R, x, y, w, {{"", L"Нет"}, {"vivid", L"Ярко"}, {"warm", L"Тепло"}, {"cool", L"Холод"}, {"vintage", L"Винтаж"}, {"sepia", L"Сепия"}, {"bw", L"Ч/Б"}, {"fade", L"Блёкло"}, {"dramatic", L"Драма"}}, cl->filter,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->filter = v; commit(); } }, "filter") + S(12);
            slider(R, {x, y, x + w, y + S(40)}, L"Яркость", cl->brightness, -1, 1, 5, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->brightness = v; liveOrCommit(f); } });
            y += S(44);
            slider(R, {x, y, x + w, y + S(40)}, L"Контраст", cl->contrast, 0, 2, 1, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->contrast = v; liveOrCommit(f); } });
            y += S(44);
            slider(R, {x, y, x + w, y + S(40)}, L"Насыщенность", cl->saturation, 0, 2, 1, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->saturation = v; liveOrCommit(f); } });
            y += S(48);
        }
        if (isVisual(cl->type)) {
            sectionTitle(x, y, w, L"Переход от предыдущего клипа");
            y += chips(R, x, y, w, {{"", L"Нет"}, {"crossfade", L"Растворение"}, {"fade_black", L"Через чёрный"}, {"slide_left", L"Сдвиг ←"}, {"slide_right", L"Сдвиг →"}, {"slide_up", L"Сдвиг ↑"}, {"wipe_right", L"Шторка"}, {"zoom", L"Зум"}}, cl->transition.type,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->transition.type = v; if (c->transition.dur <= 0) c->transition.dur = 0.5; commit(); } }, "trans") + S(10);
            if (!cl->transition.type.empty()) {
                slider(R, {x, y, x + w, y + S(40)}, L"Длительность перехода", cl->transition.dur, 0.1, 3, 2, 0.5, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->transition.dur = std::round(v * 10) / 10; liveOrCommit(f); } });
                y += S(48);
            }
            sectionTitle(x, y, w, L"Анимация появления");
            std::vector<std::pair<std::string, std::wstring>> an = {{"", L"Нет"}, {"fade", L"Плавно"}, {"pop", L"Поп"}, {"zoom_in", L"Зум +"}, {"zoom_out", L"Зум −"}, {"slide_up", L"Снизу"}, {"slide_right", L"Слева"}, {"wipe", L"Шторка"}};
            auto an2 = an;
            if (cl->type == ClipType::Text) an.push_back({"typewriter", L"Печать"});
            y += chips(R, x, y, w, an, cl->animIn.type, [C2](const std::string& v) { if (Clip* c = C2()) { c->animIn.type = v; c->animIn.dur = v == "typewriter" ? 1.2 : 0.4; commit(); } }, "ain") + S(12);
            sectionTitle(x, y, w, L"Анимация исчезания");
            y += chips(R, x, y, w, an2, cl->animOut.type, [C2](const std::string& v) { if (Clip* c = C2()) { c->animOut.type = v; c->animOut.dur = 0.4; commit(); } }, "aout") + S(12);
        }
        y += S(8);
        int bw = (w - S(8)) / 2;
        button(R, {x, y, x + bw, y + S(32)}, L"Дублировать", I::copy, 0, [] { duplicateSelected(); }, "dup");
        button(R, {x + bw + S(8), y, x + w, y + S(32)}, L"Удалить", I::del, 0, [] { deleteSelected(false); }, "delbtn");
        y += S(44);
    }
    A.propContentH = (y + A.propScroll) - y0;
    A.g.pop();
    // scrollbar
    int viewH = body.bottom - body.top;
    if (A.propContentH > viewH) {
        int th = std::max(S(30), viewH * viewH / A.propContentH);
        int ty = body.top + (viewH - th) * A.propScroll / std::max(1, A.propContentH - viewH);
        A.g.round({c.right - S(6), ty, c.right - S(3), ty + th}, (float)S(2), C::panel4);
    }
}

// ---------- timeline ----------
struct Row { int track; int y, h; };
static int tlHeaderW() { return S(112); }
static RECT tlBody() {
    RECT c = card(RTimeline);
    return {c.left + tlHeaderW(), c.top + S(44) + S(26), c.right - S(6), c.bottom - S(6)};
}
static double xToT(int x) { RECT b = tlBody(); return A.scrollT + (x - b.left) / A.pxPerSec; }
static int tToX(double t) { RECT b = tlBody(); return b.left + (int)std::lround((t - A.scrollT) * A.pxPerSec); }
static std::vector<Row> tlRows() {
    std::vector<Row> rows;
    RECT b = tlBody();
    int y = b.top + S(6) - A.scrollY;
    auto rowH = [](const Track& t) {
        if (t.audio) return S(36);
        bool onlyText = !t.clips.empty() && std::all_of(t.clips.begin(), t.clips.end(), [](const Clip& c) { return c.type == ClipType::Text || c.type == ClipType::Color; });
        return onlyText ? S(30) : S(50);
    };
    for (int i = (int)A.proj.tracks.size() - 1; i >= 0; i--) if (!A.proj.tracks[i].audio) { int h = rowH(A.proj.tracks[i]); rows.push_back({i, y, h}); y += h + S(6); }
    for (int i = 0; i < (int)A.proj.tracks.size(); i++) if (A.proj.tracks[i].audio) { int h = rowH(A.proj.tracks[i]); rows.push_back({i, y, h}); y += h + S(6); }
    return rows;
}
static double snapT(double t, const std::string& ignore, double* snapped = nullptr) {
    double best = t, bd = S(8) / A.pxPerSec;
    auto tryT = [&](double c) { if (std::fabs(c - t) < bd) { bd = std::fabs(c - t); best = c; } };
    tryT(0); tryT(A.playhead);
    for (auto& tr : A.proj.tracks) for (auto& c : tr.clips) if (c.id != ignore) { tryT(c.start); tryT(c.end()); }
    if (snapped) *snapped = best != t ? best : -1;
    return best;
}

void dropMediaOnTimeline(const std::string& path, int mx, int my) {
    double t = std::max(0.0, snapT(xToT(mx), ""));
    auto rows = tlRows();
    MediaInfo mi = probeMedia(resolvePath(A.proj.dir, path));
    bool audio = !mi.hasVideo;
    std::string trackId;
    for (auto& r : rows) if (my >= r.y && my < r.y + r.h + S(6)) { const Track& tr = A.proj.tracks[r.track]; if (tr.audio == audio || (tr.audio && !mi.isImage)) trackId = tr.id; }
    if (trackId.empty() && !rows.empty() && my < rows.front().y) trackId = A.proj.newTrackId(audio);
    addMediaAt(path, trackId, t);
}

static void drawTimeline() {
    RECT full = A.rc[RTimeline];
    A.g.fill(full, C::bg);
    RECT c = card(RTimeline);
    A.g.round(c, (float)S(12), C::panel);
    // toolbar
    int ty = c.top + S(8), x = c.left + S(12);
    button(RTimeline, {x, ty, x + S(112), ty + S(30)}, L"Разрезать", I::cut, 0, [] { splitAtPlayhead(); }, "split"); x += S(118);
    button(RTimeline, {x, ty, x + S(100), ty + S(30)}, L"Удалить", I::del, 0, [] { deleteSelected(false); }, "del"); x += S(106);
    button(RTimeline, {x, ty, x + S(124), ty + S(30)}, L"Дублировать", I::copy, 0, [] { duplicateSelected(); }, "dupt"); x += S(130);
    int rx = c.right - S(12);
    auto zoomBy = [](double k) {
        RECT b = tlBody();
        double tc = A.playhead;
        int px = tToX(tc);
        if (px < b.left || px > b.right) tc = xToT((b.left + b.right) / 2), px = (b.left + b.right) / 2;
        A.pxPerSec = std::clamp(A.pxPerSec * k, 2.0, 1200.0);
        A.scrollT = std::max(0.0, tc - (px - b.left) / A.pxPerSec);
        invalidate(1 << RTimeline);
    };
    button(RTimeline, {rx - S(32), ty, rx, ty + S(30)}, L"", I::fit, 2, [] {
        RECT b = tlBody();
        double d = std::max(1.0, getSnap()->tl.duration);
        A.pxPerSec = std::clamp((b.right - b.left - S(40)) / d, 2.0, 1200.0); A.scrollT = 0; invalidate(1 << RTimeline);
    }, "fit");
    rx -= S(36);
    button(RTimeline, {rx - S(32), ty, rx, ty + S(30)}, L"", I::zoomIn, 2, [zoomBy] { zoomBy(1.4); }, "zin"); rx -= S(36);
    button(RTimeline, {rx - S(32), ty, rx, ty + S(30)}, L"", I::zoomOut, 2, [zoomBy] { zoomBy(1 / 1.4); }, "zout");

    RECT body = tlBody();
    RECT ruler{body.left, body.top - S(26), body.right, body.top};
    // ruler
    A.g.push({body.left, ruler.top, body.right, c.bottom});
    double steps[] = {0.1, 0.2, 0.5, 1, 2, 5, 10, 15, 30, 60, 120, 300, 600};
    double major = 600;
    for (double s : steps) if (s * A.pxPerSec >= S(70)) { major = s; break; }
    double minor = major / 5;
    long long i0 = (long long)std::floor(A.scrollT / minor);
    for (long long i = i0; tToX(i * minor) < body.right; i++) {
        double t = i * minor + 1e-7;
        int px = tToX(t);
        bool isMajor = i % 5 == 0;
        A.g.fill({px, ruler.bottom - (isMajor ? S(8) : S(4)), px + 1, ruler.bottom}, isMajor ? C::text3 : C::panel4);
        if (isMajor) {
            std::string lab = major < 1 ? fmtTime(t) : fmtTime(t, false);
            A.g.text({px + S(4), ruler.top, px + S(80), ruler.bottom - S(6)}, W(lab), A.fSmall, C::text3);
        }
    }
    A.g.pop();
    // rows
    auto rows = tlRows();
    A.g.push({c.left, body.top, c.right, c.bottom});
    for (auto& r : rows) {
        const Track& tr = A.proj.tracks[r.track];
        RECT hr{c.left + S(8), r.y, c.left + tlHeaderW() - S(8), r.y + r.h};
        A.g.round(hr, (float)S(8), C::panel2);
        A.g.text({hr.left + S(10), hr.top, hr.right - S(30), hr.bottom}, W(tr.id), A.fUIb, C::text2);
        RECT tb{hr.right - S(30), (hr.top + hr.bottom) / 2 - S(13), hr.right - S(4), (hr.top + hr.bottom) / 2 + S(13)};
        bool off = tr.audio ? tr.muted : tr.hidden;
        int ti = r.track;
        button(RTimeline, tb, L"", tr.audio ? (off ? I::mute : I::vol) : (off ? I::hide : I::eye), 2, [ti] {
            Track& t = A.proj.tracks[ti];
            if (t.audio) t.muted = !t.muted; else t.hidden = !t.hidden;
            commit();
        }, "tt" + tr.id);
        A.g.push({body.left, r.y, body.right, r.y + r.h});
        A.g.fill({body.left, r.y + r.h / 2, body.right, r.y + r.h / 2 + 1}, C::panel2);
        for (auto& cl : tr.clips) {
            bool dragging = A.drag.mode == 1 && A.drag.id == cl.id && A.drag.moved;
            int x0 = tToX(cl.start), x1 = tToX(cl.end());
            if (x1 < body.left - 10 || x0 > body.right + 10) { if (!dragging) continue; }
            RECT cr{x0 + 1, r.y, std::max(x0 + S(4), x1 - 1), r.y + r.h};
            uint32_t col = clipColor(cl);
            bool isSel = cl.id == A.selId;
            A.g.round(cr, (float)S(7), dragging ? mix(col, C::panel, 0.6f) : col);
            if (off) A.g.round(cr, (float)S(7), C::panel, 0.55f);
            // fades
            if (cl.fadeIn > 0 || cl.fadeOut > 0) {
                int fi = (int)(cl.fadeIn * A.pxPerSec), fo = (int)(cl.fadeOut * A.pxPerSec);
                POINT a[3] = {{cr.left, cr.top}, {cr.left + fi, cr.top}, {cr.left, cr.bottom}};
                POINT b[3] = {{cr.right, cr.top}, {cr.right - fo, cr.top}, {cr.right, cr.bottom}};
                HBRUSH br = CreateSolidBrush(cref(mix(col, 0, 0.35f)));
                HGDIOBJ ob = SelectObject(A.g.dc, br); HGDIOBJ op = SelectObject(A.g.dc, GetStockObject(NULL_PEN));
                if (fi > 2) Polygon(A.g.dc, a, 3);
                if (fo > 2) Polygon(A.g.dc, b, 3);
                SelectObject(A.g.dc, ob); SelectObject(A.g.dc, op); DeleteObject(br);
            }
            RECT lr{cr.left + S(8), cr.top, cr.right - S(6), cr.top + std::min((int)r.h, S(26))};
            A.g.push(cr);
            drawClipMedia(cl, cr, r.h, off);
            A.g.text({lr.left, lr.top, lr.left + S(18), lr.bottom}, clipIcon(cl.type), A.fIconS, C::text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            A.g.text({lr.left + S(20), lr.top, lr.right, lr.bottom}, clipName(cl), A.fSmall, C::text);
            if (r.h > S(40)) {
                std::wstring sub = W(fmtNum(cl.duration) + "s");
                if (cl.speed != 1) sub += L"  ·  " + W(fmtNum(cl.speed)) + L"x";
                if (!cl.filter.empty()) sub += L"  ·  " + W(cl.filter);
                if (cl.x.animated() || cl.y.animated() || cl.scale.animated() || cl.opacity.animated() || cl.rotation.animated()) sub += L"  ·  ◆";
                if (cl.type == ClipType::Video || cl.type == ClipType::Image)  // thumbnails below: info goes in the top band
                    A.g.text({lr.left + S(20) + A.g.textW(clipName(cl), A.fSmall) + S(12), lr.top, lr.right, lr.bottom}, sub, A.fSmall, C::text2, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                else A.g.text({lr.left, lr.bottom - S(4), lr.right, cr.bottom - S(4)}, sub, A.fSmall, mix(C::text, col, 0.4f));
            }
            // keyframe diamonds
            for (const Anim* an : {&cl.x, &cl.y, &cl.scale, &cl.rotation, &cl.opacity, &cl.vol})
                for (auto& k : an->keys) {
                    int kx = tToX(cl.start + k.t);
                    A.g.text({kx - S(6), cr.bottom - S(14), kx + S(6), cr.bottom - S(2)}, L"◆", A.fSmall, C::kf, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            A.g.pop();
            if (!cl.transition.type.empty()) {
                RECT trr{x0 - S(9), (cr.top + cr.bottom) / 2 - S(9), x0 + S(9), (cr.top + cr.bottom) / 2 + S(9)};
                A.g.round(trr, (float)S(5), 0xffffff);
                A.g.text(trr, L"", A.fIconS, C::bg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            if (isSel) {
                A.g.round(cr, (float)S(7), 0xffffff, 1, (float)S(2));
                A.g.round({cr.left + S(3), cr.top + r.h / 2 - S(8), cr.left + S(6), cr.top + r.h / 2 + S(8)}, (float)S(1.5f), 0xffffff);
                A.g.round({cr.right - S(6), cr.top + r.h / 2 - S(8), cr.right - S(3), cr.top + r.h / 2 + S(8)}, (float)S(1.5f), 0xffffff);
            }
        }
        // ghost for moving clip
        if (A.drag.mode == 1 && A.drag.moved && A.drag.targetRow == r.track && !A.drag.newTrack) {
            if (Clip* dc = A.proj.findClip(A.drag.id)) {
                int gx0 = tToX(A.drag.ghostStart), gx1 = tToX(A.drag.ghostStart + dc->duration);
                RECT gr{gx0, r.y, gx1, r.y + r.h};
                A.g.round(gr, (float)S(7), clipColor(*dc), 0.85f);
                A.g.round(gr, (float)S(7), 0xffffff, 1, (float)S(2));
                A.g.text({gr.left + S(8), gr.top, gr.right, gr.top + S(26)}, clipName(*dc), A.fSmall, C::text);
            }
        }
        A.g.pop();
    }
    if (A.drag.mode == 1 && A.drag.moved && A.drag.newTrack && !rows.empty()) {
        A.g.fill({body.left, rows.front().y - S(4), body.right, rows.front().y - S(2)}, C::accent);
    }
    if (A.drag.mode == 5 && A.drag.moved && inRect(A.rc[RTimeline], A.mouse.x, A.mouse.y)) {
        int px = tToX(snapT(xToT(A.mouse.x), ""));
        A.g.fill({px - 1, body.top, px + 1, c.bottom - S(6)}, C::accent);
    }
    A.g.pop();
    if (rows.empty() || (A.proj.duration() <= 0)) {
        A.g.text({body.left, body.top + S(20), body.right, body.top + S(80)}, L"Перетащите сюда видео, фото или музыку", A.fUI, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (!rows.empty()) {
        int total = rows.back().y + rows.back().h + A.scrollY - rows.front().y + S(12);
        int viewH = body.bottom - body.top;
        if (total > viewH) {
            int th = std::max(S(24), viewH * viewH / total);
            int sy = body.top + (viewH - th) * A.scrollY / std::max(1, total - viewH);
            A.g.round({c.right - S(6), sy, c.right - S(3), sy + th}, (float)S(2), C::panel4);
        }
    }
    // playhead
    double ph = A.playing ? clockNow() : A.playhead;
    int px = tToX(ph);
    if (px >= body.left - 1 && px <= body.right) {
        A.g.push({body.left - S(8), ruler.top, body.right + S(8), c.bottom});
        A.g.fill({px - S(1), ruler.top + S(4), px + S(1), c.bottom - S(6)}, 0xffffff);
        A.g.round({px - S(6), ruler.top + S(2), px + S(6), ruler.top + S(14)}, (float)S(4), 0xffffff);
        A.g.pop();
    }
    // interaction: whole body + ruler
    RECT area{body.left, ruler.top, body.right, body.bottom};
    addHit(RTimeline, area, hid("tlbody"), [ruler](const MouseEv& e) {
        if (e.type == EvDown) {
            A.drag = {};
            if (e.y < ruler.bottom) { A.drag.mode = 4; seek(xToT(e.x)); return; }
            auto rows = tlRows();
            for (auto& r : rows) {
                if (e.y < r.y || e.y >= r.y + r.h) continue;
                for (auto& cl : A.proj.tracks[r.track].clips) {
                    int x0 = tToX(cl.start), x1 = tToX(cl.end());
                    if (e.x < x0 - S(4) || e.x > x1 + S(4)) continue;
                    A.selId = cl.id;
                    A.drag.id = cl.id; A.drag.mx = e.x; A.drag.my = e.y;
                    A.drag.origStart = cl.start; A.drag.origIn = cl.in; A.drag.origDur = cl.duration;
                    A.drag.targetRow = r.track; A.drag.ghostStart = cl.start;
                    int edge = S(7);
                    if (e.x <= x0 + edge && x1 - x0 > edge * 3) A.drag.mode = 2;
                    else if (e.x >= x1 - edge && x1 - x0 > edge * 3) A.drag.mode = 3;
                    else A.drag.mode = 1;
                    invalidate(0xFF);
                    return;
                }
            }
            A.selId.clear();
            A.drag.mode = 4;
            seek(xToT(e.x));
            invalidate(0xFF);
        } else if (e.type == EvDrag) {
            if (A.drag.mode == 4) { seek(snapT(xToT(e.x), "")); return; }
            Clip* c = A.proj.findClip(A.drag.id);
            if (!c) return;
            double dt = (e.x - A.drag.mx) / A.pxPerSec;
            if (A.drag.mode == 1) {
                if (std::abs(e.x - A.drag.mx) + std::abs(e.y - A.drag.my) > S(4)) A.drag.moved = true;
                if (!A.drag.moved) return;
                double ns = std::max(0.0, A.drag.origStart + dt);
                double se, ee;
                double s1 = snapT(ns, c->id, &se), s2 = snapT(ns + c->duration, c->id, &ee) - c->duration;
                if (se >= 0) ns = s1; else if (ee >= 0) ns = s2;
                A.drag.ghostStart = std::max(0.0, frameSnap(ns));
                auto rows = tlRows();
                A.drag.newTrack = !rows.empty() && e.y < rows.front().y - S(2);
                int ti; A.proj.findClip(c->id, &ti);
                for (auto& r : rows) if (e.y >= r.y - S(3) && e.y < r.y + r.h + S(3)) {
                    const Track& tr = A.proj.tracks[r.track];
                    bool ok = c->type == ClipType::Audio ? tr.audio : c->type == ClipType::Video ? true : !tr.audio;
                    if (ok) A.drag.targetRow = r.track;
                }
                invalidate(1 << RTimeline);
            } else if (A.drag.mode == 2) {  // trim left
                int ti; A.proj.findClip(c->id, &ti);
                double lo = 0;
                for (auto& o : A.proj.tracks[ti].clips) if (o.id != c->id && o.end() <= A.drag.origStart + 1e-6) lo = std::max(lo, o.end());
                if (c->type == ClipType::Video || c->type == ClipType::Audio) lo = std::max(lo, A.drag.origStart - A.drag.origIn / c->speed);
                double end = A.drag.origStart + A.drag.origDur;
                double ns = std::clamp(frameSnap(snapT(A.drag.origStart + dt, c->id)), lo, end - 0.05);
                c->start = ns; c->duration = end - ns;
                if (c->type == ClipType::Video || c->type == ClipType::Audio) c->in = std::max(0.0, A.drag.origIn + (ns - A.drag.origStart) * c->speed);
                changed((1 << RTimeline) | (1 << RCenter) | (1 << RRight));
            } else if (A.drag.mode == 3) {  // trim right
                int ti; A.proj.findClip(c->id, &ti);
                double hi = 1e9;
                for (auto& o : A.proj.tracks[ti].clips) if (o.id != c->id && o.start >= A.drag.origStart + A.drag.origDur - 1e-6) hi = std::min(hi, o.start);
                if (c->type == ClipType::Video || c->type == ClipType::Audio) {
                    MediaInfo mi = probeMedia(A.proj.mediaPath(*c));
                    if (mi.ok && mi.duration > 0) hi = std::min(hi, c->start + (mi.duration - c->in) / c->speed);
                }
                double ne = std::clamp(frameSnap(snapT(A.drag.origStart + A.drag.origDur + dt, c->id)), c->start + 0.05, hi);
                c->duration = ne - c->start;
                changed((1 << RTimeline) | (1 << RCenter) | (1 << RRight));
            }
        } else if (e.type == EvUp) {
            if (A.drag.mode == 1 && A.drag.moved) {
                std::string err, tid;
                Clip* c = A.proj.findClip(A.drag.id);
                if (A.drag.newTrack && c) {
                    tid = A.proj.newTrackId(c->type == ClipType::Audio);
                } else tid = A.proj.tracks[A.drag.targetRow].id;
                if (c && !ops::move(A.proj, A.drag.id, A.drag.ghostStart, tid, err)) toast(L"Нельзя: клипы перекрываются", true);
                else commit();
            } else if (A.drag.mode == 2 || A.drag.mode == 3) commit();
            A.drag = {};
            invalidate(0xFF);
        }
    }, LoadCursor(nullptr, IDC_ARROW));
}

// ---------- export overlay ----------
static void drawOverlay() {
    bool modal = A.exportPanel || A.exporting || A.exDone;
    if (A.edit && modal && IsWindowVisible(A.edit)) { ShowWindow(A.edit, SW_HIDE); A.editClipId.clear(); }
    if (!modal) return;
    A.g.fill(A.rc[ROverlay], 0x000000, 0.6f);
    int cw = S(440), ch = S(A.exporting || A.exDone ? 210 : 340);
    RECT r{(A.W - cw) / 2, (A.H - ch) / 2, (A.W + cw) / 2, (A.H + ch) / 2};
    addHit(ROverlay, A.rc[ROverlay], hid("ovbg"), [](const MouseEv&) {});
    A.g.round(r, (float)S(16), C::panel2);
    A.g.round(r, (float)S(16), C::border, 1, (float)S(1));
    int x = r.left + S(24), w = cw - S(48), y = r.top + S(20);
    if (A.exporting) {
        A.g.text({x, y, x + w, y + S(28)}, L"Экспорт видео…", A.fTitle, C::text); y += S(52);
        RECT bar{x, y, x + w, y + S(10)};
        A.g.round(bar, (float)S(5), C::panel4);
        A.g.round({bar.left, bar.top, bar.left + std::max(S(10), (int)(w * A.exProg.load())), bar.bottom}, (float)S(5), C::accent);
        y += S(22);
        A.g.text({x, y, x + w, y + S(22)}, std::to_wstring((int)(A.exProg.load() * 100)) + L"%", A.fUI, C::text2);
        y += S(44);
        button(ROverlay, {r.right - S(24) - S(120), y, r.right - S(24), y + S(34)}, L"Отмена", nullptr, 0, [] { A.exCancel = true; }, "excancel");
        return;
    }
    if (A.exDone) {
        A.g.text({x, y, x + w, y + S(28)}, A.exOk ? L"Готово!" : L"Ошибка экспорта", A.fTitle, A.exOk ? C::accent : C::danger); y += S(40);
        A.g.text({x, y, x + w, y + S(70)}, W(A.exResult), A.fSmall, C::text2, DT_WORDBREAK);
        y += S(96);
        if (A.exOk) {
            std::string res = A.exResult;
            button(ROverlay, {x, y, x + S(170), y + S(34)}, L"Показать в папке", I::folder, 0, [res] {
                std::wstring arg = L"/select,\"" + widen(res) + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
            }, "exshow");
        }
        button(ROverlay, {r.right - S(24) - S(110), y, r.right - S(24), y + S(34)}, L"Закрыть", nullptr, 1, [] { A.exDone = false; A.exportPanel = false; invalidate(0xFF); }, "exclose");
        return;
    }
    A.g.text({x, y, x + w, y + S(28)}, L"Экспорт", A.fTitle, C::text);
    button(ROverlay, {r.right - S(52), y - S(2), r.right - S(20), y + S(30)}, L"", I::close, 2, [] { A.exportPanel = false; invalidate(0xFF); }, "exx");
    y += S(44);
    A.g.text({x, y, x + w, y + S(18)}, L"Формат", A.fSmall, C::text2); y += S(24);
    y += chips(ROverlay, x, y, w, {{"mp4", L"MP4 (H.264)"}, {"webm", L"WebM"}, {"gif", L"GIF"}, {"mp3", L"Только звук MP3"}}, A.exFormat, [](const std::string& v) { A.exFormat = v; invalidate(1 << ROverlay); }, "exfmt") + S(18);
    A.g.text({x, y, x + w, y + S(18)}, L"Разрешение", A.fSmall, C::text2); y += S(24);
    y += chips(ROverlay, x, y, w, {{"480", L"480p"}, {"720", L"720p"}, {"1080", L"1080p"}, {"1440", L"2K"}, {"2160", L"4K"}}, std::to_string(A.exRes), [](const std::string& v) { A.exRes = atoi(v.c_str()); invalidate(1 << ROverlay); }, "exres") + S(18);
    A.g.text({x, y, x + w, y + S(18)}, L"Качество", A.fSmall, C::text2); y += S(24);
    y += chips(ROverlay, x, y, w, {{"0", L"Быстро"}, {"1", L"Рекомендуемое"}, {"2", L"Максимальное"}}, std::to_string(A.exQuality), [](const std::string& v) { A.exQuality = atoi(v.c_str()); invalidate(1 << ROverlay); }, "exq") + S(26);
    double d = A.proj.duration();
    A.g.text({x, y, x + w, y + S(34)}, L"Длительность: " + W(fmtTime(d)), A.fSmall, C::text3);
    button(ROverlay, {r.right - S(24) - S(170), y, r.right - S(24), y + S(36)}, L"Экспортировать", I::share, 1, [d] {
        if (d <= 0) { toast(L"Таймлайн пуст", true); return; }
        startExport();
    }, "exgo");
}

// ======================= window =======================
static void makeFonts() {
    auto mk = [](int px, int weight, const wchar_t* face) {
        return CreateFontW(-S((float)px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
    };
    for (HFONT f : {A.fUI, A.fUIb, A.fSmall, A.fTitle, A.fIcon, A.fIconS, A.fIconL, A.fMono, A.fEdit}) if (f) DeleteObject(f);
    // icon font: Segoe Fluent Icons (Win11) or Segoe MDL2 Assets (Win10)
    static std::wstring iconFace;
    if (iconFace.empty()) {
        iconFace = L"Segoe MDL2 Assets";
        HDC dc = GetDC(nullptr);
        LOGFONTW lf{}; lf.lfCharSet = DEFAULT_CHARSET; wcscpy(lf.lfFaceName, L"Segoe Fluent Icons");
        EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int { *(std::wstring*)p = L"Segoe Fluent Icons"; return 0; }, (LPARAM)&iconFace, 0);
        ReleaseDC(nullptr, dc);
    }
    A.fUI = mk(13, FW_NORMAL, L"Segoe UI");
    A.fUIb = mk(13, FW_SEMIBOLD, L"Segoe UI");
    A.fSmall = mk(12, FW_NORMAL, L"Segoe UI");
    A.fTitle = mk(17, FW_BOLD, L"Segoe UI");
    A.fIcon = mk(15, FW_NORMAL, iconFace.c_str());
    A.fIconS = mk(12, FW_NORMAL, iconFace.c_str());
    A.fIconL = mk(20, FW_NORMAL, iconFace.c_str());
    A.fMono = mk(14, FW_SEMIBOLD, L"Consolas");
    A.fEdit = mk(14, FW_NORMAL, L"Segoe UI");
    if (A.edit) SendMessageW(A.edit, WM_SETFONT, (WPARAM)A.fEdit, TRUE);
}

static void paint(HDC hdc) {
    A.g.resize(A.W, A.H);
    layout();
    unsigned d = A.dirty;
    if (A.exportPanel || A.exporting || A.exDone) d = 0xFF;
    A.g.reset();
    typedef void (*DrawFn)();
    DrawFn fns[RCount] = {drawTop, drawLeft, drawRight, drawCenter, drawTimeline, drawOverlay};
    for (int r = 0; r < RCount; r++) {
        if (!(d & (1u << r))) continue;
        A.hits[r].clear();
        A.g.reset();
        if (r != ROverlay) A.g.push(A.rc[r]);
        fns[r]();
        A.g.reset();
    }
    A.dirty = 0;
    GdiFlush();
    BitBlt(hdc, 0, 0, A.W, A.H, A.g.dc, 0, 0, SRCCOPY);
}

static const Hit* hitAt(int x, int y) {
    int order[] = {ROverlay, RTop, RLeft, RRight, RCenter, RTimeline};
    for (int r : order) {
        if (r == ROverlay && !(A.exportPanel || A.exporting || A.exDone)) continue;
        auto& v = A.hits[r];
        for (auto it = v.rbegin(); it != v.rend(); ++it) if (inRect(it->r, x, y)) return &*it;
        if (r == ROverlay) return nullptr;  // modal
    }
    return nullptr;
}
static Region regionAt(int x, int y) {
    for (int r = 0; r < ROverlay; r++) if (inRect(A.rc[r], x, y)) return (Region)r;
    return RTop;
}

static void onKey(WPARAM vk) {
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    double fr = 1.0 / A.proj.settings.fps;
    if (A.exportPanel && vk == VK_ESCAPE && !A.exporting) { A.exportPanel = false; A.exDone = false; invalidate(0xFF); return; }
    switch (vk) {
        case VK_SPACE: togglePlay(); break;
        case 'S': if (ctrl) { saveNow(); toast(L"Сохранено"); } else splitAtPlayhead(); break;
        case 'B': if (ctrl) splitAtPlayhead(); break;
        case VK_DELETE: case VK_BACK: deleteSelected(shift); break;
        case 'Z': if (ctrl) { if (shift) doRedo(); else doUndo(); } break;
        case 'Y': if (ctrl) doRedo(); break;
        case 'D': if (ctrl) duplicateSelected(); break;
        case 'I': if (ctrl) importDialog(); break;
        case 'O': if (ctrl) openDialog(); break;
        case 'N': if (ctrl) { stopPlayback(); newProject(); } break;
        case 'E': if (ctrl) { A.exportPanel = true; invalidate(0xFF); } break;
        case 'T': if (ctrl) addTextPreset(0); break;
        case VK_LEFT: seek(A.playhead - (shift ? 1 : fr)); break;
        case VK_RIGHT: seek(A.playhead + (shift ? 1 : fr)); break;
        case VK_HOME: seek(0); break;
        case VK_END: seek(A.proj.duration()); break;
        case VK_ESCAPE: A.selId.clear(); invalidate(0xFF); break;
        case VK_OEM_PLUS: case VK_ADD: A.pxPerSec = std::min(1200.0, A.pxPerSec * 1.4); invalidate(1 << RTimeline); break;
        case VK_OEM_MINUS: case VK_SUBTRACT: A.pxPerSec = std::max(2.0, A.pxPerSec / 1.4); invalidate(1 << RTimeline); break;
    }
}

static void checkExternalChange() {
    if (A.proj.path.empty()) return;
    int64_t mt = fileMTime(A.proj.path);
    if (!mt || mt == A.savedMTime) return;
    if (A.drag.mode) return;  // don't fight with an active drag
    Project p; std::string err;
    if (!p.load(A.proj.path, err)) { A.savedMTime = mt; toast(L"Внешнее изменение с ошибкой: " + W(err), true); return; }
    A.savedMTime = mt;
    std::string j = p.toJson().dump(0);
    if (j == A.committed) return;
    A.undo.push_back(A.committed);
    A.redo.clear();
    A.proj = std::move(p);
    A.committed = j;
    if (!A.proj.findClip(A.selId)) A.selId.clear();
    A.editClipId.clear();
    changed();
    toast(L"Проект обновлён извне");
}

static LRESULT CALLBACK EditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { SetFocus(A.hwnd); return 0; }
    if (m == WM_KEYDOWN && w == 'A' && GetKeyState(VK_CONTROL) < 0) { SendMessageW(h, EM_SETSEL, 0, -1); return 0; }
    return DefSubclassProc(h, m, w, l);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE: {
            A.hwnd = h;
            A.s = GetDpiForWindow(h) / 96.f;
            BOOL dark = TRUE;
            DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
            COLORREF cap = cref(C::bg);
            DwmSetWindowAttribute(h, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof cap);
            A.edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, 0, 0, 10, 10, h, (HMENU)100, nullptr, nullptr);
            SetWindowSubclass(A.edit, EditProc, 1, 0);
            A.editBrush = CreateSolidBrush(cref(C::panel3));
            makeFonts();
            DragAcceptFiles(h, TRUE);
            SetTimer(h, 1, 400, nullptr);
            return 0;
        }
        case WM_DPICHANGED: {
            A.s = HIWORD(w) / 96.f;
            makeFonts();
            RECT* r = (RECT*)l;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
            invalidate(0xFF);
            return 0;
        }
        case WM_SIZE: A.W = LOWORD(l); A.H = HIWORD(l); invalidate(0xFF); return 0;
        case WM_GETMINMAXINFO: { auto* mm = (MINMAXINFO*)l; mm->ptMinTrackSize = {S(1060), S(680)}; return 0; }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); paint(dc); EndPaint(h, &ps); return 0; }
        case WM_CTLCOLOREDIT: SetTextColor((HDC)w, cref(C::text)); SetBkColor((HDC)w, cref(C::panel3)); return (LRESULT)A.editBrush;
        case WM_COMMAND:
            if (LOWORD(w) == 100 && !A.editSync) {
                Clip* c = A.proj.findClip(A.editClipId);
                if (!c) break;
                if (HIWORD(w) == EN_CHANGE) {
                    int n = GetWindowTextLengthW(A.edit);
                    std::wstring t(n, 0);
                    GetWindowTextW(A.edit, t.data(), n + 1);
                    t.erase(std::remove(t.begin(), t.end(), L'\r'), t.end());
                    c->text = narrow(t);
                    changed((1 << RCenter) | (1 << RTimeline));
                } else if (HIWORD(w) == EN_KILLFOCUS) commit();
            }
            break;
        case WM_TIMER:
            if (w == 1) checkExternalChange();
            if (w == 3 && nowSec() >= A.toast.until) { KillTimer(h, 3); A.toast.text.clear(); invalidate(1 << RCenter); }
            return 0;
        case WM_APP + 1: {
            {
                std::lock_guard<std::mutex> lk(A.fmx);
                if (!A.hasPending) return 0;
                std::swap(A.shown, A.pending);
                A.boxes = A.pendingBoxes;
                A.hasPending = false;
                if (A.playing) A.playhead = A.pendingT;
            }
            if (A.playing) {
                auto sn = getSnap();
                if (A.playhead >= sn->tl.duration) { stopPlayback(); A.playhead = sn->tl.duration; }
                // auto-scroll timeline with playhead
                RECT b = tlBody();
                int px = tToX(A.playhead);
                if (px > b.right - S(40)) A.scrollT = A.playhead - (b.right - b.left) * 0.2 / A.pxPerSec;
            }
            invalidate((1 << RCenter) | (1 << RTimeline));
            return 0;
        }
        case WM_APP + 3: if (!A.playing) invalidate(1 << RTimeline); return 0;
        case WM_APP + 2:
            invalidate(1 << ROverlay);
            if (w == 1) { if (A.exThread.joinable()) A.exThread.join(); invalidate(0xFF); }
            return 0;
        case WM_MOUSEMOVE: {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            A.mouse = {x, y};
            if (A.active) { A.active({EvDrag, x, y, (w & MK_CONTROL) != 0, (w & MK_SHIFT) != 0}); return 0; }
            const Hit* ht = hitAt(x, y);
            size_t id = ht ? ht->id : 0;
            HCURSOR cur = ht && ht->cur ? ht->cur : LoadCursor(nullptr, IDC_ARROW);
            // trim cursor on clip edges
            if (inRect(tlBody(), x, y)) {
                for (auto& r : tlRows()) if (y >= r.y && y < r.y + r.h)
                    for (auto& c : A.proj.tracks[r.track].clips) {
                        int x0 = tToX(c.start), x1 = tToX(c.end());
                        if (x1 - x0 > S(21) && (std::abs(x - x0) <= S(7) || std::abs(x - x1) <= S(7))) cur = LoadCursor(nullptr, IDC_SIZEWE);
                    }
            }
            SetCursor(cur);
            if (id != A.hoverId) {
                A.hoverId = id;
                invalidate(0xFF);
            }
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0}; TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE: if (A.hoverId) { A.hoverId = 0; invalidate(0xFF); } return 0;
        case WM_SETCURSOR: if (LOWORD(l) == HTCLIENT) return TRUE; break;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            if (GetFocus() != h) SetFocus(h);
            const Hit* ht = hitAt(x, y);
            if (!ht) return 0;
            A.active = ht->fn;
            SetCapture(h);
            A.active({m == WM_LBUTTONDBLCLK ? EvDbl : EvDown, x, y, (w & MK_CONTROL) != 0, (w & MK_SHIFT) != 0});
            return 0;
        }
        case WM_LBUTTONUP: {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            ReleaseCapture();
            if (A.active) { auto fn = A.active; A.active = nullptr; fn({EvUp, x, y, (w & MK_CONTROL) != 0, (w & MK_SHIFT) != 0}); }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &p);
            int dz = GET_WHEEL_DELTA_WPARAM(w);
            bool ctrl = (GET_KEYSTATE_WPARAM(w) & MK_CONTROL) != 0, shift = (GET_KEYSTATE_WPARAM(w) & MK_SHIFT) != 0;
            Region r = regionAt(p.x, p.y);
            if (r == RTimeline) {
                if (ctrl) {
                    double tc = xToT(p.x);
                    A.pxPerSec = std::clamp(A.pxPerSec * (dz > 0 ? 1.25 : 0.8), 2.0, 1200.0);
                    RECT b = tlBody();
                    A.scrollT = std::max(0.0, tc - (p.x - b.left) / A.pxPerSec);
                } else {
                    auto rows = tlRows();
                    int total = rows.empty() ? 0 : rows.back().y + rows.back().h + A.scrollY - rows.front().y + S(12);
                    RECT b = tlBody();
                    int maxY = std::max(0, total - (int)(b.bottom - b.top));
                    // plain wheel: vertical when tracks overflow, otherwise horizontal; Shift: horizontal
                    if (shift || maxY == 0) A.scrollT = std::max(0.0, A.scrollT - dz / 120.0 * S(80) / A.pxPerSec);
                    else A.scrollY = std::clamp(A.scrollY - dz / 2, 0, maxY);
                }
                invalidate(1 << RTimeline);
            } else if (r == RRight) {
                RECT c = card(RRight);
                int viewH = c.bottom - c.top - S(60);
                A.propScroll = std::clamp(A.propScroll - dz / 2, 0, std::max(0, A.propContentH - viewH));
                invalidate(1 << RRight);
            } else if (r == RLeft) {
                A.leftScroll = std::max(0, A.leftScroll - dz / 2);
                invalidate(1 << RLeft);
            }
            return 0;
        }
        case WM_KEYDOWN: onKey(w); return 0;
        case WM_DROPFILES: {
            HDROP d = (HDROP)w;
            POINT p; DragQueryPoint(d, &p);
            UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::string> files;
            for (UINT i = 0; i < n; i++) { wchar_t f[MAX_PATH]; DragQueryFileW(d, i, f, MAX_PATH); files.push_back(narrow(f)); }
            DragFinish(d);
            if (files.size() == 1 && extLower(files[0]) == "json") { stopPlayback(); loadProject(files[0], false); return 0; }
            bool onTl = inRect(A.rc[RTimeline], p.x, p.y);
            double t = onTl ? std::max(0.0, xToT(p.x)) : -1;
            int bad = 0;
            for (auto& f : files) {
                MediaInfo mi = probeMedia(f);
                if (!mi.ok) { bad++; continue; }
                A.proj.addToBin(f);
                std::string err;
                std::string id = ops::addMedia(A.proj, f, "", t, 0, 0, err);
                if (id.empty() && t >= 0) id = ops::addMedia(A.proj, f, A.proj.newTrackId(!mi.hasVideo), t, 0, 0, err);
                if (!id.empty()) { A.selId = id; if (t >= 0) t = A.proj.findClip(id)->end(); }
            }
            if (bad) toast(L"Не поддерживается файлов: " + std::to_wstring(bad), true);
            commit();
            return 0;
        }
        case WM_CLOSE:
            if (A.exporting) { A.exCancel = true; }
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            stopPlayback();
            saveNow();
            { std::lock_guard<std::mutex> lk(A.rmx); A.rQuit = true; }
            A.rcv.notify_all();
            if (A.rthread.joinable()) A.rthread.join();
            MC.stop();
            if (A.exThread.joinable()) A.exThread.join();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    mediaInit();
    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"VEditStudio";
    RegisterClassExW(&wc);
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"VEdit Studio", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT, 1500, 920, nullptr, nullptr, inst, nullptr);
    // size to 85% of work area
    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int ww = (int)((wa.right - wa.left) * 0.86), wh = (int)((wa.bottom - wa.top) * 0.88);
    SetWindowPos(h, nullptr, wa.left + ((wa.right - wa.left) - ww) / 2, wa.top + ((wa.bottom - wa.top) - wh) / 2, ww, wh, SWP_NOZORDER);
    int argc; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc > 1) {
        std::string p = narrow(argv[1]);
        if (fileExists(p)) loadProject(p, false); else loadProject(p, true);
    } else {
        std::string last; readFile(documentsDir() + "/last-project.txt", last);
        if (!last.empty() && fileExists(last)) loadProject(last, false); else newProject();
    }
    publishSnapshot();
    A.rthread = std::thread(renderLoop);
    MC.start();
    // fit timeline on open
    (void)show;
    ShowWindow(h, SW_SHOWNORMAL);
    {
        RECT cr; GetClientRect(h, &cr); A.W = cr.right; A.H = cr.bottom; layout();
        RECT b = tlBody();
        double d = A.proj.duration();
        if (d > 0) A.pxPerSec = std::clamp((b.right - b.left - S(60)) / d, 2.0, 400.0);
    }
    requestRender();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
