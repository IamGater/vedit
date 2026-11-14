// VEdit Studio — native Win32/GDI editor UI (dark, CapCut-like). Low RAM: no GPU stack, preview decoded
// at preview resolution, decoders closed when idle. Immediate-mode drawing into one back buffer.
#include "export.hpp"
#include "audio.hpp"
#include "subtitles.hpp"
#include "tracker.hpp"
#include "matting.hpp"
#include "planar.hpp"
#include "stabilize.hpp"
#include "transcode.hpp"
#include "beats.hpp"
#include "audiofx.hpp"
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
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
#include <unordered_map>

using namespace ve;

// ======================= theme =======================
namespace C {
const uint32_t bg = 0x0e0e10, panel = 0x19191c, panel2 = 0x222226, panel3 = 0x2b2b30, panel4 = 0x37373d,
               border = 0x2c2c31, text = 0xececf1, text2 = 0xa0a0ab, text3 = 0x6c6c78, accent = 0x22d3ee,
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
        rad = std::min(rad, std::min((r.right - r.left) / 2.f, (r.bottom - r.top) / 2.f));
        float L = (float)r.left, T = (float)r.top, R = (float)r.right, B = (float)r.bottom;
        auto mx3 = [](float a1, float b1, float c1) { return std::max(a1, std::max(b1, c1)); };
        auto mn4 = [](float a1, float b1, float c1, float d1) { return std::min(std::min(a1, b1), std::min(c1, d1)); };
        auto cov = [&](float x, float y, float inset, float rr) {
            float l = L + inset, t = T + inset, ri = R - inset, b = B - inset;
            float edge = mn4(x - l, ri - x, y - t, b - y);
            if (rr <= 0) return std::clamp(edge + 0.5f, 0.f, 1.f);
            float dx = mx3(l + rr - x, 0.f, x - (ri - rr));
            float dy = mx3(t + rr - y, 0.f, y - (b - rr));
            float v = (dx > 0 && dy > 0) ? rr - std::sqrt(dx * dx + dy * dy) + 0.5f : edge + 0.5f;
            return std::clamp(v, 0.f, 1.f);
        };
        auto covAt = [&](float fx, float fy) {
            float v = cov(fx, fy, 0, rad);
            if (ring > 0) v -= cov(fx, fy, ring, std::max(0.f, rad - ring));
            return v;
        };
        int irad = (int)std::ceil(rad) + 1;
        int band = ring > 0 ? std::max(irad, (int)std::ceil(ring) + 2) : irad;  // outline: only this band is drawn
        // Per row: per-pixel coverage only near the left/right ends (corners, side edges); the long middle of
        // the row has one coverage value (1 inside, the top/bottom edge's value on edge rows). Cost ~ perimeter.
        int zw = band;
        int midL = std::max((int)q.left, (int)r.left + zw), midR = std::min((int)q.right, (int)r.right - zw);
        for (int y = q.top; y < q.bottom; y++) {
            uint32_t* row = px + (size_t)y * w;
            float fy = y + 0.5f;
            bool bandRow = y < r.top + band || y >= r.bottom - band;
            int xa = q.left, xb = q.right;
            if (midL < midR) {
                // middle span
                if (ring > 0 && !bandRow) {}  // outline interior: nothing
                else {
                    float v = bandRow || ring > 0 ? covAt((L + R) / 2, fy) : 1.f;
                    if (v >= 0.999f && a >= 0.999f) std::fill(row + midL, row + midR, c);
                    else if (v > 0.003f) { float al = v * a; for (int k = midL; k < midR; k++) row[k] = bl(row[k], c, al); }
                }
                xb = midL;  // left part below, right part after
            }
            for (int x = xa; x < xb; x++) { float v = covAt(x + 0.5f, fy); if (v > 0.003f) row[x] = bl(row[x], c, v * a); }
            if (midL < midR)
                for (int x = midR; x < q.right; x++) { float v = covAt(x + 0.5f, fy); if (v > 0.003f) row[x] = bl(row[x], c, v * a); }
        }
    }
    void text(RECT r, const std::wstring& t, HFONT f, uint32_t c, UINT fmt = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
        SelectObject(dc, f);
        SetTextColor(dc, cref(c));
        if ((fmt & DT_SINGLELINE) && !(fmt & (DT_WORDBREAK | DT_CALCRECT)) && t.find(L'\n') == std::wstring::npos) {
            int n = (int)t.size();
            if (!n) return;
            SIZE sz{};
            GetTextExtentPoint32W(dc, t.c_str(), n, &sz);
            int availW = r.right - r.left;
            std::wstring el;
            const wchar_t* s = t.c_str();
            if (sz.cx > availW && !(fmt & DT_NOCLIP)) {  // end ellipsis
                SIZE ew{}; GetTextExtentPoint32W(dc, L"\u2026", 1, &ew);
                int fit = 0; SIZE tmp{};
                GetTextExtentExPointW(dc, s, n, std::max(0, availW - (int)ew.cx), &fit, nullptr, &tmp);
                el.assign(s, (size_t)fit); el += L"\u2026";
                s = el.c_str(); n = (int)el.size();
                GetTextExtentPoint32W(dc, s, n, &sz);
            }
            int x = (fmt & DT_CENTER) ? r.left + (availW - sz.cx) / 2 : (fmt & DT_RIGHT) ? r.right - sz.cx : r.left;
            int y = (fmt & DT_VCENTER) ? r.top + (r.bottom - r.top - sz.cy) / 2 : (fmt & DT_BOTTOM) ? r.bottom - sz.cy : r.top;
            ExtTextOutW(dc, x, y, (fmt & DT_NOCLIP) ? 0 : ETO_CLIPPED, &r, s, (UINT)n, nullptr);
            return;
        }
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
struct Hit { RECT r; std::function<void(const MouseEv&)> fn; size_t id; HCURSOR cur; std::wstring tip; };

struct Snapshot { Project p; Timeline tl; };

struct Toast { std::wstring text; double until = 0; bool error = false; };

struct App {
    HWND hwnd = nullptr, edit = nullptr;
    float s = 1;
    Gfx g;
    HFONT fUI{}, fUIb{}, fSmall{}, fTiny{}, fMicro{}, fSym{}, fTitle{}, fHuge{}, fIcon{}, fIconS{}, fIconL{}, fIconXL{}, fMono{}, fEdit{};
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
    int exRes = 1080, exQuality = 1; std::string exFormat = "mp4", exAudioFmt = "mp3";
    bool exIsAudio = false;           // the running/finished export is sound only
    // voice recording: 0 idle, 1 countdown, 2 recording
    Recorder rec; int recState = 0; double recCountEnd = 0, recStartT = 0; bool recMonitor = false; std::string recPath;
    // loudness normalisation runs on a worker; results applied on the UI thread
    std::atomic<bool> loudBusy{false}; std::mutex loudMx; std::vector<std::pair<std::string, double>> loudRes; std::string loudMsg;
    std::string exCodec = "h264"; bool exGpu = true, exAlpha = false;
    std::string exEncUsed;
    std::mutex hwMx; std::map<std::string, std::string> hwEnc; bool hwKnown = false;  // codec -> GPU encoder ("" = none)
    // player view
    double pvZoom = 0;            // 0 = fit to the player, else screen px per canvas px
    double panX = 0, panY = 0;    // pan offset of the zoomed canvas (screen px)
    bool panning = false; POINT panStart{}; double panOX = 0, panOY = 0;
    int prW = 0;                  // on-screen canvas width of the last paint (renderer boxes are scaled to it)
    std::string safeZone;         // "", tiktok, reels, shorts, tv
    bool fullPreview = false; WINDOWPLACEMENT savedPlace{sizeof(WINDOWPLACEMENT)}; LONG savedStyle = 0;
    // derived media: background proxy maker
    std::atomic<bool> proxies{true}, rReset{false};
    std::thread pxThread; std::mutex pxMx; std::deque<std::string> pxQueue; bool pxBusy = false; std::atomic<bool> pxQuit{false};
    std::atomic<double> pxProg{0}; std::string pxName;
    std::function<void()> jobDone;  // runs on the UI thread when the modal background job finishes
    // timeline interaction
    struct Drag {
        int mode = 0;  // 1 move, 2 trimL, 3 trimR, 4 scrub, 5 media-drop, 6 preview-move, 7 preview-scale, 10 effect-area move, 11 effect-area size, 12 pin corner
        std::string id; double t0 = 0, origStart = 0, origIn = 0, origDur = 0; int mx = 0, my = 0;
        int targetRow = -1; bool newTrack = false; double ghostStart = 0; bool moved = false;
        std::string mediaPath; double ox = 0, oy = 0, oscale = 1, odist = 1;
        bool ctrl = false;
        Clip orig;  // clip at mouse-down (trims are computed from it)
    } drag;
    std::string editClipId;  // text clip currently bound to the edit box
    int lastPreviewW = 0, lastPreviewH = 0;  // preview picture size (A.boxes are in these pixels)
    // CapCut-style shell
    bool home = false;               // start screen
    std::string rightTab;            // active properties tab
    int popup = 0; RECT popupAnchor{};  // 1 = aspect-ratio menu, 2 = preview zoom, 3 = safe zones
    std::wstring tipText; bool tipShow = false; POINT tipPos{}; RECT tipRect{};
    // UI animation: tweens keyed by widget id, advanced by time at draw; timer 9 repaints regions still moving
    struct Tween { float cur = 0, tgt = 0; double t = 0; };
    std::unordered_map<size_t, Tween> tw; unsigned animMask = 0; bool animTimer = false; double twPrune = 0;
    std::map<std::string, bool> secOpen;  // collapsible sections (per session)
    std::string rpKey; int lpKey = -1; bool modalPrev = false;
    bool snapping = true;
    std::string dragKind; std::wstring dragLabel;  // library drag payload (media/text/transition/filter/anim_in/anim_out)
    std::string libSel;              // highlighted library item
    // auto subtitles
    bool subPanel = false;
    WhisperSetup subSetup;
    std::thread subThread;
    std::atomic<bool> subRunning{false}, subCancel{false};
    std::atomic<double> subProg{0};
    std::mutex subMx; std::string subStage, subError;
    bool subDone = false, subOk = false, subInstall = false; int subCount = 0;
    std::shared_ptr<Project> subResult;
    std::string subLang = "auto", subModel = "turbo", subStyle = "classic", subPos = "bottom", subAnim = "pop", subScope = "all";
    int subWords = 1; bool subUpper = false;
    // object tracking
    bool trkSelect = false, trkDragging = false; std::string trkSelClip, trkAddTo; POINT trkA{}, trkB{};
    std::thread trkThread; std::atomic<bool> trkRunning{false}, trkCancel{false}; std::atomic<double> trkProg{0};
    std::mutex trkMx; std::string trkStage, trkError; bool trkOk = false, trkInstall = false;
    std::shared_ptr<Project> trkResult; std::string trkResultId;
    std::wstring jobTitle = L"Отслеживание объекта";
    // multi-selection, clipboard, eyedropper
    std::set<std::string> multi;
    std::vector<Clip> clipboard;
    std::vector<std::string> clipboardTracks;
    std::string eyedropClip;  // chroma-key colour picking mode
    int leftContentH = 0;
    // panel scrolling: real visible heights (measured while drawing), smooth wheel targets
    int leftViewH = 0, propViewH = 0;
    double leftTarget = 0, propTarget = 0, tlYTarget = 0;
    int tlContentH = 0, tlViewH = 0;
    bool editSync = false;
} A;

static int S(float v) { return (int)std::lround(v * A.s); }
static size_t hid(const std::string& k) { return std::hash<std::string>()(k); }
static void invalidate(unsigned mask) { A.dirty |= mask; InvalidateRect(A.hwnd, nullptr, FALSE); }
// Smoothly follow `target` (exponential, time constant tau seconds). The first time an id is seen it starts
// at the target (no animation on first paint). Keeps the region repainting (~60 fps) until it settles.
static float tween(size_t id, float target, int region, float tau = 0.07f, float eps = 0.004f) {
    double now = nowSec();
    auto it = A.tw.find(id);
    if (it == A.tw.end()) { A.tw[id] = {target, target, now}; return target; }
    auto& w = it->second;
    float dt = (float)std::min(1.0, now - w.t);
    w.cur = w.tgt + (w.cur - w.tgt) * std::exp(-dt / tau);
    w.t = now;
    w.tgt = target;
    if (std::fabs(w.cur - w.tgt) > eps) {
        A.animMask |= 1u << region;
        if (!A.animTimer) { A.animTimer = true; SetTimer(A.hwnd, 9, 15, nullptr); }
    } else w.cur = w.tgt;
    return w.cur;
}
static void tweenStart(size_t id, float from, float to) { A.tw[id] = {from, to, nowSec()}; }
static uint32_t mixc(uint32_t a, uint32_t b, float t);
// regions a rectangle covers (to repaint only what was under a tooltip)
static unsigned regionsUnder(const RECT& r) {
    unsigned m = 1u << 5;  // ROverlay
    for (int i = 0; i < 5; i++) { RECT q; if (IntersectRect(&q, &r, &A.rc[i])) m |= 1u << i; }
    return m;
}
static void tweenStart(size_t id, float from, float to);
static size_t hid(const std::string& s);
static void toast(const std::wstring& t, bool err = false) {
    if (A.toast.text.empty() || nowSec() >= A.toast.until) tweenStart(hid("toastin"), 0.f, 1.f);
    A.toast = {t, nowSec() + (err ? 4.0 : 2.5), err}; invalidate(1 << RCenter); SetTimer(A.hwnd, 3, 300, nullptr);
}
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
static std::atomic<bool> gBeatBusy{false};
static std::atomic<double> gBeatProg{0};
static void queueBeatAnalysis(const Project& p) {
    if (gBeatBusy) return;
    auto miss = missingBeats(p);
    if (miss.empty()) return;
    gBeatBusy = true; gBeatProg = 0;
    std::thread([miss] {
        mediaInit();
        for (size_t i = 0; i < miss.size(); i++) {
            std::shared_ptr<const BeatInfo> b; std::string e;
            size_t n = miss.size();
            analyzeBeats(miss[i], b, [i, n](double f) { gBeatProg = (i + f) / n; PostMessageW(A.hwnd, WM_APP + 6, 0, 0); return true; }, e);
        }
        gBeatBusy = false;
        PostMessageW(A.hwnd, WM_APP + 9, 0, 0);
    }).detach();
}
static unsigned gProjGen = 0;                 // bumps on every project change (timeline cache key)
static std::atomic<unsigned> gMediaGen{0};     // bumps when thumbnails / waveforms arrive
static void changed(unsigned mask = 0xFF) { gProjGen++; publishSnapshot(); requestRender(); invalidate(mask); queueBeatAnalysis(A.proj); }
static void saveNow() {
    if (A.proj.path.empty()) return;
    if (A.proj.save()) A.savedMTime = fileMTime(A.proj.path);
}
// Empty tracks pile up after moving clips around and push the main track out of view: drop them
// (the first video track and the first audio track always stay).
static void pruneEmptyTracks(Project& p) {
    int firstV = -1, firstA = -1;
    for (int i = 0; i < (int)p.tracks.size(); i++) {
        if (!p.tracks[i].audio && firstV < 0) firstV = i;
        if (p.tracks[i].audio && firstA < 0) firstA = i;
    }
    std::vector<Track> keep;
    for (int i = 0; i < (int)p.tracks.size(); i++)
        if (!p.tracks[i].clips.empty() || i == firstV || i == firstA) keep.push_back(std::move(p.tracks[i]));
    p.tracks = std::move(keep);
    // a transition only works between two clips that touch: once they are moved apart (or the previous clip
    // is gone) the icon would just mislead, so drop it — CapCut does the same
    for (auto& t : p.tracks)
        for (size_t i = 0; i < t.clips.size(); i++) {
            Clip& c = t.clips[i];
            if (c.transition.type.empty()) continue;
            bool touches = i > 0 && std::fabs(c.start - t.clips[i - 1].end()) <= 0.05;
            bool overlap = i > 0 && c.start < t.clips[i - 1].end();  // transition tails overlap the previous clip
            if (!touches && !overlap) c.transition = {};
        }
}
// ---------- panel scrolling ----------
static int scrollMax(int content, int view) { return std::max(0, content - view); }
static void wheelPanel(int& cur, double& target, int content, int view, int dz) {
    target = std::clamp(target - dz * 0.6, 0.0, (double)scrollMax(content, view));
    (void)cur;
    SetTimer(A.hwnd, 6, 15, nullptr);  // animate towards the target (smooth scrolling)
}
// one animation step; true while still moving
static bool stepPanel(int& cur, double target) {
    double d = target - cur;
    if (std::fabs(d) < 1) { cur = (int)std::lround(target); return false; }
    int stepPx = (int)std::lround(d * 0.35);
    if (stepPx == 0) stepPx = d > 0 ? 1 : -1;
    cur += stepPx;
    return true;
}
// discrete edit finished: push undo, autosave
static void commit() {
    pruneEmptyTracks(A.proj);
    std::string j = A.proj.toJson().dump(0);
    if (j == A.committed) { changed(); return; }
    A.undo.push_back(A.committed);
    if (A.undo.size() > 300) A.undo.erase(A.undo.begin());
    A.redo.clear();
    A.committed = j;
    saveNow();
    changed();
}
static void pruneSelection() {
    if (!A.proj.findClip(A.selId)) A.selId.clear();
    for (auto it = A.multi.begin(); it != A.multi.end();) it = A.proj.findClip(*it) ? std::next(it) : A.multi.erase(it);
}
static bool restore(const std::string& j) {
    Json js; std::string err;
    if (!Json::parse(j, js, &err)) return false;
    Project p; p.path = A.proj.path; p.dir = A.proj.dir;
    if (!p.fromJson(js, err)) return false;
    A.proj = std::move(p);
    pruneSelection();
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
static void addRecent(const std::string& path);
static void updateTitle() {
    addRecent(A.proj.path);
    std::wstring t = L"VEdit Studio — " + W(fileName(A.proj.path));
    SetWindowTextW(A.hwnd, t.c_str());
}
// ---------- GUI preferences (%LOCALAPPDATA%\\VEdit\\gui.json) ----------
static void savePrefs() {
    Json j = Json::object();
    j["proxies"] = A.proxies ? 1.0 : 0.0;
    j["safe_zone"] = A.safeZone;
    j["export_gpu"] = A.exGpu ? 1.0 : 0.0;
    j["export_codec"] = A.exCodec;
    writeFileAtomic(appDataDir() + "\\gui.json", j.dump());
}
static void loadPrefs() {
    std::string s; Json j;
    if (!readFile(appDataDir() + "\\gui.json", s) || !Json::parse(s, j) || !j.isObj()) return;
    A.proxies = j.get("proxies", 1.0) != 0;
    A.safeZone = j.get("safe_zone", "");
    A.exGpu = j.get("export_gpu", 1.0) != 0;
    A.exCodec = j.get("export_codec", "h264");
    setProxiesEnabled(A.proxies);
}

// ---------- derived media: preview proxies (background, non-blocking) ----------
static void queueProxies(const std::vector<std::string>& files) {
    if (!A.proxies) return;
    std::vector<std::string> add;
    for (auto& f : files) if (wantsProxy(f)) add.push_back(f);
    if (add.empty()) return;
    {
        std::lock_guard<std::mutex> lk(A.pxMx);
        for (auto& f : add) if (std::find(A.pxQueue.begin(), A.pxQueue.end(), f) == A.pxQueue.end()) A.pxQueue.push_back(f);
        if (A.pxBusy) return;
        A.pxBusy = true;
    }
    if (A.pxThread.joinable()) A.pxThread.join();
    A.pxQuit = false;
    A.pxThread = std::thread([] {
        mediaInit();
        for (;;) {
            std::string f;
            {
                std::lock_guard<std::mutex> lk(A.pxMx);
                if (A.pxQueue.empty() || A.pxQuit) { A.pxBusy = false; A.pxQueue.clear(); break; }
                f = A.pxQueue.front(); A.pxName = fileName(f);
            }
            A.pxProg = 0;
            PostMessageW(A.hwnd, WM_APP + 6, 0, 0);
            std::string err;
            makeProxy(f, [](double v, const std::string&) { A.pxProg = v; PostMessageW(A.hwnd, WM_APP + 6, 0, 0); return !A.pxQuit.load(); }, err);
            { std::lock_guard<std::mutex> lk(A.pxMx); if (!A.pxQueue.empty()) A.pxQueue.pop_front(); }
            A.rReset = true;  // preview reopens its decoders and picks the proxy up
            PostMessageW(A.hwnd, WM_APP + 6, 1, 0);
        }
        PostMessageW(A.hwnd, WM_APP + 6, 1, 0);
    });
}
static std::vector<std::string> projectMedia() {
    std::vector<std::string> v;
    std::set<std::string> seen;
    for (auto& t : A.proj.tracks) for (auto& c : t.clips) if (!c.src.empty() && (c.type == ClipType::Video || c.type == ClipType::Audio) && seen.insert(A.proj.mediaPath(c)).second) v.push_back(A.proj.mediaPath(c));
    for (auto& m : A.proj.media) { std::string f = resolvePath(A.proj.dir, m); if (guessTypeFromPath(f) != ClipType::Image && seen.insert(f).second) v.push_back(f); }
    return v;
}
static void trkRun(std::function<void()> body);
static bool trkProgress(double f, const std::string& s);
// Formats Windows can't decode (MKV/WebM/AV1/ProRes...): convert once (modal job with progress), then continue.
static void withPlayable(const std::vector<std::string>& files, std::function<void()> cont) {
    std::vector<std::string> need;
    for (auto& f : files) if (needsCompat(f)) need.push_back(f);
    if (need.empty()) { cont(); return; }
    A.trkInstall = false; A.jobTitle = L"Конвертация в совместимый формат";
    A.jobDone = cont;
    trkRun([need] {
        std::string err;
        A.trkOk = true;
        for (size_t i = 0; i < need.size(); i++) {
            size_t n = need.size();
            if (!makeCompat(need[i], [i, n](double f, const std::string& s) { return trkProgress((i + f) / n, s); }, err)) { A.trkOk = false; break; }
        }
        std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err == "cancelled" ? "Отменено" : err;
    });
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
    pruneEmptyTracks(A.proj);
    A.committed = A.proj.toJson().dump(0);
    A.undo.clear(); A.redo.clear();
    A.leftScroll = 0; A.propScroll = 0; A.leftTarget = 0; A.propTarget = 0;
    A.selId.clear(); A.multi.clear(); A.playhead = 0; A.scrollT = 0; A.scrollY = 0; A.tlYTarget = 0;
    A.savedMTime = fileMTime(A.proj.path);
    updateTitle();
    changed();
    PostMessageW(A.hwnd, WM_APP + 7, 0, 0);  // check media: conversions / proxies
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
        if (A.recState == 2 && !A.recMonitor) std::fill(out, out + 2 * n, 0.f);
        A.audioPos = t + (double)n / rate;
    });
    requestRender();
    invalidate(0xFF);
}
static void togglePlay() { if (A.playing) stopPlayback(); else startPlayback(); }
static double frameSnap(double t) { double f = A.proj.settings.fps; return std::round(t * f) / f; }
static RECT tlBody();
static void seek(double t) {
    if (A.playing) stopPlayback();
    A.playhead = std::max(0.0, frameSnap(t));
    if (A.drag.mode != 4 && A.drag.mode != 8 && A.pxPerSec > 0 && !IsRectEmpty(&A.rc[RTimeline])) {  // scrubbing scrolls via the edge timer
        RECT b = tlBody();
        double vis = (b.right - b.left) / A.pxPerSec, margin = S(30) / A.pxPerSec;
        if (A.playhead < A.scrollT + margin * 0.5) A.scrollT = std::max(0.0, A.playhead - vis * 0.2);
        else if (A.playhead > A.scrollT + vis - margin) A.scrollT = std::max(0.0, A.playhead - vis * 0.8);
    }
    requestRender();
    invalidate((1 << RTimeline) | (1 << RCenter) | (1 << RRight));
}

static void renderLoop() {
    mediaInit();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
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
        if (A.rReset.exchange(false)) r.clear();
        r.useProxies = A.proxies;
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
    std::mutex m; std::condition_variable cv; std::vector<std::thread> th; bool quit = false;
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
                gMediaGen++;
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
                gMediaGen++;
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
    // several workers: a long project needs a decoder seek per clip; each worker keeps its own decoder and
    // releases it as soon as the queue is empty, so the extra memory is only used while thumbnails load
    void start() {
        int n = (int)std::clamp(std::thread::hardware_concurrency() / 4u, 1u, 3u);
        for (int i = 0; i < n; i++) th.emplace_back([this] { run(); });
    }
    void stop() { { std::lock_guard<std::mutex> lk(m); quit = true; } cv.notify_all(); for (auto& t : th) if (t.joinable()) t.join(); }
} MC;

static void drawWave(const Clip& cl, const std::string& path, RECT band, uint32_t wc, bool centred) {
    if (cl.freeze) return;  // freeze frames are silent
    const std::vector<float>* pk = MC.wave(path);
    if (!pk || pk->empty()) return;
    int mid = centred ? (band.top + band.bottom) / 2 : band.bottom - S(1), amp = centred ? (band.bottom - band.top) / 2 - S(2) : band.bottom - band.top - S(2);
    double g = cl.mute ? 0 : std::min(2.0, cl.volume * std::pow(10.0, cl.gainDb / 20));  // shows normalisation gain too
    // straight into the back buffer (a fill() per column cost a GdiFlush and a rect clip each)
    GdiFlush();
    RECT q = A.g.clip;
    int x0 = std::max(band.left, q.left), x1 = std::min(band.right, q.right);
    bool linear = !cl.speedCurve.animated() && !cl.reverse && !cl.freeze;  // most clips: no curve integration per pixel
    float alpha = centred ? 0.8f : 0.85f, gain = (float)(std::sqrt(g) * (centred ? 1.6 : 2.2));
    for (int x = x0; x < x1; x++) {
        double lt = (x - band.left) / A.pxPerSec;
        double t = linear ? cl.in + std::min(lt, cl.duration) * cl.speed : cl.sourceAt(lt);
        size_t k = (size_t)(std::max(0.0, t) * 50);
        if (k >= pk->size()) { if (cl.reverse) continue; break; }
        int a = std::min(amp, std::max(1, (int)((*pk)[k] * amp * gain)));
        int ya = std::max((int)q.top, mid - a), yb = std::min((int)q.bottom, centred ? mid + a : mid);
        for (int y = ya; y < yb; y++) { uint32_t& px = A.g.px[(size_t)y * A.g.w + x]; px = Gfx::bl(px, wc, alpha); }
    }
}
static void drawBeatTicks(const Clip& cl, const std::string& path, RECT band) {
    auto bi = cachedBeats(path);
    if (!bi || cl.freeze) return;
    double s0 = std::min(cl.sourceAt(0), cl.sourceAt(cl.duration)), s1 = std::max(cl.sourceAt(0), cl.sourceAt(cl.duration));
    for (size_t i = 0; i < bi->t.size(); i++) {
        double b = bi->t[i];
        if (b < s0 || b > s1) continue;
        int x = band.left + (int)std::lround(cl.localOf(b) * A.pxPerSec);
        if (x < A.g.clip.left || x >= A.g.clip.right) continue;
        int hgt = (int)((band.bottom - band.top) * (0.35f + 0.65f * bi->strength[i]));
        A.g.fill({x, band.bottom - hgt, x + 1, band.bottom}, 0xffd60a, 0.75f);
    }
}
static void drawClipMedia(const Clip& cl, RECT cr, int rowH, bool off) {
    std::string path = cl.src.empty() ? std::string() : A.proj.mediaPath(cl);
    if ((cl.type == ClipType::Video || cl.type == ClipType::Image) && rowH > S(40)) {
        MediaInfo mi = probeMedia(path);
        int waveH = cl.type == ClipType::Video && mi.hasAudio ? S(16) : 0;  // sound strip under the frames (CapCut-style)
        int th = rowH - S(4) - waveH;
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
            double t = cl.type == ClipType::Image ? 0 : cl.sourceAt(std::min(local, cl.duration));
            t = std::round(t / q) * q;
            if (const Frame* f = MC.thumb(path, t, th)) if (f->valid()) A.g.image(*f, x, cr.top + S(2));
            if (cl.type == ClipType::Image && x + tw >= cr.right) break;
        }
        A.g.fill({cr.left, cr.top, cr.right, cr.top + S(24)}, 0x000000, 0.45f);
        if (waveH) {
            RECT band{cr.left, cr.bottom - waveH, cr.right, cr.bottom};
            A.g.fill(band, 0x0b2a30, 1);
            drawWave(cl, path, band, cl.mute ? C::text3 : 0x4fd8e8, false);
            drawBeatTicks(cl, path, band);
        }
        if (off) A.g.fill(cr, C::panel, 0.55f);
    } else if (cl.type == ClipType::Audio || (cl.type == ClipType::Video && rowH <= S(40))) {
        RECT band{cr.left, cr.top + S(10), cr.right, cr.bottom - S(2)};
        drawWave(cl, path, band, mix(cl.type == ClipType::Audio ? C::cAudio : C::cVideo, 0xffffff, 0.35f), true);
        drawBeatTicks(cl, path, band);
    }
}

// ======================= widgets =======================
static void addHit(Region rg, RECT r, size_t id, std::function<void(const MouseEv&)> fn, HCURSOR cur = nullptr, const std::wstring& tip = {}) {
    RECT q; if (!IntersectRect(&q, &r, &A.g.clip)) return;
    A.hits[rg].push_back({q, std::move(fn), id, cur, tip});
}
static bool hovered(size_t id) { return A.hoverId == id; }
static bool inRect(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

// style: 0 subtle, 1 accent, 2 ghost (icon button), 3 selected chip, 4 ghost toggled-on
static void button(Region rg, RECT r, const std::wstring& label, const wchar_t* icon, int style, std::function<void()> fn,
                   const std::string& key = {}, const std::wstring& tip = {}, bool enabled = true) {
    size_t id = hid(std::to_string(rg) + "b" + (key.empty() ? narrow(label) + (icon ? narrow(icon) : "") : key));
    bool hv = hovered(id) && enabled;
    float a = tween(id, hv ? 1.f : 0.f, rg);
    if (style == 1) A.g.round(r, (float)S(7), mixc(C::accent, C::accentHi, a));
    else if (style == 3) A.g.round(r, (float)S(7), mixc(mix(C::panel3, C::accent, 0.22f), mix(C::panel4, C::accent, 0.34f), a));
    else if (style == 2 || style == 4) { if (a > 0.01f) A.g.round(r, (float)S(7), C::panel3, a); }
    else A.g.round(r, (float)S(7), mixc(C::panel3, C::panel4, a));
    if (style == 3) A.g.round(r, (float)S(7), C::accent, 0.9f, (float)S(1.2f));
    uint32_t fg = !enabled ? C::text3 : style == 1 ? C::accentText : (style == 3 || style == 4) ? C::accentHi : C::text;
    int iw = icon ? S(16) : 0;
    int gap = icon && !label.empty() ? S(7) : 0;
    int tw = label.empty() ? 0 : A.g.textW(label, style == 1 ? A.fUIb : A.fUI);
    int x = (r.left + r.right - (iw + gap + tw)) / 2;
    if (icon) A.g.text({x, r.top, x + iw + S(2), r.bottom}, icon, A.fIcon, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (!label.empty()) A.g.text({x + iw + gap, r.top, r.right, r.bottom}, label, style == 1 ? A.fUIb : A.fUI, fg);
    addHit(rg, r, id, [fn, enabled](const MouseEv& e) { if (e.type == EvUp && enabled) fn(); }, nullptr, tip);
}

static std::wstring fmtVal(double v, int mode) {
    wchar_t b[32];
    if (mode == 1) swprintf(b, 32, L"%d%%", (int)std::lround(v * 100));
    else if (mode == 2) swprintf(b, 32, L"%.1f с", v);
    else if (mode == 3) swprintf(b, 32, L"%d°", (int)std::lround(v));
    else if (mode == 4) swprintf(b, 32, L"%.2fx", v);
    else if (mode == 5) swprintf(b, 32, L"%+d", (int)std::lround(v * 100));
    else if (mode == 6) swprintf(b, 32, L"%+d", (int)std::lround((v - 0.5) * 100));
    else if (mode == 7) swprintf(b, 32, L"%+.2f", v);
    else if (mode == 8) swprintf(b, 32, L"%+.0f дБ", v);
    else swprintf(b, 32, L"%d", (int)std::lround(v));
    return b;
}

// Slider row: label, value, track. set(v, final). kf: -1 none, 0 not keyed, 1 animated, 2 key at playhead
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
        addHit(rg, kr, kid, [kfToggle](const MouseEv& e) { if (e.type == EvUp && kfToggle) kfToggle(); }, nullptr,
               kf == 2 ? L"Удалить ключевой кадр" : L"Добавить ключевой кадр в позиции курсора — для анимации");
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
    }, LoadCursor(nullptr, IDC_HAND), L"Перетащите. Двойной щелчок — сброс");
}

static int chips(Region rg, int x, int y, int w, const std::vector<std::pair<std::string, std::wstring>>& opts,
                 const std::string& cur, std::function<void(const std::string&)> pick, const std::string& key) {
    int cx = x, cy = y, ch = S(28), gap = S(6);
    for (auto& [val, lab] : opts) {
        int cw = A.g.textW(lab, A.fUI) + S(22);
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
        if (c == 0) A.g.round(r, sz / 2.f, C::panel4, 1, (float)S(1));
        if (sel || hovered(id)) A.g.round({r.left - S(3), r.top - S(3), r.right + S(3), r.bottom + S(3)}, sz / 2.f + S(3), sel ? C::accent : C::text3, 1, (float)S(1.6f));
        RGBA rc; if (c < 0) rc = {0, 0, 0, 0}; else rc = {uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c), 255};
        RGBA keep = cur;
        addHit(rg, r, id, [pick, rc, keep](const MouseEv& e) {
            if (e.type != EvUp) return;
            RGBA v = rc;
            if (v.a && keep.a && keep.a < 255) v.a = keep.a;  // keep translucency of backgrounds
            pick(v);
        }, nullptr, c < 0 ? L"Без цвета" : L"");
        cx += sz + gap;
    }
    return cy + sz - y;
}

static void toggle(Region rg, RECT r, const std::wstring& label, bool on, std::function<void(bool)> set) {
    size_t id = hid(std::to_string(rg) + "t" + narrow(label));
    A.g.text({r.left, r.top, r.right - S(44), r.bottom}, label, A.fUI, C::text);
    RECT sw{r.right - S(36), (r.top + r.bottom) / 2 - S(10), r.right, (r.top + r.bottom) / 2 + S(10)};
    float hvA = tween(id, hovered(id) ? 1.f : 0.f, rg);
    float k = tween(id ^ 0x9e3779b97f4a7c15ull, on ? 1.f : 0.f, rg, 0.05f);
    A.g.round(sw, (float)S(10), mixc(mixc(C::panel3, C::panel4, hvA), C::accent, k));
    int kx = sw.left + S(2) + (int)std::lround(k * (sw.right - sw.left - S(20)));
    A.g.round({kx, sw.top + S(2), kx + S(16), sw.bottom - S(2)}, (float)S(8), mixc(C::text2, 0xffffff, k));
    addHit(rg, r, id, [set, on](const MouseEv& e) { if (e.type == EvUp) set(!on); });
}

static void sectionTitle(int x, int& y, int w, const std::wstring& t) {
    y += S(6);
    A.g.text({x, y, x + w, y + S(20)}, t, A.fUIb, C::text);
    y += S(28);
}
// Collapsible section header. Starts open when defOpen or when the section already changes something (`used`).
// Returns whether its content should be drawn.
static bool section(Region rg, int x, int& y, int w, const std::wstring& t, const std::string& key, bool defOpen, bool used = false) {
    auto it = A.secOpen.find(key);
    bool open = it != A.secOpen.end() ? it->second : (defOpen || used);
    y += S(4);
    RECT r{x - S(6), y, x + w + S(6), y + S(30)};
    size_t id = hid("sec" + key);
    float a = tween(id, hovered(id) ? 1.f : 0.f, rg);
    if (a > 0.01f) A.g.round(r, (float)S(7), C::panel3, a);
    A.g.text({x, y, x + w - S(24), y + S(30)}, t, A.fUIb, C::text, DT_VCENTER | DT_SINGLELINE);
    if (used && !open) {  // a dot: this section has settings even though it's folded
        int tw = A.g.textW(t, A.fUIb);
        A.g.round({x + tw + S(8), y + S(12), x + tw + S(14), y + S(18)}, (float)S(3), C::accent);
    }
    A.g.text({x + w - S(22), y, x + w, y + S(30)}, open ? L"\uE70D" : L"\uE76C", A.fIconS, mixc(C::text3, C::text, a), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    std::string k = key;
    addHit(rg, r, id, [k, open](const MouseEv& e) { if (e.type == EvUp) { A.secOpen[k] = !open; invalidate(1 << RRight | 1 << RLeft); } });
    y += S(open ? 36 : 34);
    return open;
}
static int textHeight(const std::wstring& t, HFONT f, int w) {
    RECT m{0, 0, w, 0};
    SelectObject(A.g.dc, f);
    DrawTextW(A.g.dc, t.c_str(), (int)t.size(), &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    return m.bottom;
}
static std::wstring fitText(std::wstring t, HFONT f, int w, int maxH) {
    if (textHeight(t, f, w) <= maxH) return t;
    while (t.size() > 40 && textHeight(L"…" + t, f, w) > maxH) t.erase(0, std::max<size_t>(1, t.size() / 10));
    return L"…" + t;
}
// draws wrapped text at y and advances y by its real height (+gap)
static void textBlock(int x, int& y, int w, const std::wstring& t, HFONT f, uint32_t col, int maxH = 1 << 20, int gap = 8) {
    std::wstring s = fitText(t, f, w, maxH);
    int h = textHeight(s, f, w);
    A.g.text({x, y, x + w, y + h}, s, f, col, DT_WORDBREAK);
    y += h + S((float)gap);
}
static void hint(int x, int& y, int w, const std::wstring& t, int = 0) {
    // height adapts to the text (word-wrapped)
    RECT m{0, 0, w, 0};
    SelectObject(A.g.dc, A.fSmall);
    DrawTextW(A.g.dc, t.c_str(), (int)t.size(), &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    RECT r{x, y, x + w, y + m.bottom};
    A.g.text(r, t, A.fSmall, C::text3, DT_WORDBREAK);
    y += m.bottom + S(8);
}

// ======================= helpers on clips =======================
static uint32_t mixc(uint32_t a, uint32_t b, float t) { return t <= 0 ? a : t >= 1 ? b : mix(a, b, t); }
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
// ---- effect and transition catalogues (library cards, clip panel chips, clip names) ----
struct FxDef { const char* key; const wchar_t* name; const wchar_t* glyph; int group; };
static const std::vector<FxDef>& effectDefs() {
    static const std::vector<FxDef> v = {
        {"shake", L"Тряска", L"≈", 0}, {"zoom_pulse", L"Зум-удар", L"⦿", 0}, {"zoom_blur", L"Рывок зумом", L"✺", 0},
        {"motion_blur", L"Смаз", L"⇶", 0}, {"flash", L"Вспышка", L"☀", 0}, {"strobe", L"Стробоскоп", L"◐", 0},
        {"glitch", L"Глитч", L"▓", 1}, {"rgb_split", L"RGB-сдвиг", L"≡", 1}, {"vhs", L"VHS", L"▤", 1},
        {"wave", L"Волна", L"∿", 1}, {"fisheye", L"Рыбий глаз", L"◎", 1}, {"swirl", L"Воронка", L"↻", 1},
        {"kaleido", L"Калейдоскоп", L"✲", 1}, {"grid", L"Мультиэкран", L"⊞", 1}, {"mirror", L"Зеркало", L"◧", 1},
        {"pixelate", L"Пиксели", L"▦", 1},
        {"blur", L"Размытие", L"◌", 2}, {"letterbox", L"Кинорамка", L"▭", 2}, {"grain", L"Зерно", L"∴", 2},
        {"vignette", L"Виньетка", L"◉", 2}, {"invert", L"Негатив", L"◑", 2}, {"old_film", L"Старая плёнка", L"▣", 2},
        {"crt", L"Кинескоп", L"▥", 2}, {"sketch", L"Набросок", L"✎", 2}, {"halftone", L"Комикс", L"⁘", 2},
        {"snow", L"Снег", L"❄", 3}, {"rain", L"Дождь", L"☂", 3}, {"light_leak", L"Засветка", L"✹", 3}};
    return v;
}
static const wchar_t* const kFxGroups[] = {L"Камера и ритм", L"Искажения", L"Стиль", L"Атмосфера"};
static std::wstring effectName(const std::string& k) {
    for (auto& d : effectDefs()) if (k == d.key) return d.name;
    return W(k);
}
struct TrDef { const char* key; const wchar_t* name; int group; };
static const std::vector<TrDef>& transitionDefs() {
    static const std::vector<TrDef> v = {
        {"crossfade", L"Растворение", 0}, {"fade_black", L"Через чёрный", 0}, {"fade_white", L"Через белый", 0}, {"flash", L"Вспышка", 0}, {"blur", L"Размытие", 0},
        {"zoom", L"Наезд", 1}, {"zoom_out", L"Отъезд", 1}, {"zoom_blur", L"Рывок зумом", 1}, {"spin", L"Вращение", 1},
        {"slide_left", L"Сдвиг ←", 1}, {"slide_right", L"Сдвиг →", 1}, {"slide_up", L"Сдвиг ↑", 1}, {"slide_down", L"Сдвиг ↓", 1},
        {"whip_left", L"Смаз ←", 1}, {"whip_right", L"Смаз →", 1},
        {"wipe_right", L"Шторка →", 2}, {"wipe_left", L"Шторка ←", 2}, {"wipe_up", L"Шторка ↑", 2}, {"wipe_down", L"Шторка ↓", 2},
        {"circle", L"Круг", 2}, {"diamond", L"Ромб", 2}, {"heart", L"Сердце", 2}, {"clock", L"Часы", 2}, {"barn", L"Створки", 2},
        {"blinds", L"Жалюзи", 2}, {"stripes", L"Полосы", 2}, {"squares", L"Квадраты", 2},
        {"glitch", L"Глитч", 3}, {"pixelate", L"Пиксели", 3}, {"rgb", L"RGB-сдвиг", 3}, {"swirl", L"Воронка", 3}, {"light", L"Засветка", 3}};
    return v;
}
static const wchar_t* const kTrGroups[] = {L"Плавные", L"Движение", L"Формы и шторки", L"Эффектные"};
static std::wstring transitionName(const std::string& k) {
    for (auto& d : transitionDefs()) if (k == d.key) return d.name;
    return W(k);
}

static std::wstring clipName(const Clip& c) {
    if (c.type == ClipType::Text) { std::wstring t = W(c.text); std::replace(t.begin(), t.end(), L'\n', L' '); return t.empty() ? L"Текст" : t; }
    if (c.type == ClipType::Color) return L"Цвет";
    if (c.type == ClipType::Effect && c.effect == "filter") {
        static const std::map<std::string, std::wstring> names{{"vivid", L"Ярко"}, {"warm", L"Тепло"}, {"cool", L"Холод"}, {"vintage", L"Винтаж"},
                                                               {"sepia", L"Сепия"}, {"bw", L"Ч/Б"}, {"fade", L"Блёкло"}, {"dramatic", L"Драма"}};
        auto it = names.find(c.filter);
        return L"Фильтр: " + (c.filter.empty() ? std::wstring(L"цвет") : it != names.end() ? it->second : W(c.filter));
    }
    if (c.type == ClipType::Effect) {
        return (c.beatSync ? L"♪ " : L"") + std::wstring(L"Эффект: ") + effectName(c.effect);
    }
    if (c.type == ClipType::Shape) return L"Фигура: " + W(c.shape);
    return W(fileName(c.src));
}
static uint32_t clipColor(const Clip& c) {
    switch (c.type) { case ClipType::Image: return C::cImage; case ClipType::Audio: return C::cAudio; case ClipType::Text: return C::cText; case ClipType::Color: return C::cColor; case ClipType::Effect: return c.effect == "filter" ? 0x23766b : 0x6d3fa0; case ClipType::Shape: return 0x2f6f9a; default: return C::cVideo; }
}
static const wchar_t* clipIcon(ClipType t) {
    switch (t) { case ClipType::Image: return I::photo; case ClipType::Audio: return I::music; case ClipType::Text: return I::font; case ClipType::Color: return I::color; case ClipType::Effect: return L"\uE706"; case ClipType::Shape: return L"\uE734"; default: return I::video; }
}
static const Clip* prevAdjacent(const Clip& c) {
    int ti; if (!A.proj.findClip(c.id, &ti)) return nullptr;
    const Clip* best = nullptr;
    for (auto& o : A.proj.tracks[ti].clips) if (o.id != c.id && std::fabs(o.end() - c.start) < 0.05) best = &o;
    return best;
}

// ======================= recent projects =======================
struct RecentInfo { std::string path, thumb; std::wstring name, date; double dur = 0; };
static std::vector<RecentInfo> gRecent;
static std::vector<std::string> recentList() {
    std::string s; readFile(documentsDir() + "/recent.txt", s);
    std::vector<std::string> v; size_t p = 0;
    while (p < s.size()) { size_t e = s.find('\n', p); if (e == std::string::npos) e = s.size(); std::string l = s.substr(p, e - p); if (!l.empty() && l.back() == '\r') l.pop_back(); if (!l.empty()) v.push_back(l); p = e + 1; }
    return v;
}
static void saveRecent(const std::vector<std::string>& v) {
    std::string s; for (auto& l : v) s += l + "\n";
    writeFileAtomic(documentsDir() + "/recent.txt", s);
}
static void addRecent(const std::string& path) {
    if (path.empty()) return;
    auto v = recentList();
    v.erase(std::remove(v.begin(), v.end(), path), v.end());
    v.insert(v.begin(), path);
    if (v.size() > 30) v.resize(30);
    saveRecent(v);
}
static void refreshRecent() {
    gRecent.clear();
    for (auto& p : recentList()) {
        if (!fileExists(p)) continue;
        RecentInfo ri; ri.path = p;
        std::wstring n = W(fileName(p)); size_t d = n.rfind(L'.'); if (d != std::wstring::npos) n = n.substr(0, d);
        ri.name = n;
        Project pr; std::string err;
        if (pr.load(p, err)) {
            ri.dur = pr.duration();
            for (auto& t : pr.tracks) for (auto& c : t.clips) if (ri.thumb.empty() && (c.type == ClipType::Video || c.type == ClipType::Image)) ri.thumb = pr.mediaPath(c);
        }
        int64_t mt = fileMTime(p);
        FILETIME ft{(DWORD)mt, (DWORD)(mt >> 32)}, lt; SYSTEMTIME st;
        FileTimeToLocalFileTime(&ft, &lt); FileTimeToSystemTime(&lt, &st);
        wchar_t b[64]; swprintf(b, 64, L"%02d.%02d.%04d %02d:%02d", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
        ri.date = b;
        gRecent.push_back(ri);
    }
}

// ======================= actions =======================
static void addMediaAt(const std::string& path, const std::string& trackId, double start) {
    std::string err;
    std::string id = ops::addMedia(A.proj, path, trackId, start, 0, 0, err);
    if (id.empty()) {
        if (start >= 0) id = ops::addMedia(A.proj, path, A.proj.newTrackId(guessTypeFromPath(path) == ClipType::Audio), start, 0, 0, err);
        if (id.empty()) { toast(W(err), true); return; }
    }
    A.selId = id;
    commit();
}
static bool isMediaExt(const std::string& path) {
    static const std::set<std::string> ex{"mp4", "mov", "mkv", "avi", "wmv", "m4v", "webm", "mts", "m2ts", "ts", "flv", "3gp", "mxf",
                                          "mp3", "wav", "m4a", "aac", "flac", "ogg", "opus", "wma", "aiff", "aif",
                                          "png", "jpg", "jpeg", "bmp", "gif", "webp", "tif", "tiff", "heic"};
    return ex.count(extLower(path)) > 0;
}
// folders -> the media files inside them (recursive, sorted by name); files pass through
static std::vector<std::string> expandFolders(const std::vector<std::string>& in) {
    std::vector<std::string> out;
    std::function<void(const std::wstring&, int)> walk = [&](const std::wstring& dir, int depth) {
        if (depth > 8) return;
        std::vector<std::wstring> files, dirs;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"/*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L".." || (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) dirs.push_back(n); else files.push_back(n);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });
        std::sort(dirs.begin(), dirs.end(), [](const std::wstring& a, const std::wstring& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });
        for (auto& f : files) { std::string p8 = narrow(dir + L"/" + f); if (isMediaExt(p8)) out.push_back(absPath(p8)); }
        for (auto& d : dirs) walk(dir + L"/" + d, depth + 1);
    };
    for (auto& f : in) {
        DWORD a = GetFileAttributesW(widen(f).c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) walk(widen(f), 0);
        else out.push_back(f);
    }
    return out;
}
static void importFiles(const std::vector<std::string>& files) {
    if (files.empty()) { toast(L"В папке нет видео, фото или звука", true); return; }
    if (files.size() > 200) {  // a big folder tree by mistake: ask before adding (and converting) thousands of files
        std::wstring q = L"Найдено файлов: " + std::to_wstring(files.size()) + L".\nДобавить их все в медиатеку?";
        if (MessageBoxW(A.hwnd, q.c_str(), L"Импорт папки", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    }
    withPlayable(files, [files] {
        int bad = 0, audio = 0;
        for (auto& f : files) {
            MediaInfo mi = probeMedia(f);
            if (!mi.ok) { bad++; continue; }
            if (!mi.hasVideo) audio++;
            A.proj.addToBin(f);
        }
        int ok = (int)files.size() - bad;
        if (bad) toast(L"Добавлено: " + std::to_wstring(ok) + L", не удалось открыть: " + std::to_wstring(bad), true);
        else toast(L"Добавлено в медиатеку: " + std::to_wstring(ok) + L". Перетащите на таймлайн или нажмите +");
        A.leftTab = audio == ok && audio > 0 ? 1 : 0;
        commit();
        queueProxies(files);
    });
}
// The folder picker is a COM dialog that needs an STA thread (the UI thread runs MTA for Media Foundation).
static void importFolderDialog() {
    std::wstring startDir = widen(A.proj.dir);
    std::thread([startDir] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        IFileOpenDialog* d = nullptr;
        std::string picked;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) {
            DWORD o = 0; d->GetOptions(&o); d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
            d->SetTitle(L"Папка с видео, фото и звуком");
            IShellItem* start = nullptr;  // open next to the project, not in a random last-used place
            if (!startDir.empty() && SUCCEEDED(SHCreateItemFromParsingName(startDir.c_str(), nullptr, IID_PPV_ARGS(&start)))) { d->SetFolder(start); start->Release(); }
            if (SUCCEEDED(d->Show(A.hwnd))) {
                IShellItem* it = nullptr;
                if (SUCCEEDED(d->GetResult(&it))) {
                    PWSTR pth = nullptr;
                    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &pth))) { picked = narrow(pth); CoTaskMemFree(pth); }
                    it->Release();
                }
            }
            d->Release();
        }
        CoUninitialize();
        if (!picked.empty()) PostMessageW(A.hwnd, WM_APP + 8, 0, (LPARAM) new std::string(picked));
    }).detach();
}
static void importDialog(bool audioOnly = false) {
    std::vector<wchar_t> buf(32768, 0);
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd;
    of.lpstrFilter = audioOnly ? L"Аудио\0*.mp3;*.wav;*.m4a;*.aac;*.flac;*.wma;*.ogg\0Все файлы\0*.*\0"
                               : L"Медиа\0*.mp4;*.mov;*.mkv;*.avi;*.wmv;*.m4v;*.webm;*.mp3;*.wav;*.m4a;*.aac;*.flac;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.webp;*.tif;*.tiff\0Все файлы\0*.*\0";
    of.lpstrFile = buf.data(); of.nMaxFile = (DWORD)buf.size();
    of.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST;
    if (!GetOpenFileNameW(&of)) return;
    std::wstring dir = buf.data();
    std::vector<std::string> files;
    const wchar_t* p = buf.data() + dir.size() + 1;
    if (!*p) files.push_back(narrow(dir));
    else for (; *p; p += wcslen(p) + 1) files.push_back(narrow(dir + L"\\" + p));
    importFiles(files);
}
static void openDialog() {
    wchar_t buf[MAX_PATH] = {0};
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd; of.lpstrFilter = L"Проект VEdit (*.json)\0*.json\0"; of.lpstrFile = buf; of.nMaxFile = MAX_PATH;
    of.Flags = OFN_FILEMUSTEXIST;
    if (GetOpenFileNameW(&of)) { stopPlayback(); loadProject(narrow(buf), false); A.home = false; invalidate(0xFF); }
}
static void goHome() {
    stopPlayback();
    saveNow();
    A.home = true; A.popup = 0; A.selId.clear();
    if (A.edit) ShowWindow(A.edit, SW_HIDE);
    A.editClipId.clear();
    refreshRecent();
    invalidate(0xFF);
}
static void splitAtPlayhead() {
    std::string err, nid;
    Clip* c = sel();
    std::string id;
    // both parts must stay usable: a sliver of a frame or two can't even be grabbed on the timeline
    double minPart = std::max(0.04, 1.5 / A.proj.settings.fps);
    if (c && A.playhead > c->start && A.playhead < c->end()) id = c->id;
    else {
        for (auto& t : A.proj.tracks) {
            for (auto& x : t.clips) if (A.playhead > x.start + minPart && A.playhead < x.end() - minPart) { id = x.id; break; }
            if (!id.empty()) break;
        }
    }
    if (id.empty()) { toast(L"Поставьте курсор (белую линию) на клип, чтобы разрезать", true); return; }
    if (Clip* sc2 = A.proj.findClip(id); sc2 && (A.playhead < sc2->start + minPart || A.playhead > sc2->end() - minPart)) {
        toast(L"Курсор у самого края клипа — отрезался бы кусочек в кадр. Сдвиньте курсор", true);
        return;
    }
    if (!ops::split(A.proj, id, A.playhead, &nid, err)) { toast(W(err), true); return; }
    A.selId = nid;
    commit();
}
static std::vector<std::string> selectedIds() {
    std::vector<std::string> v(A.multi.begin(), A.multi.end());
    if (!A.selId.empty() && !A.multi.count(A.selId)) v.push_back(A.selId);
    return v;
}
static void deleteSelected(bool ripple) {
    auto ids = selectedIds();
    if (ids.empty()) { toast(L"Сначала выделите клип на таймлайне", true); return; }
    std::string err;
    for (auto& id : ids) ops::remove(A.proj, id, ripple && ids.size() == 1, err);
    A.selId.clear(); A.multi.clear();
    commit();
}
static void copySelected() {
    auto ids = selectedIds();
    if (ids.empty()) { toast(L"Выделите клипы для копирования", true); return; }
    A.clipboard.clear(); A.clipboardTracks.clear();
    for (auto& id : ids) {
        int ti;
        if (Clip* c = A.proj.findClip(id, &ti)) {
            Clip k = *c;
            if (!k.src.empty()) k.src = A.proj.mediaPath(k);
            if (!k.lut.empty()) k.lut = resolvePath(A.proj.dir, k.lut);
            A.clipboard.push_back(k); A.clipboardTracks.push_back(A.proj.tracks[ti].id);
        }
    }
    toast(L"Скопировано клипов: " + std::to_wstring(A.clipboard.size()));
}
static void pasteClipboard() {
    if (A.clipboard.empty()) return;
    double minStart = 1e18;
    for (auto& c : A.clipboard) minStart = std::min(minStart, c.start);
    A.multi.clear();
    std::map<std::string, std::string> groupMap;
    for (size_t i = 0; i < A.clipboard.size(); i++) {
        Clip c = A.clipboard[i];
        c.id = A.proj.newClipId();
        c.start = A.playhead + (c.start - minStart);
        if (!c.group.empty()) { auto& g = groupMap[c.group]; if (g.empty()) { int n = 1; while (true) { g = "g" + std::to_string(n++); bool used = false; for (auto& t : A.proj.tracks) for (auto& x : t.clips) if (x.group == g) used = true; if (!used) break; } } c.group = g; }
        Track* t = A.proj.findTrack(A.clipboardTracks[i]);
        bool free = t != nullptr;
        if (t) for (auto& x : t->clips) if (x.start < c.end() - 1e-4 && x.end() > c.start + 1e-4) free = false;
        if (!free) {
            bool audio = c.type == ClipType::Audio;
            Track nt; nt.id = A.proj.newTrackId(audio); nt.audio = audio;
            if (audio) A.proj.tracks.push_back(nt);
            else { size_t pos = 0; for (size_t k = 0; k < A.proj.tracks.size(); k++) if (!A.proj.tracks[k].audio) pos = k + 1; A.proj.tracks.insert(A.proj.tracks.begin() + pos, nt); }
            t = A.proj.findTrack(nt.id);
        }
        t->clips.push_back(c);
        A.multi.insert(c.id); A.selId = c.id;
    }
    A.proj.sortClips();
    commit();
}
static void groupSelected(bool make) {
    auto ids = selectedIds();
    if (make && ids.size() < 2) { toast(L"Выделите 2+ клипа (Ctrl+клик), чтобы сгруппировать", true); return; }
    std::string g;
    if (make) { int n = 1; while (true) { g = "g" + std::to_string(n++); bool used = false; for (auto& t : A.proj.tracks) for (auto& x : t.clips) if (x.group == g) used = true; if (!used) break; } }
    for (auto& id : ids) if (Clip* c = A.proj.findClip(id)) c->group = g;
    commit();
    toast(make ? L"Клипы сгруппированы" : L"Группа разобрана");
}
static void toggleMarker() {
    for (size_t i = 0; i < A.proj.markers.size(); i++) if (std::fabs(A.proj.markers[i].t - A.playhead) < 0.05) { A.proj.markers.erase(A.proj.markers.begin() + i); commit(); return; }
    Marker m; m.t = A.playhead; m.label = std::to_string(A.proj.markers.size() + 1);
    A.proj.markers.push_back(m);
    std::sort(A.proj.markers.begin(), A.proj.markers.end(), [](const Marker& a, const Marker& b) { return a.t < b.t; });
    commit();
}
static void freezeAtPlayhead() {
    Clip* c = sel();
    std::string id;
    if (c && c->type == ClipType::Video && A.playhead >= c->start && A.playhead <= c->end()) id = c->id;
    else for (auto& t : A.proj.tracks) { if (t.audio) continue; for (auto& x : t.clips) if (x.type == ClipType::Video && A.playhead >= x.start && A.playhead < x.end()) id = x.id; }
    if (id.empty()) { toast(L"Поставьте курсор на видеоклип", true); return; }
    std::string err, nid;
    if (!ops::freezeFrame(A.proj, id, A.playhead, 2.0, &nid, err)) { toast(W(err), true); return; }
    A.selId = nid; A.multi.clear();
    commit();
    toast(L"Стоп-кадр 2 с добавлен");
}
static void duplicateSelected() {
    Clip* c = sel();
    if (!c) { toast(L"Сначала выделите клип на таймлайне", true); return; }
    int ti; A.proj.findClip(c->id, &ti);
    Clip d = *c;
    d.id = A.proj.newClipId();
    d.start = c->end();
    d.transition = {};
    Track& t = A.proj.tracks[ti];
    for (auto& x : t.clips) if (x.start >= d.start - 1e-6) x.start += d.duration;
    t.clips.push_back(d);
    A.proj.sortClips();
    A.selId = d.id;
    commit();
}
static const wchar_t* TEXT_PRESET_NAMES[] = {L"Заголовок", L"Подзаголовок", L"Нижняя треть", L"Субтитры", L"Неон", L"Печать"};
static void addTextPreset(int k, double start = -1) {
    std::string err;
    if (start < 0) start = A.playhead;
    const char* texts[] = {"Заголовок", "Подзаголовок", "Нижняя треть", "Субтитры к видео", "НЕОН", "Печатная машинка"};
    std::string id = ops::addText(A.proj, texts[std::clamp(k, 0, 5)], "", start, 3, err);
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
    A.rightTab = "text";
    commit();
    if (A.edit) { SetFocus(A.edit); SendMessageW(A.edit, EM_SETSEL, 0, -1); }
}
static Clip* cutNearPlayhead();
static void addFilterStrip(const std::string& filter, double t);
// apply a library effect (transition / filter / animation) to a clip
static void applyEffect(const std::string& kind, const std::string& value, const std::string& clipId) {
    Clip* c = A.proj.findClip(clipId);
    if (kind == "transition" && (!c || !prevAdjacent(*c)) && !value.empty()) {  // no usable selection: the cut nearest to the playhead
        if (Clip* b = cutNearPlayhead()) c = b;
    }
    if (kind == "filter" && (!c || (c->type != ClipType::Video && c->type != ClipType::Image && !(c->type == ClipType::Effect && c->effect == "filter")))) {
        addFilterStrip(value, A.playhead);
        return;
    }
    if (kind == "filter" && c->type == ClipType::Effect) { c->filter = value; A.selId = c->id; commit(); return; }
    if (!c) { toast(kind == "transition" ? L"Нужны два клипа встык на одной дорожке" : L"Выделите клип на таймлайне или перетащите эффект прямо на клип", true); return; }
    if (!isVisual(c->type)) { toast(L"Этот эффект применяется к видео, фото или тексту", true); return; }
    if (kind == "transition") {
        if (!value.empty() && !prevAdjacent(*c)) { toast(L"Переход ставится между двумя соседними клипами одной дорожки — выберите второй из них", true); return; }
        c->transition.type = value; if (c->transition.dur <= 0) c->transition.dur = 0.5;
        A.rightTab = "anim";
    } else if (kind == "filter") {
        if (c->type != ClipType::Video && c->type != ClipType::Image) { toast(L"Фильтры применяются к видео и фото", true); return; }
        c->filter = value; A.rightTab = "color";
    } else if (kind == "anim_in") { c->animIn.type = value; c->animIn.dur = value == "typewriter" ? 1.2 : 0.4; A.rightTab = "anim"; }
    else if (kind == "anim_out") { c->animOut.type = value; c->animOut.dur = 0.4; A.rightTab = "anim"; }
    A.selId = c->id;
    commit();
    // preview the effect right away
    if (kind == "transition" || kind == "anim_in") seek(c->start);
    else if (kind == "anim_out") seek(std::max(c->start, c->end() - 0.6));
}

// ======================= voice recording =======================
static void recCancel() {
    if (A.playing) stopPlayback();
    if (A.recState == 2) A.rec.stop();
    if (!A.recPath.empty()) DeleteFileW(widen(A.recPath).c_str());
    A.recState = 0; A.recPath.clear();
    KillTimer(A.hwnd, 8);
    invalidate(0xFF);
}
static void recBegin() {
    if (!Recorder::available()) { toast(L"Микрофон не найден — подключите его и попробуйте снова", true); return; }
    stopPlayback();
    A.recState = 1; A.recCountEnd = nowSec() + 3; A.recStartT = A.playhead; A.recPath.clear();
    SetTimer(A.hwnd, 8, 50, nullptr);
    invalidate(0xFF);
}
static void recGo() {  // countdown over
    std::string dir = A.proj.dir + "\\recordings";
    CreateDirectoryW(widen(dir).c_str(), nullptr);
    SYSTEMTIME st; GetLocalTime(&st);
    char b[64]; snprintf(b, sizeof b, "\\voice-%04d%02d%02d-%02d%02d%02d.wav", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::string err;
    if (!A.rec.start(dir + b, err)) { A.recState = 0; KillTimer(A.hwnd, 8); toast(L"Не удалось начать запись: " + W(err), true); return; }
    A.recPath = dir + b;
    A.recState = 2;
    A.playhead = A.recStartT;
    if (getSnap()->tl.duration > A.recStartT + 0.05) startPlayback();  // the video plays along (silent unless "слышать проект")
}
static void recStop() {
    if (A.recState == 1) { recCancel(); return; }
    double t0 = A.recStartT;
    if (A.playing) stopPlayback();
    bool ok = A.rec.stop();
    A.recState = 0; KillTimer(A.hwnd, 8);
    std::string full = A.recPath; A.recPath.clear();
    if (!ok) { toast(L"Запись слишком короткая", true); invalidate(0xFF); return; }
    MediaInfo mi = probeMedia(full);
    double dur = mi.ok ? mi.duration : 0;
    // a free audio track at the recording position, else a new one
    std::string tid;
    for (auto& t : A.proj.tracks) {
        if (!t.audio) continue;
        bool free = std::none_of(t.clips.begin(), t.clips.end(), [&](const Clip& x) { return x.start < t0 + dur - 1e-6 && x.end() > t0 + 1e-6; });
        if (free) { tid = t.id; break; }
    }
    if (tid.empty()) for (int n = 1;; n++) { tid = "A" + std::to_string(n); if (!A.proj.findTrack(tid)) break; }
    std::string rel = "recordings\\" + fileName(full), err;
    std::string id = ops::addMedia(A.proj, rel, tid, t0, 0, 0, err);
    if (id.empty()) { toast(W(err), true); invalidate(0xFF); return; }
    A.selId = id; A.multi.clear();
    A.playhead = t0;
    commit();
    toast(L"Запись добавлена на дорожку " + W(tid) + L" · " + W(fmtTime(dur)));
}
static void drawRecording() {
    if (!A.recState || A.home) return;
    addHit(ROverlay, A.rc[ROverlay], hid("recbg"), [](const MouseEv&) {});  // nothing else is editable while recording
    RECT pc = A.rc[RCenter];
    A.g.fill({0, 0, A.W, pc.top}, 0x000000, 0.45f);
    A.g.fill({0, pc.bottom, A.W, A.H}, 0x000000, 0.45f);
    A.g.fill({0, pc.top, pc.left, pc.bottom}, 0x000000, 0.45f);
    A.g.fill({pc.right, pc.top, A.W, pc.bottom}, 0x000000, 0.45f);
    int cw = S(380), ch = S(150);
    RECT r{(pc.left + pc.right - cw) / 2, pc.bottom - ch - S(16), (pc.left + pc.right + cw) / 2, pc.bottom - S(16)};
    A.g.round(r, (float)S(14), C::panel2, 0.97f);
    A.g.round(r, (float)S(14), C::border, 1, (float)S(1));
    int x = r.left + S(20), w = cw - S(40), y = r.top + S(16);
    if (A.recState == 1) {
        int left = std::max(1, (int)std::ceil(A.recCountEnd - nowSec()));
        A.g.text({x, y, x + w, y + S(20)}, L"Запись начнётся через", A.fSmall, C::text2, DT_CENTER | DT_SINGLELINE);
        A.g.text({x, y + S(18), x + w, y + S(76)}, std::to_wstring(left), A.fTitle, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        bool blink = fmod(nowSec(), 1.0) < 0.6;
        A.g.round({x, y + S(5), x + S(12), y + S(17)}, (float)S(6), blink ? 0xff4b4b : 0x7a2a2a);
        A.g.text({x + S(20), y, x + w, y + S(22)}, L"Идёт запись  " + W(fmtTime(A.rec.seconds())), A.fUI, C::text);
        y += S(32);
        RECT bar{x, y, x + w, y + S(8)};
        A.g.round(bar, (float)S(4), C::panel4);
        float lv = std::min(1.f, A.rec.level());
        float db = lv > 1e-5f ? 20 * std::log10(lv) : -100;
        float f = std::clamp((db + 60) / 60, 0.f, 1.f);  // -60..0 dBFS
        uint32_t col = db > -3 ? 0xff4b4b : db > -12 ? 0xffc83d : C::accent;
        if (f > 0) A.g.round({bar.left, bar.top, bar.left + std::max(S(8), (int)(w * f)), bar.bottom}, (float)S(4), col);
        y += S(14);
        A.g.text({x, y, x + w, y + S(18)}, db > -3 ? L"Слишком громко — отодвиньте микрофон" : db < -45 ? L"Тихо — говорите ближе к микрофону" : L"Уровень в норме", A.fTiny, C::text3);
    }
    int by = r.bottom - S(46);
    toggle(ROverlay, {x, by, x + S(190), by + S(30)}, L"Слышать проект", A.recMonitor, [](bool v) { A.recMonitor = v; invalidate(1 << ROverlay); });
    button(ROverlay, {r.right - S(20) - S(130), by, r.right - S(20), by + S(32)}, A.recState == 1 ? L"Отмена" : L"Стоп", A.recState == 1 ? I::close : L"\uE71A", A.recState == 1 ? 0 : 1,
           [] { recStop(); }, "recstop", L"Пробел или Esc — остановить");
}

// ======================= loudness =======================
static void normalizeAsync(const std::string& id) {
    if (A.loudBusy) return;
    A.loudBusy = true;
    auto sn = getSnap();
    std::thread([sn, id] {
        mediaInit();
        Project p = sn->p;
        std::string msg, err;
        bool ok = ops::normalizeLoudness(p, id, -14, msg, err);
        {
            std::lock_guard<std::mutex> lk(A.loudMx);
            A.loudRes.clear();
            if (ok) for (auto& t : p.tracks) for (auto& c : t.clips) if (id == "all" || c.id == id) A.loudRes.push_back({c.id, c.gainDb});
            A.loudMsg = ok ? "" : err;
        }
        PostMessageW(A.hwnd, WM_APP + 10, ok, 0);
    }).detach();
    invalidate(1 << RRight);
}

// ======================= export =======================
// The frame under the playhead as a PNG at the project resolution (same renderer as the export).
static void saveFrameImage() {
    stopPlayback();
    double t = A.playhead;
    std::wstring base = W(fileName(A.proj.path));
    size_t dot = base.rfind(L'.'); if (dot != std::wstring::npos) base = base.substr(0, dot);
    if (base.empty()) base = L"кадр";
    int ms = (int)std::lround(t * 1000);
    wchar_t tb[64];
    swprintf(tb, 64, L"-кадр-%02d-%02d.%03d", ms / 60000, ms / 1000 % 60, ms % 1000);
    wchar_t buf[MAX_PATH];
    wcsncpy(buf, (base + tb + L".png").c_str(), MAX_PATH - 1);
    buf[MAX_PATH - 1] = 0;
    std::wstring filter = std::wstring(L"PNG") + std::wstring(1, L'\0') + L"*.png" + std::wstring(2, L'\0');
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd; of.lpstrFilter = filter.c_str(); of.lpstrFile = buf; of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = L"png"; of.Flags = OFN_OVERWRITEPROMPT;
    if (!GetSaveFileNameW(&of)) return;
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    auto sn = getSnap();
    int pw = A.proj.settings.width, ph = A.proj.settings.height;
    bool ok = false;
    if (sn) {
        Renderer r(pw, ph);
        Frame f;
        r.render(sn->p, sn->tl, std::min(t, std::max(0.0, sn->tl.duration - 1e-3)), f, pw, ph);
        ok = f.valid() && savePNG(narrow(buf), f);
    }
    SetCursor(old);
    toast(ok ? L"Кадр сохранён: " + W(fileName(narrow(buf))) : L"Не удалось сохранить кадр", !ok);
}

static void startExport(const std::string& soloClip = "") {
    bool audioOnly = !soloClip.empty() || A.exFormat == "audio";
    std::wstring ext = W(audioOnly ? A.exAudioFmt : A.exFormat);
    wchar_t buf[MAX_PATH];
    std::wstring base = W(fileName(A.proj.path));
    if (const Clip* sc = soloClip.empty() ? nullptr : A.proj.findClip(soloClip)) base = W(fileName(sc->src));
    size_t dot = base.rfind(L'.'); if (dot != std::wstring::npos) base = base.substr(0, dot);
    if (!soloClip.empty()) base += L"-звук";
    wcsncpy(buf, (base + L"." + ext).c_str(), MAX_PATH - 1);
    buf[MAX_PATH - 1] = 0;
    // "DESC\0*.ext\0\0" built piecewise: a wstring made from a literal stops at the first \0
    std::wstring up = ext;
    for (auto& ch : up) ch = (wchar_t)towupper(ch);
    std::wstring filter = up + std::wstring(1, L'\0') + L"*." + ext + std::wstring(2, L'\0');
    OPENFILENAMEW of{sizeof(of)};
    of.hwndOwner = A.hwnd; of.lpstrFilter = filter.c_str(); of.lpstrFile = buf; of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = ext.c_str(); of.Flags = OFN_OVERWRITEPROMPT;
    if (!GetSaveFileNameW(&of)) return;
    stopPlayback();
    ExportOptions o;
    o.out = narrow(buf);
    o.soloClip = soloClip;
    if (!soloClip.empty()) A.exportPanel = true;  // show the progress card
    A.exIsAudio = audioOnly;
    int ph = A.proj.settings.height, pw = A.proj.settings.width;
    int shortSide = std::min(pw, ph);
    if (A.exRes > 0 && A.exRes != shortSide) {
        double k = (double)A.exRes / shortSide;
        o.width = ((int)std::lround(pw * k)) & ~1;
        o.height = ((int)std::lround(ph * k)) & ~1;
    }
    o.crf = A.exQuality == 0 ? 24 : A.exQuality == 1 ? 20 : 16;
    o.preset = A.exQuality == 2 ? "slow" : A.exQuality == 0 ? "veryfast" : "medium";
    bool vidFmt = A.exFormat == "mp4" || A.exFormat == "mov" || A.exFormat == "mkv";
    o.transparent = A.exAlpha && (A.exFormat == "mov" || A.exFormat == "webm");
    if (vidFmt) o.codec = A.exCodec == "prores" && A.exFormat != "mov" ? "h264" : A.exCodec;
    o.hw = A.exGpu ? "auto" : "cpu";
    A.exEncUsed.clear();
    if (A.exThread.joinable()) A.exThread.join();
    A.exporting = true; A.exCancel = false; A.exProg = 0; A.exDone = false;
    auto sn = getSnap();
    A.exThread = std::thread([o, sn] {
        mediaInit();
        std::string err;
        bool ok = exportProject(sn->p, o, [](double f) { A.exProg = f; PostMessageW(A.hwnd, WM_APP + 2, 0, 0); return !A.exCancel.load(); }, err);
        // results are published by the UI thread after join() (WM_APP+2, w=1): no data race with painting
        A.exOk = ok;
        A.exResult = ok ? o.out : err;
        A.exEncUsed = ok ? o.usedEncoder : "";
        PostMessageW(A.hwnd, WM_APP + 2, 1, 0);
    });
    invalidate(0xFF);
}

// ======================= layout =======================
static void layout() {
    int w = A.W, h = A.H;
    int topH = S(48);
    int tlH = std::clamp((int)(h * 0.42), S(230), std::max(S(230), h - S(330)));
    int leftW = std::clamp((int)(w * 0.25), S(330), S(420)), rightW = std::clamp((int)(w * 0.2), S(290), S(350));
    A.rc[RTop] = {0, 0, w, topH};
    A.rc[RLeft] = {0, topH, leftW, h - tlH};
    A.rc[RRight] = {w - rightW, topH, w, h - tlH};
    A.rc[RCenter] = {leftW, topH, w - rightW, h - tlH};
    A.rc[RTimeline] = {0, h - tlH, w, h};
    A.rc[ROverlay] = {0, 0, w, h};
    if (A.fullPreview) {  // fullscreen player: only the centre region
        for (int r = 0; r < ROverlay; r++) A.rc[r] = {0, 0, 0, 0};
        A.rc[RCenter] = {0, 0, w, h};
    }
}
static RECT card(Region r) {
    RECT c = A.rc[r];
    int m = S(3);
    c.left += r == RLeft || r == RTimeline ? S(6) : m; c.right -= r == RRight || r == RTimeline ? S(6) : m;
    c.top += r == RTop ? 0 : m; c.bottom -= r == RTimeline ? S(6) : m;
    return c;
}

// ======================= top bar =======================
static void drawTop() {
    RECT r = A.rc[RTop];
    A.g.fill(r, C::bg);
    int x = S(14), cy = (r.top + r.bottom) / 2;
    A.g.round({x, cy - S(12), x + S(24), cy + S(12)}, (float)S(7), C::accent);
    A.g.text({x, cy - S(12), x + S(24), cy + S(12)}, I::play, A.fIconS, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    A.g.text({x + S(32), r.top, x + S(110), r.bottom}, L"VEdit", A.fTitle, C::text);
    x += S(100);
    button(RTop, {x, cy - S(15), x + S(30), cy + S(15)}, L"", L"", 2, [] { goHome(); }, "home", L"Главная: все проекты");
    x += S(34);
    button(RTop, {x, cy - S(15), x + S(30), cy + S(15)}, L"", I::newdoc, 2, [] { stopPlayback(); newProject(); }, "new", L"Новый проект (Ctrl+N)");
    x += S(34);
    button(RTop, {x, cy - S(15), x + S(30), cy + S(15)}, L"", I::open, 2, [] { openDialog(); }, "open", L"Открыть проект (Ctrl+O)");
    // centred project name + save state
    std::wstring name = W(fileName(A.proj.path));
    size_t d = name.rfind(L'.'); if (d != std::wstring::npos) name = name.substr(0, d);
    RECT nr{A.W / 2 - S(220), r.top, A.W / 2 + S(220), r.bottom};
    A.g.text({nr.left, r.top, nr.right, cy + S(2)}, name, A.fUIb, C::text, DT_CENTER | DT_BOTTOM | DT_SINGLELINE);
    std::wstring sub = L"Сохраняется автоматически";
    bool pxb; { std::lock_guard<std::mutex> lk(A.pxMx); pxb = A.pxBusy; if (pxb) sub = L"Прокси для плавного превью: " + W(A.pxName) + L"  " + std::to_wstring((int)(A.pxProg.load() * 100)) + L"%"; }
    if (!pxb && gBeatBusy) { pxb = true; sub = L"Анализ ритма музыки…  " + std::to_wstring((int)(gBeatProg.load() * 100)) + L"%"; }
    A.g.text({nr.left, cy + S(2), nr.right, r.bottom - S(4)}, sub, A.fSmall, pxb ? C::accentHi : C::text3, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);
    int rx = A.W - S(14);
    RECT ex{rx - S(118), cy - S(16), rx, cy + S(16)};
    button(RTop, ex, L"Экспорт", I::share, 1, [] { A.exportPanel = true; invalidate(0xFF); }, "export", L"Сохранить готовое видео (Ctrl+E)");
}

// ======================= left: library =======================
void dropOnTimeline(const std::string& kind, const std::string& value, int mx, int my);
static void openSubPanel();
static const struct { const wchar_t* icon; const wchar_t* label; } LTABS[] = {
    {L"", L"Медиа"}, {L"", L"Аудио"}, {L"", L"Текст"}, {L"", L"Переходы"}, {L"", L"Фильтры"}, {L"", L"Анимация"}, {L"\uE706", L"Эффекты"}, {L"\uE734", L"Фигуры"}};

// library item: click / double-click / drag onto the timeline
static void libItem(RECT r, const std::string& kind, const std::string& value, const std::wstring& label,
                    std::function<void(const MouseEv&)> onClick, std::function<void()> onDbl, const std::wstring& tip) {
    size_t id = hid("lib" + kind + value);
    addHit(RLeft, r, id, [kind, value, label, onClick, onDbl](const MouseEv& e) {
        if (e.type == EvDown) {
            A.drag = {}; A.drag.mode = 5; A.drag.mediaPath = value; A.drag.mx = e.x; A.drag.my = e.y;
            A.dragKind = kind; A.dragLabel = label;
        } else if (e.type == EvDrag && A.drag.mode == 5) {
            if (std::abs(e.x - A.drag.mx) + std::abs(e.y - A.drag.my) > S(6)) A.drag.moved = true;
            if (A.drag.moved) invalidate(0xFF);
        } else if (e.type == EvUp) {
            bool moved = A.drag.mode == 5 && A.drag.moved;
            A.drag = {};
            if (moved) { if (inRect(A.rc[RTimeline], e.x, e.y)) dropOnTimeline(kind, value, e.x, e.y); }
            else if (onClick) onClick(e);
            invalidate(0xFF);
        } else if (e.type == EvDbl) { A.drag = {}; if (onDbl) onDbl(); }
    }, nullptr, tip);
}

static void drawThumbInto(const std::string& path, double t, RECT r) {
    int th = r.bottom - r.top;
    if (const Frame* f = MC.thumb(path, t, th)) {
        if (!f->valid()) return;
        A.g.push(r);
        A.g.image(*f, (r.left + r.right - f->w) / 2, r.top);
        A.g.pop();
    }
}

static void drawTransPreview(RECT r, const std::string& t) {
    if (t.empty()) { A.g.fill(r, C::panel3); A.g.text(r, L"", A.fIcon, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE); return; }
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    // a frame "halfway through" the transition between two colours, cached per type and size
    static std::map<std::string, Frame> cache;
    std::string key = t + "|" + std::to_string(w) + "x" + std::to_string(h);
    auto it = cache.find(key);
    if (it == cache.end()) {
        if (cache.size() > 200) cache.clear();
        const uint32_t a = 0x2a7d86, b = 0x8a5cc8;
        Frame f; f.w = w; f.h = h; f.px.resize((size_t)w * h);
        int sh = transitionShape(t);
        float asp = (float)w / h;
        auto hsh = [](int i) { uint32_t x = (uint32_t)i * 2654435761u; x ^= x >> 15; return (x & 1023) / 1023.f; };
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            float u = (x + 0.5f) / w, v = (y + 0.5f) / h;
            uint32_t col;
            float k;
            if (sh) col = mix(a, b, transitionCoverage(sh, u, v, 0.55f, asp));
            else if (t == "fade_black") col = u < 0.5f ? mix(a, 0, std::clamp(u * 2.2f, 0.f, 1.f)) : mix(0, b, std::clamp((u - 0.5f) * 2.2f, 0.f, 1.f));
            else if (t == "fade_white" || t == "flash") {
                float wd = t == "flash" ? 0.18f : 0.4f;
                float wh = std::clamp(1 - std::fabs(u - 0.5f) / wd, 0.f, 1.f);
                col = mix(u < 0.5f ? a : b, 0xffffff, wh);
            } else if (t == "wipe_up" || t == "wipe_down") col = (t == "wipe_up" ? v > 0.45f : v < 0.55f) ? b : a;
            else if (t.rfind("wipe", 0) == 0) col = (t == "wipe_left" ? u > 0.45f : u < 0.55f) ? b : a;
            else if (t == "pixelate") {
                int bs = std::max(3, w / 9);
                float qu = ((x / bs) * bs + bs / 2.f) / w;
                k = qu < 0.5f ? 0.f : 1.f;
                col = mix(mix(a, b, k), (hsh(x / bs * 31 + y / bs) > 0.5f) ? 0xffffff : 0x000000, 0.15f);
            } else if (t == "glitch") {
                int band = y * 9 / h;
                float sh2 = (hsh(band) - 0.5f) * 0.4f;
                col = (u + sh2) < 0.5f ? a : b;
                if (hsh(band * 7 + 3) > 0.7f) col = mix(col, (band & 1) ? 0xff3b6b : 0x3bd5ff, 0.5f);
            } else if (t == "rgb") {
                uint32_t c0 = mix(a, b, std::clamp((u - 0.2f) / 0.6f, 0.f, 1.f));
                uint32_t c1 = mix(a, b, std::clamp((u - 0.28f) / 0.6f, 0.f, 1.f)), c2 = mix(a, b, std::clamp((u - 0.12f) / 0.6f, 0.f, 1.f));
                col = (c1 & 0xff0000) | (c0 & 0x00ff00) | (c2 & 0x0000ff);
            } else if (t == "swirl") {
                float dx = (u - 0.5f) * asp, dy = v - 0.5f, rr = std::sqrt(dx * dx + dy * dy);
                float ang = std::atan2(dy, dx) + 5 * std::max(0.f, 0.6f - rr);
                col = std::sin(ang * 2) > 0 ? a : b;
            } else if (t == "light") {
                float dx = (u - 0.35f) * asp, dy = v - 0.35f;
                float g = std::exp(-(dx * dx + dy * dy) / 0.12f);
                col = mix(mix(a, b, std::clamp((u - 0.2f) / 0.6f, 0.f, 1.f)), 0xffc070, g);
            } else if (t == "blur") {
                col = mix(a, b, std::clamp((u - 0.1f) / 0.8f, 0.f, 1.f));
                col = mix(col, 0x7a7a90, 0.25f);
            } else if (t == "zoom" || t == "zoom_out" || t == "zoom_blur" || t == "spin") col = mix(a, b, 0.5f);
            else if (t == "crossfade") col = mix(a, b, std::clamp((u - 0.2f) / 0.6f, 0.f, 1.f));
            else if (t == "whip_left" || t == "whip_right") {
                float s = std::sin(v * 40) * 0.02f;
                col = (u + s) < 0.5f ? a : b;
                col = mix(col, mix(a, b, 0.5f), std::clamp(1 - std::fabs(u - 0.5f) * 5, 0.f, 1.f));
            } else col = u < 0.5f ? a : b;
            f.px[(size_t)y * w + x] = 0xFF000000u | col;
        }
        it = cache.emplace(key, std::move(f)).first;
    }
    A.g.image(it->second, r.left, r.top);
    const wchar_t* glyph = t == "slide_left" || t == "whip_left" ? L"←" : t == "slide_right" || t == "whip_right" ? L"→" : t == "slide_up" ? L"↑" : t == "slide_down" ? L"↓"
                         : t == "zoom" ? L"⤢" : t == "spin" ? L"↻" : t == "zoom_blur" ? L"✺" : t == "wipe_right" ? L"│" : t == "wipe_left" ? L"│" : L"";
    if (*glyph) A.g.text(r, glyph, t == "spin" || t == "zoom_blur" ? A.fSym : A.fTitle, 0xffffff, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    if (t == "zoom") A.g.round({cx - S(14), cy - S(9), cx + S(14), cy + S(9)}, (float)S(3), 0xffffff, 0.9f, (float)S(1.5f));
    if (t == "zoom_out") {
        A.g.round({cx - S(18), cy - S(12), cx + S(18), cy + S(12)}, (float)S(3), 0xffffff, 0.35f, (float)S(1.5f));
        A.g.round({cx - S(9), cy - S(6), cx + S(9), cy + S(6)}, (float)S(2), 0xffffff, 0.9f);
    }
}
static void drawAnimPreview(RECT r, const std::string& t, bool out) {
    A.g.fill(r, C::panel3);
    int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    if (t.empty()) { A.g.text(r, L"", A.fIcon, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE); return; }
    if (t == "typewriter") { A.g.text(r, L"Ab|", A.fTitle, C::accentHi, DT_CENTER | DT_VCENTER | DT_SINGLELINE); return; }
    {
        const wchar_t* g = t == "spin" ? L"↻" : t == "drop" ? L"⬇" : t == "circle" ? L"◯" : t == "diamond" ? L"◇" : t == "clock" ? L"◔" : t == "barn" ? L"◫" : nullptr;
        if (g) { A.g.text(r, g, A.fSym, C::accentHi, DT_CENTER | DT_VCENTER | DT_SINGLELINE); return; }
    }
    int s = S(12);
    float alpha = t == "fade" ? 0.5f : 1.f;
    int dx = t == "slide_right" ? S(8) : t == "slide_left" ? -S(8) : 0, dy = t == "slide_up" ? -S(6) : t == "slide_down" ? S(6) : 0;
    if (out) { dx = -dx; dy = -dy; }
    if (t == "zoom_in" || t == "pop") { A.g.round({cx - s / 2, cy - s / 2, cx + s / 2, cy + s / 2}, (float)S(3), C::accent, 0.45f); s = S(20); }
    if (t == "zoom_out") { A.g.round({cx - S(16), cy - S(16), cx + S(16), cy + S(16)}, (float)S(4), C::accent, 0.3f); }
    if (dx || dy) A.g.round({cx - s - dx, cy - s - dy, cx + s - dx, cy + s - dy}, (float)S(4), C::accent, 0.3f);
    if (t == "wipe") { A.g.round({cx - s, cy - s, cx, cy + s}, (float)S(4), C::accent); A.g.round({cx, cy - s, cx + s, cy + s}, (float)S(4), C::accent, 0.25f); return; }
    A.g.round({cx - s + dx, cy - s + dy, cx + s + dx, cy + s + dy}, (float)S(4), C::accent, alpha);
}

// generic card: preview area + caption, highlight when active
static void effectCard(RECT r, const std::string& kind, const std::string& value, const std::wstring& label, bool active,
                       std::function<void(RECT)> preview, const std::wstring& tip) {
    size_t id = hid("lib" + kind + value);
    bool hv = hovered(id);
    RECT pv{r.left, r.top, r.right, r.bottom - S(22)};
    A.g.push(pv);
    A.g.round(pv, (float)S(8), C::panel3);
    preview(pv);
    A.g.pop();
    float a = tween(id, hv ? 1.f : 0.f, RLeft);
    if (active) A.g.round(pv, (float)S(8), C::accent, 1, (float)S(2.f));
    else if (a > 0.01f) A.g.round(pv, (float)S(8), C::text3, a, (float)S(1.2f));
    A.g.text({r.left, r.bottom - S(20), r.right, r.bottom}, label, A.fSmall, active ? C::accentHi : mixc(C::text2, C::text, a), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    std::string k = kind, v = value;
    libItem(r, kind, value, label, [k, v](const MouseEv&) { applyEffect(k, v, A.selId); }, nullptr, tip);
}

// scrollbar: draws the thumb and makes it (and the track) draggable
static void panelScrollbar(Region rg, RECT body, int right, int content, int& cur, double& target, const char* key) {
    int viewH = body.bottom - body.top;
    if (content <= viewH || viewH <= 0) return;
    int th = std::max(S(30), viewH * viewH / content);
    int maxS = scrollMax(content, viewH);
    int sy = body.top + (viewH - th) * cur / std::max(1, maxS);
    size_t id = hid(std::string("sb") + key);
    bool hv = hovered(id) || (A.active && A.drag.mode == 9 && A.drag.mediaPath == key);
    A.g.round({right - S(hv ? 7 : 5), sy, right - S(2), sy + th}, (float)S(2), hv ? C::text3 : C::panel4);
    int* curP = &cur; double* tgtP = &target;
    std::string k = key;
    addHit(rg, {right - S(12), body.top, right, body.bottom}, id, [=](const MouseEv& e) {
        if (e.type == EvDown) {
            A.drag = {}; A.drag.mode = 9; A.drag.mediaPath = k;
            // grab the thumb where clicked; clicking the track jumps the thumb under the mouse
            A.drag.my = (e.y >= sy && e.y < sy + th) ? e.y - sy : th / 2;
        }
        if ((e.type == EvDown || e.type == EvDrag) && A.drag.mode == 9) {
            double f = (double)(e.y - A.drag.my - body.top) / std::max(1, viewH - th);
            *curP = (int)std::lround(std::clamp(f, 0.0, 1.0) * maxS);
            *tgtP = *curP;
            invalidate(1u << rg);
        }
        if (e.type == EvUp) A.drag = {};
    }, LoadCursor(nullptr, IDC_ARROW), L"");
}
static void drawLeft() {
    A.g.fill(A.rc[RLeft], C::bg);
    RECT c = card(RLeft);
    A.g.round(c, (float)S(10), C::panel);
    // icon tabs (CapCut-style)
    int n = 8, perRow = 4, tw = (c.right - c.left - S(8)) / perRow, ty = c.top + S(6), rowH = S(46), th = rowH * 2;
    for (int i = 0; i < n; i++) {
        int rr = i / perRow, cc = i % perRow;
        RECT tr{c.left + S(4) + cc * tw, ty + rr * rowH, c.left + S(4) + (cc + 1) * tw, ty + (rr + 1) * rowH};
        size_t id = hid("ltab" + std::to_string(i));
        bool act = A.leftTab == i;
        float a = tween(id, hovered(id) && !act ? 1.f : 0.f, RLeft);
        float on = tween(id ^ 0x5bd1e995ull, act ? 1.f : 0.f, RLeft, 0.06f);
        if (on > 0.01f) A.g.round(tr, (float)S(8), mix(C::panel2, C::accent, 0.10f), on);
        if (a > 0.01f) A.g.round(tr, (float)S(8), C::panel2, a);
        uint32_t fg = mixc(mixc(C::text2, C::text, a), C::accentHi, on);
        A.g.text({tr.left, tr.top + S(2), tr.right, tr.top + S(26)}, LTABS[i].icon, A.fIconL, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        HFONT lf = A.g.textW(LTABS[i].label, A.fTiny) > tr.right - tr.left - S(2) ? A.fMicro : A.fTiny;
        A.g.text({tr.left - S(4), tr.top + S(26), tr.right + S(4), tr.bottom - S(2)}, LTABS[i].label, lf, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
        int k = i;
        addHit(RLeft, tr, id, [k](const MouseEv& e) { if (e.type == EvDown) { A.leftTab = k; A.leftScroll = 0; A.leftTarget = 0; invalidate(1 << RLeft); } });
    }
    A.g.fill({c.left, ty + th + S(4), c.right, ty + th + S(5)}, C::border);
    RECT body{c.left, ty + th + S(5), c.right, c.bottom - S(4)};
    A.g.push(body);
    int x = c.left + S(12), w = c.right - c.left - S(24);
    int y = body.top + S(12) - A.leftScroll, y0 = y;
    Clip* sc = sel();

    if (A.leftTab == 0 || A.leftTab == 1) {
        bool audioTab = A.leftTab == 1;
        RECT ib{x, y, x + w - S(48), y + S(40)};
        button(RLeft, ib, audioTab ? L"Импорт звука" : L"Импорт видео и фото", I::add, 3, [audioTab] { importDialog(audioTab); }, audioTab ? "impa" : "impv",
               L"Можно выделить много файлов сразу (Ctrl+A в окне выбора) или перетащить файлы и папки в окно");
        button(RLeft, {x + w - S(42), y, x + w, y + S(40)}, L"", I::folder, 3, [] { importFolderDialog(); }, "impdir", L"Импортировать всю папку (со вложенными папками)");
        y += S(52);
        if (audioTab) {
            button(RLeft, {x, y, x + w, y + S(40)}, L"Записать голос", L"\uE720", 0, [] { recBegin(); }, "recvoice",
                   L"Запись с микрофона с позиции курсора: видео играет, пока вы говорите. Файл сохранится в папку проекта (recordings)");
            y += S(52);
        }
        std::vector<std::string> items = A.proj.media;
        for (auto& t : A.proj.tracks) for (auto& cl : t.clips) if (!cl.src.empty() && std::find(items.begin(), items.end(), cl.src) == items.end()) items.push_back(cl.src);
        std::vector<std::pair<std::string, MediaInfo>> list;
        for (auto& m : items) {
            MediaInfo mi = probeMedia(resolvePath(A.proj.dir, m));
            bool isAudio = mi.ok && !mi.hasVideo;
            if (isAudio == audioTab || (!mi.ok && !audioTab)) list.push_back({m, mi});
        }
        if (list.empty()) {
            A.g.text({x, y + S(30), x + w, y + S(60)}, audioTab ? L"" : L"", A.fIconXL, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            A.g.text({x, y + S(70), x + w, y + S(120)}, audioTab ? L"Добавьте музыку или звуковые эффекты.\nПотом перетащите их на таймлайн." : L"Добавьте видео и фото.\nПотом перетащите их на таймлайн внизу.", A.fSmall, C::text3, DT_CENTER | DT_WORDBREAK);
            y += S(130);
        } else if (!audioTab) {
            hint(x, y, w, L"Перетащите на таймлайн или нажмите  +", 18);
            int cols = 2, gap = S(10), cw = (w - gap) / cols, chh = cw * 9 / 16;
            for (size_t i = 0; i < list.size(); i++) {
                auto& [m, mi] = list[i];
                int col = (int)(i % cols);
                RECT cr{x + col * (cw + gap), y, x + col * (cw + gap) + cw, y + chh};
                std::string full = resolvePath(A.proj.dir, m);
                size_t id = hid("libmedia" + m);
                bool hv = hovered(id), selc = A.libSel == m;
                A.g.round(cr, (float)S(8), C::panel3);
                if (mi.ok) drawThumbInto(full, mi.isImage ? 0 : std::min(1.0, mi.duration * 0.3), {cr.left, cr.top, cr.right, cr.bottom});
                else A.g.text(cr, L"", A.fIconL, C::danger, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                if (mi.ok && !mi.isImage) {
                    std::wstring dur = W(fmtTime(mi.duration, false));
                    int dw = A.g.textW(dur, A.fTiny) + S(10);
                    RECT db{cr.right - dw - S(4), cr.bottom - S(20), cr.right - S(4), cr.bottom - S(4)};
                    A.g.round(db, (float)S(4), 0x000000, 0.7f);
                    A.g.text(db, dur, A.fTiny, 0xffffff, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
                RECT pb{cr.right - S(26), cr.top + S(4), cr.right - S(4), cr.top + S(26)};
                if (hv) {
                    A.g.round(pb, (float)S(11), C::accent);
                    A.g.text(pb, I::add, A.fIconS, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
                if (hv || selc) A.g.round(cr, (float)S(8), selc ? C::accent : C::text3, 1, (float)S(1.5f));
                A.g.text({cr.left, cr.bottom + S(2), cr.right, cr.bottom + S(20)}, W(fileName(m)), A.fSmall, C::text2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                std::string mm = m;
                int pbx = pb.left, pby = pb.bottom;
                libItem({cr.left, cr.top, cr.right, cr.bottom + S(20)}, "media", m, W(fileName(m)),
                        [mm, pbx, pby](const MouseEv& e) { if (e.x >= pbx && e.y <= pby) addMediaAt(mm, "", -1); else { A.libSel = mm; invalidate(1 << RLeft); } },
                        [mm] { addMediaAt(mm, "", -1); }, L"Перетащите на таймлайн. + или двойной щелчок — добавить в конец");
                if (col == cols - 1 || i + 1 == list.size()) y += chh + S(30);
            }
        } else {
            hint(x, y, w, L"Перетащите на таймлайн или нажмите  +", 18);
            for (auto& [m, mi] : list) {
                RECT ir{x, y, x + w, y + S(48)};
                size_t id = hid("libmedia" + m);
                bool hv = hovered(id);
                A.g.round(ir, (float)S(8), hv ? C::panel3 : C::panel2);
                RECT ic{ir.left + S(6), ir.top + S(6), ir.left + S(42), ir.bottom - S(6)};
                A.g.round(ic, (float)S(6), C::cAudio);
                A.g.text(ic, I::music, A.fIcon, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                A.g.text({ic.right + S(10), ir.top + S(5), ir.right - S(36), ir.top + S(25)}, W(fileName(m)), A.fUI, C::text);
                A.g.text({ic.right + S(10), ir.top + S(25), ir.right - S(36), ir.bottom - S(4)}, mi.ok ? W(fmtTime(mi.duration, false)) : L"не поддерживается", A.fSmall, C::text3);
                RECT pb{ir.right - S(32), ir.top + S(12), ir.right - S(8), ir.bottom - S(12)};
                if (hv) { A.g.round(pb, (float)S(12), C::accent); A.g.text(pb, I::add, A.fIconS, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE); }
                std::string mm = m;
                int pbx = pb.left;
                libItem(ir, "media", m, W(fileName(m)), [mm, pbx](const MouseEv& e) { if (e.x >= pbx) addMediaAt(mm, "", -1); },
                        [mm] { addMediaAt(mm, "", -1); }, L"Перетащите на аудиодорожку. + — добавить в конец");
                y += S(54);
            }
        }
    } else if (A.leftTab == 2) {
        {   // auto subtitles (word-by-word)
            RECT sb{x, y, x + w, y + S(74)};
            size_t sid = hid("autosubs");
            A.g.round(sb, (float)S(10), hovered(sid) ? mix(C::panel3, C::accent, 0.18f) : mix(C::panel2, C::accent, 0.10f));
            A.g.round(sb, (float)S(10), C::accent, hovered(sid) ? 1.f : 0.6f, (float)S(1.2f));
            RECT badge{sb.left + S(14), sb.top + S(18), sb.left + S(52), sb.top + S(56)};
            A.g.round(badge, (float)S(8), C::accent);
            A.g.text(badge, L"CC", A.fUIb, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            A.g.text({badge.right + S(14), sb.top + S(12), sb.right - S(10), sb.top + S(36)}, L"Автосубтитры", A.fTitle, C::text);
            A.g.text({badge.right + S(14), sb.top + S(38), sb.right - S(10), sb.bottom - S(8)}, L"по одному слову, точно в момент речи", A.fSmall, C::text2);
            addHit(RLeft, sb, sid, [](const MouseEv& e) { if (e.type == EvUp) openSubPanel(); }, nullptr, L"Распознать речь и создать субтитры слово-в-слово");
            y += S(86);
        }
        RECT ab{x, y, x + w, y + S(56)};
        size_t aid = hid("libtextadd");  // not "0": that is the first style card below
        A.g.round(ab, (float)S(10), hovered(aid) ? C::panel4 : C::panel3);
        A.g.text({ab.left + S(16), ab.top, ab.right, ab.bottom}, L"Добавить текст", A.fTitle, C::text);
        A.g.text({ab.right - S(46), ab.top, ab.right - S(12), ab.bottom}, I::add, A.fIconL, C::accent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        libItem(ab, "text", "add", L"Текст", [](const MouseEv&) { addTextPreset(1); }, nullptr, L"Добавит текст в позицию курсора. Можно перетащить на таймлайн");
        y += S(68);
        A.g.text({x, y, x + w, y + S(20)}, L"Стили", A.fUIb, C::text); y += S(28);
        struct P { const wchar_t* sample; uint32_t col; int size; const wchar_t* font; bool box; bool stroke; };
        P presets[] = {{L"Aa", 0xffffff, 24, L"Segoe UI", false, false}, {L"Aa", 0xd4d4d8, 17, L"Segoe UI", false, false},
                       {L"Aa", 0xffffff, 15, L"Segoe UI", true, false}, {L"Aa", 0xffffff, 17, L"Segoe UI", false, true},
                       {L"AA", 0x22d3ee, 22, L"Impact", false, false}, {L"A_", 0xffffff, 17, L"Consolas", false, false}};
        int cols = 3, gap = S(8), cw = (w - gap * (cols - 1)) / cols, chh = S(84);
        for (int i = 0; i < 6; i++) {
            int col = i % cols, row = i / cols;
            RECT pr{x + col * (cw + gap), y + row * (chh + gap), x + col * (cw + gap) + cw, y + row * (chh + gap) + chh};
            size_t id = hid("libtext" + std::to_string(i));
            A.g.round(pr, (float)S(10), hovered(id) ? C::panel3 : C::panel2);
            if (hovered(id)) A.g.round(pr, (float)S(10), C::accent, 1, (float)S(1.2f));
            HFONT f = CreateFontW(-S((float)presets[i].size + 6), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, presets[i].font);
            RECT sr{pr.left, pr.top + S(6), pr.right, pr.top + S(54)};
            if (presets[i].box) A.g.round({(sr.left + sr.right) / 2 - S(22), sr.top + S(10), (sr.left + sr.right) / 2 + S(22), sr.bottom - S(8)}, (float)S(5), 0x000000, 0.85f);
            if (presets[i].stroke) for (int d = 0; d < 4; d++) A.g.text({sr.left + (d % 2 ? 2 : -2), sr.top + (d / 2 ? 2 : -2), sr.right + (d % 2 ? 2 : -2), sr.bottom + (d / 2 ? 2 : -2)}, presets[i].sample, f, 0x000000, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            A.g.text(sr, presets[i].sample, f, presets[i].col, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DeleteObject(f);
            A.g.text({pr.left + S(2), pr.bottom - S(26), pr.right - S(2), pr.bottom - S(6)}, TEXT_PRESET_NAMES[i], A.fTiny, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            int k = i;
            libItem(pr, "text", std::to_string(i), TEXT_PRESET_NAMES[i], [k](const MouseEv&) { addTextPreset(k); }, nullptr, L"Щёлкните или перетащите на таймлайн");
        }
        y += 2 * (chh + gap);
    } else if (A.leftTab == 3) {
        hint(x, y, w, L"Перетащите переход на стык двух клипов — он встанет сам. Щелчок — на стык, ближайший к курсору.", 34);
        int cols = 3, gap = S(8), cw = (w - gap * (cols - 1)) / cols, chh = cw * 3 / 4 + S(22);
        for (int g = 0; g < 4; g++) {
            A.g.text({x, y, x + w, y + S(20)}, kTrGroups[g], A.fUIb, C::text); y += S(26);
            std::vector<std::pair<std::string, std::wstring>> tr;
            if (g == 0) tr.push_back({"", L"Нет"});
            for (auto& d : transitionDefs()) if (d.group == g) tr.push_back({d.key, d.name});
            for (size_t i = 0; i < tr.size(); i++) {
                int col = (int)(i % cols), row = (int)(i / cols);
                RECT r{x + col * (cw + gap), y + row * (chh + gap), x + col * (cw + gap) + cw, y + row * (chh + gap) + chh};
                std::string t = tr[i].first;
                effectCard(r, "transition", t, tr[i].second, sc && sc->transition.type == t && isVisual(sc->type), [t](RECT pv) { drawTransPreview(pv, t); }, L"");
            }
            y += (int)((tr.size() + cols - 1) / cols) * (chh + gap) + S(6);
        }
    } else if (A.leftTab == 4) {
        hint(x, y, w, L"На клип — фильтр только для него. На пустое место таймлайна (или щелчок без выделения) — отдельная полоса-фильтр над видео, её можно растянуть.", 34);
        std::vector<std::pair<std::string, std::wstring>> fl = {{"", L"Оригинал"}, {"vivid", L"Ярко"}, {"warm", L"Тепло"}, {"cool", L"Холод"},
            {"vintage", L"Винтаж"}, {"sepia", L"Сепия"}, {"bw", L"Ч/Б"}, {"fade", L"Блёкло"}, {"dramatic", L"Драма"}};
        int cols = 3, gap = S(8), cw = (w - gap * (cols - 1)) / cols, ph = cw * 9 / 16, chh = ph + S(22);
        // preview source: the RAW frame of the selected (or visible) video/photo, so the clip's own filter
        // isn't applied twice; falls back to the player frame
        Frame base;
        {
            const Clip* src = sc && (sc->type == ClipType::Video || sc->type == ClipType::Image) ? sc : nullptr;
            if (!src) for (auto& t : A.proj.tracks) if (!t.audio && !t.hidden) for (auto& x : t.clips)
                if ((x.type == ClipType::Video || x.type == ClipType::Image) && A.playhead >= x.start && A.playhead < x.end()) src = &x;
            if (src) {
                double st = src->type == ClipType::Image ? 0 : std::round(src->sourceAt(std::clamp(A.playhead - src->start, 0.0, src->duration)) * 4) / 4;
                if (const Frame* f = MC.thumb(A.proj.mediaPath(*src), st, ph * 2)) if (f->valid()) {
                    base.w = cw; base.h = ph; base.px.resize((size_t)cw * ph);
                    double k = std::max((double)cw / f->w, (double)ph / f->h);  // cover
                    double ox = (f->w * k - cw) / 2, oy = (f->h * k - ph) / 2;
                    for (int yy = 0; yy < ph; yy++) for (int xx = 0; xx < cw; xx++) {
                        int sx = std::clamp((int)((xx + ox) / k), 0, f->w - 1), sy = std::clamp((int)((yy + oy) / k), 0, f->h - 1);
                        base.px[(size_t)yy * cw + xx] = f->px[(size_t)sy * f->w + sx] | 0xFF000000u;
                    }
                }
            }
        }
        if (!base.valid() && A.shown.valid()) {
            base.w = cw; base.h = ph; base.px.resize((size_t)cw * ph);
            for (int yy = 0; yy < ph; yy++) for (int xx = 0; xx < cw; xx++)
                base.px[(size_t)yy * cw + xx] = A.shown.px[(size_t)(yy * A.shown.h / ph) * A.shown.w + xx * A.shown.w / cw] | 0xFF000000u;
        }
        for (size_t i = 0; i < fl.size(); i++) {
            int col = (int)(i % cols), row = (int)(i / cols);
            RECT r{x + col * (cw + gap), y + row * (chh + gap), x + col * (cw + gap) + cw, y + row * (chh + gap) + chh};
            std::string f = fl[i].first;
            Frame pv = base;
            if (pv.valid()) applyColorPreview(f, pv);
            effectCard(r, "filter", f, fl[i].second, sc && sc->filter == f && (sc->type == ClipType::Video || sc->type == ClipType::Image),
                       [pv](RECT rr) { if (pv.valid()) A.g.image(pv, rr.left, rr.top); }, L"");
        }
        y += (int)((fl.size() + cols - 1) / cols) * (chh + gap);
    } else if (A.leftTab == 6) {
        hint(x, y, w, L"Эффект — это клип на таймлайне: он действует на всё, что под ним. Щёлкните — добавится в позицию курсора, или перетащите.", 34);
        int cols = 3, gap = S(8), cw = (w - gap * (cols - 1)) / cols, chh = S(78);
        for (int g = 0; g < 4; g++) {
            A.g.text({x, y, x + w, y + S(20)}, kFxGroups[g], A.fUIb, C::text); y += S(26);
            int i = 0;
            for (auto& d : effectDefs()) {
                if (d.group != g) continue;
                int col = i % cols, row = i / cols;
                i++;
                RECT r{x + col * (cw + gap), y + row * (chh + gap), x + col * (cw + gap) + cw, y + row * (chh + gap) + chh};
                std::string key = d.key;
                size_t id = hid("lib" + std::string("effect") + key);
                float hv = tween(id, hovered(id) ? 1.f : 0.f, RLeft);
                A.g.round(r, (float)S(10), mixc(C::panel2, C::panel3, hv));
                if (hv > 0.01f) A.g.round(r, (float)S(10), 0x9a6ad0, hv, (float)S(1.5f));
                A.g.text({r.left, r.top + S(6), r.right, r.top + S(50)}, d.glyph, A.fSym, 0xc9a6ff, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                A.g.text({r.left + S(2), r.bottom - S(24), r.right - S(2), r.bottom - S(4)}, d.name, A.fSmall, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                libItem(r, "effect", key, d.name, [key](const MouseEv&) { dropOnTimeline("effect", key, -1, -1); }, nullptr, L"");
            }
            y += (i + cols - 1) / cols * (chh + gap) + S(6);
        }
    } else if (A.leftTab == 7) {
        hint(x, y, w, L"Фигуры и стикеры: стрелки, рамки, выноски. Щёлкните или перетащите на таймлайн.", 20);
        std::vector<std::tuple<std::string, std::wstring, const wchar_t*>> sh = {
            {"arrow", L"Стрелка", L"\u279C"}, {"circle", L"Круг", L"\u25CF"}, {"ring", L"Кольцо", L"\u25EF"}, {"rect", L"Плашка", L"\u25AC"},
            {"star", L"Звезда", L"\u2605"}, {"heart", L"Сердце", L"\u2665"}, {"triangle", L"Треугольник", L"\u25B2"}, {"check", L"Галочка", L"\u2714"},
            {"cross", L"Крест", L"\u2716"}, {"line", L"Линия", L"\u2501"}, {"bubble", L"Выноска", L"\u25A2"}};
        int cols = 4, gap = S(6), cw = (w - gap * (cols - 1)) / cols, chh = S(72);
        for (size_t i = 0; i < sh.size(); i++) {
            int col = (int)(i % cols), row = (int)(i / cols);
            RECT r{x + col * (cw + gap), y + row * (chh + gap), x + col * (cw + gap) + cw, y + row * (chh + gap) + chh};
            std::string key = std::get<0>(sh[i]);
            size_t id = hid("lib" + std::string("shape") + key);
            A.g.round(r, (float)S(10), hovered(id) ? C::panel3 : C::panel2);
            if (hovered(id)) A.g.round(r, (float)S(10), C::accent, 1, (float)S(1.5f));
            A.g.text({r.left, r.top + S(4), r.right, r.top + S(46)}, std::get<2>(sh[i]), A.fSym, 0xffd60a, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            A.g.text({r.left, r.bottom - S(22), r.right, r.bottom - S(4)}, std::get<1>(sh[i]), A.fTiny, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            libItem(r, "shape", key, std::get<1>(sh[i]), [key](const MouseEv&) { dropOnTimeline("shape", key, -1, -1); }, nullptr, L"");
        }
        y += (int)((sh.size() + cols - 1) / cols) * (chh + gap);
    } else {
        hint(x, y, w, sc ? L"Щёлкните, чтобы применить к выделенному клипу." : L"Выделите клип или перетащите анимацию на него.", 20);
        bool isText = sc && sc->type == ClipType::Text;
        for (int pass = 0; pass < 2; pass++) {
            A.g.text({x, y, x + w, y + S(20)}, pass == 0 ? L"Появление" : L"Исчезание", A.fUIb, C::text); y += S(28);
            std::vector<std::pair<std::string, std::wstring>> an = {{"", L"Нет"}, {"fade", L"Плавно"}, {"pop", L"Поп"}, {"zoom_in", L"Зум +"}, {"zoom_out", L"Зум −"},
                {"slide_up", L"Вверх"}, {"slide_down", L"Вниз"}, {"slide_right", L"Вправо"}, {"slide_left", L"Влево"}, {"wipe", L"Шторка"},
                {"spin", L"Вращение"}, {"drop", L"Падение"}, {"circle", L"Круг"}, {"diamond", L"Ромб"}, {"clock", L"Часы"}, {"barn", L"Створки"}};
            if (pass == 0 && isText) an.push_back({"typewriter", L"Печать"});
            int cols = 4, gap = S(6), cw = (w - gap * (cols - 1)) / cols, chh = cw * 3 / 4 + S(22);
            const std::string kind = pass == 0 ? "anim_in" : "anim_out";
            for (size_t i = 0; i < an.size(); i++) {
                int col = (int)(i % cols), row = (int)(i / cols);
                RECT r{x + col * (cw + gap), y + row * (chh + gap), x + col * (cw + gap) + cw, y + row * (chh + gap) + chh};
                std::string t = an[i].first;
                bool act = sc && isVisual(sc->type) && (pass == 0 ? sc->animIn.type : sc->animOut.type) == t;
                bool out = pass == 1;
                effectCard(r, kind, t, an[i].second, act, [t, out](RECT pv) { drawAnimPreview(pv, t, out); }, L"");
            }
            y += (int)((an.size() + cols - 1) / cols) * (chh + gap) + S(10);
        }
    }
    A.leftContentH = y - y0 + S(20);  // y0 already includes the scroll offset
    A.g.pop();
    A.leftViewH = body.bottom - body.top;
    {   // content got shorter (other tab, fewer items): pull the scroll back instead of showing emptiness
        int mx = scrollMax(A.leftContentH, A.leftViewH);
        if (A.leftScroll > mx || A.leftTarget > mx) { A.leftScroll = std::min(A.leftScroll, mx); A.leftTarget = std::min(A.leftTarget, (double)mx); invalidate(1 << RLeft); }
    }
    {
        size_t fid = hid("lpfade");
        if (A.leftTab != A.lpKey) { if (A.lpKey >= 0) tweenStart(fid, 0.f, 1.f); A.lpKey = A.leftTab; }
        float f = tween(fid, 1.f, RLeft, 0.06f);
        if (f < 0.995f) A.g.fill(body, C::panel, 1 - f);
    }
    panelScrollbar(RLeft, body, c.right, A.leftContentH, A.leftScroll, A.leftTarget, "left");
}

// ======================= object tracking actions =======================
static const ObjTrack* trackOfClip(const std::string& clipId) {
    const ObjTrack* last = nullptr;
    const Clip* c = A.proj.findClip(clipId);
    for (auto& o : A.proj.objTracks) {
        if (o.clip == clipId) last = &o;
        else if (c && c->type == ClipType::Video && !c->src.empty()) {  // split/cut parts of the tracked clip
            const Clip* oc = A.proj.findClip(o.clip);
            std::string src = oc ? oc->src : o.src;
            if (src == c->src) last = &o;
        }
    }
    return last;
}
static bool trkProgress(double f, const std::string& s) {
    A.trkProg = f;
    { std::lock_guard<std::mutex> lk(A.trkMx); A.trkStage = s; }
    PostMessageW(A.hwnd, WM_APP + 5, 0, 0);
    return !A.trkCancel.load();
}
static void trkRun(std::function<void()> body) {
    if (A.trkThread.joinable()) A.trkThread.join();
    A.trkRunning = true; A.trkCancel = false; A.trkProg = 0; A.trkOk = false;
    { std::lock_guard<std::mutex> lk(A.trkMx); A.trkStage.clear(); A.trkError.clear(); }
    invalidate(0xFF);
    A.trkThread = std::thread([body] {
        mediaInit();
        body();
        A.trkRunning = false;
        PostMessageW(A.hwnd, WM_APP + 5, 1, 0);
    });
}
static void startTrackerInstall() {
    A.trkInstall = true;
    trkRun([] {
        std::string err;
        A.trkOk = installTracker(trkProgress, err);
        std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err;
    });
}
static void startTracking(const std::string& clipId, const std::string& addTo, const TrackAnchor& an) {
    auto work = std::make_shared<Project>(A.proj);
    std::string id = addTo;
    ObjTrack* o = id.empty() ? nullptr : work->findObjTrack(id);
    if (!o) {
        ObjTrack nt; nt.id = work->newObjTrackId(); nt.clip = clipId;
        nt.name = "Объект " + nt.id.substr(3);
        work->objTracks.push_back(nt);
        o = &work->objTracks.back();
    }
    o->anchors.erase(std::remove_if(o->anchors.begin(), o->anchors.end(), [&](const TrackAnchor& x) { return std::fabs(x.t - an.t) < 0.02; }), o->anchors.end());
    o->anchors.push_back(an);
    std::sort(o->anchors.begin(), o->anchors.end(), [](const TrackAnchor& x, const TrackAnchor& y) { return x.t < y.t; });
    id = o->id;
    A.trkInstall = false; A.jobTitle = L"Отслеживание объекта";
    trkRun([work, id] {
        std::string err;
        A.trkOk = runProjectTrack(*work, id, trkProgress, err);
        if (A.trkOk) { A.trkResult = work; A.trkResultId = id; }
        std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err == "cancelled" ? "Отменено" : err;
    });
}
// ---- "on the floor": planar tracking, cut-out of the character ----
static void startFloorTrack(const std::string& pinId) {
    auto work = std::make_shared<Project>(A.proj);
    double at = A.playhead;
    A.trkInstall = false; A.jobTitle = L"Привязка к полу";
    trkRun([work, pinId, at] {
        std::string err;
        A.trkOk = pinFollowVideo(*work, pinId, "", at, trkProgress, err);
        if (A.trkOk) { A.trkResult = work; A.trkResultId.clear(); }
        std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err == "отменено" ? "Отменено" : err;
    });
}
// occluderOf: empty = make `id` itself a cut-out; else put a cut-out copy of the video under `id` above it
static void startCutout(const std::string& id, bool occluder) {
    auto work = std::make_shared<Project>(A.proj);
    A.trkInstall = false; A.jobTitle = occluder ? L"Персонаж поверх картинки" : L"Вырезание персонажа";
    trkRun([work, id, occluder] {
        std::string err, cid = id;
        A.trkOk = false;
        if (!mattingAvailable() && !installMatting(trkProgress, err)) { std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err; return; }
        if (occluder && !makeOccluder(*work, id, "", cid, err)) { std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err; return; }
        Clip* c = work->findClip(cid);
        if (!c) return;
        c->cutout = true;
        double s0, s1;
        std::string media;
        if (!cutoutSourceRange(*work, *c, s0, s1, &media)) { std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = "копия не пересекается с исходным клипом"; return; }
        A.trkOk = analyzeMatte(media, s0, s1, trkProgress, err);
        if (A.trkOk) { A.trkResult = work; A.trkResultId.clear(); if (occluder) A.selId = cid; }
        std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err == "отменено" ? "Отменено" : err;
    });
}

static void beginTrackSelect(const std::string& clipId, const std::string& addTo) {
    if (!trackerAvailable()) { startTrackerInstall(); return; }
    stopPlayback();
    Clip* c = A.proj.findClip(clipId);
    if (!c) return;
    if (A.playhead < c->start || A.playhead >= c->end()) seek(c->start + std::min(0.5, c->duration / 2));
    A.trkSelect = true; A.trkDragging = false; A.trkSelClip = clipId; A.trkAddTo = addTo;
    toast(addTo.empty() ? L"Обведите объект рамкой в плеере (Esc — отмена)" : L"Обведите объект заново в этом кадре — участок будет пересчитан");
    invalidate(0xFF);
}
// attach a clip to a tracker keeping its current on-screen offset
static void attachClip(const std::string& clipId, const std::string& trackId) {
    Clip* c = A.proj.findClip(clipId);
    if (!c) return;
    if (trackId.empty()) { c->followTrack.clear(); commit(); return; }
    const ObjTrack* o = A.proj.findObjTrack(trackId);
    auto sn = getSnap();
    double t = std::clamp(A.playhead, c->start, c->end() - 1e-3);
    double X, Y, sz;
    if (!o || !objectOnCanvas(sn->tl, *o, t, X, Y, sz)) { toast(L"Объект не виден в этот момент — поставьте курсор туда, где он есть", true); return; }
    double lt = t - c->start;
    c->followTrack = trackId;
    c->followDx = (c->x.at(lt) * A.proj.settings.width - X) / std::max(1.0, sz);   // in object sizes
    c->followDy = (c->y.at(lt) * A.proj.settings.height - Y) / std::max(1.0, sz);
    c->followRef = sz / A.proj.settings.height;
    c->x.keys.clear(); c->y.keys.clear();
    commit();
    toast(L"Клип приклеен к объекту");
}
static void addTextOnObject(const std::string& trackId) {
    const ObjTrack* o = A.proj.findObjTrack(trackId);
    if (!o) return;
    const Clip* src = A.proj.findClip(o->clip);
    if (!src) return;
    std::string err;
    double start = std::clamp(A.playhead, src->start, src->end() - 0.1);
    std::string id = ops::addText(A.proj, "Текст", "", start, std::max(0.5, src->end() - start), err);
    if (id.empty()) { toast(W(err), true); return; }
    Clip* c = A.proj.findClip(id);
    c->size = std::round(std::min(A.proj.settings.width, A.proj.settings.height) * 0.06);
    c->strokeWidth = std::round(c->size * 0.08); c->stroke = {0, 0, 0, 255}; c->shadow = true;
    publishSnapshot();
    auto sn = getSnap();
    double X, Y, sz;
    if (objectOnCanvas(sn->tl, *o, start, X, Y, sz)) {
        c = A.proj.findClip(id);
        c->followTrack = trackId;
        c->followDx = 0;
        c->followDy = -(0.5 + c->size * 0.9 / std::max(1.0, sz));  // just above the object (in object sizes)
        c->followRef = sz / A.proj.settings.height;
    }
    A.selId = id; A.rightTab = "text";
    commit();
    if (A.edit) { SetFocus(A.edit); SendMessageW(A.edit, EM_SETSEL, 0, -1); }
}

// ======================= center: player =======================
static RECT previewArea() {  // visible viewport of the player
    RECT c = card(RCenter);
    if (A.fullPreview) return {c.left, c.top, c.right, c.bottom - S(54)};
    return {c.left + S(14), c.top + S(34), c.right - S(14), c.bottom - S(54)};
}
static double fitZoom() {
    RECT a = previewArea();
    return std::max(0.01, std::min((double)(a.right - a.left) / A.proj.settings.width, (double)(a.bottom - a.top) / A.proj.settings.height));
}
static RECT previewRect() {  // the whole canvas on screen (larger than the viewport when zoomed in)
    RECT area = previewArea();
    double aw = area.right - area.left, ah = area.bottom - area.top;
    double k = A.pvZoom > 0 ? A.pvZoom : fitZoom();
    int pw = std::max(16, (int)(A.proj.settings.width * k)) & ~1, ph = std::max(16, (int)(A.proj.settings.height * k)) & ~1;
    if (A.pvZoom > 0) {  // keep at least a quarter of the viewport covered
        double mx = std::max(0.0, (pw - aw) / 2 + aw * 0.25), my = std::max(0.0, (ph - ah) / 2 + ah * 0.25);
        A.panX = std::clamp(A.panX, -mx, mx); A.panY = std::clamp(A.panY, -my, my);
    } else A.panX = A.panY = 0;
    int x = (int)(area.left + (aw - pw) / 2 + A.panX), y = (int)(area.top + (ah - ph) / 2 + A.panY);
    return {x, y, x + pw, y + ph};
}
static void zoomPreview(double z, POINT at) {  // z = new zoom (<=0: fit); keeps the canvas point under `at`
    RECT pr = previewRect(), area = previewArea();
    double u = (double)(at.x - pr.left) / std::max(1L, pr.right - pr.left), v = (double)(at.y - pr.top) / std::max(1L, pr.bottom - pr.top);
    double fit = fitZoom();
    if (z > 0 && std::fabs(z - fit) / fit < 0.04) z = 0;
    if (z > 0) z = std::clamp(z, std::min(fit, 0.1), 8.0);
    A.pvZoom = z;
    if (z > 0) {
        double pw = A.proj.settings.width * z, ph = A.proj.settings.height * z;
        double aw = area.right - area.left, ah = area.bottom - area.top;
        A.panX = at.x - u * pw - area.left - (aw - pw) / 2;
        A.panY = at.y - v * ph - area.top - (ah - ph) / 2;
    }
    invalidate(1 << RCenter);
}
static std::wstring zoomLabel() {
    if (A.pvZoom <= 0) return L"Вписать";
    return std::to_wstring((int)std::lround(A.pvZoom * 100)) + L"%";
}
static void setFullPreview(bool on) {
    if (on == A.fullPreview) return;
    A.fullPreview = on; A.popup = 0;
    if (on) {
        A.savedStyle = GetWindowLongW(A.hwnd, GWL_STYLE);
        A.savedPlace.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(A.hwnd, &A.savedPlace);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(A.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(A.hwnd, GWL_STYLE, (A.savedStyle & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(A.hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        if (A.edit) ShowWindow(A.edit, SW_HIDE);
        A.editClipId.clear();
    } else {
        SetWindowLongW(A.hwnd, GWL_STYLE, A.savedStyle);
        SetWindowPlacement(A.hwnd, &A.savedPlace);
        SetWindowPos(A.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    A.pvZoom = 0; A.panX = A.panY = 0;
    invalidate(0xFF);
}
// Platform UI overlays (fractions of the canvas covered by the app's buttons/captions).
struct SafeZone { double l, t, r, b; const wchar_t* name; bool social; };
static bool safeZoneOf(const std::string& k, SafeZone& z) {
    if (k == "tiktok") z = {0.05, 0.08, 0.14, 0.20, L"TikTok", true};
    else if (k == "reels") z = {0.06, 0.14, 0.14, 0.35, L"Reels", true};
    else if (k == "shorts") z = {0.06, 0.10, 0.16, 0.24, L"Shorts", true};
    else if (k == "tv") z = {0.10, 0.10, 0.10, 0.10, L"Титры (ТВ)", false};
    else return false;
    return true;
}
static void drawSafeZones(RECT pr) {
    SafeZone z;
    if (!safeZoneOf(A.safeZone, z)) return;
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    RECT s{pr.left + (int)(pw * z.l), pr.top + (int)(ph * z.t), pr.right - (int)(pw * z.r), pr.bottom - (int)(ph * z.b)};
    uint32_t col = 0xffd60a;
    if (z.social) {
        A.g.fill({pr.left, pr.top, pr.right, s.top}, 0x000000, 0.35f);
        A.g.fill({pr.left, s.bottom, pr.right, pr.bottom}, 0x000000, 0.35f);
        A.g.fill({pr.left, s.top, s.left, s.bottom}, 0x000000, 0.35f);
        A.g.fill({s.right, s.top, pr.right, s.bottom}, 0x000000, 0.35f);
        // sketch of the app UI: action buttons on the right, caption lines at the bottom
        int bx = pr.right - (int)(pw * z.r * 0.5), br = std::max(4, (int)(pw * 0.035));
        for (int i = 0; i < 4; i++) {
            int by = pr.top + (int)(ph * (0.48 + i * 0.09));
            A.g.round({bx - br, by - br, bx + br, by + br}, (float)br, 0xffffff, 0.55f, 1.5f);
        }
        int ly = pr.bottom - (int)(ph * z.b * 0.75);
        A.g.round({pr.left + (int)(pw * 0.04), ly, pr.left + (int)(pw * 0.42), ly + std::max(3, ph / 90)}, 2, 0xffffff, 0.6f);
        A.g.round({pr.left + (int)(pw * 0.04), ly + ph / 45, pr.left + (int)(pw * 0.66), ly + ph / 45 + std::max(3, ph / 110)}, 2, 0xffffff, 0.45f);
    } else {
        RECT act{pr.left + pw / 20, pr.top + ph / 20, pr.right - pw / 20, pr.bottom - ph / 20};
        A.g.round(act, 2, 0x5ad1e6, 0.7f, 1.0f);
    }
    A.g.round(s, 2, col, 0.9f, 1.5f);
    std::wstring lab = std::wstring(z.name) + L": безопасная зона";
    if (s.right - s.left > A.g.textW(lab, A.fTiny) + S(12)) A.g.text({s.left + S(6), s.top + S(4), s.right, s.top + S(20)}, lab, A.fTiny, col);
}

static bool boxContains(const Renderer::Box& b, double px, double py, double* lx = nullptr, double* ly = nullptr) {
    double rad = b.rot * 3.14159265358979 / 180.0;
    double dx = px - b.cx, dy = py - b.cy;
    double x = dx * std::cos(rad) + dy * std::sin(rad), y = -dx * std::sin(rad) + dy * std::cos(rad);
    if (lx) *lx = x;
    if (ly) *ly = y;
    return std::fabs(x) <= b.w / 2 && std::fabs(y) <= b.h / 2;
}

static std::string aspectName() {
    const Settings& st = A.proj.settings;
    return st.width * 9 == st.height * 16 ? "16:9" : st.width * 16 == st.height * 9 ? "9:16" : st.width == st.height ? "1:1"
         : st.width * 5 == st.height * 4 ? "4:5" : st.width * 3 == st.height * 4 ? "4:3" : st.width * 4 == st.height * 3 ? "3:4" : "";
}
static void setAspect(const std::string& v) {
    Settings& s = A.proj.settings;
    int sh = std::min(s.width, s.height);
    if (v == "16:9") { s.width = sh * 16 / 9; s.height = sh; }
    else if (v == "9:16") { s.width = sh; s.height = sh * 16 / 9; }
    else if (v == "1:1") { s.width = s.height = sh; }
    else if (v == "4:5") { s.width = sh; s.height = sh * 5 / 4; }
    else if (v == "4:3") { s.width = sh * 4 / 3; s.height = sh; }
    else if (v == "3:4") { s.width = sh; s.height = sh * 4 / 3; }
    s.width &= ~1; s.height &= ~1;
    commit();
}

// Area of a selected effect / filter strip on the preview: outline, drag inside to move, corner dot to resize.
static void drawEffectArea(const RECT& pr, const RECT& prv) {
    Clip* sc = sel();
    if (!sc || sc->type != ClipType::Effect || sc->maskType.empty() || A.playing) return;
    if (A.playhead < sc->start || A.playhead >= sc->end()) return;
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    double cx = pr.left + sc->maskX * pw, cy = pr.top + sc->maskY * ph;
    double rad = sc->maskRot * 3.14159265358979 / 180.0, cs = std::cos(rad), sn = std::sin(rad);
    double hw = sc->maskW * pw / 2, hh = sc->maskH * ph / 2;
    auto P = [&](double lx, double ly) { return POINT{(LONG)std::lround(cx + lx * cs - ly * sn), (LONG)std::lround(cy + lx * sn + ly * cs)}; };
    std::vector<std::vector<POINT>> lines;
    const std::string& m = sc->maskType;
    if (m == "rect") lines.push_back({P(-hw, -hh), P(hw, -hh), P(hw, hh), P(-hw, hh), P(-hw, -hh)});
    else if (m == "circle") { std::vector<POINT> e; for (int i = 0; i <= 72; i++) { double a = i * 2 * 3.14159265358979 / 72; e.push_back(P(hw * std::cos(a), hh * std::sin(a))); } lines.push_back(e); }
    else if (m == "band") { double L = pw + ph; lines.push_back({P(-L, -hh), P(L, -hh)}); lines.push_back({P(-L, hh), P(L, hh)}); }
    else { double L = pw + ph; lines.push_back({P(-L, 0), P(L, 0)}); }
    A.g.push(pr);
    for (int pass = 0; pass < 2; pass++) {  // dark halo, then the accent line: visible on any picture
        HPEN pen = CreatePen(PS_SOLID, pass ? std::max(1, S(1.5f)) : std::max(3, S(3.5f)), cref(pass ? C::accentHi : 0x000000));
        HGDIOBJ op = SelectObject(A.g.dc, pen);
        int obk = SetBkMode(A.g.dc, TRANSPARENT);
        for (auto& l : lines) Polyline(A.g.dc, l.data(), (int)l.size());
        SetBkMode(A.g.dc, obk);
        SelectObject(A.g.dc, op); DeleteObject(pen);
    }
    POINT c0 = P(0, 0);
    A.g.round({c0.x - S(6), c0.y - S(6), c0.x + S(6), c0.y + S(6)}, (float)S(6), C::accent);
    POINT hd = m == "line" ? P(0, S(28)) : m == "band" ? P(0, hh) : P(hw, hh);
    bool sizeable = m != "line";
    if (sizeable) A.g.round({hd.x - S(6), hd.y - S(6), hd.x + S(6), hd.y + S(6)}, (float)S(6), 0xffffff);
    A.g.pop();
    std::string id = sc->id;
    // move: inside the shape's bounding box (lines: around the centre dot)
    RECT mb;
    if (m == "line" || m == "band") mb = {c0.x - S(22), c0.y - S(22), c0.x + S(22), c0.y + S(22)};
    else {
        LONG l = LONG_MAX, t = LONG_MAX, r = LONG_MIN, b = LONG_MIN;
        for (auto& p : lines[0]) { l = std::min(l, p.x); t = std::min(t, p.y); r = std::max(r, p.x); b = std::max(b, p.y); }
        mb = {l, t, r, b};
    }
    RECT q; IntersectRect(&q, &mb, &prv);
    addHit(RCenter, q, hid("fxarea_mv"), [id, pw, ph](const MouseEv& e) {
        Clip* c = A.proj.findClip(id); if (!c) return;
        if (e.type == EvDown) { A.drag = {}; A.drag.mode = 10; A.drag.id = id; A.drag.mx = e.x; A.drag.my = e.y; A.drag.ox = c->maskX; A.drag.oy = c->maskY; }
        else if (e.type == EvDrag && A.drag.mode == 10) {
            c->maskX = std::clamp(A.drag.ox + (double)(e.x - A.drag.mx) / pw, -0.2, 1.2);
            c->maskY = std::clamp(A.drag.oy + (double)(e.y - A.drag.my) / ph, -0.2, 1.2);
            changed((1 << RRight) | (1 << RCenter));
        } else if (e.type == EvUp && A.drag.mode == 10) { A.drag = {}; commit(); }
    }, LoadCursor(nullptr, IDC_SIZEALL), L"Область эффекта: тяните, чтобы переместить");
    if (sizeable) {
        RECT hr{hd.x - S(9), hd.y - S(9), hd.x + S(9), hd.y + S(9)};
        IntersectRect(&q, &hr, &prv);
        addHit(RCenter, q, hid("fxarea_sz"), [id, pw, ph, cx, cy, cs, sn](const MouseEv& e) {
            Clip* c = A.proj.findClip(id); if (!c) return;
            if (e.type == EvDown) { A.drag = {}; A.drag.mode = 11; A.drag.id = id; }
            else if (e.type == EvDrag && A.drag.mode == 11) {
                double dx = e.x - cx, dy = e.y - cy;
                double lx = dx * cs + dy * sn, ly = -dx * sn + dy * cs;  // into the area's rotated frame
                if (c->maskType != "band") c->maskW = std::clamp(2 * std::fabs(lx) / pw, 0.02, 1.5);
                c->maskH = std::clamp(2 * std::fabs(ly) / ph, 0.02, 1.5);
                changed((1 << RRight) | (1 << RCenter));
            } else if (e.type == EvUp && A.drag.mode == 11) { A.drag = {}; commit(); }
        }, LoadCursor(nullptr, IDC_SIZENWSE), L"Размер области");
    }
}

// Corner pin of the selected clip: quad outline + 4 draggable corners.
static void drawPinHandles(const RECT& pr, const RECT& prv) {
    A.lastPreviewW = pr.right - pr.left; A.lastPreviewH = pr.bottom - pr.top;
    Clip* sc = sel();
    if (!sc || !sc->pin.on || A.playing || A.trkSelect) return;
    if (A.playhead < sc->start || A.playhead >= sc->end()) return;
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    double q[8];
    sc->pin.at(localT(*sc), q);
    POINT pts[5];
    for (int i = 0; i < 4; i++) pts[i] = {pr.left + (LONG)std::lround(q[i * 2] * pw), pr.top + (LONG)std::lround(q[i * 2 + 1] * ph)};
    pts[4] = pts[0];
    A.g.push(pr);
    for (int pass = 0; pass < 2; pass++) {
        HPEN pen = CreatePen(PS_SOLID, pass ? std::max(1, S(1.5f)) : std::max(3, S(3.5f)), cref(pass ? C::accentHi : 0x000000));
        HGDIOBJ op = SelectObject(A.g.dc, pen);
        Polyline(A.g.dc, pts, 5);
        SelectObject(A.g.dc, op); DeleteObject(pen);
    }
    for (int i = 0; i < 4; i++) {
        A.g.round({pts[i].x - S(8), pts[i].y - S(8), pts[i].x + S(8), pts[i].y + S(8)}, (float)S(8), 0x000000, 0.5f);
        A.g.round({pts[i].x - S(6), pts[i].y - S(6), pts[i].x + S(6), pts[i].y + S(6)}, (float)S(6), i == 0 ? C::accentHi : 0xffffff);
    }
    A.g.pop();
    std::string id = sc->id;
    static const wchar_t* names[4] = {L"Левый верхний угол", L"Правый верхний угол", L"Правый нижний угол", L"Левый нижний угол"};
    for (int i = 0; i < 4; i++) {
        RECT hr{pts[i].x - S(11), pts[i].y - S(11), pts[i].x + S(11), pts[i].y + S(11)}, q2;
        IntersectRect(&q2, &hr, &prv);
        addHit(RCenter, q2, hid("pin" + std::to_string(i)), [id, i, pr, pw, ph](const MouseEv& e) {
            Clip* c = A.proj.findClip(id); if (!c) return;
            if (e.type == EvDown) { A.drag = {}; A.drag.mode = 12; A.drag.id = id; A.drag.targetRow = i; }
            else if (e.type == EvDrag && A.drag.mode == 12) {
                double lt = localT(*c), v[8];
                c->pin.at(lt, v);
                v[i * 2] = std::clamp((double)(e.x - pr.left) / pw, -1.0, 2.0);
                v[i * 2 + 1] = std::clamp((double)(e.y - pr.top) / ph, -1.0, 2.0);
                c->pin.setAt(lt, v);
                changed((1 << RRight) | (1 << RCenter));
            } else if (e.type == EvUp && A.drag.mode == 12) { A.drag = {}; commit(); }
        }, LoadCursor(nullptr, IDC_CROSS), std::wstring(names[i]) + L": тяните, чтобы уложить картинку в перспективу");
    }
}

static void drawCenter() {
    RECT c = card(RCenter);
    if (A.fullPreview) A.g.fill(A.rc[RCenter], 0x000000);
    else {
        A.g.fill(A.rc[RCenter], C::bg);
        A.g.round(c, (float)S(10), C::panel);
        A.g.text({c.left + S(14), c.top + S(6), c.right - S(14), c.top + S(30)}, L"Плеер", A.fUIb, C::text2);
    }
    RECT area = previewArea();
    RECT pr = previewRect();
    RECT prv; IntersectRect(&prv, &pr, &area);  // visible part (hit testing)
    int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    {   // render size: never above the project resolution nor 2x the viewport (zoomed views upscale instead)
        double cap = std::min({1.0, (double)A.proj.settings.width / pw, 2.0 * (area.right - area.left) / pw});
        int rw = pw, rh = ph;
        if (cap < 1) { rw = std::max(16, (int)(pw * cap)) & ~1; rh = std::max(16, (int)(ph * cap)) & ~1; }
        A.prW = pw;
        if (rw != A.pvW || rh != A.pvH) { { std::lock_guard<std::mutex> lk(A.rmx); A.pvW = rw; A.pvH = rh; } requestRender(); }
    }
    A.g.push(area);
    A.g.fill(pr, 0x000000);
    bool empty = A.proj.duration() <= 0;
    if (A.shown.w == pw && A.shown.h == ph) A.g.image(A.shown, pr.left, pr.top);
    else if (A.shown.valid()) {
        GdiFlush();
        RECT q; IntersectRect(&q, &pr, &A.g.clip);
        for (int y = q.top; y < q.bottom; y++) {
            int sy = (y - pr.top) * A.shown.h / ph;
            for (int x = q.left; x < q.right; x++) A.g.px[(size_t)y * A.g.w + x] = A.shown.px[(size_t)sy * A.shown.w + (x - pr.left) * A.shown.w / pw];
        }
    }
    if (A.pvZoom > 0) {  // canvas border when zoomed: shows where the frame ends
        A.g.round({pr.left - 1, pr.top - 1, pr.right + 1, pr.bottom + 1}, 0, C::border, 1, 1.0f);
    }
    drawSafeZones(pr);
    if (empty) {
        int cx = (pr.left + pr.right) / 2, cy = (pr.top + pr.bottom) / 2;
        A.g.text({pr.left, cy - S(70), pr.right, cy - S(20)}, L"", A.fIconXL, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        A.g.text({pr.left + S(10), cy - S(16), pr.right - S(10), cy + S(8)}, L"Начните с импорта видео или фото", A.fUIb, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        button(RCenter, {cx - S(80), cy + S(18), cx + S(80), cy + S(52)}, L"Импорт", I::add, 1, [] { importDialog(false); }, "emptyimp");
    }
    // selection box on canvas
    Clip* sc = sel();
    if (sc && isVisual(sc->type) && !A.playing && !sc->pin.on) {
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
    // tracked object box for the selected clip (tracked video or attached clip)
    if (sc && !A.trkSelect) {
        const ObjTrack* ot = sc->type == ClipType::Video ? trackOfClip(sc->id) : nullptr;
        if (!ot && !sc->followTrack.empty()) ot = A.proj.findObjTrack(sc->followTrack);
        if (!ot && !sc->camTrack.empty()) ot = A.proj.findObjTrack(sc->camTrack);
        auto sn = getSnap();
        double X, Y, sz;
        if (ot && !ot->pts.empty() && sn && objectOnCanvas(sn->tl, *ot, A.playing ? clockNow() : A.playhead, X, Y, sz)) {
            double k = (double)pw / A.proj.settings.width;
            // box aspect from the track sample
            const Layer* SL = nullptr;
            {
                double tnow = A.playing ? clockNow() : A.playhead;
                for (auto* l : trackSourceLayers(sn->tl, *ot, nullptr)) if (!SL || (tnow >= l->start && tnow < l->end)) SL = l;
            }
            double bw = sz, bh = sz;
            if (SL) {
                LayerState ss = Timeline::eval(*SL, std::clamp(A.playhead, SL->start, SL->end - 1e-6));
                TrackPoint tp;
                double dw, dh;
                if (ot->sample(ss.srcTime, tp) && layerDisplaySize(*SL, ss.scale, dw, dh)) { bw = tp.w * dw; bh = tp.h * dh; }
            }
            RECT tb{pr.left + (LONG)((X - bw / 2) * k), pr.top + (LONG)((Y - bh / 2) * k), pr.left + (LONG)((X + bw / 2) * k), pr.top + (LONG)((Y + bh / 2) * k)};
            A.g.push(pr);
            HPEN pen = CreatePen(PS_DOT, 1, cref(C::kf));
            HGDIOBJ op = SelectObject(A.g.dc, pen); HGDIOBJ ob = SelectObject(A.g.dc, GetStockObject(NULL_BRUSH));
            Rectangle(A.g.dc, tb.left, tb.top, tb.right, tb.bottom);
            SelectObject(A.g.dc, op); SelectObject(A.g.dc, ob); DeleteObject(pen);
            std::wstring nm = W(ot->name.empty() ? ot->id : ot->name);
            int nw2 = A.g.textW(nm, A.fTiny) + S(10);
            A.g.round({tb.left, tb.top - S(18), tb.left + nw2, tb.top - S(2)}, (float)S(4), C::kf);
            A.g.text({tb.left, tb.top - S(18), tb.left + nw2, tb.top - S(2)}, nm, A.fTiny, C::bg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            A.g.pop();
        }
    }
    // selection mode: draw the user's rectangle
    if (A.trkSelect) {
        A.g.push(pr);
        A.g.fill(pr, 0x000000, 0.25f);
        A.g.round({pr.left + S(10), pr.top + S(10), pr.right - S(10), pr.top + S(40)}, (float)S(8), 0x000000, 0.7f);
        A.g.text({pr.left + S(10), pr.top + S(10), pr.right - S(10), pr.top + S(40)}, L"Обведите объект рамкой  ·  Esc — отмена", A.fUIb, C::kf, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (A.trkDragging) {
            RECT rr{std::min(A.trkA.x, A.trkB.x), std::min(A.trkA.y, A.trkB.y), std::max(A.trkA.x, A.trkB.x), std::max(A.trkA.y, A.trkB.y)};
            A.g.round(rr, 2, C::kf, 0.15f);
            A.g.round(rr, 2, C::kf, 1, (float)S(2));
        }
        A.g.pop();
        addHit(RCenter, prv, hid("trksel"), [pr](const MouseEv& e) {
            if (e.type == EvDown) { A.trkDragging = true; A.trkA = {e.x, e.y}; A.trkB = A.trkA; invalidate(1 << RCenter); }
            else if (e.type == EvDrag && A.trkDragging) {
                A.trkB = {std::clamp(e.x, (int)pr.left, (int)pr.right), std::clamp(e.y, (int)pr.top, (int)pr.bottom)};
                invalidate(1 << RCenter);
            } else if (e.type == EvUp && A.trkDragging) {
                A.trkDragging = false; A.trkSelect = false;
                double k = (double)(pr.right - pr.left) / A.proj.settings.width;
                double x0 = (std::min(A.trkA.x, A.trkB.x) - pr.left) / k, x1 = (std::max(A.trkA.x, A.trkB.x) - pr.left) / k;
                double y0 = (std::min(A.trkA.y, A.trkB.y) - pr.top) / k, y1 = (std::max(A.trkA.y, A.trkB.y) - pr.top) / k;
                if ((x1 - x0) * k < 6 || (y1 - y0) * k < 6) { toast(L"Рамка слишком маленькая — обведите объект целиком", true); invalidate(0xFF); return; }
                auto sn = getSnap();
                const Layer* L = nullptr;
                for (auto& l : sn->tl.visual) if (l.clip->id == A.trkSelClip) L = &l;
                if (!L) { invalidate(0xFF); return; }
                LayerState s = Timeline::eval(*L, std::clamp(A.playhead, L->start, L->end - 1e-6));
                double u0, v0, u1, v1, uc, vc;
                canvasToSource(*L, s, x0, y0, u0, v0);
                canvasToSource(*L, s, x1, y1, u1, v1);
                canvasToSource(*L, s, (x0 + x1) / 2, (y0 + y1) / 2, uc, vc);
                TrackAnchor an; an.t = s.srcTime; an.box = {uc, vc, std::fabs(u1 - u0), std::fabs(v1 - v0)};
                startTracking(A.trkSelClip, A.trkAddTo, an);
            }
        }, LoadCursor(nullptr, IDC_CROSS), L"Обведите объект");
    }
    if (!A.eyedropClip.empty() && !A.trkSelect) {
        addHit(RCenter, prv, hid("eyedrop"), [pr](const MouseEv& e) {
            if (e.type != EvUp) return;
            int px = (int)((int64_t)(e.x - pr.left) * A.shown.w / std::max(1L, pr.right - pr.left)), py = (int)((int64_t)(e.y - pr.top) * A.shown.h / std::max(1L, pr.bottom - pr.top));
            if (A.shown.valid() && px >= 0 && py >= 0 && px < A.shown.w && py < A.shown.h) {
                uint32_t v = A.shown.px[(size_t)py * A.shown.w + px];
                if (Clip* c = A.proj.findClip(A.eyedropClip)) {
                    c->chroma = true;
                    // sample the clip's own (un-keyed) colour: temporarily the composite is fine for a green screen
                    c->chromaColor = {uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v), 255};
                }
            }
            A.eyedropClip.clear();
            commit();
        }, LoadCursor(nullptr, IDC_CROSS), L"Щёлкните по цвету фона, который нужно убрать");
    }
    if (!empty && !A.trkSelect && A.eyedropClip.empty()) addHit(RCenter, prv, hid("canvas"), [pr](const MouseEv& e) {
        double px = e.x - pr.left, py = e.y - pr.top;
        Clip* c = nullptr;
        if (e.type == EvDown) {
            if (A.playing) stopPlayback();
            A.drag = {};
            Clip* s0 = sel();
            if (s0 && !s0->pin.on && A.boxes.count(s0->id)) {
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
            auto sn = getSnap();
            for (auto it = sn->tl.visual.rbegin(); it != sn->tl.visual.rend(); ++it) {
                auto bi = A.boxes.find(it->clip->id);
                if (bi == A.boxes.end() || A.playhead < it->start || A.playhead >= it->end) continue;
                if (it->clip->cutout) continue;  // a cut-out copy covers the frame but shows only the character
                if (boxContains(bi->second, px, py)) { c = A.proj.findClip(it->clip->id); break; }
            }
            if (!c) { A.selId.clear(); invalidate(0xFF); return; }
            A.selId = c->id;
            double lt = localT(*c);
            A.drag.mode = 6; A.drag.id = c->id; A.drag.mx = e.x; A.drag.my = e.y;
            A.drag.ox = c->x.at(lt); A.drag.oy = c->y.at(lt);
            A.drag.orig = *c;
            if (!c->followTrack.empty()) {  // attached clip: drag edits the offset from the object
                A.drag.ox = c->followDx; A.drag.oy = c->followDy; A.drag.odist = 0;
                if (const ObjTrack* ot = A.proj.findObjTrack(c->followTrack)) {
                    double X, Y, sz;
                    if (objectOnCanvas(getSnap()->tl, *ot, A.playhead, X, Y, sz)) A.drag.odist = sz;
                }
            }
            invalidate(0xFF);
        } else if (e.type == EvDrag && (A.drag.mode == 6 || A.drag.mode == 7)) {
            c = A.proj.findClip(A.drag.id);
            if (!c) return;
            double lt = localT(*c);
            if (A.drag.mode == 6 && c->pin.on) {  // perspective: move all four corners
                double q[8];
                A.drag.orig.pin.at(lt, q);
                double dx = (double)(e.x - A.drag.mx) / (pr.right - pr.left), dy = (double)(e.y - A.drag.my) / (pr.bottom - pr.top);
                for (int i = 0; i < 4; i++) { q[i * 2] += dx; q[i * 2 + 1] += dy; }
                c->pin.setAt(lt, q);
            } else if (A.drag.mode == 6) {
                if (!c->followTrack.empty()) {
                    double k = (double)(pr.right - pr.left) / A.proj.settings.width;
                    double sz = std::max(1.0, A.drag.odist);
                    c->followDx = A.drag.ox + (e.x - A.drag.mx) / k / sz;
                    c->followDy = A.drag.oy + (e.y - A.drag.my) / k / sz;
                } else {
                double nx = A.drag.ox + (double)(e.x - A.drag.mx) / (pr.right - pr.left);
                double ny = A.drag.oy + (double)(e.y - A.drag.my) / (pr.bottom - pr.top);
                if (std::fabs(nx - 0.5) < 0.012) nx = 0.5;
                if (std::fabs(ny - 0.5) < 0.012) ny = 0.5;
                animSet(c->x, lt, nx); animSet(c->y, lt, ny);
                }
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
    }, LoadCursor(nullptr, IDC_SIZEALL), L"Щёлкните по объекту, чтобы выделить. Тяните — переместить, за угол — масштаб");
    drawEffectArea(pr, prv);
    drawPinHandles(pr, prv);

    A.g.pop();  // viewport clip
    // view controls: safe zones, zoom, fullscreen (title row; in fullscreen: the transport bar)
    {
        int vy = A.fullPreview ? c.bottom - S(42) : c.top + S(4);
        int vx = c.right - S(14);
        if (A.fullPreview) {  // leave room for the aspect button on the right
            std::string an0 = aspectName();
            std::wstring al0 = (an0.empty() ? std::to_wstring(A.proj.settings.width) + L"×" + std::to_wstring(A.proj.settings.height) : W(an0)) + L"  ▾";
            vx -= A.g.textW(al0, A.fUI) + S(24) + S(10);
        }
        button(RCenter, {vx - S(30), vy, vx, vy + S(28)}, L"", A.fullPreview ? L"\uE73F" : L"\uE740", 2, [] { setFullPreview(!A.fullPreview); }, "fullscr", A.fullPreview ? L"Выйти из полноэкранного режима (Esc / F11)" : L"Во весь экран (F11)");
        vx -= S(36);
        std::wstring zl = zoomLabel() + L"  ▾";
        int zw = A.g.textW(zl, A.fSmall) + S(20);
        RECT zr{vx - zw, vy, vx, vy + S(28)};
        button(RCenter, zr, zl, nullptr, 0, [zr] { A.popup = A.popup == 2 ? 0 : 2; A.popupAnchor = zr; invalidate(0xFF); }, "zoom", L"Масштаб превью (Ctrl+колесо). Колесо и средняя кнопка — сдвиг");
        vx -= zw + S(6);
        SafeZone z;
        std::wstring sl = (safeZoneOf(A.safeZone, z) ? std::wstring(z.name) : std::wstring(L"Зоны")) + L"  ▾";
        int sw = A.g.textW(sl, A.fSmall) + S(20);
        RECT sr{vx - sw, vy, vx, vy + S(28)};
        button(RCenter, sr, sl, nullptr, A.safeZone.empty() ? 0 : 3, [sr] { A.popup = A.popup == 3 ? 0 : 3; A.popupAnchor = sr; invalidate(0xFF); }, "safez", L"Безопасные зоны TikTok / Reels / Shorts: где интерфейс приложения закроет картинку");
    }
    // transport bar
    int ty = c.bottom - S(46);
    int cx = (c.left + c.right) / 2;
    double dur = getSnap() ? getSnap()->tl.duration : 0;
    std::wstring tc = W(fmtTime(A.playing ? clockNow() : A.playhead));
    A.g.text({c.left + S(16), ty, cx - S(70), ty + S(36)}, tc, A.fMono, C::accentHi);
    int tcw = A.g.textW(tc, A.fMono);
    A.g.text({c.left + S(16) + tcw, ty, cx - S(70), ty + S(36)}, L" / " + W(fmtTime(dur)), A.fMono, C::text3);
    button(RCenter, {cx - S(62), ty + S(2), cx - S(30), ty + S(34)}, L"", I::prev, 2, [] { seek(0); }, "home", L"В начало (Home)");
    RECT pb{cx - S(20), ty, cx + S(20), ty + S(36)};
    size_t pid = hid("playbtn");
    A.g.round(pb, (float)S(18), hovered(pid) ? 0xffffff : C::text);
    A.g.text(pb, A.playing ? I::pause : I::play, A.fIcon, C::bg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    addHit(RCenter, pb, pid, [](const MouseEv& e) { if (e.type == EvUp) togglePlay(); }, nullptr, A.playing ? L"Пауза (Пробел)" : L"Воспроизвести (Пробел)");
    button(RCenter, {cx + S(30), ty + S(2), cx + S(62), ty + S(34)}, L"", I::next, 2, [dur] { seek(dur); }, "end", L"В конец (End)");
    std::string an = aspectName();
    std::wstring al = (an.empty() ? std::to_wstring(A.proj.settings.width) + L"×" + std::to_wstring(A.proj.settings.height) : W(an)) + L"  ▾";
    int aw = A.g.textW(al, A.fUI) + S(24);
    RECT arr{c.right - S(14) - aw, ty + S(4), c.right - S(14), ty + S(32)};
    button(RCenter, arr, al, nullptr, 0, [arr] { A.popup = A.popup == 1 ? 0 : 1; A.popupAnchor = arr; invalidate(0xFF); }, "aspect", L"Формат кадра: 16:9 для YouTube, 9:16 для Shorts/TikTok/Reels");

    if (!A.toast.text.empty() && nowSec() < A.toast.until) {
        int tw = std::min(A.g.textW(A.toast.text, A.fUI) + S(36), (int)(c.right - c.left - S(40)));
        int tb = std::min(pr.bottom, area.bottom);
        float f = tween(hid("toastin"), 1.f, RCenter, 0.06f);
        int dy = (int)std::lround((1 - f) * S(14));
        RECT tr{cx - tw / 2, tb - S(54) + dy, cx + tw / 2, tb - S(16) + dy};
        A.g.round(tr, (float)S(10), A.toast.error ? 0x3a1517 : 0x14262a, 0.96f * f);
        A.g.round(tr, (float)S(10), A.toast.error ? C::danger : C::accent, 0.8f * f, (float)S(1));
        A.g.text(tr, A.toast.text, A.fUI, mixc(C::panel, C::text, f), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

// ======================= right: properties (tabs) =======================
static void syncEdit(const Clip* c, RECT r) {
    if (!A.edit) return;
    bool modal = A.exportPanel || A.exporting || A.exDone || A.home || A.subPanel;
    if (!c || c->type != ClipType::Text || modal) { if (IsWindowVisible(A.edit)) ShowWindow(A.edit, SW_HIDE); A.editClipId.clear(); return; }
    if (A.editClipId != c->id) {
        A.editSync = true;
        std::wstring t = W(c->text), crlf;
        for (wchar_t ch : t) { if (ch == L'\n') crlf += L"\r\n"; else crlf += ch; }
        SetWindowTextW(A.edit, crlf.c_str());
        A.editSync = false;
        A.editClipId = c->id;
    }
    RECT cur; GetWindowRect(A.edit, &cur); MapWindowPoints(nullptr, A.hwnd, (POINT*)&cur, 2);
    if (memcmp(&cur, &r, sizeof r) || !IsWindowVisible(A.edit))
        SetWindowPos(A.edit, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

static std::vector<std::pair<std::string, std::wstring>> tabsFor(const Clip& c) {
    switch (c.type) {
        case ClipType::Video: return {{"video", L"Видео"}, {"mask", L"Маска"}, {"color", L"Цвет"}, {"speed", L"Скорость"}, {"audio", L"Аудио"}, {"track", L"Трекинг"}, {"anim", L"Анимация"}};
        case ClipType::Image: return {{"video", L"Фото"}, {"mask", L"Маска"}, {"color", L"Цвет"}, {"anim", L"Анимация"}};
        case ClipType::Effect: if (c.effect == "filter") return {{"color", L"Фильтр"}, {"effect", L"Сила"}, {"area", L"Область"}}; return {{"effect", L"Эффект"}, {"area", L"Область"}};
        case ClipType::Shape: return {{"shape", L"Фигура"}, {"video", L"Положение"}, {"anim", L"Анимация"}};
        case ClipType::Audio: return {{"audio", L"Аудио"}, {"speed", L"Скорость"}};
        case ClipType::Text: return {{"text", L"Текст"}, {"video", L"Положение"}, {"anim", L"Анимация"}};
        default: return {{"video", L"Основное"}, {"anim", L"Анимация"}};
    }
}

static void drawRight() {
    A.g.fill(A.rc[RRight], C::bg);
    RECT c = card(RRight);
    A.g.round(c, (float)S(10), C::panel);
    int x = c.left + S(16), w = c.right - c.left - S(32);
    Clip* cl = sel();
    int y = c.top + S(12);
    Region R = RRight;
    if (cl) {
        RECT ic{x, y, x + S(30), y + S(30)};
        A.g.round(ic, (float)S(8), clipColor(*cl));
        A.g.text(ic, clipIcon(cl->type), A.fIconS, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        A.g.text({x + S(40), y, x + w - S(30), y + S(16)}, clipName(*cl), A.fUIb, C::text);
        A.g.text({x + S(40), y + S(16), x + w - S(30), y + S(32)}, W(fmtTime(cl->start) + " – " + fmtTime(cl->end()) + "  ·  " + fmtNum(std::round(cl->duration * 100) / 100) + " с"), A.fSmall, C::text3);
        button(R, {x + w - S(28), y + S(2), x + w, y + S(30)}, L"", I::close, 2, [] { A.selId.clear(); invalidate(0xFF); }, "desel", L"Снять выделение (Esc)");
        y += S(42);
        // tabs
        auto tabs = tabsFor(*cl);
        bool found = false;
        for (auto& t : tabs) if (t.first == A.rightTab) found = true;
        if (!found) A.rightTab = tabs[0].first;
        {   // segmented rows: as few rows as needed in the normal font; cells sized by their label, stretched to the row
            int n = (int)tabs.size(), gap = S(2), pad = S(16), rows = 1, cols = n;
            std::vector<int> tw(n);
            for (int i = 0; i < n; i++) tw[i] = A.g.textW(tabs[i].second, A.fUI) + pad;
            for (; rows < n; rows++) {
                cols = (n + rows - 1) / rows;
                bool fit = true;
                for (int r0 = 0; r0 < n; r0 += cols) {
                    int sum = 0;
                    for (int i = r0; i < std::min(n, r0 + cols); i++) sum += tw[i] + gap;
                    if (sum - gap > w) fit = false;
                }
                if (fit) break;
            }
            cols = (n + rows - 1) / rows;
            int ch = S(32);
            RECT box{x - S(3), y - S(3), x + w + S(3), y + rows * ch + (rows - 1) * gap + S(3)};
            A.g.round(box, (float)S(9), C::panel2);
            int activeIdx = 0;
            for (int i = 0; i < n; i++) if (tabs[i].first == A.rightTab) activeIdx = i;
            std::vector<RECT> cells(n);
            for (int r0 = 0, row = 0; r0 < n; r0 += cols, row++) {
                int r1 = std::min(n, r0 + cols), sum = 0;
                for (int i = r0; i < r1; i++) sum += tw[i];
                double extra = (double)(w - sum - (r1 - r0 - 1) * gap) / (r1 - r0);
                double cx = x;
                for (int i = r0; i < r1; i++) {
                    double cw = tw[i] + extra;
                    cells[i] = {(int)std::lround(cx), y + row * (ch + gap), i == r1 - 1 ? x + w : (int)std::lround(cx + cw), y + row * (ch + gap) + ch};
                    cx += cw + gap;
                }
            }
            auto cellRect = [&](int i) { return cells[i]; };
            // the highlight slides to the active tab
            RECT ar = cellRect(activeIdx);
            float hx = tween(hid("rtabhl_x"), (float)ar.left, RRight, 0.06f, 0.5f), hy = tween(hid("rtabhl_y"), (float)ar.top, RRight, 0.06f, 0.5f);
            float hw = tween(hid("rtabhl_w"), (float)(ar.right - ar.left), RRight, 0.06f, 0.5f);
            A.g.round({(int)hx, (int)hy, (int)(hx + hw), (int)hy + ch}, (float)S(7), C::panel4);
            for (int i = 0; i < n; i++) {
                auto& [key, lab] = tabs[i];
                RECT tr = cellRect(i);
                size_t id = hid("rtab" + key);
                bool act = i == activeIdx;
                float a = tween(id, hovered(id) && !act ? 1.f : 0.f, RRight);
                if (a > 0.01f) A.g.round(tr, (float)S(7), C::panel3, a * 0.8f);
                A.g.text(tr, lab, A.fUI, act ? C::text : mixc(C::text2, C::text, a), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                std::string k = key;
                addHit(R, tr, id, [k](const MouseEv& e) { if (e.type == EvDown) { A.rightTab = k; A.propScroll = 0; A.propTarget = 0; invalidate(1 << RRight); } });
            }
            y += rows * ch + (rows - 1) * gap + S(10);
        }
    } else {
        A.g.text({x, y, x + w, y + S(30)}, L"Настройки проекта", A.fTitle, C::text);
        y += S(42);
    }
    A.g.fill({c.left, y, c.right, y + 1}, C::border);
    y += S(10);
    RECT body{c.left, y, c.right, c.bottom - S(8)};
    A.g.push(body);
    y -= A.propScroll;
    int y0 = y;
    bool editShown = false;

    if (!cl) {
        Settings& st = A.proj.settings;
        sectionTitle(x, y, w, L"Формат кадра");
        y += chips(R, x, y, w, {{"16:9", L"16:9  YouTube"}, {"9:16", L"9:16  Shorts / TikTok"}, {"1:1", L"1:1  Instagram"}, {"4:5", L"4:5"}, {"4:3", L"4:3"}}, aspectName(),
                   [](const std::string& v) { setAspect(v); }, "ar") + S(16);
        sectionTitle(x, y, w, L"Разрешение");
        int sh = std::min(st.width, st.height);
        y += chips(R, x, y, w, {{"720", L"720p"}, {"1080", L"1080p"}, {"1440", L"2K"}, {"2160", L"4K"}}, std::to_string(sh), [](const std::string& v) {
            Settings& s = A.proj.settings;
            int nsh = atoi(v.c_str()), osh = std::min(s.width, s.height);
            s.width = (int)((long long)s.width * nsh / osh) & ~1; s.height = (int)((long long)s.height * nsh / osh) & ~1;
            commit();
        }, "res") + S(16);
        sectionTitle(x, y, w, L"Кадров в секунду");
        y += chips(R, x, y, w, {{"24", L"24"}, {"25", L"25"}, {"30", L"30"}, {"50", L"50"}, {"60", L"60"}}, fmtNum(st.fps), [](const std::string& v) { A.proj.settings.fps = atof(v.c_str()); commit(); }, "fps") + S(16);
        sectionTitle(x, y, w, L"Цвет фона");
        y += swatches(R, x, y, w, st.background, false, [](RGBA c) { A.proj.settings.background = c; commit(); }, "bgsw") + S(20);
        sectionTitle(x, y, w, L"Производительность");
        toggle(R, {x, y, x + w, y + S(30)}, L"Прокси для 4K-видео", A.proxies.load(), [](bool v) {
            A.proxies = v; setProxiesEnabled(v); savePrefs();
            A.rReset = true; requestRender();
            if (v) queueProxies(projectMedia());
            invalidate(0xFF);
        });
        y += S(34);
        hint(x, y, w, L"Для видео больше 1080p создаётся лёгкая копия 720p — превью не тормозит. Экспорт всегда из оригинала.", 34);
        const wchar_t* howto = L"1. Импортируйте файлы слева.\n2. Перетащите их на таймлайн внизу.\n3. Щёлкните по клипу — здесь появятся его настройки.\n4. Переходы, фильтры и анимации — во вкладках слева.\n5. Нажмите «Экспорт» вверху справа.";
        RECT m{0, 0, w - S(24), 0};  // the box grows with the wrapped text (narrow panel, large fonts)
        SelectObject(A.g.dc, A.fSmall);
        DrawTextW(A.g.dc, howto, -1, &m, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        RECT tip{x, y, x + w, y + S(48) + m.bottom};
        A.g.round(tip, (float)S(10), C::panel2);
        int ty2 = y + S(12);
        A.g.text({x + S(12), ty2, x + w - S(12), ty2 + S(20)}, L"Как монтировать", A.fUIb, C::text); ty2 += S(24);
        A.g.text({x + S(12), ty2, x + w - S(12), tip.bottom - S(4)}, howto, A.fSmall, C::text2, DT_WORDBREAK);
        y = tip.bottom + S(12);
    } else {
        double lt = localT(*cl);
        std::string id = cl->id;
        auto C2 = [id]() { return A.proj.findClip(id); };
        auto liveOrCommit = [](bool fin) { if (fin) commit(); else changed((1 << RRight) | (1 << RCenter) | (1 << RTimeline)); };
        auto animSlider = [&](const std::wstring& label, Anim Clip::*field, double lo, double hi, int mode, double def) {
            Anim& a = cl->*field;
            slider(R, {x, y, x + w, y + S(40)}, label, a.at(lt), lo, hi, mode, def,
                   [C2, field, liveOrCommit](double v, bool fin) { Clip* c = C2(); if (!c) return; animSet(c->*field, localT(*c), v); liveOrCommit(fin); },
                   kfState(a, lt), [C2, field] { Clip* c = C2(); if (!c) return; animToggle(c->*field, localT(*c)); commit(); });
            y += S(46);
        };
        auto fades = [&]() {
            slider(R, {x, y, x + w, y + S(40)}, L"Плавное появление", cl->fadeIn, 0, std::min(5.0, cl->duration / 2), 2, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fadeIn = std::round(v * 10) / 10; liveOrCommit(f); } });
            y += S(46);
            slider(R, {x, y, x + w, y + S(40)}, L"Плавное исчезание", cl->fadeOut, 0, std::min(5.0, cl->duration / 2), 2, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fadeOut = std::round(v * 10) / 10; liveOrCommit(f); } });
            y += S(50);
        };
        const std::string& tab = A.rightTab;
        if (tab == "text" && cl->note == "auto-subtitle") {
            RECT box{x - S(6), y, x + w + S(6), y + S(10)};
            (void)box;
            sectionTitle(x, y, w, L"Все автосубтитры");
            auto restyle = [](const std::string& preset, const std::string& pos, bool upper) {
                CaptionStyle st; st.preset = preset; st.position = pos; st.upper = upper; st.anim = A.subAnim;
                int n = restyleCaptions(A.proj, st);
                commit();
                toast(L"Обновлено субтитров: " + std::to_wstring(n));
            };
            y += chips(R, x, y, w, {{"classic", L"Белый"}, {"yellow", L"Жёлтый"}, {"box", L"Плашка"}, {"neon", L"Неон"}, {"minimal", L"Минимал"}}, A.subStyle,
                       [restyle](const std::string& v) { A.subStyle = v; restyle(v, A.subPos, false); }, "allsubstyle") + S(10);
            y += chips(R, x, y, w, {{"bottom", L"Внизу"}, {"center", L"По центру"}, {"top", L"Вверху"}}, A.subPos,
                       [restyle](const std::string& v) { A.subPos = v; restyle(A.subStyle, v, false); }, "allsubpos") + S(10);
            int bw = (w - S(8)) / 2;
            button(R, {x, y, x + bw, y + S(30)}, L"ЗАГЛАВНЫЕ", nullptr, 0, [restyle] { restyle(A.subStyle, A.subPos, true); }, "allsubupper", L"Сделать все слова заглавными");
            button(R, {x + bw + S(8), y, x + w, y + S(30)}, L"Пересоздать", L"", 0, [] { openSubPanel(); }, "allsubredo", L"Снова распознать или выбрать другие настройки");
            y += S(40);
            double curSize = cl->size;
            slider(R, {x, y, x + w, y + S(40)}, L"Размер всех субтитров", curSize, 20, 300, 0, 0, [liveOrCommit](double v, bool f) {
                for (auto& t : A.proj.tracks) for (auto& c : t.clips) if (c.note == "auto-subtitle") { double k = v / std::max(1.0, c.size); c.size = v; c.strokeWidth *= k; }
                liveOrCommit(f);
            });
            y += S(50);
            A.g.fill({x, y, x + w, y + 1}, C::border);
            y += S(10);
        }
        if (tab == "text") {
            sectionTitle(x, y, w, cl->note == "auto-subtitle" ? L"Это слово" : L"Текст");
            RECT er{x, y, x + w, y + S(80)};
            A.g.round({er.left - S(1), er.top - S(1), er.right + S(1), er.bottom + S(1)}, (float)S(8), C::panel3);
            RECT inner{er.left + S(8), er.top + S(6), er.right - S(8), er.bottom - S(6)};
            RECT vis; IntersectRect(&vis, &inner, &body);
            if (vis.bottom - vis.top >= S(20)) { syncEdit(cl, inner); editShown = true; }
            y += S(92);
            sectionTitle(x, y, w, L"Шрифт");
            y += chips(R, x, y, w, {{"Segoe UI", L"Segoe UI"}, {"Arial", L"Arial"}, {"Impact", L"Impact"}, {"Georgia", L"Georgia"}, {"Consolas", L"Consolas"}, {"Comic Sans MS", L"Comic"}}, cl->font,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->font = v; commit(); } }, "font") + S(12);
            slider(R, {x, y, x + w, y + S(40)}, L"Размер", cl->size, 12, 300, 0, 80, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->size = v; liveOrCommit(f); } });
            y += S(48);
            A.g.text({x, y, x + w, y + S(18)}, L"Цвет текста", A.fSmall, C::text2); y += S(24);
            y += swatches(R, x, y, w, cl->color, false, [C2](RGBA v) { if (Clip* c = C2()) { c->color = v; commit(); } }, "tcol") + S(14);
            A.g.text({x, y, x + w, y + S(18)}, L"Подложка", A.fSmall, C::text2); y += S(24);
            y += swatches(R, x, y, w, cl->bg, true, [C2](RGBA v) { if (Clip* c = C2()) { if (v.a == 255 && c->bg.a == 0) v.a = 0xb3; c->bg = v; commit(); } }, "tbg") + S(14);
            slider(R, {x, y, x + w, y + S(40)}, L"Обводка", cl->strokeWidth, 0, 20, 0, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->strokeWidth = std::round(v); liveOrCommit(f); } });
            y += S(46);
            if (cl->strokeWidth > 0) { y += swatches(R, x, y, w, cl->stroke, false, [C2](RGBA v) { if (Clip* c = C2()) { c->stroke = v; commit(); } }, "tstr") + S(12); }
            toggle(R, {x, y, x + w, y + S(30)}, L"Жирный", cl->bold, [C2](bool v) { if (Clip* c = C2()) { c->bold = v; commit(); } }); y += S(34);
            toggle(R, {x, y, x + w, y + S(30)}, L"Тень", cl->shadow, [C2](bool v) { if (Clip* c = C2()) { c->shadow = v; commit(); } }); y += S(40);
            sectionTitle(x, y, w, L"Выравнивание");
            y += chips(R, x, y, w, {{"left", L"Слева"}, {"center", L"По центру"}, {"right", L"Справа"}}, cl->align,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->align = v; commit(); } }, "align") + S(12);
        } else if (tab == "video") {
            if (cl->type == ClipType::Color) {
                sectionTitle(x, y, w, L"Заливка");
                y += swatches(R, x, y, w, cl->fill, false, [C2](RGBA v) { if (Clip* c = C2()) { c->fill = v; commit(); } }, "fill") + S(14);
            }
            sectionTitle(x, y, w, L"Положение и размер");
            animSlider(L"Масштаб", &Clip::scale, 0.05, 4, 1, 1);
            if (cl->followTrack.empty()) {
                animSlider(L"Позиция X", &Clip::x, -0.5, 1.5, 6, 0.5);
                animSlider(L"Позиция Y", &Clip::y, -0.5, 1.5, 6, 0.5);
            } else {
                std::string fid = cl->id;
                slider(R, {x, y, x + w, y + S(40)}, L"Смещение от объекта X", cl->followDx, -3, 3, 7, 0, [fid](double v, bool f) { if (Clip* c = A.proj.findClip(fid)) { c->followDx = v; if (f) commit(); else changed((1 << RCenter) | (1 << RRight)); } });
                y += S(46);
                slider(R, {x, y, x + w, y + S(40)}, L"Смещение от объекта Y", cl->followDy, -3, 3, 7, 0, [fid](double v, bool f) { if (Clip* c = A.proj.findClip(fid)) { c->followDy = v; if (f) commit(); else changed((1 << RCenter) | (1 << RRight)); } });
                y += S(46);
            }
            animSlider(L"Поворот", &Clip::rotation, -180, 180, 3, 0);
            animSlider(L"Непрозрачность", &Clip::opacity, 0, 1, 1, 1);
            if (cl->type != ClipType::Color && !cl->cutout && section(R, x, y, w, L"Перспектива (на пол)", "persp", false, cl->pin.on)) {
                std::string pid = cl->id;
                toggle(R, {x, y, x + w, y + S(30)}, L"Уложить по 4 углам", cl->pin.on, [pid](bool v) {
                    Clip* c = A.proj.findClip(pid); if (!c) return;
                    if (v && !c->pin.on) {
                        // start from where the clip is now (no jump), else a floor-like trapezoid
                        double q[8] = {0.3, 0.55, 0.7, 0.55, 0.85, 0.85, 0.15, 0.85};
                        auto sn = getSnap();
                        for (auto& L : sn->tl.visual) if (L.clip->id == pid && A.playhead >= L.start && A.playhead < L.end) {
                            LayerState s = Timeline::eval(L, A.playhead);
                            double dw, dh;
                            if (layerDisplaySize(L, s.scale, dw, dh)) {
                                double uu[4] = {c->cropL, 1 - c->cropR, 1 - c->cropR, c->cropL}, vv[4] = {c->cropT, c->cropT, 1 - c->cropB, 1 - c->cropB};
                                for (int i = 0; i < 4; i++) { double X, Y; sourceToCanvas(L, s, uu[i], vv[i], X, Y); q[i * 2] = X / A.proj.settings.width; q[i * 2 + 1] = Y / A.proj.settings.height; }
                            } else if (A.boxes.count(pid) && A.lastPreviewW > 0) {
                                auto& b = A.boxes[pid];
                                double l = (b.cx - b.w / 2) / A.lastPreviewW, r = (b.cx + b.w / 2) / A.lastPreviewW, t = (b.cy - b.h / 2) / A.lastPreviewH, bt = (b.cy + b.h / 2) / A.lastPreviewH;
                                double qq[8] = {l, t, r, t, r, bt, l, bt};
                                std::copy(qq, qq + 8, q);
                            }
                        }
                        std::copy(q, q + 8, c->pin.c);
                        c->pin.keys.clear();
                    }
                    c->pin.on = v;
                    commit();
                });
                y += S(36);
                if (cl->pin.on) {
                    button(R, {x, y, x + w, y + S(32)}, L"Положить на пол", L"", 0, [pid] {
                        Clip* c = A.proj.findClip(pid); if (!c) return;
                        // tilt back: the top edge moves down and gets narrower
                        double lt = localT(*c), q[8];
                        c->pin.at(lt, q);
                        double h = ((q[7] - q[1]) + (q[5] - q[3])) / 2, cx = (q[0] + q[2]) / 2;
                        for (int i : {0, 1}) { q[i * 2] = cx + (q[i * 2] - cx) * 0.7; q[i * 2 + 1] += h * 0.45; }
                        c->pin.setAt(lt, q);
                        commit();
                    }, "pinfloor", L"Наклоняет картинку «от зрителя». Дальше подгоните углы мышью по линиям пола в плеере");
                    y += S(40);
                    slider(R, {x, y, x + w, y + S(40)}, L"Размытие вдали", cl->pin.depthBlur, 0, 1, 1, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->pin.depthBlur = v; liveOrCommit(f); } });
                    y += S(46);
                    const Clip* under = videoUnder(A.proj, *cl, std::clamp(A.playhead, cl->start, cl->end() - 1e-3));
                    if (under) {
                        if (cl->pin.keys.empty()) {
                            button(R, {x, y, x + w, y + S(34)}, L"Приклеить к полу (трекинг)", L"\uE7C9", 1, [pid] { stopPlayback(); startFloorTrack(pid); }, "pintrack",
                                   L"Картинка поедет вместе с полом, когда камера двигается. Сначала уложите углы на пол в этом кадре");
                            y += S(44);
                        } else {
                            hint(x, y, w, L"Приклеено к полу: углы следуют за камерой. Перетаскивание углов сдвигает всю дорожку движения.", 34);
                            int bw = (w - S(8)) / 2;
                            button(R, {x, y, x + bw, y + S(30)}, L"Пересчитать", L"", 0, [pid] { stopPlayback(); startFloorTrack(pid); }, "pinretrack", L"Снова отследить от текущего кадра");
                            button(R, {x + bw + S(8), y, x + w, y + S(30)}, L"Отклеить", I::close, 0, [pid] {
                                Clip* c = A.proj.findClip(pid); if (!c) return;
                                double q[8]; c->pin.at(localT(*c), q);
                                c->pin.keys.clear(); std::copy(q, q + 8, c->pin.c);
                                commit();
                            }, "pinuntrack");
                            y += S(40);
                        }
                        bool hasOcc = false;
                        int ti = -1; A.proj.findClip(cl->id, &ti);
                        if (ti >= 0 && ti + 1 < (int)A.proj.tracks.size())
                            for (auto& o : A.proj.tracks[ti + 1].clips) if (o.cutout && o.src == under->src) hasOcc = true;
                        if (!hasOcc) {
                            button(R, {x, y, x + w, y + S(34)}, L"Персонаж поверх картинки", L"\uE77B", 1, [pid] { stopPlayback(); startCutout(pid, true); }, "pinocc",
                                   L"Нейросеть вырезает персонажа из видео и кладёт его копию над картинкой — он проходит перед ней. Первый раз скачивается модель ~100 МБ");
                            y += S(44);
                        }
                    }
                    hint(x, y, w, L"Тяните углы в плеере, чтобы совместить картинку с полом. Режим наложения «Умножение» или «Перекрытие» оставит видимой текстуру пола.", 50);
                }
            }
            if (cl->type == ClipType::Video && section(R, x, y, w, L"Вырезать персонажа", "cutout", false, cl->cutout)) {
                std::string vid = cl->id;
                toggle(R, {x, y, x + w, y + S(30)}, L"Только персонаж (без фона)", cl->cutout, [vid](bool v) {
                    Clip* c = A.proj.findClip(vid); if (!c) return;
                    if (!v) { c->cutout = false; commit(); return; }
                    double s0, s1;
                    std::string media;
                    cutoutSourceRange(A.proj, *c, s0, s1, &media);
                    auto mi = loadMatte(media);
                    if (mi && mi->coverage(s0, s1) > 0.98) { c->cutout = true; commit(); return; }
                    stopPlayback();
                    startCutout(vid, false);
                });
                y += S(36);
                if (cl->cutout) {
                    double s0 = 0, s1 = 0;
                    std::string media;
                    bool overlap = cutoutSourceRange(A.proj, *cl, s0, s1, &media);
                    auto mi = overlap ? loadMatte(media) : nullptr;
                    if (overlap && (!mi || mi->coverage(s0, s1) < 0.98)) {
                        hint(x, y, w, L"Часть клипа не проанализирована (клип удлинили или сдвинули) — там персонаж не виден.", 34);
                        button(R, {x, y, x + w, y + S(30)}, L"Досчитать", L"", 0, [vid] { stopPlayback(); startCutout(vid, false); }, "cutagain");
                        y += S(40);
                    }
                }
                hint(x, y, w, L"Нейросеть оставляет только человека/персонажа. Положите такую копию видео над картинкой — персонаж пройдёт перед ней.", 34);
            }
            if (cl->type == ClipType::Video || cl->type == ClipType::Image) {
                sectionTitle(x, y, w, L"Заполнение кадра");
                y += chips(R, x, y, w, {{"contain", L"Вписать"}, {"cover", L"Заполнить"}, {"stretch", L"Растянуть"}}, cl->fit,
                           [C2](const std::string& v) { if (Clip* c = C2()) { c->fit = v; commit(); } }, "fit") + S(14);
            }
            {   // easing of the keyframes under the playhead
                bool keyHere = false; Ease cur = Ease::InOut;
                for (const Anim* an : {&cl->x, &cl->y, &cl->scale, &cl->rotation, &cl->opacity}) { int k = keyIndex(*an, lt); if (k >= 0) { keyHere = true; cur = an->keys[k].e; } }
                if (keyHere) {
                    sectionTitle(x, y, w, L"Ключевой кадр: переход к следующему");
                    std::string ce = easeName(cur);
                    y += chips(R, x, y, w, {{"linear", L"Линейно"}, {"ease", L"Плавно"}, {"in", L"Разгон"}, {"out", L"Торможение"}, {"hold", L"Ступенька"}}, ce, [C2](const std::string& v) {
                        Clip* c = C2(); if (!c) return;
                        double lt2 = localT(*c);
                        for (Anim* an : {&c->x, &c->y, &c->scale, &c->rotation, &c->opacity}) { int k = keyIndex(*an, lt2); if (k >= 0) an->keys[k].e = parseEase(v); }
                        commit();
                    }, "ease") + S(12);
                }
            }
            if (cl->type == ClipType::Video || cl->type == ClipType::Image) {
                sectionTitle(x, y, w, L"Поворот и отражение");
                int b3 = (w - S(12)) / 3;
                button(R, {x, y, x + b3, y + S(32)}, L"90°", L"\uE7AD", 0, [C2] { if (Clip* c = C2()) { double lt2 = localT(*c); animSet(c->rotation, lt2, std::fmod(c->rotation.at(lt2) + 90 + 180, 360) - 180); commit(); } }, "rot90", L"Повернуть на 90°");
                button(R, {x + b3 + S(6), y, x + 2 * b3 + S(6), y + S(32)}, L"", L"\uE8AB", cl->flipH ? 3 : 0, [C2] { if (Clip* c = C2()) { c->flipH = !c->flipH; commit(); } }, "fliph", L"Отразить по горизонтали");
                button(R, {x + 2 * b3 + S(12), y, x + w, y + S(32)}, L"", L"\uE8CB", cl->flipV ? 3 : 0, [C2] { if (Clip* c = C2()) { c->flipV = !c->flipV; commit(); } }, "flipv", L"Отразить по вертикали");
                y += S(44);
                if (section(R, x, y, w, L"Кадрирование", "crop", false, cl->cropL + cl->cropR + cl->cropT + cl->cropB > 0)) {
                    auto cropSlider = [&](const wchar_t* lab, double Clip::*f) {
                        slider(R, {x, y, x + w, y + S(40)}, lab, cl->*f, 0, 0.45, 1, 0, [C2, f, liveOrCommit](double v, bool fin) { if (Clip* c = C2()) { c->*f = std::round(v * 200) / 200; liveOrCommit(fin); } });
                        y += S(44);
                    };
                    cropSlider(L"Слева", &Clip::cropL); cropSlider(L"Справа", &Clip::cropR); cropSlider(L"Сверху", &Clip::cropT); cropSlider(L"Снизу", &Clip::cropB);
                }
                if (section(R, x, y, w, L"Фон под клипом", "bgfill", false, !cl->bgFill.empty())) {
                    y += chips(R, x, y, w, {{"", L"Нет"}, {"blur", L"Размытие"}, {"color", L"Цвет"}}, cl->bgFill, [C2](const std::string& v) { if (Clip* c = C2()) { c->bgFill = v; commit(); } }, "bgfill") + S(10);
                    if (cl->bgFill == "blur") { slider(R, {x, y, x + w, y + S(40)}, L"Сила размытия", cl->bgBlur, 0, 1, 1, 0.6, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->bgBlur = v; liveOrCommit(f); } }); y += S(48); }
                    if (cl->bgFill == "color") { y += swatches(R, x, y, w, cl->bgColor, false, [C2](RGBA v) { if (Clip* c = C2()) { c->bgColor = v; commit(); } }, "bgcol") + S(12); }
                    hint(x, y, w, L"«Размытие» — для вертикального видео из горизонтального: края заполняются размытой копией.", 34);
                }
            }
            if (section(R, x, y, w, L"Режим наложения", "blend", false, !cl->blend.empty() && cl->blend != "normal")) {
                y += chips(R, x, y, w, {{"normal", L"Обычный"}, {"screen", L"Экран"}, {"multiply", L"Умножение"}, {"overlay", L"Перекрытие"}, {"add", L"Добавление"}, {"lighten", L"Светлее"}, {"darken", L"Темнее"}, {"soft_light", L"Мягкий свет"}, {"difference", L"Разница"}},
                           cl->blend.empty() ? "normal" : cl->blend, [C2](const std::string& v) { if (Clip* c = C2()) { c->blend = v; commit(); } }, "blend") + S(12);
            }
            if (cl->type == ClipType::Video && section(R, x, y, w, L"Стабилизация", "stab", false, !cl->stabData.empty())) {
                if (cl->stabData.empty()) {
                    std::string cid = cl->id;
                    button(R, {x, y, x + w, y + S(34)}, L"Стабилизировать", L"\uE7C9", 1, [cid] {
                        Clip* c0 = A.proj.findClip(cid); if (!c0) return;
                        auto work = std::make_shared<Project>(A.proj);
                        A.trkInstall = false; A.jobTitle = L"Стабилизация";
                        trkRun([work, cid] {
                            Clip* c = work->findClip(cid);
                            std::vector<std::array<float, 3>> data; std::string err;
                            double s0 = std::min(c->sourceAt(0), c->sourceAt(c->duration)), s1 = std::max(c->sourceAt(0), c->sourceAt(c->duration));
                            A.trkOk = analyzeShake(work->mediaPath(*c), std::max(0.0, s0 - 0.5), s1 + 0.5, data, trkProgress, err);
                            if (A.trkOk) { c = work->findClip(cid); c->stabData = data; c->stabStrength = 0.6; A.trkResult = work; A.trkResultId.clear(); }
                            std::lock_guard<std::mutex> lk(A.trkMx); A.trkError = err == "cancelled" ? "Отменено" : err;
                        });
                    }, "stab", L"Убирает дрожание камеры (небольшое приближение скрывает края)");
                    y += S(44);
                } else {
                    slider(R, {x, y, x + w, y + S(40)}, L"Сила стабилизации", cl->stabStrength, 0, 1, 1, 0.6, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->stabStrength = v; liveOrCommit(f); } });
                    y += S(46);
                    button(R, {x, y, x + w, y + S(30)}, L"Убрать стабилизацию", I::close, 0, [C2] { if (Clip* c = C2()) { c->stabData.clear(); c->stabStrength = 0; commit(); } }, "stabdel");
                    y += S(42);
                }
            }
            button(R, {x, y, x + w, y + S(32)}, L"Сбросить положение", L"", 0, [C2] {
                Clip* c = C2(); if (!c) return;
                c->x = Anim{0.5}; c->y = Anim{0.5}; c->scale = Anim{1}; c->rotation = Anim{0}; c->opacity = Anim{1};
                commit();
            }, "resetpos");
            y += S(42);
            if (!A.proj.objTracks.empty() && !(cl->type == ClipType::Video && trackOfClip(cl->id))) {
                sectionTitle(x, y, w, L"Привязка к объекту");
                std::vector<std::pair<std::string, std::wstring>> opts = {{"", L"Нет"}};
                for (auto& o : A.proj.objTracks) if (o.clip != cl->id) opts.push_back({o.id, W(o.name.empty() ? o.id : o.name)});
                std::string cid = cl->id;
                y += chips(R, x, y, w, opts, cl->followTrack, [cid](const std::string& v) { attachClip(cid, v); }, "follow") + S(10);
                if (!cl->followTrack.empty()) {
                    toggle(R, {x, y, x + w, y + S(30)}, L"Менять размер вместе с объектом", cl->followScale, [cid](bool v) { if (Clip* c = A.proj.findClip(cid)) { c->followScale = v; commit(); } });
                    y += S(38);
                    hint(x, y, w, L"Клип двигается вместе с объектом. Смещение задаётся выше (в размерах объекта) или перетаскиванием в плеере.", 18);
                }
            }
            hint(x, y, w, L"◆ — ключевой кадр: поставьте курсор, нажмите ◆ и измените значение, затем повторите в другом месте — получится анимация.", 48);
        } else if (tab == "track") {
            std::string cid = cl->id;
            if (!trackerAvailable()) {
                sectionTitle(x, y, w, L"Отслеживание объектов");
                hint(x, y, w, L"Нейросетевой трекер (VitTrack) держит объект при быстрых движениях, поворотах камеры и перекрытиях — подходит для 3D-игр. Нужно один раз скачать (~80 МБ, после распаковки ~18 МБ).", 64);
                button(R, {x, y, x + w, y + S(38)}, L"Установить трекер", I::add, 1, [] { startTrackerInstall(); }, "trkinst");
                y += S(48);
            } else {
                const ObjTrack* ot = trackOfClip(cid);
                if (!ot) {
                    sectionTitle(x, y, w, L"Отслеживание объекта");
                    hint(x, y, w, L"1. Поставьте курсор на кадр, где объект хорошо виден.\n2. Нажмите кнопку и обведите объект рамкой в плеере.\nДальше трекер проследит его по всему клипу (вперёд и назад).", 70);
                    button(R, {x, y, x + w, y + S(40)}, L"Обвести объект", L"\uE7C9", 1, [cid] { beginTrackSelect(cid, ""); }, "trkstart");
                    y += S(52);
                } else {
                    std::string tid = ot->id;
                    int lost = 0; double cs = 0;
                    for (auto& q : ot->pts) { if (q.conf <= 0) lost++; cs += q.conf; }
                    sectionTitle(x, y, w, W(ot->name.empty() ? ot->id : ot->name));
                    std::wstring st = std::to_wstring(ot->pts.size()) + L" кадров  ·  уверенность " + std::to_wstring((int)(100 * cs / std::max<size_t>(1, ot->pts.size()))) + L"%  ·  якорей: " + std::to_wstring(ot->anchors.size());
                    hint(x, y, w, st + (lost ? L"\nНеуверенных кадров: " + std::to_wstring(lost) + L" — если рамка съехала, исправьте." : L""), lost ? 34 : 18);
                    int bw = (w - S(8)) / 2;
                    button(R, {x, y, x + bw, y + S(32)}, L"Исправить здесь", L"\uE7C9", 0, [cid, tid] { beginTrackSelect(cid, tid); }, "trkfix",
                           L"Если рамка ушла с объекта: поставьте курсор на этот кадр и обведите объект заново — участок пересчитается");
                    button(R, {x + bw + S(8), y, x + w, y + S(32)}, L"Удалить", I::del, 0, [tid] {
                        auto& v = A.proj.objTracks;
                        v.erase(std::remove_if(v.begin(), v.end(), [&](const ObjTrack& o) { return o.id == tid; }), v.end());
                        for (auto& t : A.proj.tracks) for (auto& c : t.clips) { if (c.followTrack == tid) c.followTrack.clear(); if (c.camTrack == tid) c.camTrack.clear(); }
                        commit();
                    }, "trkdel");
                    y += S(42);
                    button(R, {x, y, x + w, y + S(30)}, L"Обвести другой объект", I::add, 0, [cid] { beginTrackSelect(cid, ""); }, "trknew");
                    y += S(42);
                    A.g.fill({x, y, x + w, y + 1}, C::border); y += S(8);
                    sectionTitle(x, y, w, L"Камера следит за объектом");
                    bool on = cl->camTrack == tid;
                    toggle(R, {x, y, x + w, y + S(30)}, L"Держать объект в центре", on, [cid, tid](bool v) { if (Clip* c = A.proj.findClip(cid)) { c->camTrack = v ? tid : ""; commit(); } });
                    y += S(38);
                    if (on) {
                        slider(R, {x, y, x + w, y + S(40)}, L"Приближение", cl->camZoom, 1, 4, 4, 2, [cid](double v, bool f) { if (Clip* c = A.proj.findClip(cid)) { c->camZoom = std::round(v * 20) / 20; if (f) commit(); else changed((1 << RCenter) | (1 << RRight)); } });
                        y += S(46);
                        slider(R, {x, y, x + w, y + S(40)}, L"Плавность камеры", cl->camSmooth, 0, 1, 1, 0.3, [cid](double v, bool f) { if (Clip* c = A.proj.findClip(cid)) { c->camSmooth = v; if (f) commit(); else changed((1 << RCenter) | (1 << RRight)); } });
                        y += S(46);
                        toggle(R, {x, y, x + w, y + S(30)}, L"Без чёрных полей", cl->camInside, [cid](bool v) { if (Clip* c = A.proj.findClip(cid)) { c->camInside = v; commit(); } });
                        y += S(38);
                    }
                    A.g.fill({x, y, x + w, y + 1}, C::border); y += S(8);
                    sectionTitle(x, y, w, L"Приклеить к объекту");
                    button(R, {x, y, x + w, y + S(34)}, L"Приклеить текст", I::font, 1, [tid] { addTextOnObject(tid); }, "trktext", L"Текст будет двигаться вместе с объектом");
                    y += S(44);
                    hint(x, y, w, L"Любой другой клип (фото, стикер, видео): выделите его → вкладка «Положение» → «Привязка к объекту».", 34);
                }
            }
        } else if (tab == "area") {
            sectionTitle(x, y, w, L"Где действует");
            y += chips(R, x, y, w, {{"", L"Весь кадр"}, {"rect", L"Прямоугольник"}, {"circle", L"Круг"}, {"band", L"Полоса"}, {"line", L"Половина"}}, cl->maskType,
                       [C2](const std::string& v) {
                           Clip* c = C2(); if (!c) return;
                           if (c->maskType.empty() && !v.empty()) { c->maskX = c->maskY = 0.5; c->maskW = v == "band" ? 1.2 : 0.45; c->maskH = v == "band" ? 0.3 : 0.45; c->maskRot = 0; c->maskFeather = 0.04; }
                           c->maskType = v; commit();
                       }, "fxarea") + S(12);
            if (cl->maskType.empty()) {
                hint(x, y, w, L"Сейчас эффект действует на весь кадр. Выберите форму — и он останется только в этой области.", 34);
            } else {
                hint(x, y, w, L"Двигайте область мышью прямо на превью, белая точка в углу меняет размер.", 34);
                auto ms = [&](const wchar_t* lab, double Clip::*f, double lo, double hi, int mode, double def) {
                    slider(R, {x, y, x + w, y + S(40)}, lab, cl->*f, lo, hi, mode, def, [C2, f, liveOrCommit](double v, bool fin) { if (Clip* c = C2()) { c->*f = v; liveOrCommit(fin); } });
                    y += S(44);
                };
                if (cl->maskType != "line") { ms(L"Ширина", &Clip::maskW, 0.02, 1.5, 1, 0.45); ms(L"Высота", &Clip::maskH, 0.02, 1.5, 1, 0.45); }
                ms(L"Поворот", &Clip::maskRot, -180, 180, 3, 0);
                ms(L"Мягкий край", &Clip::maskFeather, 0, 0.5, 1, 0.04);
                if (cl->maskType == "rect") ms(L"Скругление", &Clip::maskRound, 0, 1, 1, 0);
                toggle(R, {x, y, x + w, y + S(30)}, L"Снаружи области", cl->maskInvert, [C2](bool v) { if (Clip* c = C2()) { c->maskInvert = v; commit(); } });
                y += S(40);
            }
        } else if (tab == "mask") {
            sectionTitle(x, y, w, L"Маска");
            y += chips(R, x, y, w, {{"", L"Нет"}, {"rect", L"Прямоугольник"}, {"circle", L"Круг"}, {"line", L"Линия"}, {"band", L"Полоса"}}, cl->maskType,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->maskType = v; commit(); } }, "mask") + S(12);
            if (!cl->maskType.empty()) {
                auto ms = [&](const wchar_t* lab, double Clip::*f, double lo, double hi, int mode, double def) {
                    slider(R, {x, y, x + w, y + S(40)}, lab, cl->*f, lo, hi, mode, def, [C2, f, liveOrCommit](double v, bool fin) { if (Clip* c = C2()) { c->*f = v; liveOrCommit(fin); } });
                    y += S(44);
                };
                ms(L"Центр X", &Clip::maskX, 0, 1, 6, 0.5); ms(L"Центр Y", &Clip::maskY, 0, 1, 6, 0.5);
                if (cl->maskType != "line") { ms(L"Ширина", &Clip::maskW, 0.02, 1.5, 1, 0.6); ms(L"Высота", &Clip::maskH, 0.02, 1.5, 1, 0.6); }
                ms(L"Поворот", &Clip::maskRot, -180, 180, 3, 0);
                ms(L"Растушёвка", &Clip::maskFeather, 0, 0.5, 1, 0.03);
                if (cl->maskType == "rect") ms(L"Скругление", &Clip::maskRound, 0, 1, 1, 0);
                toggle(R, {x, y, x + w, y + S(30)}, L"Инвертировать", cl->maskInvert, [C2](bool v) { if (Clip* c = C2()) { c->maskInvert = v; commit(); } });
                y += S(40);
            }
            A.g.fill({x, y, x + w, y + 1}, C::border); y += S(8);
            sectionTitle(x, y, w, L"Хромакей (зелёный фон)");
            toggle(R, {x, y, x + w, y + S(30)}, L"Убрать фон по цвету", cl->chroma, [C2](bool v) { if (Clip* c = C2()) { c->chroma = v; commit(); } });
            y += S(38);
            if (cl->chroma) {
                std::string cid = cl->id;
                RECT sw{x, y, x + S(30), y + S(30)};
                A.g.round(sw, (float)S(6), ((uint32_t)cl->chromaColor.r << 16) | ((uint32_t)cl->chromaColor.g << 8) | cl->chromaColor.b);
                button(R, {x + S(40), y, x + w, y + S(30)}, A.eyedropClip == cid ? L"Щёлкните по фону в плеере…" : L"Пипетка: взять цвет из кадра", L"\uEF3C", A.eyedropClip == cid ? 3 : 0, [cid] { A.eyedropClip = A.eyedropClip == cid ? "" : cid; invalidate(0xFF); }, "eyedrop");
                y += S(40);
                std::vector<std::pair<std::string, std::wstring>> keys = {{"#00d000", L"Зелёный"}, {"#0047ff", L"Синий"}};
                y += chips(R, x, y, w, keys, colorToHex(cl->chromaColor), [C2](const std::string& v) { if (Clip* c = C2()) { parseColor(v, c->chromaColor); commit(); } }, "keycol") + S(10);
                auto ks = [&](const wchar_t* lab, double Clip::*f, double lo, double hi, double def) {
                    slider(R, {x, y, x + w, y + S(40)}, lab, cl->*f, lo, hi, 1, def, [C2, f, liveOrCommit](double v, bool fin) { if (Clip* c = C2()) { c->*f = v; liveOrCommit(fin); } });
                    y += S(44);
                };
                ks(L"Сила", &Clip::chromaSim, 0.01, 0.6, 0.25); ks(L"Мягкость края", &Clip::chromaSmooth, 0.005, 0.3, 0.08); ks(L"Убрать засветку", &Clip::chromaSpill, 0, 1, 0.6);
            }
        } else if (tab == "shape") {
            sectionTitle(x, y, w, L"Фигура");
            y += chips(R, x, y, w, {{"arrow", L"Стрелка"}, {"circle", L"Круг"}, {"ring", L"Кольцо"}, {"rect", L"Плашка"}, {"star", L"Звезда"}, {"heart", L"Сердце"}, {"triangle", L"Треугольник"}, {"check", L"Галочка"}, {"cross", L"Крест"}, {"line", L"Линия"}, {"bubble", L"Выноска"}}, cl->shape,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->shape = v; commit(); } }, "shapek") + S(12);
            A.g.text({x, y, x + w, y + S(18)}, L"Заливка", A.fSmall, C::text2); y += S(24);
            y += swatches(R, x, y, w, cl->fill, false, [C2](RGBA v) { if (Clip* c = C2()) { c->fill = v; commit(); } }, "shfill") + S(12);
            slider(R, {x, y, x + w, y + S(40)}, L"Ширина", cl->shapeW, 20, 2000, 0, 300, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->shapeW = std::round(v); liveOrCommit(f); } }); y += S(44);
            slider(R, {x, y, x + w, y + S(40)}, L"Высота", cl->shapeH, 20, 2000, 0, 300, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->shapeH = std::round(v); liveOrCommit(f); } }); y += S(44);
            slider(R, {x, y, x + w, y + S(40)}, L"Обводка", cl->strokeWidth, 0, 30, 0, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->strokeWidth = std::round(v); liveOrCommit(f); } }); y += S(46);
            if (cl->strokeWidth > 0) y += swatches(R, x, y, w, cl->stroke, false, [C2](RGBA v) { if (Clip* c = C2()) { c->stroke = v; commit(); } }, "shstroke") + S(12);
        } else if (tab == "effect" && cl->effect == "filter") {
            sectionTitle(x, y, w, L"Полоса-фильтр");
            slider(R, {x, y, x + w, y + S(40)}, L"Сила фильтра", cl->fxIntensity, 0, 1, 1, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fxIntensity = v; liveOrCommit(f); } }); y += S(48);
            hint(x, y, w, L"Фильтр действует на всё, что под полосой на таймлайне. Цвет и LUT — во вкладке «Фильтр».", 34);
            fades();
        } else if (tab == "effect") {
            {
                // effects of the same group as the current one; the whole catalogue is in the Effects library
                int grp = 0;
                for (auto& d : effectDefs()) if (cl->effect == d.key) grp = d.group;
                sectionTitle(x, y, w, std::wstring(L"Эффект · ") + kFxGroups[grp]);
                std::vector<std::pair<std::string, std::wstring>> fx;
                for (auto& d : effectDefs()) if (d.group == grp) fx.push_back({d.key, d.name});
                y += chips(R, x, y, w, fx, cl->effect, [C2](const std::string& v) { if (Clip* c = C2()) { c->effect = v; commit(); } }, "fxk") + S(8);
                button(R, {x, y, x + w, y + S(30)}, L"Все эффекты (28)…", L"", 0, [] { A.leftTab = 6; A.leftScroll = 0; A.leftTarget = 0; invalidate(1 << RLeft); }, "allfx");
                y += S(42);
            }
            slider(R, {x, y, x + w, y + S(40)}, L"Сила", cl->fxIntensity, 0, 1.5, 1, 0.5, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fxIntensity = v; liveOrCommit(f); } }); y += S(44);
            if (!cl->beatSync) { slider(R, {x, y, x + w, y + S(40)}, L"Скорость", cl->fxSpeed, 0.1, 4, 4, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->fxSpeed = v; liveOrCommit(f); } }); y += S(48); }
            A.g.fill({x, y, x + w, y + 1}, C::border); y += S(8);
            toggle(R, {x, y, x + w, y + S(30)}, L"В ритм музыки", cl->beatSync, [C2](bool v) { if (Clip* c = C2()) { c->beatSync = v; commit(); } });
            y += S(36);
            if (cl->beatSync) {
                y += chips(R, x, y, w, {{"1", L"Каждый бит"}, {"2", L"Через бит"}, {"4", L"Раз в такт"}, {"0.5", L"Дважды за бит"}}, fmtNum(cl->beatEvery),
                           [C2](const std::string& v) { if (Clip* c = C2()) { c->beatEvery = atof(v.c_str()); commit(); } }, "beatev") + S(10);
                auto srcs = beatSources(A.proj);
                std::wstring st;
                if (srcs.empty()) st = L"Добавьте музыку на аудиодорожку — эффект будет срабатывать на её битах.";
                else if (gBeatBusy) st = L"Анализ ритма…";
                else {
                    auto bi = cachedBeats(srcs.front());
                    st = bi ? L"Музыка: " + W(fileName(srcs.front())) + L" · " + std::to_wstring((int)std::lround(bi->bpm)) + L" BPM" : L"Ритм ещё не найден";
                }
                hint(x, y, w, st, 18);
            }
            hint(x, y, w, cl->beatSync ? L"Эффект срабатывает на ударах музыки (жёлтые отметки на звуковой дорожке)." : L"Эффект действует на все клипы под ним на таймлайне. Растяните или сдвиньте клип эффекта, чтобы выбрать время.", 34);
            fades();
        } else if (tab == "audio") {
            sectionTitle(x, y, w, L"Громкость");
            Anim& va = cl->vol;
            double vv = va.animated() ? va.at(lt) : cl->volume;
            slider(R, {x, y, x + w, y + S(40)}, L"Громкость", vv, 0, 2, 1, 1,
                   [C2, liveOrCommit](double v, bool f) { Clip* c = C2(); if (!c) return; if (c->vol.animated()) animSet(c->vol, localT(*c), v); else { c->volume = v; c->vol.base = v; } liveOrCommit(f); },
                   kfState(va, lt), [C2] { Clip* c = C2(); if (!c) return; if (!c->vol.animated()) c->vol.base = c->volume; animToggle(c->vol, localT(*c)); commit(); });
            y += S(48);
            toggle(R, {x, y, x + w, y + S(30)}, L"Выключить звук", cl->mute, [C2](bool v) { if (Clip* c = C2()) { c->mute = v; commit(); } });
            y += S(40);
            if (cl->type == ClipType::Video) {
                std::string cid = cl->id;
                button(R, {x, y, x + w, y + S(32)}, L"Отделить звук", I::music, 0, [cid] {
                    std::string err, nid;
                    if (!ops::detachAudio(A.proj, cid, &nid, err)) { toast(W(err), true); return; }
                    A.selId = nid; commit(); toast(L"Звук вынесен на аудиодорожку");
                }, "detach", L"Звук станет отдельным клипом на аудиодорожке — его можно двигать и резать отдельно");
                y += S(42);
            }
            std::string cid = cl->id;
            sectionTitle(x, y, w, L"Улучшение звука");
            toggle(R, {x, y, x + w, y + S(30)}, L"Шумоподавление", cl->denoise > 0, [C2](bool v) { if (Clip* c = C2()) { c->denoise = v ? 0.6 : 0; commit(); } });
            y += S(38);
            if (cl->denoise > 0) {
                slider(R, {x, y, x + w, y + S(40)}, L"Сила", cl->denoise, 0.05, 1, 1, 0.6, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->denoise = v; liveOrCommit(f); } });
                y += S(48);
            }
            int bw = (w - S(8)) / 2;
            button(R, {x, y, x + bw, y + S(32)}, A.loudBusy ? L"Измеряю…" : L"Выровнять", nullptr, 0, [cid] { normalizeAsync(cid); }, "loudone",
                   L"Подстроит громкость клипа к стандарту соцсетей (−14 LUFS): тихие станут громче, громкие — тише");
            button(R, {x + bw + S(8), y, x + w, y + S(32)}, L"Выровнять все", nullptr, 0, [] { normalizeAsync("all"); }, "loudall",
                   L"Выровнять громкость всех видео и звуков проекта — они будут звучать одинаково громко");
            y += S(40);
            slider(R, {x, y, x + w, y + S(40)}, L"Усиление", cl->gainDb, -20, 20, 8, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->gainDb = std::round(v); liveOrCommit(f); } });
            y += S(48);
            sectionTitle(x, y, w, L"Автоприглушение");
            toggle(R, {x, y, x + w, y + S(30)}, L"Тише, когда звучит голос", cl->duck, [C2](bool v) { if (Clip* c = C2()) { c->duck = v; commit(); } });
            y += S(38);
            if (cl->duck) {
                slider(R, {x, y, x + w, y + S(40)}, L"Приглушать на", cl->duckDb, -30, -3, 8, -12, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->duckDb = std::round(v); liveOrCommit(f); } });
                y += S(48);
            }
            hint(x, y, w, L"Включите для музыки: она станет тише, пока звучат голос, запись или звук видео.", 34);
            sectionTitle(x, y, w, L"Изменение голоса");
            y += chips(R, x, y, w, {{"", L"Нет"}, {"chipmunk", L"Бурундук"}, {"deep", L"Низкий"}, {"robot", L"Робот"}, {"echo", L"Эхо"}, {"radio", L"Радио"},
                                    {"telephone", L"Телефон"}, {"megaphone", L"Мегафон"}, {"hall", L"Зал"}}, cl->voiceFx,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->voiceFx = v; commit(); } }, "voicefx") + S(14);
            button(R, {x, y, x + w, y + S(32)}, L"Сохранить звук клипа…", I::share, 0, [cid] { startExport(cid); }, "clipaudio",
                   L"Сохранить звук этого клипа отдельным файлом (формат — как в «Экспорт → Только звук», по умолчанию MP3)");
            y += S(44);
            sectionTitle(x, y, w, L"Плавность звука");
            fades();
        } else if (tab == "speed") {
            sectionTitle(x, y, w, L"Скорость");
            auto setSpeed = [C2](double v) {
                Clip* c = C2(); if (!c) return;
                v = std::max(0.05, std::round(v * 20) / 20);
                double nd = c->duration * c->speed / v;
                int ti; A.proj.findClip(c->id, &ti);
                double room = 1e18;  // up to the next clip on the track (it must never be overlapped)
                for (auto& o : A.proj.tracks[ti].clips) if (o.id != c->id && o.start >= c->start + 1e-6) room = std::min(room, o.start - c->start);
                c->duration = std::min(std::max(0.05, nd), std::max(c->duration, room)); c->speed = v;
            };
            y += chips(R, x, y, w, {{"0.25", L"0.25x"}, {"0.5", L"0.5x"}, {"1", L"1x"}, {"1.5", L"1.5x"}, {"2", L"2x"}, {"4", L"4x"}}, fmtNum(cl->speed),
                       [setSpeed](const std::string& v) { setSpeed(atof(v.c_str())); commit(); }, "speedc") + S(14);
            slider(R, {x, y, x + w, y + S(40)}, L"Точное значение", cl->speed, 0.25, 4, 4, 1, [setSpeed, liveOrCommit](double v, bool f) { setSpeed(v); liveOrCommit(f); });
            y += S(48);
            hint(x, y, w, L"Длительность клипа меняется вместе со скоростью: " + W(fmtNum(std::round(cl->duration * 100) / 100)) + L" с.", 34);
            sectionTitle(x, y, w, L"Кривая скорости");
            std::string curPreset = cl->speedCurve.animated() ? "custom" : "";
            y += chips(R, x, y, w, {{"", L"Нет"}, {"montage", L"Монтаж"}, {"hero", L"Герой"}, {"bullet", L"Пуля"}, {"jump", L"Скачок"}, {"flash_in", L"Вспышка вход"}, {"flash_out", L"Вспышка выход"}}, curPreset,
                       [C2](const std::string& v) { Clip* c = C2(); if (!c) return; std::string err; if (!ops::speedPreset(A.proj, c->id, v, err)) toast(W(err), true); else commit(); }, "spreset") + S(10);
            if (cl->speedCurve.animated()) hint(x, y, w, L"Кривая задана ключевыми кадрами скорости (в JSON: keyframes.speed).", 18);
            toggle(R, {x, y, x + w, y + S(30)}, L"Сохранять тон голоса", cl->keepPitch, [C2](bool v) { if (Clip* c = C2()) { c->keepPitch = v; commit(); } });
            y += S(36);
            toggle(R, {x, y, x + w, y + S(30)}, L"Обратное воспроизведение", cl->reverse, [C2](bool v) { if (Clip* c = C2()) { c->reverse = v; commit(); } });
            y += S(40);
            if (cl->type == ClipType::Video) {
                button(R, {x, y, x + w, y + S(32)}, L"Стоп-кадр в позиции курсора", L"\uE9CA", 0, [] { freezeAtPlayhead(); }, "freeze", L"Вставит 2 секунды неподвижного кадра (F)");
                y += S(42);
            }
        } else if (tab == "color") {
            sectionTitle(x, y, w, L"Фильтр");
            y += chips(R, x, y, w, {{"", L"Нет"}, {"vivid", L"Ярко"}, {"warm", L"Тепло"}, {"cool", L"Холод"}, {"vintage", L"Винтаж"}, {"sepia", L"Сепия"}, {"bw", L"Ч/Б"}, {"fade", L"Блёкло"}, {"dramatic", L"Драма"}}, cl->filter,
                       [C2](const std::string& v) { if (Clip* c = C2()) { c->filter = v; commit(); } }, "filter") + S(14);
            sectionTitle(x, y, w, L"Настройка");
            slider(R, {x, y, x + w, y + S(40)}, L"Яркость", cl->brightness, -1, 1, 5, 0, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->brightness = v; liveOrCommit(f); } });
            y += S(46);
            slider(R, {x, y, x + w, y + S(40)}, L"Контраст", cl->contrast, 0, 2, 1, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->contrast = v; liveOrCommit(f); } });
            y += S(46);
            slider(R, {x, y, x + w, y + S(40)}, L"Насыщенность", cl->saturation, 0, 2, 1, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->saturation = v; liveOrCommit(f); } });
            y += S(50);
            auto cs = [&](const wchar_t* lab, double Clip::*f, double lo, double hi, int mode, double def) {
                slider(R, {x, y, x + w, y + S(40)}, lab, cl->*f, lo, hi, mode, def, [C2, f, liveOrCommit](double v, bool fin) { if (Clip* c = C2()) { c->*f = v; liveOrCommit(fin); } });
                y += S(44);
            };
            if (section(R, x, y, w, L"Баланс и тон", "balance", false, cl->temperature || cl->tint || cl->hue || cl->highlights || cl->shadows || cl->vignette || cl->sharpen)) {
                cs(L"Температура", &Clip::temperature, -1, 1, 5, 0); cs(L"Оттенок", &Clip::tint, -1, 1, 5, 0); cs(L"Цветовой тон", &Clip::hue, -180, 180, 3, 0);
                cs(L"Света", &Clip::highlights, -1, 1, 5, 0); cs(L"Тени", &Clip::shadows, -1, 1, 5, 0);
                cs(L"Виньетка", &Clip::vignette, -1, 1, 5, 0); cs(L"Резкость", &Clip::sharpen, 0, 2, 1, 0);
            }
            if (section(R, x, y, w, L"Кривая и LUT", "curvelut", false, !cl->curve.empty() || !cl->lut.empty())) {
            std::string curvePreset;
            auto curveIs = [&](std::vector<std::pair<double, double>> v) { return cl->curve == v; };
            std::vector<std::pair<double, double>> sCurve = {{0.25, 0.18}, {0.75, 0.82}}, soft = {{0.25, 0.3}, {0.75, 0.72}}, faded = {{0.0, 0.08}, {1.0, 0.92}}, lift = {{0.2, 0.3}};
            curvePreset = cl->curve.empty() ? "" : curveIs(sCurve) ? "s" : curveIs(soft) ? "soft" : curveIs(faded) ? "faded" : curveIs(lift) ? "lift" : "custom";
            y += chips(R, x, y, w, {{"", L"Нет"}, {"s", L"S-контраст"}, {"soft", L"Мягкая"}, {"faded", L"Выцветшая"}, {"lift", L"Светлые тени"}}, curvePreset, [C2, sCurve, soft, faded, lift](const std::string& v) {
                Clip* c = C2(); if (!c) return;
                c->curve = v == "s" ? sCurve : v == "soft" ? soft : v == "faded" ? faded : v == "lift" ? lift : std::vector<std::pair<double, double>>{};
                commit();
            }, "curve") + S(12);
            hint(x, y, w, L"LUT (.cube) — готовая цветокоррекция из DaVinci, Premiere и других программ.", 18);
            if (cl->lut.empty()) {
                button(R, {x, y, x + w, y + S(32)}, L"Загрузить LUT…", I::open, 0, [C2] {
                    wchar_t buf[MAX_PATH] = {0};
                    OPENFILENAMEW of{sizeof(of)}; of.hwndOwner = A.hwnd; of.lpstrFilter = L"LUT (*.cube)\0*.cube\0"; of.lpstrFile = buf; of.nMaxFile = MAX_PATH; of.Flags = OFN_FILEMUSTEXIST;
                    if (GetOpenFileNameW(&of)) { if (Clip* c = C2()) { c->lut = narrow(buf); c->lutMix = 1; commit(); } }
                }, "lutload", L"Цветокоррекция из файла .cube (как в DaVinci / Premiere)");
                y += S(42);
            } else {
                hint(x, y, w, W(fileName(cl->lut)), 18);
                slider(R, {x, y, x + w, y + S(40)}, L"Сила LUT", cl->lutMix, 0, 1, 1, 1, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->lutMix = v; liveOrCommit(f); } });
                y += S(46);
                button(R, {x, y, x + w, y + S(30)}, L"Убрать LUT", I::close, 0, [C2] { if (Clip* c = C2()) { c->lut.clear(); commit(); } }, "lutdel");
                y += S(40);
            }
            }
            button(R, {x, y, x + w, y + S(32)}, L"Сбросить цвет", L"", 0, [C2] { Clip* c = C2(); if (!c) return; c->filter.clear(); c->brightness = 0; c->contrast = 1; c->saturation = 1; c->temperature = c->tint = c->hue = c->highlights = c->shadows = c->vignette = c->sharpen = 0; c->curve.clear(); c->lut.clear(); commit(); }, "resetcol");
            y += S(42);
        } else if (tab == "anim") {
            sectionTitle(x, y, w, L"Переход перед клипом");
            if (!prevAdjacent(*cl)) hint(x, y, w, L"Переход появится, когда перед клипом на этой же дорожке будет вплотную стоять другой клип.", 34);
            {
                // the popular ones here; the full catalogue (with previews) is in the Transitions library
                std::vector<std::pair<std::string, std::wstring>> tr = {{"", L"Нет"}};
                for (const char* k : {"crossfade", "fade_black", "flash", "blur", "zoom_blur", "whip_left", "circle", "glitch"}) tr.push_back({k, transitionName(k)});
                bool listed = false;
                for (auto& o : tr) listed |= o.first == cl->transition.type;
                if (!listed) tr.push_back({cl->transition.type, transitionName(cl->transition.type)});
                y += chips(R, x, y, w, tr, cl->transition.type,
                           [C2](const std::string& v) { if (Clip* c = C2()) applyEffect("transition", v, c->id); }, "trans") + S(8);
                button(R, {x, y, x + w, y + S(30)}, L"Все переходы (32)…", L"", 0, [] { A.leftTab = 3; A.leftScroll = 0; A.leftTarget = 0; invalidate(1 << RLeft); }, "alltrans");
                y += S(40);
            }
            if (!cl->transition.type.empty()) {
                slider(R, {x, y, x + w, y + S(40)}, L"Длительность перехода", cl->transition.dur, 0.1, 3, 2, 0.5, [C2, liveOrCommit](double v, bool f) { if (Clip* c = C2()) { c->transition.dur = std::round(v * 10) / 10; liveOrCommit(f); } });
                y += S(48);
            }
            std::vector<std::pair<std::string, std::wstring>> an = {{"", L"Нет"}, {"fade", L"Плавно"}, {"pop", L"Поп"}, {"zoom_in", L"Зум +"}, {"zoom_out", L"Зум −"}, {"slide_up", L"Снизу"}, {"slide_right", L"Слева"}, {"wipe", L"Шторка"},
                {"spin", L"Вращение"}, {"drop", L"Падение"}, {"circle", L"Круг"}, {"clock", L"Часы"}};
            auto an2 = an;
            if (cl->type == ClipType::Text) an.push_back({"typewriter", L"Печать"});
            sectionTitle(x, y, w, L"Анимация появления");
            y += chips(R, x, y, w, an, cl->animIn.type, [C2](const std::string& v) { if (Clip* c = C2()) applyEffect("anim_in", v, c->id); }, "ain") + S(14);
            sectionTitle(x, y, w, L"Анимация исчезания");
            y += chips(R, x, y, w, an2, cl->animOut.type, [C2](const std::string& v) { if (Clip* c = C2()) applyEffect("anim_out", v, c->id); }, "aout") + S(14);
            sectionTitle(x, y, w, L"Плавность");
            fades();
        }
        y += S(6);
        int bw = (w - S(8)) / 2;
        button(R, {x, y, x + bw, y + S(32)}, L"Дублировать", I::copy, 0, [] { duplicateSelected(); }, "dup", L"Ctrl+D");
        button(R, {x + bw + S(8), y, x + w, y + S(32)}, L"Удалить", I::del, 0, [] { deleteSelected(false); }, "delbtn", L"Delete");
        y += S(44);
    }
    if (!editShown) syncEdit(nullptr, {});
    A.propContentH = y - y0 + S(16);  // y0 already includes the scroll offset
    {   // content fades in when the selection or the tab changes
        std::string key = A.selId + "|" + A.rightTab;
        size_t fid = hid("rpfade");
        if (key != A.rpKey) { if (!A.rpKey.empty() || !A.selId.empty()) tweenStart(fid, 0.f, 1.f); A.rpKey = key; }
        float f = tween(fid, 1.f, RRight, 0.06f);
        if (f < 0.995f) A.g.fill(body, C::panel, 1 - f);
    }
    A.g.pop();
    A.propViewH = body.bottom - body.top;
    {
        int mx = scrollMax(A.propContentH, A.propViewH);
        if (A.propScroll > mx || A.propTarget > mx) { A.propScroll = std::min(A.propScroll, mx); A.propTarget = std::min(A.propTarget, (double)mx); invalidate(1 << RRight); }
    }
    panelScrollbar(RRight, body, c.right, A.propContentH, A.propScroll, A.propTarget, "right");
}

// ======================= timeline =======================
struct Row { int track; int y, h; };
static int tlHeaderW() { return S(124); }
static RECT tlBody() {
    RECT c = card(RTimeline);
    return {c.left + tlHeaderW(), c.top + S(42) + S(26), c.right - S(6), c.bottom - S(6)};
}
static double xToT(int x) { RECT b = tlBody(); return A.scrollT + (x - b.left) / A.pxPerSec; }
static int tToX(double t) { RECT b = tlBody(); return b.left + (int)std::lround((t - A.scrollT) * A.pxPerSec); }
static std::vector<Row> tlRows() {
    std::vector<Row> rows;
    RECT b = tlBody();
    int y = b.top + S(6) - A.scrollY;
    auto rowH = [](const Track& t) {
        if (t.audio) return S(38);
        // only tracks with frames (video/photo) need room for thumbnails + the sound strip
        bool media = std::any_of(t.clips.begin(), t.clips.end(), [](const Clip& c) { return c.type == ClipType::Video || c.type == ClipType::Image; });
        bool onlyText = !t.clips.empty() && std::all_of(t.clips.begin(), t.clips.end(), [](const Clip& c) { return c.type == ClipType::Text || c.type == ClipType::Color; });
        return media || t.clips.empty() ? S(66) : onlyText ? S(30) : S(40);
    };
    for (int i = (int)A.proj.tracks.size() - 1; i >= 0; i--) if (!A.proj.tracks[i].audio) { int h = rowH(A.proj.tracks[i]); rows.push_back({i, y, h}); y += h + S(6); }
    for (int i = 0; i < (int)A.proj.tracks.size(); i++) if (A.proj.tracks[i].audio) { int h = rowH(A.proj.tracks[i]); rows.push_back({i, y, h}); y += h + S(6); }
    return rows;
}
static double snapT(double t, const std::string& ignore, double* snapped = nullptr) {
    if (snapped) *snapped = -1;
    if (!A.snapping) return t;
    double best = t, bd = S(8) / A.pxPerSec;
    auto tryT = [&](double c) { if (std::fabs(c - t) < bd) { bd = std::fabs(c - t); best = c; } };
    tryT(0); tryT(A.playhead);
    for (auto& m : A.proj.markers) tryT(m.t);
    for (auto& tr : A.proj.tracks) for (auto& c : tr.clips) if (c.id != ignore) { tryT(c.start); tryT(c.end()); }
    if (snapped) *snapped = best != t ? best : -1;
    return best;
}
static Clip* clipAt(int x, int y) {
    for (auto& r : tlRows()) {
        if (y < r.y || y >= r.y + r.h) continue;
        for (auto& cl : A.proj.tracks[r.track].clips) if (x >= tToX(cl.start) && x < tToX(cl.end())) return &cl;
    }
    return nullptr;
}
static bool dragTargetsClip() { return A.dragKind == "filter" || A.dragKind == "anim_in" || A.dragKind == "anim_out"; }  // effect/shape create clips; transitions go to a cut
// The cut (clip B starting where clip A ends on the same track) nearest to x on the row under y.
static Clip* findCut(int mx, int my, int maxPx) {
    Clip* best = nullptr; int bd = maxPx;
    for (auto& r : tlRows()) {
        if (my < r.y - S(6) || my >= r.y + r.h + S(6)) continue;
        auto& cl = A.proj.tracks[r.track].clips;
        for (size_t i = 1; i < cl.size(); i++) {
            if (std::fabs(cl[i].start - cl[i - 1].end()) > 0.05 || !isVisual(cl[i].type) || cl[i].type == ClipType::Effect) continue;
            int d = std::abs(mx - tToX(cl[i].start));
            if (d < bd) { bd = d; best = &cl[i]; }
        }
    }
    return best;
}
// Cut closest to the playhead (any visual track), for clicks on a transition card.
static Clip* cutNearPlayhead() {
    Clip* best = nullptr; double bd = 1e18;
    for (auto& t : A.proj.tracks) {
        if (t.audio) continue;
        for (size_t i = 1; i < t.clips.size(); i++) {
            if (std::fabs(t.clips[i].start - t.clips[i - 1].end()) > 0.05 || t.clips[i].type == ClipType::Effect) continue;
            double d = std::fabs(t.clips[i].start - A.playhead);
            if (d < bd) { bd = d; best = &t.clips[i]; }
        }
    }
    return best;
}
static void addFilterStrip(const std::string& filter, double t) {
    Json op = Json::object();
    op["op"] = "effect"; op["effect"] = "filter"; op["filter"] = filter; op["start"] = std::max(0.0, t); op["duration"] = 3.0; op["intensity"] = 1.0;
    Json ops = Json::array(); ops.push(op);
    std::vector<std::string> log; std::string err;
    if (!ops::apply(A.proj, ops, log, err)) { toast(W(err), true); return; }
    A.selId = log.back().substr(log.back().rfind(' ') + 1); A.multi.clear();
    A.rightTab = "color";
    commit();
    toast(L"Фильтр добавлен отдельной полосой — растяните её на нужный участок");
}

void dropMediaOnTimeline(const std::string& path, int mx, int my) {
    double t = std::max(0.0, frameSnap(snapT(xToT(mx), "")));
    auto rows = tlRows();
    MediaInfo mi = probeMedia(resolvePath(A.proj.dir, path));
    bool audio = !mi.hasVideo;
    std::string trackId;
    for (auto& r : rows) if (my >= r.y && my < r.y + r.h + S(6)) { const Track& tr = A.proj.tracks[r.track]; if (tr.audio == audio || (tr.audio && !mi.isImage)) trackId = tr.id; }
    if (trackId.empty() && !rows.empty() && my < rows.front().y) trackId = A.proj.newTrackId(audio);
    addMediaAt(path, trackId, t);
}
void dropOnTimeline(const std::string& kind, const std::string& value, int mx, int my) {
    if (kind == "media") { dropMediaOnTimeline(value, mx, my); return; }
    if (kind == "effect" || kind == "shape") {
        double t = mx < 0 ? A.playhead : std::max(0.0, frameSnap(snapT(xToT(mx), "")));
        Json op = Json::object();
        op["op"] = kind; op[kind] = value; op["start"] = t; op["duration"] = kind == "effect" ? 2.0 : 3.0;
        if (kind == "shape") {
            double base = std::min(A.proj.settings.width, A.proj.settings.height) * 0.25;
            op["width"] = value == "arrow" || value == "line" ? base * 1.6 : value == "bubble" ? base * 1.5 : base;
            op["height"] = value == "arrow" ? base * 0.9 : value == "line" ? base * 0.25 : value == "bubble" ? base : base;
            if (value == "ring" || value == "rect") op["fill"] = value == "rect" ? "#000000b3" : "#ffd60a";
        }
        Json ops = Json::array(); ops.push(op);
        std::vector<std::string> log; std::string err;
        if (!ops::apply(A.proj, ops, log, err)) { toast(W(err), true); return; }
        std::string id = log.back().substr(log.back().rfind(' ') + 1);
        A.selId = id; A.multi.clear();
        A.rightTab = kind;
        commit();
        return;
    }
    if (kind == "text") { addTextPreset(value == "add" ? 1 : atoi(value.c_str()), std::max(0.0, frameSnap(snapT(xToT(mx), "")))); return; }
    if (kind == "transition") {
        Clip* b = findCut(mx, my, S(80));
        if (!b) { toast(L"Отпустите переход на стыке двух клипов", true); return; }
        applyEffect(kind, value, b->id);
        return;
    }
    if (kind == "filter") {
        Clip* c = clipAt(mx, my);
        if (c && (c->type == ClipType::Video || c->type == ClipType::Image)) applyEffect(kind, value, c->id);
        else addFilterStrip(value, frameSnap(snapT(xToT(mx), "")));
        return;
    }
    Clip* c = clipAt(mx, my);
    if (!c) { toast(L"Отпустите эффект прямо на клипе", true); return; }
    applyEffect(kind, value, c->id);
}

double gTlT[6];  // diagnostics (VEDIT_DEBUG_PAINT): toolbar, ruler, rows, media, rest
static void drawTimelineContent() {
    double tt0 = nowSec();
    for (double& v : gTlT) v = 0;
    RECT full = A.rc[RTimeline];
    A.g.fill(full, C::bg);
    RECT c = card(RTimeline);
    A.g.round(c, (float)S(10), C::panel);
    // toolbar: icon buttons with tooltips (CapCut-style)
    int ty = c.top + S(6), x = c.left + S(10), bs = S(32);
    auto ib = [&](const wchar_t* icon, const char* key, const wchar_t* tip, std::function<void()> fn, bool enabled = true, bool on = false) {
        button(RTimeline, {x, ty, x + bs, ty + bs}, L"", icon, on ? 4 : 2, fn, key, tip, enabled);
        x += bs + S(4);
    };
    auto sep = [&] { A.g.fill({x + S(4), ty + S(8), x + S(5), ty + bs - S(8)}, C::border); x += S(12); };
    ib(I::undo, "undo", L"Отменить (Ctrl+Z)", [] { doUndo(); }, !A.undo.empty());
    ib(I::redo, "redo", L"Повторить (Ctrl+Y)", [] { doRedo(); }, !A.redo.empty());
    sep();
    ib(I::cut, "split", L"Разрезать в позиции курсора (S)", [] { splitAtPlayhead(); });
    ib(I::del, "del", L"Удалить выделенный клип (Delete)", [] { deleteSelected(false); }, !A.selId.empty());
    ib(I::copy, "dup", L"Дублировать (Ctrl+D)", [] { duplicateSelected(); }, !A.selId.empty());
    ib(L"\uE9CA", "frz", L"Стоп-кадр в позиции курсора (F)", [] { freezeAtPlayhead(); });
    ib(L"\uE7C1", "mrk", L"Маркер в позиции курсора (M). Повторно — удалить", [] { toggleMarker(); });
    sep();
    {
        // snapping: a magnet (drawn: the icon font has none), highlighted while on
        RECT br{x, ty, x + bs, ty + bs};
        button(RTimeline, br, L"", L"", A.snapping ? 3 : 2, [] { A.snapping = !A.snapping; invalidate(1 << RTimeline); }, "snap",
               A.snapping ? L"Привязка включена: клипы прилипают к краям соседних клипов и курсору. Нажмите, чтобы выключить"
                          : L"Привязка выключена. Нажмите, чтобы клипы прилипали к краям");
        int cx = (br.left + br.right) / 2, cy = (br.top + br.bottom) / 2 + S(2);
        int r = S(6), wpx = std::max(2, S(3));
        uint32_t col = A.snapping ? C::accentHi : C::text;
        A.g.push({cx - r - S(3), cy - r + S(1), cx + r + S(3), cy + r + S(3)});
        A.g.round({cx - r, cy - r - S(10), cx + r, cy + r}, (float)r, col, 1, (float)wpx);
        A.g.pop();
        // pole tips
        A.g.fill({cx - r - wpx / 2, cy - r - S(3), cx - r + wpx - wpx / 2, cy - r + S(1)}, A.snapping ? 0xffffff : C::text2);
        A.g.fill({cx + r - wpx + wpx / 2, cy - r - S(3), cx + r + wpx / 2, cy - r + S(1)}, A.snapping ? 0xffffff : C::text2);
        x += bs + S(4);
    }
    ib(L"\uE722", "shot", L"Сохранить текущий кадр как картинку (PNG, в разрешении проекта)", [] { saveFrameImage(); });
    // zoom slider on the right
    int rx = c.right - S(10);
    button(RTimeline, {rx - bs, ty, rx, ty + bs}, L"", I::fit, 2, [] {
        RECT b = tlBody();
        double d = std::max(1.0, getSnap()->tl.duration);
        A.pxPerSec = std::clamp((b.right - b.left - S(40)) / d, 2.0, 1200.0); A.scrollT = 0; invalidate(1 << RTimeline);
    }, "fit", L"Показать весь проект");
    rx -= bs + S(30);
    RECT zs{rx - S(120), ty + bs / 2 - S(2), rx, ty + bs / 2 + S(2)};
    double zf = std::log(A.pxPerSec / 2.0) / std::log(600.0);
    A.g.round(zs, (float)S(2), C::panel4);
    int zx = zs.left + (int)((zs.right - zs.left) * std::clamp(zf, 0.0, 1.0));
    A.g.round({zs.left, zs.top, zx, zs.bottom}, (float)S(2), C::text3);
    A.g.round({zx - S(6), (zs.top + zs.bottom) / 2 - S(6), zx + S(6), (zs.top + zs.bottom) / 2 + S(6)}, (float)S(6), 0xffffff);
    int zl = zs.left, zr = zs.right;
    addHit(RTimeline, {zs.left - S(6), ty, zs.right + S(6), ty + bs}, hid("zoomsl"), [zl, zr](const MouseEv& e) {
        if (e.type == EvDbl) return;
        double f = std::clamp((double)(e.x - zl) / (zr - zl), 0.0, 1.0);
        RECT b = tlBody();
        double tc = A.playhead; int px = tToX(tc);
        if (px < b.left || px > b.right) { px = (b.left + b.right) / 2; tc = xToT(px); }
        A.pxPerSec = 2.0 * std::pow(600.0, f);
        A.scrollT = std::max(0.0, tc - (px - b.left) / A.pxPerSec);
        invalidate(1 << RTimeline);
    }, LoadCursor(nullptr, IDC_HAND), L"Масштаб таймлайна (Ctrl + колесо мыши)");
    A.g.text({zs.left - S(26), ty, zs.left - S(6), ty + bs}, I::zoomOut, A.fIconS, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    A.g.text({zs.right + S(4), ty, zs.right + S(22), ty + bs}, I::zoomIn, A.fIconS, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    GdiFlush(); gTlT[0] = (nowSec() - tt0) * 1000; tt0 = nowSec();
    RECT body = tlBody();
    RECT ruler{body.left, body.top - S(26), body.right, body.top};
    A.g.fill({c.left + S(6), ruler.bottom, c.right - S(6), ruler.bottom + 1}, C::border);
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
        if (isMajor) A.g.text({px + S(4), ruler.top, px + S(80), ruler.bottom - S(6)}, W(major < 1 ? fmtTime(t) : fmtTime(t, false)), A.fSmall, C::text3);
    }
    A.g.pop();
    A.g.push({body.left, ruler.top, body.right, ruler.bottom + S(2)});
    for (auto& m : A.proj.markers) {
        int mx = tToX(m.t);
        if (mx < body.left - 10 || mx > body.right + 10) continue;
        uint32_t mc = ((uint32_t)m.color.r << 16) | ((uint32_t)m.color.g << 8) | m.color.b;
        POINT tri[3] = {{mx - S(6), ruler.top + S(2)}, {mx + S(6), ruler.top + S(2)}, {mx, ruler.top + S(12)}};
        HBRUSH br = CreateSolidBrush(cref(mc)); HGDIOBJ ob = SelectObject(A.g.dc, br); HGDIOBJ op = SelectObject(A.g.dc, GetStockObject(NULL_PEN));
        Polygon(A.g.dc, tri, 3);
        SelectObject(A.g.dc, ob); SelectObject(A.g.dc, op); DeleteObject(br);
        A.g.fill({mx, ruler.top + S(12), mx + 1, ruler.bottom}, mc, 0.8f);
        if (!m.label.empty()) A.g.text({mx + S(7), ruler.top, mx + S(60), ruler.top + S(14)}, W(m.label), A.fMicro, mc);
    }
    A.g.pop();
    GdiFlush(); gTlT[1] = (nowSec() - tt0) * 1000; tt0 = nowSec();
    auto rows = tlRows();
    bool dropFx = A.drag.mode == 5 && A.drag.moved && dragTargetsClip();
    if (dropFx && A.dragKind == "filter") {  // over a video/photo: that clip; elsewhere: a new filter strip (insertion line)
        Clip* hc = clipAt(A.mouse.x, A.mouse.y);
        dropFx = hc && (hc->type == ClipType::Video || hc->type == ClipType::Image);
    }
    std::string mainId;
    for (auto& t : A.proj.tracks) if (!t.audio) { mainId = t.id; break; }
    A.g.push({c.left, body.top, c.right, c.bottom});
    for (auto& r : rows) {
        const Track& tr = A.proj.tracks[r.track];
        bool isText = !tr.audio && !tr.clips.empty() && std::all_of(tr.clips.begin(), tr.clips.end(), [](const Clip& c) { return c.type == ClipType::Text; });
        RECT hr{c.left + S(6), r.y, c.left + tlHeaderW() - S(6), r.y + r.h};
        A.g.round(hr, (float)S(6), C::panel2);
        const wchar_t* ticon = tr.audio ? I::music : isText ? I::font : I::video;
        A.g.text({hr.left + S(6), hr.top, hr.left + S(26), hr.bottom}, ticon, A.fIconS, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        bool isMain = tr.id == mainId;
        A.g.text({hr.left + S(28), hr.top, hr.right - S(28), hr.bottom}, isMain ? L"Основная" : W(tr.id), A.fTiny, isMain ? C::text2 : C::text3);
        RECT tb{hr.right - S(26), (hr.top + hr.bottom) / 2 - S(12), hr.right - S(2), (hr.top + hr.bottom) / 2 + S(12)};
        bool off = tr.audio ? tr.muted : tr.hidden;
        int ti = r.track;
        button(RTimeline, tb, L"", tr.audio ? (off ? I::mute : I::vol) : (off ? I::hide : I::eye), 2, [ti] {
            Track& t = A.proj.tracks[ti];
            if (t.audio) t.muted = !t.muted; else t.hidden = !t.hidden;
            commit();
        }, "tt" + tr.id, tr.audio ? (off ? L"Включить звук дорожки" : L"Выключить звук дорожки") : (off ? L"Показать дорожку" : L"Скрыть дорожку"));
        A.g.push({body.left, r.y, body.right, r.y + r.h});
        A.g.round({body.left, r.y, body.right, r.y + r.h}, (float)S(6), C::panel2, 0.45f);
        for (auto& cl : tr.clips) {
            bool dragging = A.drag.mode == 1 && A.drag.id == cl.id && A.drag.moved;
            int x0 = tToX(cl.start), x1 = tToX(cl.end());
            if (x1 < body.left - 10 || x0 > body.right + 10) { if (!dragging) continue; }
            RECT cr{x0 + 1, r.y, std::max(x0 + S(4), x1 - 1), r.y + r.h};
            uint32_t col = clipColor(cl);
            bool isSel = cl.id == A.selId || A.multi.count(cl.id);
            A.g.round(cr, (float)S(6), dragging ? mix(col, C::panel, 0.6f) : col);
            if (off) A.g.round(cr, (float)S(6), C::panel, 0.55f);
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
            RECT lr{cr.left + S(8), cr.top, cr.right - S(6), cr.top + std::min((int)r.h, S(24))};
            A.g.push(cr);
            drawClipMedia(cl, cr, r.h, off);
            A.g.text({lr.left, lr.top, lr.left + S(18), lr.bottom}, clipIcon(cl.type), A.fIconS, C::text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            A.g.text({lr.left + S(20), lr.top, lr.right, lr.bottom}, clipName(cl), A.fSmall, C::text);
            if (r.h > S(40)) {
                std::wstring sub = W(fmtNum(std::round(cl.duration * 10) / 10)) + L" с";
                if (cl.speed != 1) sub += L"  ·  " + W(fmtNum(cl.speed)) + L"x";
                if (cl.x.animated() || cl.y.animated() || cl.scale.animated() || cl.opacity.animated() || cl.rotation.animated()) sub += L"  ·  ◆";
                if (cl.type == ClipType::Video || cl.type == ClipType::Image)
                    A.g.text({lr.left + S(20) + A.g.textW(clipName(cl), A.fSmall) + S(12), lr.top, lr.right, lr.bottom}, sub, A.fSmall, C::text2, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                else A.g.text({lr.left, lr.bottom - S(4), lr.right, cr.bottom - S(4)}, sub, A.fSmall, mix(C::text, col, 0.4f));
            }
            if (!cl.filter.empty() && r.h > S(40)) {
                RECT fb{cr.left + S(6), cr.bottom - S(18), cr.left + S(22), cr.bottom - S(4)};
                A.g.round(fb, (float)S(4), 0x000000, 0.6f);
                A.g.text(fb, L"", A.fIconS, C::accentHi, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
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
                A.g.round(cr, (float)S(6), 0xffffff, 1, (float)S(2));
                A.g.round({cr.left + S(3), cr.top + r.h / 2 - S(8), cr.left + S(6), cr.top + r.h / 2 + S(8)}, (float)S(1.5f), 0xffffff);
                A.g.round({cr.right - S(6), cr.top + r.h / 2 - S(8), cr.right - S(3), cr.top + r.h / 2 + S(8)}, (float)S(1.5f), 0xffffff);
            }
        }
        A.g.pop();
    }
    A.g.pop();
    GdiFlush(); gTlT[2] = (nowSec() - tt0) * 1000 - gTlT[3]; tt0 = nowSec();
    if (A.proj.duration() <= 0 && !rows.empty()) {
        // empty main track: big drop zone
        Row mr = rows.front();
        for (auto& r : rows) if (A.proj.tracks[r.track].id == mainId) mr = r;
        RECT dz{body.left + S(10), mr.y, body.right - S(10), mr.y + mr.h};
        A.g.round(dz, (float)S(8), C::panel2);
        A.g.round(dz, (float)S(8), C::text3, 0.6f, (float)S(1));
        A.g.text(dz, L"Перетащите сюда видео и фото из медиатеки", A.fUI, C::text2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (!rows.empty()) {
        A.tlContentH = rows.back().y + rows.back().h - rows.front().y + S(6) + S(12);  // row y already include the scroll
        A.tlViewH = body.bottom - body.top;
        int mx = scrollMax(A.tlContentH, A.tlViewH);
        if (A.scrollY > mx) { A.scrollY = mx; A.tlYTarget = mx; }
        panelScrollbar(RTimeline, {body.left, body.top, c.right, body.bottom}, c.right, A.tlContentH, A.scrollY, A.tlYTarget, "tlv");
    }
    {   // horizontal: where the view is within the project; drag to move along the timeline
        double vis = (body.right - body.left) / A.pxPerSec;
        double total = std::max(A.proj.duration() + vis * 0.3, A.scrollT + vis);
        if (total > vis * 1.02) {
            int bw = body.right - body.left;
            int tw = std::max(S(40), (int)(bw * vis / total));
            int tx = body.left + (int)((bw - tw) * A.scrollT / std::max(1e-9, total - vis));
            RECT bar{body.left, c.bottom - S(9), body.right, c.bottom - S(1)};
            size_t hidH = hid("tlh");
            bool hv = hovered(hidH) || (A.active && A.drag.mode == 9 && A.drag.mediaPath == "tlh");
            A.g.round({tx, bar.bottom - S(hv ? 7 : 5), tx + tw, bar.bottom - S(1)}, (float)S(2), hv ? C::text3 : C::panel4);
            addHit(RTimeline, bar, hidH, [=](const MouseEv& e) {
                if (e.type == EvDown) { A.drag = {}; A.drag.mode = 9; A.drag.mediaPath = "tlh"; A.drag.mx = (e.x >= tx && e.x < tx + tw) ? e.x - tx : tw / 2; }
                if ((e.type == EvDown || e.type == EvDrag) && A.drag.mode == 9) {
                    double f = (double)(e.x - A.drag.mx - body.left) / std::max(1, bw - tw);
                    A.scrollT = std::clamp(f, 0.0, 1.0) * (total - vis);
                    invalidate(1 << RTimeline);
                }
                if (e.type == EvUp) A.drag = {};
            }, LoadCursor(nullptr, IDC_ARROW), L"");
        }
    }
    GdiFlush(); gTlT[4] = (nowSec() - tt0) * 1000;
    RECT area{body.left, ruler.top, body.right - S(8), body.bottom - S(4)};  // leave the scrollbars to themselves
    addHit(RTimeline, area, hid("tlbody"), [ruler](const MouseEv& e) {
        if (e.type == EvDown) {
            A.drag = {};
            if (e.y < ruler.bottom) { A.drag.mode = 4; SetTimer(A.hwnd, 5, 30, nullptr); seek(xToT(e.x)); return; }
            for (auto& r : tlRows()) {
                if (e.y < r.y || e.y >= r.y + r.h) continue;
                for (auto& cl : A.proj.tracks[r.track].clips) {
                    int x0 = tToX(cl.start), x1 = tToX(cl.end());
                    if (e.x < x0 - S(4) || e.x > x1 + S(4)) continue;
                    if (e.ctrl) {  // toggle multi-selection
                        if (!A.selId.empty()) A.multi.insert(A.selId);
                        if (A.multi.count(cl.id)) A.multi.erase(cl.id); else A.multi.insert(cl.id);
                        A.selId = cl.id;
                        invalidate(0xFF);
                        return;
                    }
                    if (!A.multi.count(cl.id)) {
                        A.multi.clear();
                        if (!cl.group.empty()) for (auto& t2 : A.proj.tracks) for (auto& x2 : t2.clips) if (x2.group == cl.group) A.multi.insert(x2.id);
                    }
                    A.selId = cl.id;
                    A.drag.id = cl.id; A.drag.mx = e.x; A.drag.my = e.y;
                    A.drag.origStart = cl.start; A.drag.origIn = cl.in; A.drag.origDur = cl.duration; A.drag.orig = cl;
                    A.drag.targetRow = r.track; A.drag.ghostStart = cl.start;
                    int edge = S(7);
                    if (e.x <= x0 + edge && x1 - x0 > edge * 3) A.drag.mode = 2;
                    else if (e.x >= x1 - edge && x1 - x0 > edge * 3) A.drag.mode = 3;
                    else A.drag.mode = 1;
                    SetTimer(A.hwnd, 5, 30, nullptr);  // auto-scroll while dragging past the edges
                    invalidate(0xFF);
                    return;
                }
            }
            // empty area: rubber-band selection (a click without dragging = move the playhead + deselect)
            A.drag.mode = 8; A.drag.mx = e.x; A.drag.my = e.y; A.drag.ctrl = e.ctrl;
            SetTimer(A.hwnd, 5, 30, nullptr);
            invalidate(1 << RTimeline);
        } else if (e.type == EvDrag) {
            if (A.drag.mode == 4) { seek(snapT(xToT(e.x), "")); return; }
            if (A.drag.mode == 8) {
                if (std::abs(e.x - A.drag.mx) + std::abs(e.y - A.drag.my) > S(5)) A.drag.moved = true;
                if (A.drag.moved) invalidate(1 << RTimeline);
                return;
            }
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
                for (auto& r : rows) if (e.y >= r.y - S(3) && e.y < r.y + r.h + S(3)) {
                    const Track& tr = A.proj.tracks[r.track];
                    bool ok = c->type == ClipType::Audio ? tr.audio : c->type == ClipType::Video ? true : !tr.audio;
                    if (ok) A.drag.targetRow = r.track;
                }
                invalidate(1 << RTimeline);
            } else if (A.drag.mode == 2) {
                const Clip& o = A.drag.orig;
                int ti; A.proj.findClip(c->id, &ti);
                bool media = o.type == ClipType::Video || o.type == ClipType::Audio;
                double lo = 0;
                for (auto& x : A.proj.tracks[ti].clips) if (x.id != c->id && x.end() <= o.start + 1e-6) lo = std::max(lo, x.end());
                if (media && !o.freeze) {
                    double sp0 = std::max(0.01, o.speedAt(0));
                    if (!o.reverse) lo = std::max(lo, o.start - o.in / sp0);  // can't go before the source start
                    else {  // reversed: extending left reveals source above the current top
                        MediaInfo mi = probeMedia(A.proj.mediaPath(o));
                        if (mi.ok && mi.duration > 0) lo = std::max(lo, o.start - std::max(0.0, mi.duration - o.sourceAt(0)) / sp0);
                    }
                }
                double end = o.start + o.duration;
                // the neighbour wins over the minimum length (a clip shorter than 0.05 s next to it stays put)
                double ns = std::clamp(frameSnap(snapT(o.start + dt, c->id)), lo, std::max(lo, end - 0.05));
                double d = ns - o.start;  // > 0 trims, < 0 extends
                c->start = ns; c->duration = end - ns;
                if (media && !o.freeze && !o.reverse) c->in = d >= 0 ? o.sourceAt(d) : std::max(0.0, o.in + d * std::max(0.01, o.speedAt(0)));
                // keyframes are relative to the clip start: shift them so animations stay on the same content
                const Anim* srcA[] = {&o.x, &o.y, &o.scale, &o.rotation, &o.opacity, &o.vol, &o.speedCurve};
                Anim* dstA[] = {&c->x, &c->y, &c->scale, &c->rotation, &c->opacity, &c->vol, &c->speedCurve};
                for (int k = 0; k < 7; k++) for (size_t i = 0; i < srcA[k]->keys.size() && i < dstA[k]->keys.size(); i++) dstA[k]->keys[i].t = srcA[k]->keys[i].t - d;
                changed((1 << RTimeline) | (1 << RCenter) | (1 << RRight));
            } else if (A.drag.mode == 3) {
                const Clip& o = A.drag.orig;
                int ti; A.proj.findClip(c->id, &ti);
                bool media = o.type == ClipType::Video || o.type == ClipType::Audio;
                double hi = 1e9;
                for (auto& x : A.proj.tracks[ti].clips) if (x.id != c->id && x.start >= o.start + o.duration - 1e-6) hi = std::min(hi, x.start);
                double sp = std::max(0.01, o.speedAt(o.duration));
                if (media && !o.freeze) {
                    if (!o.reverse) {
                        MediaInfo mi = probeMedia(A.proj.mediaPath(o));
                        if (mi.ok && mi.duration > 0) hi = std::min(hi, o.start + o.duration + std::max(0.0, mi.duration - o.sourceAt(o.duration)) / sp);
                    } else hi = std::min(hi, o.start + o.duration + o.in / sp);  // reversed: the end shows `in`, can go down to 0
                }
                double ne = std::clamp(frameSnap(snapT(o.start + o.duration + dt, c->id)), std::min(o.start + 0.05, hi), hi);
                c->duration = ne - o.start;
                if (media && !o.freeze && o.reverse) c->in = std::max(0.0, o.in - (c->duration - o.duration) * sp);  // first frame stays put
                changed((1 << RTimeline) | (1 << RCenter) | (1 << RRight));
            }
        } else if (e.type == EvUp) {
            KillTimer(A.hwnd, 5);
            if (A.drag.mode == 8) {
                if (!A.drag.moved) {
                    if (!A.drag.ctrl) { A.selId.clear(); A.multi.clear(); }
                    seek(xToT(e.x));
                } else {
                    RECT mr{std::min(A.drag.mx, e.x), std::min(A.drag.my, e.y), std::max(A.drag.mx, e.x), std::max(A.drag.my, e.y)};
                    if (!A.drag.ctrl) { A.multi.clear(); A.selId.clear(); }
                    for (auto& r : tlRows()) {
                        if (r.y + r.h < mr.top || r.y > mr.bottom) continue;
                        for (auto& cl : A.proj.tracks[r.track].clips) {
                            int x0 = tToX(cl.start), x1 = tToX(cl.end());
                            if (x1 < mr.left || x0 > mr.right) continue;
                            A.multi.insert(cl.id); A.selId = cl.id;
                            if (!cl.group.empty()) for (auto& t2 : A.proj.tracks) for (auto& x2 : t2.clips) if (x2.group == cl.group) A.multi.insert(x2.id);
                        }
                    }
                }
                A.drag = {};
                invalidate(0xFF);
                return;
            }
            if (A.drag.mode == 1 && A.drag.moved) {
                std::string err, tid;
                Clip* c = A.proj.findClip(A.drag.id);
                if (A.drag.newTrack && c) tid = A.proj.newTrackId(c->type == ClipType::Audio);
                else tid = A.proj.tracks[A.drag.targetRow].id;
                double dt = A.drag.ghostStart - A.drag.origStart;
                if (c) {
                    // the dragged clip goes to the target track, the rest of the selection keeps its tracks;
                    // all clips are lifted first so they don't collide with each other's old positions
                    double minStart = A.drag.ghostStart;
                    for (auto& id2 : A.multi) if (const Clip* o = A.proj.findClip(id2)) minStart = std::min(minStart, o->start + dt);
                    if (minStart < 0) dt -= minStart;  // keep the whole selection at t >= 0
                    Project work = A.proj;
                    std::vector<std::pair<Clip, std::string>> moving;
                    std::set<std::string> ids(A.multi.begin(), A.multi.end()); ids.insert(A.drag.id);
                    for (auto& id2 : ids) {
                        int ti2; Clip* o = work.findClip(id2, &ti2);
                        if (!o) continue;
                        Clip m = *o; m.start = std::max(0.0, A.drag.origStart + dt + (o->start - A.drag.origStart));
                        moving.push_back({m, id2 == A.drag.id ? tid : work.tracks[ti2].id});
                    }
                    for (auto& id2 : ids) ops::remove(work, id2, false, err);
                    bool ok = true;
                    for (auto& [m, dst] : moving) {
                        Track* t = work.findTrack(dst);
                        if (!t) {  // new track above the visual tracks / below the audio tracks
                            Track nt; nt.id = dst; nt.audio = m.type == ClipType::Audio;
                            if (nt.audio) work.tracks.push_back(nt);
                            else { size_t pos = 0; for (size_t k = 0; k < work.tracks.size(); k++) if (!work.tracks[k].audio) pos = k + 1; work.tracks.insert(work.tracks.begin() + pos, nt); }
                            t = work.findTrack(dst);
                        }
                        if ((t->audio && m.type != ClipType::Audio && m.type != ClipType::Video) || (!t->audio && m.type == ClipType::Audio)) { ok = false; break; }
                        for (auto& x : t->clips) if (x.start < m.end() - 1e-4 && x.end() > m.start + 1e-4) ok = false;
                        if (!ok) break;
                        t->clips.push_back(m);
                    }
                    if (!ok) toast(L"Нельзя: клипы перекрываются", true);
                    else { work.sortClips(); A.proj = std::move(work); commit(); }
                }
            } else if (A.drag.mode == 2 || A.drag.mode == 3) commit();
            else if (A.drag.mode == 1 && !A.drag.moved) {  // plain click on a selected (ungrouped) clip: select just it
                const Clip* c = A.proj.findClip(A.drag.id);
                if (c && c->group.empty() && A.multi.size() > 1) { A.multi.clear(); }
            }
            A.drag = {};
            invalidate(0xFF);
        }
    }, LoadCursor(nullptr, IDC_ARROW));
}

// The timeline only changes on edits, scrolling, hover and drags; the playhead moves every frame.
// Its pixels and hit list are cached and the playhead is drawn on top (scrub/playback ~1 ms instead of ~15).
static struct { std::string key; std::vector<uint32_t> px; RECT r{}; std::vector<Hit> hits; } gTl;
static std::string tlKey() {
    std::string sel = A.selId;
    for (auto& id : A.multi) sel += "," + id;
    char b[400];
    // (the dragged clip is drawn faded in the content; its ghost, the marquee and drop hints are overlays)
    snprintf(b, sizeof b, "%u|%u|%.6f|%d|%.6f|%zu|%d|%d|%d|%d|%d|%.3f|%d|%d",
             gProjGen, gMediaGen.load(), A.scrollT, A.scrollY, A.pxPerSec, A.hoverId, A.drag.mode == 1 && A.drag.moved ? 1 : 0,
             (int)A.snapping, (int)A.undo.empty(), (int)A.redo.empty(), 0, A.s, A.W, A.H);
    return std::string(b) + "|" + (A.drag.mode == 1 && A.drag.moved ? A.drag.id : std::string()) + "|" + sel;
}
static void drawPlayhead() {
    RECT c = card(RTimeline);
    RECT body = tlBody();
    RECT ruler{body.left, body.top - S(26), body.right, body.top};
    double ph = A.playing ? clockNow() : A.playhead;
    int px = tToX(ph);
    if (px >= body.left - 1 && px <= body.right) {
        A.g.push({body.left - S(8), ruler.top, body.right + S(8), c.bottom});
        A.g.fill({px - S(1), ruler.top + S(4), px + S(1), c.bottom - S(6)}, 0xffffff);
        A.g.round({px - S(6), ruler.top + S(2), px + S(6), ruler.top + S(14)}, (float)S(4), 0xffffff);
        A.g.pop();
    }
}
// Things that follow the mouse during drags: drawn on top of the cached timeline, so moving the mouse
// doesn't redraw every clip.
static void drawTimelineDragOverlay() {
    if (!(A.drag.moved && (A.drag.mode == 1 || A.drag.mode == 5 || A.drag.mode == 8))) return;
    RECT c = card(RTimeline);
    RECT body = tlBody();
    auto rows = tlRows();
    A.g.push({body.left, body.top, body.right, body.bottom});
    if (A.drag.mode == 1) {
        Clip* dc = A.proj.findClip(A.drag.id);
        if (dc && A.drag.newTrack && !rows.empty()) A.g.fill({body.left, rows.front().y - S(4), body.right, rows.front().y - S(2)}, C::accent);
        else if (dc) for (auto& r : rows) if (r.track == A.drag.targetRow) {
            int gx0 = tToX(A.drag.ghostStart), gx1 = tToX(A.drag.ghostStart + dc->duration);
            RECT gr{gx0, r.y, gx1, r.y + r.h};
            A.g.round(gr, (float)S(6), clipColor(*dc), 0.85f);
            A.g.round(gr, (float)S(6), 0xffffff, 1, (float)S(2));
            A.g.text({gr.left + S(8), gr.top, gr.right, gr.top + S(24)}, clipName(*dc), A.fSmall, C::text);
        }
    } else if (A.drag.mode == 8) {
        RECT mr{std::min(A.drag.mx, (int)A.mouse.x), std::min(A.drag.my, (int)A.mouse.y), std::max(A.drag.mx, (int)A.mouse.x), std::max(A.drag.my, (int)A.mouse.y)};
        A.g.fill(mr, C::accent, 0.12f);
        A.g.round(mr, 2, C::accent, 0.9f, 1.0f);
    } else if (inRect(A.rc[RTimeline], A.mouse.x, A.mouse.y)) {  // library item being dragged
        bool onClip = false;
        if (dragTargetsClip()) {
            Clip* hc = clipAt(A.mouse.x, A.mouse.y);
            if (hc && (A.dragKind != "filter" || hc->type == ClipType::Video || hc->type == ClipType::Image))
                for (auto& r : rows) for (auto& x : A.proj.tracks[r.track].clips) if (&x == hc) {
                    A.g.round({tToX(x.start) + 1, r.y, std::max(tToX(x.start) + S(4), tToX(x.end()) - 1), r.y + r.h}, (float)S(6), C::accent, 1, (float)S(2.5f));
                    onClip = true;
                }
        }
        if (A.dragKind == "transition") {
            if (Clip* b = findCut(A.mouse.x, A.mouse.y, S(80))) {
                int cx = tToX(b->start);
                for (auto& r : rows) {
                    bool has = false;
                    for (auto& x : A.proj.tracks[r.track].clips) if (&x == b) has = true;
                    if (!has) continue;
                    A.g.round({cx - S(3), r.y - S(2), cx + S(3), r.y + r.h + S(2)}, (float)S(3), C::accent);
                    A.g.round({cx - S(10), r.y + r.h / 2 - S(10), cx + S(10), r.y + r.h / 2 + S(10)}, (float)S(6), 0xffffff);
                    A.g.text({cx - S(10), r.y + r.h / 2 - S(10), cx + S(10), r.y + r.h / 2 + S(10)}, L"\u21C4", A.fIconS, C::bg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            }
        } else if (!onClip) {
            int px = tToX(snapT(xToT(A.mouse.x), ""));
            A.g.fill({px - 1, body.top, px + 1, c.bottom - S(6)}, C::accent);
        }
    }
    A.g.pop();
}
static void drawTimeline() {
    RECT R = A.rc[RTimeline];
    int W = R.right - R.left, H = R.bottom - R.top;
    std::string key = tlKey();
    if (W > 0 && H > 0 && key == gTl.key && EqualRect(&gTl.r, &R) && gTl.px.size() == (size_t)W * H && R.right <= A.g.w && R.bottom <= A.g.h) {
        GdiFlush();
        for (int y = 0; y < H; y++) memcpy(A.g.px + (size_t)(R.top + y) * A.g.w + R.left, gTl.px.data() + (size_t)y * W, (size_t)W * 4);
        A.hits[RTimeline] = gTl.hits;
    } else {
        // hover fades of the toolbar/track buttons are tweens: while one is running the cached pixels hold a
        // half-faded frame, so the cache is only reused once every tween here has settled
        unsigned bit = 1u << RTimeline, before = A.animMask & bit;
        A.animMask &= ~bit;
        drawTimelineContent();
        bool animating = (A.animMask & bit) != 0;
        A.animMask |= before;
        GdiFlush();
        if (W > 0 && H > 0 && R.right <= A.g.w && R.bottom <= A.g.h) {
            gTl.px.resize((size_t)W * H);
            for (int y = 0; y < H; y++) memcpy(gTl.px.data() + (size_t)y * W, A.g.px + (size_t)(R.top + y) * A.g.w + R.left, (size_t)W * 4);
            gTl.hits = A.hits[RTimeline]; gTl.key = animating ? std::string() : key; gTl.r = R;
        }
    }
    drawTimelineDragOverlay();
    drawPlayhead();
}

// ======================= home screen =======================
static void drawHome() {
    RECT full = A.rc[ROverlay];
    A.g.fill(full, C::bg);
    addHit(ROverlay, full, hid("homebg"), [](const MouseEv&) {});
    int x = S(28), y = S(18);
    A.g.round({x, y, x + S(30), y + S(30)}, (float)S(8), C::accent);
    A.g.text({x, y, x + S(30), y + S(30)}, I::play, A.fIcon, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    A.g.text({x + S(40), y, x + S(300), y + S(30)}, L"VEdit", A.fTitle, C::text);
    int cw = std::min(A.W - S(80), S(1100));
    int cx0 = (A.W - cw) / 2;
    y = S(84);
    // hero: create project
    RECT hero{cx0, y, cx0 + cw, y + S(150)};
    size_t hidc = hid("homecreate");
    A.g.round(hero, (float)S(16), hovered(hidc) ? C::panel3 : C::panel2);
    A.g.round(hero, (float)S(16), hovered(hidc) ? C::accent : C::border, 1, (float)S(1.5f));
    RECT plus{hero.left + S(36), hero.top + S(35), hero.left + S(116), hero.top + S(115)};
    A.g.round(plus, (float)S(40), C::accent);
    A.g.text(plus, I::add, A.fIconXL, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    A.g.text({plus.right + S(28), hero.top + S(40), hero.right - S(260), hero.top + S(78)}, L"Создать проект", A.fHuge, C::text);
    A.g.text({plus.right + S(28), hero.top + S(80), hero.right - S(260), hero.top + S(118)}, L"Импортируйте видео, фото и музыку — или доверьте монтаж нейросети через vedit.exe", A.fUI, C::text2);
    addHit(ROverlay, hero, hidc, [](const MouseEv& e) { if (e.type == EvUp) { A.home = false; newProject(); invalidate(0xFF); } });
    button(ROverlay, {hero.right - S(230), hero.top + S(55), hero.right - S(36), hero.top + S(95)}, L"Открыть файл проекта", I::open, 0, [] { openDialog(); }, "homeopen");
    y = hero.bottom + S(36);
    A.g.text({cx0, y, cx0 + cw, y + S(26)}, L"Недавние проекты", A.fTitle, C::text);
    y += S(40);
    if (gRecent.empty()) {
        A.g.text({cx0, y, cx0 + cw, y + S(40)}, L"Здесь появятся ваши проекты.", A.fUI, C::text3);
        return;
    }
    int gap = S(18), cols = std::max(2, (cw + gap) / (S(230) + gap)), tw = (cw - gap * (cols - 1)) / cols, th = tw * 9 / 16;
    for (size_t i = 0; i < gRecent.size(); i++) {
        int col = (int)(i % cols), row = (int)(i / cols);
        RECT r{cx0 + col * (tw + gap), y + row * (th + S(62)), cx0 + col * (tw + gap) + tw, y + row * (th + S(62)) + th};
        if (r.top > A.H) break;
        const RecentInfo& ri = gRecent[i];
        size_t id = hid("recent" + ri.path);
        A.g.round(r, (float)S(10), C::panel2);
        if (!ri.thumb.empty()) drawThumbInto(ri.thumb, 0.5, {r.left + S(1), r.top + S(1), r.right - S(1), r.bottom - S(1)});
        else A.g.text(r, I::video, A.fIconXL, C::text3, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (hovered(id)) A.g.round(r, (float)S(10), C::accent, 1, (float)S(2));
        if (ri.dur > 0) {
            std::wstring d = W(fmtTime(ri.dur, false));
            int dw = A.g.textW(d, A.fTiny) + S(10);
            RECT db{r.right - dw - S(6), r.bottom - S(22), r.right - S(6), r.bottom - S(6)};
            A.g.round(db, (float)S(4), 0x000000, 0.7f);
            A.g.text(db, d, A.fTiny, 0xffffff, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        A.g.text({r.left, r.bottom + S(6), r.right, r.bottom + S(26)}, ri.name, A.fUIb, C::text);
        A.g.text({r.left, r.bottom + S(26), r.right, r.bottom + S(44)}, ri.date, A.fSmall, C::text3);
        std::string p = ri.path;
        RECT xb{r.right - S(30), r.top + S(6), r.right - S(6), r.top + S(30)};
        if (hovered(id) || hovered(hid("recentx" + p))) {
            A.g.round(xb, (float)S(12), 0x000000, 0.7f);
            A.g.text(xb, I::close, A.fIconS, C::text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        addHit(ROverlay, {r.left, r.top, r.right, r.bottom + S(44)}, id, [p](const MouseEv& e) {
            if (e.type == EvUp) { A.home = false; loadProject(p, false); invalidate(0xFF); }
        }, nullptr, W(p));
        addHit(ROverlay, xb, hid("recentx" + p), [p](const MouseEv& e) {
            if (e.type != EvUp) return;
            auto v = recentList(); v.erase(std::remove(v.begin(), v.end(), p), v.end()); saveRecent(v);
            refreshRecent(); invalidate(0xFF);
        }, nullptr, L"Убрать из списка (файл не удаляется)");
    }
}

// ======================= auto subtitles dialog =======================
static void openSubPanel() {
    stopPlayback();
    A.subSetup = findWhisper();
    A.subDone = false; A.subOk = false; A.subError.clear();
    if (A.subSetup.ok && A.subSetup.model.find("turbo") == std::string::npos) A.subModel = "small";
    A.subPanel = true;
    invalidate(0xFF);
}
static void subThreadStart(std::function<void()> body) {
    if (A.subThread.joinable()) A.subThread.join();
    A.subRunning = true; A.subCancel = false; A.subProg = 0; A.subDone = false; A.subOk = false;
    { std::lock_guard<std::mutex> lk(A.subMx); A.subStage.clear(); A.subError.clear(); }
    A.subThread = std::thread([body] {
        mediaInit();
        body();
        A.subRunning = false; A.subDone = true;
        PostMessageW(A.hwnd, WM_APP + 4, 1, 0);
    });
}
static bool subProgress(double f, const std::string& s) {
    A.subProg = f;
    { std::lock_guard<std::mutex> lk(A.subMx); A.subStage = s; }
    PostMessageW(A.hwnd, WM_APP + 4, 0, 0);
    return !A.subCancel.load();
}
static void startInstall(const std::string& model) {
    A.subInstall = true;
    subThreadStart([model] {
        std::string err;
        A.subOk = installWhisper(model, subProgress, err);
        std::lock_guard<std::mutex> lk(A.subMx); A.subError = err;
    });
}
static void startSubtitles() {
    auto work = std::make_shared<Project>(A.proj);
    std::vector<std::string> ids;
    if (A.subScope == "selected") {
        Clip* c = sel();
        if (!c || (c->type != ClipType::Video && c->type != ClipType::Audio)) { toast(L"Выделите на таймлайне видео или аудио с речью", true); return; }
        ids.push_back(c->id);
    }
    TranscribeOptions o;
    o.language = A.subLang;
    o.model = A.subModel;
    CaptionStyle st;
    st.wordsPerCaption = A.subWords; st.preset = A.subStyle; st.upper = A.subUpper; st.position = A.subPos; st.anim = A.subAnim;
    A.subInstall = false;
    subThreadStart([work, ids, o, st] {
        TranscribeOptions oo = o;
        oo.progress = subProgress;
        std::string err; int n = 0;
        A.subOk = generateSubtitles(*work, ids, oo, st, &n, err);
        A.subCount = n;
        if (A.subOk) A.subResult = work;
        std::lock_guard<std::mutex> lk(A.subMx); A.subError = err == "cancelled" ? "Отменено" : err;
    });
}

static void drawSubPanel() {
    A.g.fill(A.rc[ROverlay], 0x000000, 0.6f);
    addHit(ROverlay, A.rc[ROverlay], hid("subbg"), [](const MouseEv&) {});
    bool running = A.subRunning, ready = A.subSetup.ok;
    int cw = S(520), ch = S(running ? 230 : ready ? 560 : 330);
    RECT r{(A.W - cw) / 2, (A.H - ch) / 2, (A.W + cw) / 2, (A.H + ch) / 2};
    A.g.round(r, (float)S(16), C::panel2);
    A.g.round(r, (float)S(16), C::border, 1, (float)S(1));
    int x = r.left + S(24), w = cw - S(48), y = r.top + S(20);
    A.g.text({x, y, x + w, y + S(28)}, L"Автосубтитры", A.fTitle, C::text);
    if (!running) button(ROverlay, {r.right - S(52), y - S(2), r.right - S(20), y + S(30)}, L"", I::close, 2, [] { A.subPanel = false; invalidate(0xFF); }, "subx", L"Закрыть (Esc)");
    y += S(32);
    textBlock(x, y, w, L"Каждое слово появляется ровно в тот момент, когда его произносят. Распознавание работает офлайн на вашем компьютере.", A.fSmall, C::text3, 1 << 20, 12);

    if (running) {
        std::string stage; { std::lock_guard<std::mutex> lk(A.subMx); stage = A.subStage; }
        A.g.text({x, y, x + w, y + S(22)}, W(stage.empty() ? "Подготовка…" : stage), A.fUI, C::text2); y += S(32);
        RECT bar{x, y, x + w, y + S(10)};
        A.g.round(bar, (float)S(5), C::panel4);
        A.g.round({bar.left, bar.top, bar.left + std::max(S(10), (int)(w * A.subProg.load())), bar.bottom}, (float)S(5), C::accent);
        y += S(22);
        A.g.text({x, y, x + w, y + S(22)}, std::to_wstring((int)(A.subProg.load() * 100)) + L"%", A.fUI, C::text2);
        y += S(36);
        button(ROverlay, {r.right - S(24) - S(120), y, r.right - S(24), y + S(34)}, L"Отмена", nullptr, 0, [] { A.subCancel = true; }, "subcancel");
        return;
    }
    if (!ready) {
        RECT box{x, y, x + w, y + S(84)};
        A.g.round(box, (float)S(10), C::panel3);
        A.g.text({box.left + S(14), box.top + S(10), box.right - S(14), box.bottom - S(8)},
                 L"Нужно один раз скачать распознаватель речи whisper.cpp (~70 МБ) и языковую модель. Модель «Точная» лучше понимает русский, «Быстрая» в 3 раза быстрее.",
                 A.fSmall, C::text2, DT_WORDBREAK);
        y += S(100);
        if (!A.subError.empty()) textBlock(x, y, w, W(A.subError), A.fSmall, C::danger, S(60));
        int bw = (w - S(10)) / 2;
        button(ROverlay, {x, y, x + bw, y + S(40)}, L"Точная (≈550 МБ)", I::add, 1, [] { startInstall("turbo"); }, "instturbo", L"large-v3-turbo: лучшее качество, ~1× реального времени на CPU");
        button(ROverlay, {x + bw + S(10), y, x + w, y + S(40)}, L"Быстрая (≈470 МБ)", I::add, 0, [] { startInstall("small"); }, "instsmall", L"small: ~3× быстрее реального времени, чуть больше ошибок");
        return;
    }
    auto row = [&](const wchar_t* label, const std::vector<std::pair<std::string, std::wstring>>& opts, std::string& cur, const char* key) {
        A.g.text({x, y, x + w, y + S(18)}, label, A.fSmall, C::text2); y += S(22);
        std::string* p = &cur;
        y += chips(ROverlay, x, y, w, opts, cur, [p](const std::string& v) { *p = v; invalidate(1 << ROverlay); }, key) + S(12);
    };
    row(L"Язык речи", {{"auto", L"Определить"}, {"ru", L"Русский"}, {"en", L"English"}, {"uk", L"Українська"}, {"de", L"Deutsch"}, {"es", L"Español"}}, A.subLang, "sublang");
    std::vector<std::pair<std::string, std::wstring>> models;
    if (fileExists(A.subSetup.dir + "\\models\\ggml-large-v3-turbo-q5_0.bin")) models.push_back({"turbo", L"Точная"});
    if (fileExists(A.subSetup.dir + "\\models\\ggml-small.bin")) models.push_back({"small", L"Быстрая"});
    if (models.size() > 1) row(L"Распознавание", models, A.subModel, "submodel");
    std::string words = std::to_string(A.subWords);
    A.g.text({x, y, x + w, y + S(18)}, L"Слов на экране", A.fSmall, C::text2); y += S(22);
    y += chips(ROverlay, x, y, w, {{"1", L"1 слово"}, {"2", L"2 слова"}, {"3", L"3 слова"}}, words, [](const std::string& v) { A.subWords = atoi(v.c_str()); invalidate(1 << ROverlay); }, "subwords") + S(12);
    row(L"Стиль", {{"classic", L"Белый с обводкой"}, {"yellow", L"Жёлтый"}, {"box", L"На плашке"}, {"neon", L"Неон"}, {"minimal", L"Минимал"}}, A.subStyle, "substyle");
    row(L"Положение", {{"bottom", L"Внизу"}, {"center", L"По центру"}, {"top", L"Вверху"}}, A.subPos, "subpos");
    row(L"Появление слова", {{"pop", L"Поп"}, {"fade", L"Плавно"}, {"none", L"Сразу"}}, A.subAnim, "subanim");
    toggle(ROverlay, {x, y, x + w / 2, y + S(30)}, L"ЗАГЛАВНЫЕ", A.subUpper, [](bool v) { A.subUpper = v; invalidate(1 << ROverlay); });
    Clip* sc = sel();
    bool canSel = sc && (sc->type == ClipType::Video || sc->type == ClipType::Audio);
    if (!canSel && A.subScope == "selected") A.subScope = "all";
    if (canSel) {
        std::string* p = &A.subScope;
        chips(ROverlay, x + w / 2 + S(10), y, w / 2 - S(10), {{"all", L"Все клипы"}, {"selected", L"Выделенный"}}, A.subScope, [p](const std::string& v) { *p = v; invalidate(1 << ROverlay); }, "subscope");
    }
    y += S(44);
    if (!A.subError.empty()) { int ey = y - S(6); textBlock(x, ey, w - S(200), W(A.subError), A.fSmall, C::danger, S(44)); }
    button(ROverlay, {r.right - S(24) - S(190), y, r.right - S(24), y + S(38)}, L"Создать субтитры", I::font, 1, [] { startSubtitles(); }, "subgo",
           L"Старые автосубтитры будут заменены. Повторный запуск с другим стилем — мгновенно (кэш)");
}

// ======================= overlay: export dialog, popup menu, drag ghost, tooltip =======================
static void drawOverlay() {
    if (A.home) { drawHome(); }
    bool modal = A.exportPanel || A.exporting || A.exDone || A.subPanel;
    if (A.edit && modal && IsWindowVisible(A.edit)) { ShowWindow(A.edit, SW_HIDE); A.editClipId.clear(); }
    if (A.trkRunning && !A.home) {
        A.g.fill(A.rc[ROverlay], 0x000000, 0.55f);
        addHit(ROverlay, A.rc[ROverlay], hid("trkbg"), [](const MouseEv&) {});
        int cw = S(440), ch = S(170);
        RECT r{(A.W - cw) / 2, (A.H - ch) / 2, (A.W + cw) / 2, (A.H + ch) / 2};
        A.g.round(r, (float)S(16), C::panel2);
        A.g.round(r, (float)S(16), C::border, 1, (float)S(1));
        int x = r.left + S(24), w = cw - S(48), y = r.top + S(20);
        std::string stage; { std::lock_guard<std::mutex> lk(A.trkMx); stage = A.trkStage; }
        A.g.text({x, y, x + w, y + S(28)}, A.trkInstall ? L"Установка трекера" : A.jobTitle, A.fTitle, C::text); y += S(36);
        A.g.text({x, y, x + w, y + S(20)}, W(stage.empty() ? "Подготовка…" : stage) + L"  " + std::to_wstring((int)(A.trkProg.load() * 100)) + L"%", A.fUI, C::text2); y += S(28);
        RECT bar{x, y, x + w, y + S(10)};
        A.g.round(bar, (float)S(5), C::panel4);
        A.g.round({bar.left, bar.top, bar.left + std::max(S(10), (int)(w * A.trkProg.load())), bar.bottom}, (float)S(5), C::kf);
        y += S(24);
        button(ROverlay, {r.right - S(24) - S(110), y, r.right - S(24), y + S(32)}, L"Отмена", nullptr, 0, [] { A.trkCancel = true; }, "trkcancel");
    }
    if (A.subPanel && !A.home) drawSubPanel();
    else if (modal && !A.home) {
        if (!A.modalPrev) tweenStart(hid("modalin"), 0.f, 1.f);
        float mf = tween(hid("modalin"), 1.f, ROverlay, 0.05f);
        A.g.fill(A.rc[ROverlay], 0x000000, 0.6f * mf);
        bool vidFmt0 = A.exFormat == "mp4" || A.exFormat == "mov" || A.exFormat == "mkv";
        int cw = S(480), ch = S(A.exporting || A.exDone ? 210 : A.exFormat == "audio" ? 250 : 316 + (vidFmt0 ? 120 : 0) + (A.exFormat == "mov" || A.exFormat == "webm" ? 44 : 0));
        std::wstring exMsg;
        int exMsgH = 0;
        if (A.exDone && !A.exporting) {
            exMsg = fitText(W(A.exResult), A.fSmall, cw - S(48), S(200));
            exMsgH = textHeight(exMsg, A.fSmall, cw - S(48));
            ch += std::max(0, exMsgH - S(50));
        }
        int slide = (int)std::lround((1 - mf) * S(18));
        RECT r{(A.W - cw) / 2, (A.H - ch) / 2 + slide, (A.W + cw) / 2, (A.H + ch) / 2 + slide};
        addHit(ROverlay, A.rc[ROverlay], hid("ovbg"), [](const MouseEv&) {});
        A.g.round(r, (float)S(16), C::panel2);
        A.g.round(r, (float)S(16), C::border, 1, (float)S(1));
        int x = r.left + S(24), w = cw - S(48), y = r.top + S(20);
        if (A.exporting) {
            A.g.text({x, y, x + w, y + S(28)}, A.exIsAudio ? L"Экспорт звука…" : L"Экспорт видео…", A.fTitle, C::text); y += S(52);
            RECT bar{x, y, x + w, y + S(10)};
            A.g.round(bar, (float)S(5), C::panel4);
            A.g.round({bar.left, bar.top, bar.left + std::max(S(10), (int)(w * A.exProg.load())), bar.bottom}, (float)S(5), C::accent);
            y += S(22);
            A.g.text({x, y, x + w, y + S(22)}, std::to_wstring((int)(A.exProg.load() * 100)) + L"%", A.fUI, C::text2);
            y += S(44);
            button(ROverlay, {r.right - S(24) - S(120), y, r.right - S(24), y + S(34)}, L"Отмена", nullptr, 0, [] { A.exCancel = true; }, "excancel");
        } else if (A.exDone) {
            A.g.text({x, y, x + w, y + S(28)}, A.exOk ? L"Готово!" : L"Ошибка экспорта", A.fTitle, A.exOk ? C::accent : C::danger); y += S(40);
            A.g.text({x, y, x + w, y + exMsgH}, exMsg, A.fSmall, A.exOk ? C::text2 : C::text, DT_WORDBREAK);
            y += exMsgH + S(8);
            if (A.exOk && !A.exEncUsed.empty()) A.g.text({x, y, x + w, y + S(20)}, L"Кодек: " + W(A.exEncUsed) + L"  ·  " + W(encoderVendor(A.exEncUsed)), A.fSmall, C::text3);
            y += S(34);
            if (A.exOk) {
                std::string res = A.exResult;
                button(ROverlay, {x, y, x + S(170), y + S(34)}, L"Показать в папке", I::folder, 0, [res] {
                    std::wstring arg = L"/select,\"" + widen(res) + L"\"";
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                }, "exshow");
            }
            button(ROverlay, {r.right - S(24) - S(110), y, r.right - S(24), y + S(34)}, L"Закрыть", nullptr, 1, [] { A.exDone = false; A.exportPanel = false; invalidate(0xFF); }, "exclose");
        } else {
            A.g.text({x, y, x + w, y + S(28)}, L"Экспорт", A.fTitle, C::text);
            button(ROverlay, {r.right - S(52), y - S(2), r.right - S(20), y + S(30)}, L"", I::close, 2, [] { A.exportPanel = false; invalidate(0xFF); }, "exx", L"Закрыть (Esc)");
            y += S(44);
            A.g.text({x, y, x + w, y + S(18)}, L"Формат", A.fSmall, C::text2); y += S(24);
            y += chips(ROverlay, x, y, w, {{"mp4", L"MP4"}, {"mov", L"MOV"}, {"mkv", L"MKV"}, {"webm", L"WebM"}, {"gif", L"GIF"}, {"audio", L"Только звук"}}, A.exFormat, [](const std::string& v) { A.exFormat = v; invalidate(0xFF); }, "exfmt") + S(18);
            bool vidFmt = A.exFormat == "mp4" || A.exFormat == "mov" || A.exFormat == "mkv";
            bool alphaOn = A.exAlpha && (A.exFormat == "mov" || A.exFormat == "webm");
            if (vidFmt && !alphaOn) {
                A.g.text({x, y, x + w, y + S(18)}, L"Кодек", A.fSmall, C::text2); y += S(24);
                std::vector<std::pair<std::string, std::wstring>> cs = {{"h264", L"H.264 (везде играет)"}, {"hevc", L"H.265 (меньше размер)"}, {"av1", L"AV1"}};
                if (A.exFormat == "mov") cs.push_back({"prores", L"ProRes"});
                std::string cur = A.exCodec == "prores" && A.exFormat != "mov" ? "h264" : A.exCodec;
                y += chips(ROverlay, x, y, w, cs, cur, [](const std::string& v) { A.exCodec = v; savePrefs(); invalidate(1 << ROverlay); }, "excodec") + S(14);
                std::string hw;
                bool known;
                { std::lock_guard<std::mutex> lk(A.hwMx); known = A.hwKnown; auto it = A.hwEnc.find(cur); if (it != A.hwEnc.end()) hw = it->second; }
                std::wstring gl = cur == "prores" ? L"Ускорение видеокартой (для ProRes нет)" : !known ? L"Ускорение видеокартой (проверка…)" : hw.empty() ? L"Ускорение видеокартой (не поддерживается — CPU)" : L"Ускорение видеокартой: " + W(encoderVendor(hw));
                toggle(ROverlay, {x, y, x + w, y + S(30)}, gl, A.exGpu, [](bool v) { A.exGpu = v; savePrefs(); invalidate(1 << ROverlay); });
                y += S(40);
            } else if (vidFmt) y += S(78);
            if (A.exFormat == "mov" || A.exFormat == "webm") {
                toggle(ROverlay, {x, y, x + w, y + S(30)}, A.exFormat == "mov" ? L"Прозрачный фон (ProRes 4444)" : L"Прозрачный фон (VP9 с альфа-каналом)", A.exAlpha, [](bool v) { A.exAlpha = v; invalidate(0xFF); });
                y += S(44);
            }
            if (A.exFormat == "audio") {
                A.g.text({x, y, x + w, y + S(18)}, L"Формат звука", A.fSmall, C::text2); y += S(24);
                y += chips(ROverlay, x, y, w, {{"mp3", L"MP3"}, {"wav", L"WAV (без сжатия)"}, {"m4a", L"M4A (AAC)"}}, A.exAudioFmt, [](const std::string& v) { A.exAudioFmt = v; invalidate(1 << ROverlay); }, "exafmt") + S(26);
            } else {
                A.g.text({x, y, x + w, y + S(18)}, L"Разрешение", A.fSmall, C::text2); y += S(24);
                y += chips(ROverlay, x, y, w, {{"480", L"480p"}, {"720", L"720p"}, {"1080", L"1080p"}, {"1440", L"2K"}, {"2160", L"4K"}}, std::to_string(A.exRes), [](const std::string& v) { A.exRes = atoi(v.c_str()); invalidate(1 << ROverlay); }, "exres") + S(18);
                A.g.text({x, y, x + w, y + S(18)}, L"Качество", A.fSmall, C::text2); y += S(24);
                y += chips(ROverlay, x, y, w, {{"0", L"Быстро"}, {"1", L"Рекомендуемое"}, {"2", L"Максимальное"}}, std::to_string(A.exQuality), [](const std::string& v) { A.exQuality = atoi(v.c_str()); invalidate(1 << ROverlay); }, "exq") + S(26);
            }
            double d = A.proj.duration();
            A.g.text({x, y, x + w, y + S(34)}, L"Длительность: " + W(fmtTime(d)), A.fSmall, C::text3);
            button(ROverlay, {r.right - S(24) - S(170), y, r.right - S(24), y + S(36)}, L"Экспортировать", I::share, 1, [d] {
                if (d <= 0) { toast(L"Таймлайн пуст — добавьте медиа", true); return; }
                startExport();
            }, "exgo");
        }
    }
    drawRecording();
    // popup menu (aspect ratio)
    if (A.popup == 1 && !A.home) {
        addHit(ROverlay, A.rc[ROverlay], hid("popbg"), [](const MouseEv& e) { if (e.type == EvDown) { A.popup = 0; invalidate(0xFF); } });
        std::vector<std::pair<std::string, std::wstring>> items = {{"16:9", L"16:9   YouTube, горизонтальное"}, {"9:16", L"9:16   Shorts, TikTok, Reels"}, {"1:1", L"1:1    Instagram, квадрат"},
                                                                    {"4:5", L"4:5    Instagram, пост"}, {"4:3", L"4:3    Классика"}, {"3:4", L"3:4    Вертикальное"}};
        int iw = S(260), ih = S(34);
        RECT m{A.popupAnchor.right - iw, A.popupAnchor.top - (int)items.size() * ih - S(14), A.popupAnchor.right, A.popupAnchor.top - S(6)};
        A.g.round({m.left + S(2), m.top + S(4), m.right + S(2), m.bottom + S(4)}, (float)S(10), 0x000000, 0.4f);
        A.g.round(m, (float)S(10), C::panel3);
        A.g.round(m, (float)S(10), C::border, 1, (float)S(1));
        std::string cur = aspectName();
        for (size_t i = 0; i < items.size(); i++) {
            RECT ir{m.left + S(4), m.top + S(4) + (int)i * ih, m.right - S(4), m.top + S(4) + (int)(i + 1) * ih};
            size_t id = hid("pop" + items[i].first);
            if (hovered(id)) A.g.round(ir, (float)S(6), C::panel4);
            bool act = items[i].first == cur;
            A.g.text({ir.left + S(12), ir.top, ir.right - S(30), ir.bottom}, items[i].second, A.fUI, act ? C::accentHi : C::text);
            if (act) A.g.text({ir.right - S(30), ir.top, ir.right - S(8), ir.bottom}, L"", A.fIconS, C::accentHi, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            std::string v = items[i].first;
            addHit(ROverlay, ir, id, [v](const MouseEv& e) { if (e.type == EvUp) { A.popup = 0; setAspect(v); invalidate(0xFF); } });
        }
    }
    if ((A.popup == 2 || A.popup == 3) && !A.home) {
        addHit(ROverlay, A.rc[ROverlay], hid("popbg"), [](const MouseEv& e) { if (e.type == EvDown) { A.popup = 0; invalidate(0xFF); } });
        std::vector<std::pair<std::string, std::wstring>> items;
        std::string cur;
        if (A.popup == 2) {
            items = {{"0", L"Вписать в окно"}, {"0.25", L"25%"}, {"0.5", L"50%"}, {"1", L"100%  (пиксель в пиксель)"}, {"2", L"200%"}, {"4", L"400%"}};
            cur = A.pvZoom <= 0 ? "0" : fmtNum(A.pvZoom);
        } else {
            items = {{"", L"Без разметки"}, {"tiktok", L"TikTok"}, {"reels", L"Instagram Reels"}, {"shorts", L"YouTube Shorts"}, {"tv", L"Титры для ТВ (90% / 80%)"}};
            cur = A.safeZone;
        }
        int iw = S(250), ih = S(34);
        int mh = (int)items.size() * ih + S(8);
        bool down = A.popupAnchor.top < A.H / 2;
        RECT m{A.popupAnchor.right - iw, down ? A.popupAnchor.bottom + S(6) : A.popupAnchor.top - mh - S(6), A.popupAnchor.right, 0};
        m.bottom = m.top + mh;
        A.g.round({m.left + S(2), m.top + S(4), m.right + S(2), m.bottom + S(4)}, (float)S(10), 0x000000, 0.4f);
        A.g.round(m, (float)S(10), C::panel3);
        A.g.round(m, (float)S(10), C::border, 1, (float)S(1));
        int kind = A.popup;
        for (size_t i = 0; i < items.size(); i++) {
            RECT ir{m.left + S(4), m.top + S(4) + (int)i * ih, m.right - S(4), m.top + S(4) + (int)(i + 1) * ih};
            size_t id = hid("pp" + std::to_string(kind) + items[i].first);
            if (hovered(id)) A.g.round(ir, (float)S(6), C::panel4);
            bool act = items[i].first == cur;
            A.g.text({ir.left + S(12), ir.top, ir.right - S(30), ir.bottom}, items[i].second, A.fUI, act ? C::accentHi : C::text);
            if (act) A.g.text({ir.right - S(30), ir.top, ir.right - S(8), ir.bottom}, L"\uE73E", A.fIconS, C::accentHi, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            std::string v = items[i].first;
            addHit(ROverlay, ir, id, [v, kind](const MouseEv& e) {
                if (e.type != EvUp) return;
                A.popup = 0;
                if (kind == 2) { RECT a = previewArea(); zoomPreview(atof(v.c_str()), {(a.left + a.right) / 2, (a.top + a.bottom) / 2}); }
                else { A.safeZone = v; savePrefs(); }
                invalidate(0xFF);
            });
        }
    }
    // drag ghost for library items
    if (A.drag.mode == 5 && A.drag.moved && !A.dragLabel.empty()) {
        int tw = std::min(A.g.textW(A.dragLabel, A.fUI), S(220)) + S(24);
        RECT gr{A.mouse.x + S(14), A.mouse.y + S(10), A.mouse.x + S(14) + tw, A.mouse.y + S(40)};
        A.g.round(gr, (float)S(8), C::accent, 0.95f);
        A.g.text(gr, A.dragLabel, A.fUI, C::accentText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    // tooltip
    if (A.tipShow && !A.tipText.empty()) {
        int maxW = S(320);
        RECT tr{0, 0, maxW, 0};
        SelectObject(A.g.dc, A.fSmall);
        DrawTextW(A.g.dc, A.tipText.c_str(), (int)A.tipText.size(), &tr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        int w = tr.right + S(20), h = tr.bottom + S(12);
        int x = std::min((int)A.tipPos.x + S(12), A.W - w - S(6)), y = (int)A.tipPos.y + S(22);
        if (y + h > A.H - S(4)) y = A.tipPos.y - h - S(8);
        RECT r{x, y, x + w, y + h};
        A.tipRect = r;
        A.g.round(r, (float)S(6), 0x050506, 0.96f);
        A.g.round(r, (float)S(6), C::border, 1, (float)S(1));
        A.g.text({r.left + S(10), r.top + S(6), r.right - S(10), r.bottom - S(6)}, A.tipText, A.fSmall, C::text, DT_WORDBREAK);
    }
}

// ======================= window =======================
static void makeFonts() {
    auto mk = [](int px, int weight, const wchar_t* face) {
        return CreateFontW(-S((float)px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
    };
    for (HFONT f : {A.fUI, A.fUIb, A.fSmall, A.fTiny, A.fMicro, A.fSym, A.fTitle, A.fHuge, A.fIcon, A.fIconS, A.fIconL, A.fIconXL, A.fMono, A.fEdit}) if (f) DeleteObject(f);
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
    A.fTiny = mk(11, FW_NORMAL, L"Segoe UI");
    A.fMicro = mk(10, FW_NORMAL, L"Segoe UI");
    A.fHuge = mk(26, FW_BOLD, L"Segoe UI");
    A.fIconXL = mk(30, FW_NORMAL, iconFace.c_str());
    A.fTitle = mk(17, FW_BOLD, L"Segoe UI");
    A.fIcon = mk(15, FW_NORMAL, iconFace.c_str());
    A.fIconS = mk(12, FW_NORMAL, iconFace.c_str());
    A.fIconL = mk(20, FW_NORMAL, iconFace.c_str());
    A.fMono = mk(14, FW_SEMIBOLD, L"Consolas");
    A.fSym = mk(26, FW_NORMAL, L"Segoe UI Symbol");
    A.fEdit = mk(14, FW_NORMAL, L"Segoe UI");
    if (A.edit) SendMessageW(A.edit, WM_SETFONT, (WPARAM)A.fEdit, TRUE);
}

extern double gTlT[6];
static void paint(HDC hdc) {
    A.g.resize(A.W, A.H);
    layout();
    unsigned d = A.dirty;
    if (A.exportPanel || A.exporting || A.exDone || A.subPanel || A.trkRunning || A.recState) d = 0xFF;  // dimmed overlays cover every region
    if (A.popup || A.tipShow || (A.drag.mode == 5 && A.drag.moved)) d |= 1u << ROverlay;  // floating layers stay on top
    if (A.home) {  // start screen covers the editor
        d = 1u << ROverlay;
        for (int r = 0; r < ROverlay; r++) A.hits[r].clear();
    }
    A.g.reset();
    double regMs[RCount] = {0};
    typedef void (*DrawFn)();
    DrawFn fns[RCount] = {drawTop, drawLeft, drawRight, drawCenter, drawTimeline, drawOverlay};
    for (int r = 0; r < RCount; r++) {
        if (!(d & (1u << r))) continue;
        A.hits[r].clear();
        if (r != ROverlay && IsRectEmpty(&A.rc[r])) continue;
        A.g.reset();
        if (r != ROverlay) A.g.push(A.rc[r]);
        double pt0 = nowSec();
        fns[r]();
        GdiFlush();
        regMs[r] = (nowSec() - pt0) * 1000;
        A.g.reset();
    }
    A.dirty = 0;
    A.modalPrev = A.exportPanel || A.exporting || A.exDone || A.subPanel;
    if (nowSec() - A.twPrune > 10) {  // forget widgets not drawn for a while
        A.twPrune = nowSec();
        for (auto it = A.tw.begin(); it != A.tw.end();) { if (A.twPrune - it->second.t > 10) it = A.tw.erase(it); else ++it; }
    }
    GdiFlush();
    double bt0 = nowSec();
    RECT u{0, 0, 0, 0};
    if (d & (1u << ROverlay)) u = {0, 0, A.W, A.H};
    else for (int r = 0; r < ROverlay; r++) if (d & (1u << r)) UnionRect(&u, &u, &A.rc[r]);
    if (!IsRectEmpty(&u)) BitBlt(hdc, u.left, u.top, u.right - u.left, u.bottom - u.top, A.g.dc, u.left, u.top, SRCCOPY);
    // debug: one hover id on two different places = hovering one widget lights up the other too
    static const bool dbgHits = getenv("VEDIT_DEBUG_HITS") != nullptr;
    if (dbgHits) {
        static FILE* hf = _wfopen((widen(tempDir()) + L"\\vedit_hits.log").c_str(), L"w");
        static std::set<std::string> seen;
        std::map<size_t, std::pair<int, RECT>> first;
        for (int r = 0; r < RCount; r++) for (auto& hh : A.hits[r]) {
            auto it = first.find(hh.id);
            if (it == first.end()) { first[hh.id] = {r, hh.r}; continue; }
            const RECT& a = it->second.second;
            if (EqualRect(&a, &hh.r)) continue;
            char b[512];
            snprintf(b, sizeof b, "dup id %zx: region %d [%ld,%ld,%ld,%ld] and region %d [%ld,%ld,%ld,%ld] tip='%s' | left=%d right=%s sel=%s",
                     hh.id, it->second.first, a.left, a.top, a.right, a.bottom, r, hh.r.left, hh.r.top, hh.r.right, hh.r.bottom,
                     narrow(hh.tip).c_str(), A.leftTab, A.rightTab.c_str(), A.selId.c_str());
            std::string key = std::to_string(hh.id) + A.rightTab + std::to_string(A.leftTab);
            if (hf && seen.insert(key).second) { fprintf(hf, "%s\n", b); fflush(hf); }
        }
    }
    static const bool dbg = getenv("VEDIT_DEBUG_PAINT") != nullptr;
    if (dbg) {
        static FILE* lf = _wfopen((widen(tempDir()) + L"\\vedit_paint.log").c_str(), L"w");
        if (lf) { fprintf(lf, "%.3f mask=%02x top=%.1f left=%.1f right=%.1f center=%.1f tl=%.1f ov=%.1f blit=%.1f | tb=%.1f ruler=%.1f rows=%.1f media=%.1f rest=%.1f\n", nowSec(), d, regMs[0], regMs[1], regMs[2], regMs[3], regMs[4], regMs[5], (nowSec() - bt0) * 1000, gTlT[0], gTlT[1], gTlT[2], gTlT[3], gTlT[4]); fflush(lf); }
    }
}

static const Hit* hitAt(int x, int y) {
    bool modal = A.home || A.popup || A.exportPanel || A.exporting || A.exDone || A.subPanel || A.trkRunning;
    auto& ov = A.hits[ROverlay];
    for (auto it = ov.rbegin(); it != ov.rend(); ++it) if (inRect(it->r, x, y)) return &*it;
    if (modal) return nullptr;
    int order[] = {RTop, RLeft, RRight, RCenter, RTimeline};
    for (int r : order) {
        auto& v = A.hits[r];
        for (auto it = v.rbegin(); it != v.rend(); ++it) if (inRect(it->r, x, y)) return &*it;
    }
    return nullptr;
}
static Region regionAt(int x, int y) {
    for (int r = 0; r < ROverlay; r++) if (inRect(A.rc[r], x, y)) return (Region)r;
    return RTop;
}

static void onKey(WPARAM vk) {
    if (A.recState) { if (vk == VK_SPACE || vk == VK_ESCAPE || vk == VK_RETURN) recStop(); return; }
    bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
    double fr = 1.0 / A.proj.settings.fps;
    if (A.exportPanel && vk == VK_ESCAPE && !A.exporting) { A.exportPanel = false; A.exDone = false; invalidate(0xFF); return; }
    if (A.popup && vk == VK_ESCAPE) { A.popup = 0; invalidate(0xFF); return; }
    if (vk == VK_F11 && !A.home) { setFullPreview(!A.fullPreview); return; }
    if (A.fullPreview && vk == VK_ESCAPE) { setFullPreview(false); return; }
    if (A.trkSelect && vk == VK_ESCAPE) { A.trkSelect = false; A.trkDragging = false; invalidate(0xFF); return; }
    if (A.trkRunning) { if (vk == VK_ESCAPE) A.trkCancel = true; return; }
    if (A.subPanel) { if (vk == VK_ESCAPE && !A.subRunning) { A.subPanel = false; A.subDone = false; invalidate(0xFF); } return; }
    if (A.home) {
        if (ctrl && vk == 'N') { A.home = false; newProject(); invalidate(0xFF); }
        if (ctrl && vk == 'O') openDialog();
        return;
    }
    switch (vk) {
        case VK_SPACE: togglePlay(); break;
        case 'S': if (ctrl) { saveNow(); toast(L"Сохранено"); } else splitAtPlayhead(); break;
        case 'B': if (ctrl) splitAtPlayhead(); break;
        case VK_DELETE: case VK_BACK: deleteSelected(shift); break;
        case 'Z': if (ctrl) { if (shift) doRedo(); else doUndo(); } break;
        case 'Y': if (ctrl) doRedo(); break;
        case 'D': if (ctrl) duplicateSelected(); break;
        case 'C': if (ctrl) copySelected(); break;
        case 'V': if (ctrl) pasteClipboard(); break;
        case 'G': if (ctrl) groupSelected(!shift); break;
        case 'M': if (!ctrl) toggleMarker(); break;
        case 'F': if (!ctrl) freezeAtPlayhead(); break;
        case '0': if (ctrl) { A.pvZoom = 0; invalidate(1 << RCenter); } break;
        case 'A': if (ctrl) { A.multi.clear(); for (auto& t : A.proj.tracks) for (auto& x : t.clips) A.multi.insert(x.id); invalidate(0xFF); } break;
        case 'I': if (ctrl) importDialog(); break;
        case 'O': if (ctrl) openDialog(); break;
        case 'N': if (ctrl) { stopPlayback(); newProject(); } break;
        case 'E': if (ctrl) { A.exportPanel = true; invalidate(0xFF); } break;
        case 'T': if (ctrl) addTextPreset(0); break;
        case VK_LEFT: seek(A.playhead - (shift ? 1 : fr)); break;
        case VK_RIGHT: seek(A.playhead + (shift ? 1 : fr)); break;
        case VK_HOME: seek(0); break;
        case VK_END: seek(A.proj.duration()); break;
        case VK_ESCAPE: A.selId.clear(); A.multi.clear(); invalidate(0xFF); break;
        case VK_OEM_PLUS: case VK_ADD: if (ctrl) { RECT a = previewArea(); zoomPreview((A.pvZoom > 0 ? A.pvZoom : fitZoom()) * 1.25, {(a.left + a.right) / 2, (a.top + a.bottom) / 2}); } else { A.pxPerSec = std::min(1200.0, A.pxPerSec * 1.4); invalidate(1 << RTimeline); } break;
        case VK_OEM_MINUS: case VK_SUBTRACT: if (ctrl) { RECT a = previewArea(); zoomPreview((A.pvZoom > 0 ? A.pvZoom : fitZoom()) * 0.8, {(a.left + a.right) / 2, (a.top + a.bottom) / 2}); } else { A.pxPerSec = std::max(2.0, A.pxPerSec / 1.4); invalidate(1 << RTimeline); } break;
    }
}

static void checkExternalChange() {
    if (A.proj.path.empty()) return;
    int64_t mt = fileMTime(A.proj.path);
    if (!mt || mt == A.savedMTime) return;
    if (A.drag.mode || A.active || A.trkRunning || A.subRunning) return;  // don't fight with a drag / slider / job
    Project p; std::string err;
    if (!p.load(A.proj.path, err)) { A.savedMTime = mt; toast(L"Внешнее изменение с ошибкой: " + W(err), true); return; }
    A.savedMTime = mt;
    std::string j = p.toJson().dump(0);
    if (j == A.committed) return;
    A.undo.push_back(A.committed);
    A.redo.clear();
    A.proj = std::move(p);
    A.committed = j;
    pruneSelection();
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
            if (w == 9) {  // UI animations: repaint what is still moving
                unsigned m = A.animMask; A.animMask = 0;
                if (!m) { KillTimer(h, 9); A.animTimer = false; } else invalidate(m);
                return 0;
            }
            if (w == 1) checkExternalChange();
            if (w == 8) {  // recording: countdown, timer and level meter
                if (A.recState == 1 && nowSec() >= A.recCountEnd) recGo();
                if (A.recState == 2 && A.playing) {
                    double dur = getSnap()->tl.duration;
                    if (clockNow() >= dur - 0.05) { A.playhead = clockNow(); }  // keep recording after the end; the video just stops
                }
                invalidate(0xFF);
                return 0;
            }
            if (w == 3 && nowSec() >= A.toast.until) { KillTimer(h, 3); A.toast.text.clear(); invalidate(1 << RCenter); }
            if (w == 7) { KillTimer(h, 7); invalidate((A.playing ? 0 : 1 << RTimeline) | (1 << RLeft)); return 0; }  // library cards show thumbnails too
            if (w == 6) {  // smooth panel scrolling
                bool a1 = stepPanel(A.leftScroll, A.leftTarget), a2 = stepPanel(A.propScroll, A.propTarget), a3 = stepPanel(A.scrollY, A.tlYTarget);
                invalidate((a1 ? 1 << RLeft : 0) | (a2 ? 1 << RRight : 0) | (a3 ? 1 << RTimeline : 0));
                if (!a1 && !a2 && !a3) KillTimer(h, 6);
                return 0;
            }
            if (w == 5) {
                bool dragging = A.active && (A.drag.mode == 1 || A.drag.mode == 2 || A.drag.mode == 3 || A.drag.mode == 4 || A.drag.mode == 8);
                if (!dragging) { KillTimer(h, 5); return 0; }
                RECT b = tlBody();
                int mx = A.mouse.x, edge = S(24);
                double dx = mx > b.right - edge ? mx - (b.right - edge) : mx < b.left + edge ? mx - (b.left + edge) : 0;
                if (dx != 0 && !(dx < 0 && A.scrollT <= 0)) {
                    dx = std::clamp(dx, (double)-S(80), (double)S(80));
                    A.scrollT = std::max(0.0, A.scrollT + dx * 0.6 / A.pxPerSec);
                    auto fn = A.active;
                    fn({EvDrag, A.mouse.x, A.mouse.y, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0});
                    invalidate(1 << RTimeline);
                }
                return 0;
            }
            if (w == 4) { KillTimer(h, 4); if (!A.tipText.empty() && !A.active) { A.tipShow = true; A.tipPos = A.mouse; invalidate(1 << ROverlay); } }
            return 0;
        case WM_APP + 1: {
            {
                std::lock_guard<std::mutex> lk(A.fmx);
                if (!A.hasPending) return 0;
                std::swap(A.shown, A.pending);
                A.boxes = A.pendingBoxes;
                if (A.prW > 0 && A.shown.w > 0 && A.prW != A.shown.w) {
                    double k = (double)A.prW / A.shown.w;
                    for (auto& [bid, b] : A.boxes) { b.cx *= k; b.cy *= k; b.w *= k; b.h *= k; }
                }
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
        case WM_APP + 3: SetTimer(h, 7, 80, nullptr); return 0;  // thumbnails arrive in bursts: repaint at most every 80 ms
        case WM_APP + 6:  // proxy progress / done
            if (w == 1) { requestRender(); }
            invalidate(1 << RTop);
            return 0;
        case WM_APP + 10: {  // loudness measured
            A.loudBusy = false;
            std::lock_guard<std::mutex> lk(A.loudMx);
            if (!w) { toast(A.loudMsg == "all clips are silent" ? L"В клипах нет звука" : A.loudMsg.find("silent") != std::string::npos ? L"Клип беззвучный" : W(A.loudMsg), true); invalidate(1 << RRight); return 0; }
            int n = 0;
            for (auto& [cid, g] : A.loudRes) if (Clip* c = A.proj.findClip(cid)) { c->gainDb = g; n++; }
            commit();
            toast(n == 1 ? L"Громкость выровнена (−14 LUFS, как в YouTube/TikTok)" : L"Выровнено клипов: " + std::to_wstring(n));
            return 0;
        }
        case WM_APP + 9:  // music beats analysed: rebuild the timeline with them
            changed(0xFF);
            return 0;
        case WM_APP + 8: {  // folder picked (from the STA dialog thread)
            std::unique_ptr<std::string> path((std::string*)l);
            if (A.home) { A.home = false; newProject(); }
            importFiles(expandFolders({*path}));
            invalidate(0xFF);
            return 0;
        }
        case WM_APP + 7: {  // project opened: convert undecodable media, queue proxies
            if (A.home || A.trkRunning) return 0;
            auto files = projectMedia();
            withPlayable(files, [files] { A.rReset = true; requestRender(); queueProxies(files); invalidate(0xFF); });
            return 0;
        }
        case WM_APP + 5:
            if (w == 1) {
                if (A.trkThread.joinable()) A.trkThread.join();
                std::string err; { std::lock_guard<std::mutex> lk(A.trkMx); err = A.trkError; }
                if (A.jobDone) {
                    auto fn = std::move(A.jobDone); A.jobDone = nullptr;
                    fn();
                    if (!err.empty()) toast(W(err), err != "Отменено");
                } else if (A.trkInstall) {
                    A.trkInstall = false;
                    toast(A.trkOk ? L"Трекер установлен. Теперь нажмите «Обвести объект»" : L"Установка не удалась: " + W(err), !A.trkOk);
                } else if (A.trkOk && A.trkResult) {
                    std::string path = A.proj.path, dir = A.proj.dir;
                    A.proj = *A.trkResult; A.proj.path = path; A.proj.dir = dir;
                    A.trkResult.reset();
                    bool wasTrack = !A.trkResultId.empty();
                    if (wasTrack) A.rightTab = "track";
                    commit();
                    toast(wasTrack ? L"Объект отслежен. Включите «Камера следит» или «Приклеить текст»" : L"Готово");
                } else if (!err.empty()) toast(W(err), err != "Отменено");
            }
            invalidate(0xFF);
            return 0;
        case WM_APP + 4:
            if (w == 1) {
                if (A.subThread.joinable()) A.subThread.join();
                if (A.subInstall) {
                    A.subSetup = findWhisper();
                    A.subInstall = false;
                    if (!A.subOk) toast(L"Загрузка не удалась: " + W(A.subError), true);
                } else if (A.subOk && A.subResult) {
                    std::string path = A.proj.path, dir = A.proj.dir;
                    A.proj = *A.subResult; A.proj.path = path; A.proj.dir = dir;
                    A.subResult.reset();
                    A.selId.clear();
                    commit();
                    A.subPanel = false;
                    toast(L"Готово: " + std::to_wstring(A.subCount) + L" субтитров. Стиль можно поменять справа, выделив любой из них");
                }
            }
            invalidate(0xFF);
            return 0;
        case WM_APP + 2:
            invalidate(1 << ROverlay);
            if (w == 1) { if (A.exThread.joinable()) A.exThread.join(); A.exDone = true; A.exporting = false; invalidate(0xFF); }
            return 0;
        case WM_MBUTTONDOWN: {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            if (!A.home && A.pvZoom > 0 && inRect(previewArea(), x, y)) {
                A.panning = true; A.panStart = {x, y}; A.panOX = A.panX; A.panOY = A.panY;
                SetCapture(h);
                SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
            }
            return 0;
        }
        case WM_MBUTTONUP:
            if (A.panning) { A.panning = false; ReleaseCapture(); }
            return 0;
        case WM_MOUSEMOVE: {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            A.mouse = {x, y};
            if (A.panning) { A.panX = A.panOX + (x - A.panStart.x); A.panY = A.panOY + (y - A.panStart.y); invalidate(1 << RCenter); return 0; }
            if (A.active) { A.active({EvDrag, x, y, (w & MK_CONTROL) != 0, (w & MK_SHIFT) != 0}); return 0; }
            const Hit* ht = hitAt(x, y);
            size_t id = ht ? ht->id : 0;
            HCURSOR cur = ht && ht->cur ? ht->cur : LoadCursor(nullptr, IDC_ARROW);
            // trim cursor on clip edges
            if (!A.home && !A.popup && inRect(tlBody(), x, y)) {
                for (auto& r : tlRows()) if (y >= r.y && y < r.y + r.h)
                    for (auto& c : A.proj.tracks[r.track].clips) {
                        int x0 = tToX(c.start), x1 = tToX(c.end());
                        if (x1 - x0 > S(21) && (std::abs(x - x0) <= S(7) || std::abs(x - x1) <= S(7))) cur = LoadCursor(nullptr, IDC_SIZEWE);
                    }
            }
            SetCursor(cur);
            if (id != A.hoverId) {
                auto regOf = [](size_t hidv) -> unsigned {
                    if (!hidv) return 0;
                    for (int r = 0; r < RCount; r++) for (auto& hh : A.hits[r]) if (hh.id == hidv) return 1u << r;
                    return 0;
                };
                unsigned mask = regOf(A.hoverId) | regOf(id);
                A.hoverId = id;
                if (A.tipShow) { A.tipShow = false; mask |= regionsUnder(A.tipRect); }  // repaint what the tooltip covered
                A.tipText = ht ? ht->tip : L"";
                if (!A.tipText.empty()) SetTimer(h, 4, 550, nullptr); else KillTimer(h, 4);
                if (A.popup || A.home || A.exportPanel || A.exDone || A.subPanel) mask = 0xFF;
                invalidate(mask);
            } else if (A.tipShow && (std::abs(x - A.tipPos.x) > S(30) || std::abs(y - A.tipPos.y) > S(30))) { A.tipShow = false; invalidate(regionsUnder(A.tipRect)); }
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0}; TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE: KillTimer(h, 4); if (A.hoverId || A.tipShow) { A.hoverId = 0; A.tipShow = false; invalidate(0xFF); } return 0;  // rare: full repaint is fine
        case WM_SETCURSOR: if (LOWORD(l) == HTCLIENT) return TRUE; break;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            if (GetFocus() != h) SetFocus(h);
            if (A.tipShow) { A.tipShow = false; invalidate(regionsUnder(A.tipRect)); }
            KillTimer(h, 4);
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
            if (r == RCenter && !A.home) {
                RECT area = previewArea();
                if (inRect(area, p.x, p.y)) {
                    if (ctrl) {
                        double z = (A.pvZoom > 0 ? A.pvZoom : fitZoom()) * (dz > 0 ? 1.25 : 0.8);
                        zoomPreview(z, p);
                    } else if (A.pvZoom > 0) {
                        if (shift) A.panX += dz / 2.0; else A.panY += dz / 2.0;
                        invalidate(1 << RCenter);
                    }
                    return 0;
                }
            }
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
                    else { A.tlYTarget = std::clamp(A.tlYTarget - dz * 0.6, 0.0, (double)maxY); SetTimer(h, 6, 15, nullptr); }
                }
                invalidate(1 << RTimeline);
            } else if (r == RRight) {
                wheelPanel(A.propScroll, A.propTarget, A.propContentH, A.propViewH, dz);
            } else if (r == RLeft) {
                wheelPanel(A.leftScroll, A.leftTarget, A.leftContentH, A.leftViewH, dz);
            }
            return 0;
        }
        case WM_KEYDOWN: onKey(w); return 0;
        case WM_DROPFILES: {
            HDROP d = (HDROP)w;
            POINT p; DragQueryPoint(d, &p);
            UINT n = DragQueryFileW(d, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::string> files;
            for (UINT i = 0; i < n; i++) {
                UINT len = DragQueryFileW(d, i, nullptr, 0);
                std::wstring f(len + 1, 0);
                DragQueryFileW(d, i, f.data(), len + 1); f.resize(len);
                files.push_back(narrow(f));
            }
            DragFinish(d);
            if (!(files.size() == 1 && extLower(files[0]) == "json")) files = expandFolders(files);
            if (files.empty()) { toast(L"Там нет видео, фото или звука", true); return 0; }
            if (files.size() == 1 && extLower(files[0]) == "json") { stopPlayback(); loadProject(files[0], false); A.home = false; invalidate(0xFF); return 0; }
            if (A.home) { A.home = false; newProject(); p = {-1, -1}; }
            bool onTl = inRect(A.rc[RTimeline], p.x, p.y);
            double t0 = onTl ? std::max(0.0, xToT(p.x)) : -1;
            withPlayable(files, [files, t0] {
                double t = t0;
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
                queueProxies(files);
            });
            return 0;
        }
        case WM_CLOSE:
            if (A.exporting) { A.exCancel = true; }
            DestroyWindow(h);
            return 0;
        case WM_DESTROY:
            A.pxQuit = true;
            if (A.pxThread.joinable()) A.pxThread.detach();  // ffmpeg stops when its progress pipe closes
            stopPlayback();
            saveNow();
            { std::lock_guard<std::mutex> lk(A.rmx); A.rQuit = true; }
            A.rcv.notify_all();
            if (A.rthread.joinable()) A.rthread.join();
            A.subCancel = true;
            if (A.subThread.joinable()) A.subThread.join();
            A.trkCancel = true;
            if (A.trkThread.joinable()) A.trkThread.join();
            MC.stop();
            if (A.exThread.joinable()) A.exThread.join();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    mediaInit();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);  // responsive UI even when other apps load the CPU
    loadPrefs();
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
        A.home = true;
        refreshRecent();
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
    std::thread([] {  // detect GPU encoders for the export panel (cached after the first run)
        std::map<std::string, std::string> m;
        for (const char* c : {"h264", "hevc", "av1"}) m[c] = hwEncoder(c);
        { std::lock_guard<std::mutex> lk(A.hwMx); A.hwEnc = m; A.hwKnown = true; }
        PostMessageW(A.hwnd, WM_APP + 6, 0, 0);
    }).detach();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
