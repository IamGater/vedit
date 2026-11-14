#include "media.hpp"
#include "util.hpp"
#include "project.hpp"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <initguid.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mutex>
#include <map>
#include <algorithm>
#include <cmath>
#include <atomic>

namespace ve {

template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** operator&() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; }
    operator T*() const { return p; }
    T* detach() { T* x = p; p = nullptr; return x; }
};

void mediaInit() {
    thread_local bool done = false;
    if (done) return;
    done = true;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    static std::once_flag once;
    std::call_once(once, [] { MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET); });
}

static IWICImagingFactory* wic() {
    thread_local IWICImagingFactory* f = nullptr;
    if (!f) { mediaInit(); CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)); }
    return f;
}

static HRESULT createReader(const std::string& path, bool videoProcessing, IMFSourceReader** out) {
    mediaInit();
    Com<IMFAttributes> attr;
    MFCreateAttributes(&attr, 3);
    if (videoProcessing) attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
    attr->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
    // NOTE: MF_LOW_LATENCY / AVLowLatencyMode must stay off: with B-frames they make the H.264 decoder
    // emit frames with wrong timestamps (verified: 3-frame offsets).
    return MFCreateSourceReaderFromURL(widen(path).c_str(), attr, out);
}

// ---------------- derived media cache ----------------
static std::string cacheKey(const std::string& src) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    GetFileAttributesExW(widen(src).c_str(), GetFileExInfoStandard, &d);
    std::wstring full = widen(absPath(src));
    CharLowerBuffW(full.data(), (DWORD)full.size());
    char b[160];
    snprintf(b, sizeof b, "|%lu|%lu|%lu|%lu", d.nFileSizeHigh, d.nFileSizeLow, d.ftLastWriteTime.dwHighDateTime, d.ftLastWriteTime.dwLowDateTime);
    char h[24];
    snprintf(h, sizeof h, "%016llx", (unsigned long long)hash64(narrow(full) + b));
    return h;
}
static std::string cacheDir() {
    std::string d = appDataDir() + "\\cache";
    CreateDirectoryW(widen(d).c_str(), nullptr);
    return d;
}
std::string compatPath(const std::string& src) { return cacheDir() + "\\" + cacheKey(src) + "_full.mp4"; }
std::string proxyPath(const std::string& src) { return cacheDir() + "\\" + cacheKey(src) + "_proxy.mp4"; }
std::string derivedPath(const std::string& src, const std::string& suffix) { return cacheDir() + "\\" + cacheKey(src) + suffix; }
static std::atomic<bool> gProxies{true};
void setProxiesEnabled(bool on) { gProxies = on; }
bool proxiesEnabled() { return gProxies; }
static std::string existingCompat(const std::string& path) {
    if (guessTypeFromPath(path) == ClipType::Image) return {};
    std::string c = compatPath(path);
    return fileExists(c) ? c : std::string();
}

// ---------------- probe ----------------
static MediaInfo probeRaw(const std::string& path);
MediaInfo probeMedia(const std::string& path) {
    MediaInfo mi = probeRaw(path);
    if (!mi.ok && fileExists(path)) {
        std::string c = existingCompat(path);
        if (!c.empty()) { MediaInfo m2 = probeRaw(c); if (m2.ok) return m2; }
    }
    return mi;
}
bool needsCompat(const std::string& path) {
    if (!fileExists(path) || guessTypeFromPath(path) == ClipType::Image) return false;
    if (!existingCompat(path).empty()) return false;
    static std::mutex mtx;
    static std::map<std::string, std::pair<int64_t, bool>> cache;
    int64_t mt = fileMTime(path);
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = cache.find(path);
        if (it != cache.end() && it->second.first == mt) return it->second.second;
    }
    // the verdict is also kept on disk (key = path+size+mtime): CLI runs are separate processes
    std::string mark = cacheDir() + "\\" + cacheKey(path) + ".chk";
    std::string s;
    bool bad;
    if (readFile(mark, s) && !s.empty()) bad = s[0] == '1';
    else {
        MediaInfo mi = probeRaw(path);
        bad = !mi.ok;
        if (!bad && mi.hasVideo) { VideoDecoder vd; bad = !vd.open(path, 64, 64, 1) || !vd.frameAt(0); }
        else if (!bad && mi.hasAudio) { AudioDecoder ad; bad = !ad.open(path); }
        writeFileAtomic(mark, bad ? "1" : "0");
    }
    std::lock_guard<std::mutex> lk(mtx);
    cache[path] = {mt, bad};
    return bad;
}
static MediaInfo probeRaw(const std::string& path) {
    // The UI asks for every clip on every repaint: re-checking the file on disk each time (a syscall, slow on
    // external/HDD drives) made the timeline crawl, so a cached answer is trusted for 2 seconds.
    struct Entry { int64_t mt; MediaInfo mi; double checked; };
    static std::mutex mtx;
    static std::map<std::string, Entry> cache;
    double now = nowSec();
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = cache.find(path);
        if (it != cache.end() && now - it->second.checked < 2.0) return it->second.mi;
    }
    int64_t mt = fileMTime(path);
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = cache.find(path);
        if (it != cache.end() && it->second.mt == mt) { it->second.checked = now; return it->second.mi; }
    }
    MediaInfo mi;
    if (!mt) { mi.error = "file not found"; return mi; }
    if (guessTypeFromPath(path) == ClipType::Image) {
        Frame f; int w = 0, h = 0;
        if (loadImage(path, 1, 1, f, &w, &h)) { mi.ok = true; mi.isImage = true; mi.hasVideo = true; mi.width = w; mi.height = h; mi.duration = 0; }
        else mi.error = "WIC cannot decode image";
    } else {
        Com<IMFSourceReader> r;
        HRESULT hr = createReader(path, false, &r);
        if (FAILED(hr)) { char b[64]; snprintf(b, sizeof b, "Media Foundation cannot open (hr=0x%08lx)", (unsigned long)hr); mi.error = b; }
        else {
            PROPVARIANT v; PropVariantInit(&v);
            if (SUCCEEDED(r->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &v))) {
                mi.duration = (double)v.uhVal.QuadPart / 1e7; PropVariantClear(&v);
            }
            Com<IMFMediaType> vt;
            if (SUCCEEDED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &vt))) {
                UINT32 w = 0, h = 0, n = 0, dn = 1;
                MFGetAttributeSize(vt, MF_MT_FRAME_SIZE, &w, &h);
                MFVideoArea ap;
                if (SUCCEEDED(vt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&ap, sizeof ap, nullptr))) { w = ap.Area.cx; h = ap.Area.cy; }
                MFGetAttributeRatio(vt, MF_MT_FRAME_RATE, &n, &dn);
                mi.hasVideo = w > 0; mi.width = (int)w; mi.height = (int)h; mi.fps = dn ? (double)n / dn : 0;
                std::string ext = extLower(path);
                if (mi.hasVideo && ext != "mp4" && ext != "mov" && ext != "m4v") {
                    // MKV/WebM sources report MF_MT_FRAME_RATE unreliably (e.g. 15 for 30 fps): measure it from the
                    // timestamps of the first compressed packets (no decoding needed)
                    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
                    r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
                    std::vector<double> ts;
                    for (int k = 0; k < 140 && ts.size() < 130; k++) {
                        DWORD idx, flags = 0; LONGLONG t = 0; Com<IMFSample> s;
                        if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &t, &s)) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                        if (s) ts.push_back(t / 1e7);
                    }
                    std::sort(ts.begin(), ts.end());
                    ts.erase(std::unique(ts.begin(), ts.end(), [](double x, double y) { return y - x < 1e-4; }), ts.end());
                    // packets come in decode order (B-frames): the newest pts may still have holes below them,
                    // so use the lower, contiguous part of the sorted stamps; a long span beats ms-rounded stamps
                    if (ts.size() > 20) ts.resize(ts.size() * 3 / 4);
                    if (ts.size() >= 4 && ts.back() > ts.front()) {
                        double f = (ts.size() - 1) / (ts.back() - ts.front());
                        double best = 0, bestErr = 0.006;
                        for (double sr : {23.976, 24.0, 25.0, 29.97, 30.0, 48.0, 50.0, 59.94, 60.0, 90.0, 100.0, 119.88, 120.0, 144.0})
                            if (std::fabs(f - sr) / sr < bestErr) { bestErr = std::fabs(f - sr) / sr; best = sr; }
                        if (best > 0) f = best;
                        if (f > 1 && f < 300 && std::fabs(f - mi.fps) > mi.fps * 0.001) mi.fps = f;
                    }
                }
            }
            Com<IMFMediaType> at;
            if (SUCCEEDED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &at))) {
                mi.hasAudio = true;
                mi.sampleRate = (int)MFGetAttributeUINT32(at, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
                mi.channels = (int)MFGetAttributeUINT32(at, MF_MT_AUDIO_NUM_CHANNELS, 0);
            }
            mi.ok = mi.hasVideo || mi.hasAudio;
            if (!mi.ok) mi.error = "no audio/video streams";
        }
    }
    std::lock_guard<std::mutex> lk(mtx);
    cache[path] = {mt, mi, now};
    return mi;
}

// ---------------- video ----------------
struct VideoDecoder::Impl {
    Com<IMFSourceReader> r;
    bool nv12 = false;
    int w = 0, h = 0; LONG stride = 0;  // RGB32 path: output size; NV12 path: coded frame size
    int vx = 0, vy = 0, vw = 0, vh = 0;  // NV12 visible area
    int ow = 0, oh = 0;                  // NV12 output size (downscaled)
    bool bt709 = true, fullRange = false;
    double fps = 30;
    double t0 = 0;  // first sample timestamp (MF ignores MP4 edit lists, so B-frame delay shows up here)
};

VideoDecoder::~VideoDecoder() { delete d; }

static void readOutputFormat(IMFSourceReader* r, VideoDecoder::Impl* d) {
    Com<IMFMediaType> cur;
    if (FAILED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) return;
    UINT32 uw = 0, uh = 0;
    MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &uw, &uh);
    d->w = (int)uw; d->h = (int)uh;
    UINT32 s = 0;
    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &s))) d->stride = (LONG)s;
    else d->stride = d->nv12 ? (LONG)uw : (LONG)uw * 4;
    if (d->nv12) {
        MFVideoArea ap;
        d->vx = 0; d->vy = 0; d->vw = d->w; d->vh = d->h;
        if (SUCCEEDED(cur->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&ap, sizeof ap, nullptr)) && ap.Area.cx > 0) {
            d->vx = ap.OffsetX.value; d->vy = ap.OffsetY.value; d->vw = ap.Area.cx; d->vh = ap.Area.cy;
        }
        UINT32 m = MFGetAttributeUINT32(cur, MF_MT_YUV_MATRIX, 0);
        d->bt709 = m == MFVideoTransferMatrix_BT709 || (m == 0 && d->vh >= 720);
        d->fullRange = MFGetAttributeUINT32(cur, MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235) == MFNominalRange_0_255;
    }
}

// Hint the decoder towards low latency / fewer worker threads (best effort; some decoders ignore it).
static void tuneDecoder(IMFSourceReader* r, int threads) {
    Com<IMFSourceReaderEx> rx;
    if (FAILED(r->QueryInterface(IID_PPV_ARGS(&rx)))) return;
    for (DWORD i = 0;; i++) {
        GUID cat; Com<IMFTransform> t;
        if (FAILED(rx->GetTransformForStream((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &cat, &t))) break;
        if (cat != MFT_CATEGORY_VIDEO_DECODER) continue;
        Com<IMFAttributes> ta;
        if (SUCCEEDED(t->GetAttributes(&ta))) {
            if (threads > 0) ta->SetUINT32(CODECAPI_AVDecNumWorkerThreads, (UINT32)threads);

        }
    }
}

bool VideoDecoder::open(const std::string& path, int maxW, int maxH, int threads, bool allowProxy) {
    // Preferred path: raw NV12 from the decoder (no MF video processor = far fewer frame buffers),
    // our own YUV->RGB + downscale. Fallback: MF advanced video processing to RGB32.
    auto tryOpen = [&](const std::string& p) { return openImpl(p, maxW, maxH, threads, true) || openImpl(p, maxW, maxH, threads, false); };
    usingProxy = false;
    if (allowProxy && gProxies) {
        std::string px = proxyPath(path);
        if (fileExists(px) && tryOpen(px)) { usingProxy = true; return true; }
    }
    if (tryOpen(path)) return true;
    std::string c = existingCompat(path);
    return !c.empty() && tryOpen(c);
}

bool VideoDecoder::openImpl(const std::string& path, int maxW, int maxH, int threads, bool nv12) {
    delete d; d = new Impl;
    d->nv12 = nv12;
    curPts = curEnd = -1; eof = false;
    if (FAILED(createReader(path, !nv12, &d->r))) return false;
    IMFSourceReader* r = d->r;
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE))) return false;
    Com<IMFMediaType> nat;
    if (FAILED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nat))) return false;
    UINT32 nw = 0, nh = 0, fn = 30, fd = 1;
    MFGetAttributeSize(nat, MF_MT_FRAME_SIZE, &nw, &nh);
    MFVideoArea ap;
    if (SUCCEEDED(nat->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&ap, sizeof ap, nullptr))) { nw = ap.Area.cx; nh = ap.Area.cy; }
    if (SUCCEEDED(MFGetAttributeRatio(nat, MF_MT_FRAME_RATE, &fn, &fd)) && fd) d->fps = (double)fn / fd;
    double s = std::min({1.0, (double)maxW / std::max(1u, nw), (double)maxH / std::max(1u, nh)});
    UINT32 ow = std::max(2u, (UINT32)(nw * s) & ~1u), oh = std::max(2u, (UINT32)(nh * s) & ~1u);

    if (nv12) {
        Com<IMFMediaType> mt;
        MFCreateMediaType(&mt);
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt))) return false;
        d->ow = ow; d->oh = oh;
        readOutputFormat(r, d);
        if (d->w <= 0) return false;
        tuneDecoder(r, threads);
        return readFirst();
    }
    Com<IMFMediaType> mt;
    MFCreateMediaType(&mt);
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, ow, oh);
    MFSetAttributeRatio(mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HRESULT hr = r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
    if (FAILED(hr)) {
        Com<IMFMediaType> mt2;
        MFCreateMediaType(&mt2);
        mt2->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt2->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt2))) return false;
    }
    readOutputFormat(r, d);
    if (d->w <= 0) return false;
    tuneDecoder(r, threads);
    return readFirst();
}

// read the first frame: establishes the time origin and gives an instant first picture
bool VideoDecoder::readFirst() {
    IMFSourceReader* r = d->r;
    // Media Foundation stamps samples differently on the initial read than after a seek (B-frame / edit-list
    // handling): seek to 0 first so the time origin matches every later seek.
    {
        PROPVARIANT v; InitPropVariantFromInt64(0, &v);
        r->SetCurrentPosition(GUID_NULL, v);
        PropVariantClear(&v);
    }
    for (int guard = 0; guard < 50; guard++) {
        DWORD idx, flags = 0; LONGLONG ts = 0;
        Com<IMFSample> s;
        if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s))) return false;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) readOutputFormat(r, d);
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
        if (!s) continue;
        d->t0 = ts / 1e7;
        if (getenv("VEDIT_DEBUG_PTS")) fprintf(stderr, "[video] first sample raw %.4f\n", d->t0);
        LONGLONG sd = 0; s->GetSampleDuration(&sd);
        if (!convert(s.p)) return false;
        curPts = 0; curEnd = sd > 0 ? sd / 1e7 : 1.0 / d->fps;
        return true;
    }
    return false;
}

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// NV12 -> BGRA with downscale (bilinear luma, nearest chroma), BT.709/601, limited/full range.
static void nv12ToBGRA(const BYTE* Y, const BYTE* UV, LONG pitch, const VideoDecoder::Impl* d, Frame& f) {
    int ow = d->ow, oh = d->oh;
    f.w = ow; f.h = oh;
    f.px.resize((size_t)ow * oh);
    // fixed-point coefficients (<<10)
    int cy = d->fullRange ? 1024 : 1192, yoff = d->fullRange ? 0 : 16;
    int crv, cgu, cgv, cbu;
    if (d->bt709) { crv = d->fullRange ? 1613 : 1836; cgu = d->fullRange ? 192 : 218; cgv = d->fullRange ? 479 : 546; cbu = d->fullRange ? 1900 : 2163; }
    else { crv = d->fullRange ? 1436 : 1634; cgu = d->fullRange ? 352 : 401; cgv = d->fullRange ? 731 : 833; cbu = d->fullRange ? 1815 : 2066; }
    double sx = (double)d->vw / ow, sy = (double)d->vh / oh;
    std::vector<int> x0(ow), fx(ow);
    for (int x = 0; x < ow; x++) {
        double s = (x + 0.5) * sx - 0.5;
        if (s < 0) s = 0;
        int i = (int)s;
        if (i >= d->vw - 1) { i = d->vw - 2; s = i + 1; }
        x0[x] = i + d->vx; fx[x] = (int)((s - i) * 256);
    }
    for (int y = 0; y < oh; y++) {
        double s = (y + 0.5) * sy - 0.5;
        if (s < 0) s = 0;
        int j = (int)s;
        if (j >= d->vh - 1) { j = d->vh - 2; s = j + 1; }
        int fy = (int)((s - j) * 256);
        const BYTE* r0 = Y + (ptrdiff_t)pitch * (j + d->vy);
        const BYTE* r1 = r0 + pitch;
        const BYTE* uvr = UV + (ptrdiff_t)pitch * ((j + d->vy + (fy > 128)) >> 1);
        uint32_t* out = f.px.data() + (size_t)y * ow;
        for (int x = 0; x < ow; x++) {
            int i = x0[x], a = fx[x];
            int top = r0[i] * (256 - a) + r0[i + 1] * a;
            int bot = r1[i] * (256 - a) + r1[i + 1] * a;
            int yy = ((top * (256 - fy) + bot * fy) >> 16) - yoff;
            int ci = (i + (a > 128)) & ~1;
            int u = uvr[ci] - 128, v = uvr[ci + 1] - 128;
            int c = yy * cy;
            int R = (c + crv * v + 512) >> 10;
            int G = (c - cgu * u - cgv * v + 512) >> 10;
            int B = (c + cbu * u + 512) >> 10;
            out[x] = 0xFF000000u | ((uint32_t)clamp8(R) << 16) | ((uint32_t)clamp8(G) << 8) | clamp8(B);
        }
    }
}

bool VideoDecoder::convert(void* sp) {
    IMFSample* sample = (IMFSample*)sp;
    Com<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return false;
    if (d->nv12) {
        Com<IMF2DBuffer> b2;
        BYTE* scan0 = nullptr; LONG pitch = 0;
        BYTE* raw = nullptr; DWORD maxLen = 0, len = 0;
        bool l2 = SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&scan0, &pitch));
        if (!l2) {
            if (FAILED(buf->Lock(&raw, &maxLen, &len))) return false;
            scan0 = raw; pitch = d->stride > 0 ? d->stride : d->w;
            if ((size_t)pitch * d->h * 3 / 2 > len) { buf->Unlock(); return false; }
        }
        if (d->vw >= 2 && d->vh >= 2) nv12ToBGRA(scan0, scan0 + (size_t)pitch * d->h, pitch, d, frame_);
        if (l2) b2->Unlock2D(); else buf->Unlock();
        return true;
    }
    int w = d->w, h = d->h;
    frame_.w = w; frame_.h = h;
    frame_.px.resize((size_t)w * h);
    Com<IMF2DBuffer> b2;
    BYTE* scan0 = nullptr; LONG pitch = 0;
    bool locked2d = false;
    BYTE* raw = nullptr; DWORD maxLen = 0, len = 0;
    if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&scan0, &pitch))) locked2d = true;
    else {
        if (FAILED(buf->Lock(&raw, &maxLen, &len))) return false;
        pitch = d->stride;
        scan0 = pitch < 0 ? raw + (size_t)(-pitch) * (h - 1) : raw;
        if ((size_t)std::abs(pitch) * h > len) { buf->Unlock(); return false; }
    }
    for (int y = 0; y < h; y++) {
        const uint32_t* src = (const uint32_t*)(scan0 + (ptrdiff_t)pitch * y);
        uint32_t* dst = frame_.px.data() + (size_t)y * w;
        for (int x = 0; x < w; x++) dst[x] = src[x] | 0xFF000000u;
    }
    if (locked2d) b2->Unlock2D(); else buf->Unlock();
    return true;
}

bool VideoDecoder::readUntil(double t) {
    IMFSourceReader* r = d->r;
    Com<IMFSample> last;
    double lastPts = -1, lastDur = 0;
    for (int guard = 0; guard < 100000; guard++) {
        DWORD idx, flags = 0; LONGLONG ts = 0;
        Com<IMFSample> s;
        HRESULT hr = r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr)) { eof = true; break; }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) readOutputFormat(r, d);
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { eof = true; break; }
        if (!s) continue;
        LONGLONG sd = 0; s->GetSampleDuration(&sd);
        double pts = ts / 1e7 - d->t0, dur = sd > 0 ? sd / 1e7 : 1.0 / d->fps;
        if (getenv("VEDIT_DEBUG_PTS")) fprintf(stderr, "[video] want %.4f got pts %.4f dur %.4f raw %.4f\n", t, pts, dur, ts / 1e7);
        if (pts + dur > t + 1e-4) {
            if (!convert(s.p)) return false;
            curPts = pts; curEnd = pts + dur;
            return true;
        }
        if (last.p) last.p->Release();
        last.p = s.detach();  // keep for EOF hold
        lastPts = pts; lastDur = dur;
    }
    if (last.p) { if (convert(last.p)) { curPts = lastPts; curEnd = lastPts + lastDur; } }
    return frame_.valid();
}

const Frame* VideoDecoder::frameAt(double t) {
    if (!d || !d->r) return nullptr;
    lastUse = nowSec();
    if (t < 0) t = 0;
    if (curPts >= 0 && t >= curPts - 1e-4 && t < curEnd) return &frame_;
    if (eof && curPts >= 0 && t >= curPts) return &frame_;
    if (curPts < 0 || t < curPts - 1e-4 || t > curEnd + 1.0) {
        PROPVARIANT v; InitPropVariantFromInt64((LONGLONG)((t + d->t0) * 1e7), &v);
        d->r->SetCurrentPosition(GUID_NULL, v);
        PropVariantClear(&v);
        eof = false;
    }
    if (!readUntil(t)) return frame_.valid() ? &frame_ : nullptr;
    return &frame_;
}

// ---------------- audio ----------------
struct AudioDecoder::Impl {
    Com<IMFSourceReader> r;
    int ch = 2;
};
AudioDecoder::~AudioDecoder() { delete d; }

// ---- MP4 edit list: Media Foundation ignores it, so AAC priming samples shift audio later than
// ffmpeg/browsers play it. Returns the first audio track's edit-list media_time in seconds (0 if none).
static uint64_t be(const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n; i++) v = (v << 8) | p[i]; return v; }
static double mp4AudioEditSkip(const std::string& path) {
    FILE* f = _wfopen(widen(path).c_str(), L"rb");
    if (!f) return 0;
    // find moov among top-level boxes
    std::vector<uint8_t> moov;
    for (int guard = 0; guard < 64; guard++) {
        uint8_t h[16];
        if (fread(h, 1, 8, f) != 8) break;
        uint64_t size = be(h, 4); std::string type((char*)h + 4, 4);
        uint64_t hdr = 8;
        if (size == 1) { if (fread(h + 8, 1, 8, f) != 8) break; size = be(h + 8, 8); hdr = 16; }
        if (size < hdr && size != 0) break;
        if (type == "moov") {
            if (size == 0 || size > (64u << 20)) break;
            moov.resize((size_t)(size - hdr));
            if (fread(moov.data(), 1, moov.size(), f) != moov.size()) moov.clear();
            break;
        }
        if (size == 0) break;
        if (_fseeki64(f, (long long)(size - hdr), SEEK_CUR) != 0) break;
    }
    fclose(f);
    if (moov.empty()) return 0;
    // walk moov -> trak -> (edts/elst, mdia/hdlr, mdia/mdhd)
    struct Box { size_t off, len; std::string type; };
    auto children = [&](size_t off, size_t len) {
        std::vector<Box> v;
        size_t p = off, end = off + len;
        while (p + 8 <= end) {
            uint64_t s = be(&moov[p], 4); size_t hdr = 8;
            if (s == 1 && p + 16 <= end) { s = be(&moov[p + 8], 8); hdr = 16; }
            if (s < hdr || p + s > end) break;
            v.push_back({p + hdr, (size_t)s - hdr, std::string((char*)&moov[p + 4], 4)});
            p += (size_t)s;
        }
        return v;
    };
    for (auto& trak : children(0, moov.size())) {
        if (trak.type != "trak") continue;
        bool audio = false; uint32_t ts = 0; int64_t mediaTime = -1;
        for (auto& b : children(trak.off, trak.len)) {
            if (b.type == "mdia") for (auto& m : children(b.off, b.len)) {
                if (m.type == "hdlr" && m.len >= 12) audio = std::string((char*)&moov[m.off + 8], 4) == "soun";
                if (m.type == "mdhd" && m.len >= 24) ts = (uint32_t)(moov[m.off] == 1 ? be(&moov[m.off + 20], 4) : be(&moov[m.off + 12], 4));
            }
            if (b.type == "edts") for (auto& e : children(b.off, b.len)) {
                if (e.type != "elst" || e.len < 8) continue;
                int ver = moov[e.off];
                uint32_t cnt = (uint32_t)be(&moov[e.off + 4], 4);
                size_t q = e.off + 8, esz = ver == 1 ? 20 : 12;
                for (uint32_t i = 0; i < cnt && q + esz <= e.off + e.len; i++, q += esz) {
                    int64_t mt = ver == 1 ? (int64_t)be(&moov[q + 8], 8) : (int32_t)be(&moov[q + 4], 4);
                    if (mt >= 0) { mediaTime = mt; break; }  // skip empty edits
                }
            }
        }
        if (audio) return (mediaTime > 0 && ts) ? (double)mediaTime / ts : 0;
    }
    return 0;
}

// ---- MP3: MF decodes the Xing/Info/LAME header frame as silence and does not drop the encoder delay.
// Returns samples to skip (header frame + encoder delay from the LAME tag), 0 if there is no such header.
static int mp3HeaderSkip(const std::string& path, int* rateOut) {
    FILE* f = _wfopen(widen(path).c_str(), L"rb");
    if (!f) return 0;
    std::vector<uint8_t> b(64 * 1024);
    size_t n = fread(b.data(), 1, b.size(), f);
    fclose(f);
    size_t p = 0;
    if (n > 10 && !memcmp(b.data(), "ID3", 3)) {  // skip ID3v2
        size_t sz = ((b[6] & 0x7F) << 21) | ((b[7] & 0x7F) << 14) | ((b[8] & 0x7F) << 7) | (b[9] & 0x7F);
        p = 10 + sz + ((b[5] & 0x10) ? 10 : 0);
        if (p >= n) {  // large tag: re-read after it
            FILE* g = _wfopen(widen(path).c_str(), L"rb");
            if (!g) return 0;
            _fseeki64(g, (long long)p, SEEK_SET);
            n = fread(b.data(), 1, b.size(), g); fclose(g); p = 0;
        }
    }
    for (; p + 4 < n; p++) if (b[p] == 0xFF && (b[p + 1] & 0xE0) == 0xE0) break;
    if (p + 200 >= n) return 0;
    int ver = (b[p + 1] >> 3) & 3;  // 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5
    int layer = (b[p + 1] >> 1) & 3;
    if (layer != 1) return 0;       // layer III only
    static const int rates[4][3] = {{11025, 12000, 8000}, {0, 0, 0}, {22050, 24000, 16000}, {44100, 48000, 32000}};
    int ri = (b[p + 2] >> 2) & 3;
    if (ri == 3 || ver == 1) return 0;
    int rate = rates[ver][ri];
    int spf = ver == 3 ? 1152 : 576;
    size_t end = std::min(n, p + 2000);
    size_t tag = 0;
    for (size_t q = p + 4; q + 4 < end; q++) if (!memcmp(&b[q], "Xing", 4) || !memcmp(&b[q], "Info", 4)) { tag = q; break; }
    if (!tag) return 0;
    int delay = 576;
    for (size_t q = tag; q + 24 < end; q++) if (!memcmp(&b[q], "LAME", 4) || !memcmp(&b[q], "Lavc", 4) || !memcmp(&b[q], "Lavf", 4)) {
        delay = (b[q + 21] << 4) | (b[q + 22] >> 4);
        break;
    }
    if (rateOut) *rateOut = rate;
    return spf + delay;
}

bool AudioDecoder::open(const std::string& path) {
    if (openImpl(path)) return true;
    std::string c = existingCompat(path);
    return !c.empty() && openImpl(c);
}
bool AudioDecoder::openImpl(const std::string& path) {
    delete d; d = new Impl;
    buf.clear(); eof = false;
    skip = 0;
    if (FAILED(createReader(path, false, &d->r))) return false;
    IMFSourceReader* r = d->r;
    r->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(r->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) return false;
    Com<IMFMediaType> mt;
    MFCreateMediaType(&mt);
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    if (FAILED(r->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, mt))) return false;
    Com<IMFMediaType> cur;
    if (FAILED(r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) return false;
    rate = (int)MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    d->ch = (int)MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (d->ch < 1) d->ch = 1;
    if (getenv("VEDIT_DEBUG")) {
        UINT32 bps = MFGetAttributeUINT32(cur, MF_MT_AUDIO_BITS_PER_SAMPLE, 0), ba = MFGetAttributeUINT32(cur, MF_MT_AUDIO_BLOCK_ALIGNMENT, 0);
        GUID sub{}; cur->GetGUID(MF_MT_SUBTYPE, &sub);
        fprintf(stderr, "[audio] %s rate=%d ch=%d bps=%u align=%u float=%d\n", path.c_str(), rate, d->ch, bps, ba, sub == MFAudioFormat_Float);
    }
    // AAC in MP4/MOV: MF outputs the encoder priming (edit list) plus one frame of decoder delay.
    Com<IMFMediaType> nat;
    GUID nsub{};
    if (SUCCEEDED(r->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nat)) && SUCCEEDED(nat->GetGUID(MF_MT_SUBTYPE, &nsub)) && nsub == MFAudioFormat_AAC) {
        UINT32 nrate = MFGetAttributeUINT32(nat, MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
        if (nrate) skip = mp4AudioEditSkip(path) + 1024.0 / nrate;
    } else if (nat && (nsub == MFAudioFormat_MP3 || nsub == MFAudioFormat_MPEG)) {
        int mr = 0, s = mp3HeaderSkip(path, &mr);
        if (s > 0 && mr > 0) skip = (double)s / mr;
    }
    if (getenv("VEDIT_DEBUG")) fprintf(stderr, "[audio] skip=%.4f s\n", skip);
    seek(0);
    return true;
}

void AudioDecoder::seek(double t) {
    PROPVARIANT v; InitPropVariantFromInt64((LONGLONG)(std::max(0.0, t) * 1e7), &v);
    d->r->SetCurrentPosition(GUID_NULL, v);
    PropVariantClear(&v);
    buf.clear(); eof = false; bufStart = t;
}

bool AudioDecoder::fill(double until) {
    while (!eof && bufStart + (double)(buf.size() / 2) / rate < until) {
        DWORD idx, flags = 0; LONGLONG ts = 0;
        Com<IMFSample> s;
        HRESULT hr = d->r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) { eof = true; break; }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            // e.g. the AAC decoder first announces 32 kHz stereo (HE-AAC guess) and corrects it here
            Com<IMFMediaType> cur;
            if (SUCCEEDED(d->r->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur))) {
                int nr = (int)MFGetAttributeUINT32(cur, MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
                int nc = (int)MFGetAttributeUINT32(cur, MF_MT_AUDIO_NUM_CHANNELS, d->ch);
                if (getenv("VEDIT_DEBUG")) fprintf(stderr, "[audio] format changed: rate=%d ch=%d\n", nr, nc);
                if (nr != rate && !buf.empty()) {  // keep timing of what is already buffered
                    double t = bufStart + (double)(buf.size() / 2) / rate;
                    buf.clear(); bufStart = t;
                }
                rate = nr; d->ch = std::max(1, nc);
            }
        }
        if (!s) continue;
        Com<IMFMediaBuffer> mb;
        if (FAILED(s->ConvertToContiguousBuffer(&mb))) continue;
        BYTE* p; DWORD maxLen, len;
        if (FAILED(mb->Lock(&p, &maxLen, &len))) continue;
        const float* f = (const float*)p;
        int ch = d->ch;
        size_t frames = len / (sizeof(float) * ch);
        double pts = ts / 1e7;
        if (buf.empty()) bufStart = pts;
        else {  // fill gaps with silence / skip overlaps
            double expect = bufStart + (double)(buf.size() / 2) / rate;
            if (pts > expect + 0.02) buf.resize(buf.size() + 2 * (size_t)((pts - expect) * rate), 0.f);
        }
        size_t o = buf.size();
        buf.resize(o + frames * 2);
        for (size_t i = 0; i < frames; i++) {
            const float* sm = f + i * ch;
            float L, R;
            if (ch == 1) L = R = sm[0];
            else if (ch == 2) { L = sm[0]; R = sm[1]; }
            else {
                float c = ch > 2 ? sm[2] * 0.707f : 0.f;
                float bl = ch > 4 ? sm[4] * 0.5f : 0.f, br = ch > 5 ? sm[5] * 0.5f : 0.f;
                L = (sm[0] + c + bl) * 0.6f; R = (sm[1] + c + br) * 0.6f;
            }
            buf[o + 2 * i] = L; buf[o + 2 * i + 1] = R;
        }
        mb->Unlock();
    }
    return true;
}

void AudioDecoder::read(double t, double step, float* out, int n) {
    std::fill(out, out + 2 * n, 0.f);
    if (!d || !d->r) return;
    t += skip;  // compensate container/codec delay (see open)
    lastUse = nowSec();
    double bufEnd = bufStart + (double)(buf.size() / 2) / rate;
    if (t < bufStart - 1e-3 || t > bufEnd + 0.5 || (buf.empty() && eof)) seek(std::max(0.0, t - 0.01));
    double tEnd = t + step * n;
    fill(tEnd + 4.0 / rate);
    size_t frames = buf.size() / 2;
    double pos = (t - bufStart) * rate, inc = step * rate;
    for (int i = 0; i < n; i++, pos += inc) {
        if (pos < 0) continue;
        size_t k = (size_t)pos;
        if (k + 1 >= frames) break;
        float fr = (float)(pos - k);
        out[2 * i] = buf[2 * k] + (buf[2 * k + 2] - buf[2 * k]) * fr;
        out[2 * i + 1] = buf[2 * k + 1] + (buf[2 * k + 3] - buf[2 * k + 1]) * fr;
    }
    // drop consumed samples to keep memory bounded
    double keepFrom = tEnd - 0.05;
    if (keepFrom > bufStart) {
        size_t drop = std::min(frames, (size_t)((keepFrom - bufStart) * rate));
        if (drop > (size_t)rate / 4) {
            buf.erase(buf.begin(), buf.begin() + drop * 2);
            bufStart += (double)drop / rate;
        }
    }
}

// ---------------- images ----------------
bool loadImage(const std::string& path, int maxW, int maxH, Frame& out, int* nw, int* nh) {
    IWICImagingFactory* f = wic();
    if (!f) return false;
    Com<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(widen(path).c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return false;
    Com<IWICBitmapFrameDecode> fr;
    if (FAILED(dec->GetFrame(0, &fr))) return false;
    UINT w, h;
    fr->GetSize(&w, &h);
    if (nw) *nw = (int)w;
    if (nh) *nh = (int)h;
    if (maxW <= 1 && maxH <= 1) return true;  // size probe only
    double s = std::min({1.0, (double)maxW / w, (double)maxH / h});
    UINT ow = std::max(1u, (UINT)(w * s)), oh = std::max(1u, (UINT)(h * s));
    IWICBitmapSource* src = fr;
    Com<IWICBitmapScaler> sc;
    if (ow != w || oh != h) {
        if (SUCCEEDED(f->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(fr, ow, oh, WICBitmapInterpolationModeFant))) src = sc;
        else { ow = w; oh = h; }
    }
    Com<IWICFormatConverter> cv;
    if (FAILED(f->CreateFormatConverter(&cv))) return false;
    if (FAILED(cv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    out.w = (int)ow; out.h = (int)oh;
    out.px.resize((size_t)ow * oh);
    return SUCCEEDED(cv->CopyPixels(nullptr, ow * 4, ow * oh * 4, (BYTE*)out.px.data()));
}

bool savePNG(const std::string& path, const Frame& fimg) {
    IWICImagingFactory* f = wic();
    if (!f || !fimg.valid()) return false;
    std::string e = extLower(path);
    GUID fmt = e == "jpg" || e == "jpeg" ? GUID_ContainerFormatJpeg : e == "bmp" ? GUID_ContainerFormatBmp : GUID_ContainerFormatPng;
    Com<IWICStream> st;
    if (FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromFilename(widen(path).c_str(), GENERIC_WRITE))) return false;
    Com<IWICBitmapEncoder> enc;
    if (FAILED(f->CreateEncoder(fmt, nullptr, &enc)) || FAILED(enc->Initialize(st, WICBitmapEncoderNoCache))) return false;
    Com<IWICBitmapFrameEncode> fr;
    if (FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr))) return false;
    fr->SetSize(fimg.w, fimg.h);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    fr->SetPixelFormat(&pf);
    std::vector<uint32_t> px(fimg.px);
    for (auto& p : px) p |= 0xFF000000u;
    if (pf == GUID_WICPixelFormat32bppBGRA) {
        if (FAILED(fr->WritePixels(fimg.h, fimg.w * 4, fimg.w * fimg.h * 4, (BYTE*)px.data()))) return false;
    } else {  // encoder wants another format (JPEG: 24bpp BGR)
        Com<IWICBitmap> bmp;
        if (FAILED(f->CreateBitmapFromMemory(fimg.w, fimg.h, GUID_WICPixelFormat32bppBGRA, fimg.w * 4, fimg.w * fimg.h * 4, (BYTE*)px.data(), &bmp))) return false;
        Com<IWICFormatConverter> cv;
        f->CreateFormatConverter(&cv);
        if (FAILED(cv->Initialize(bmp, pf, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
        if (FAILED(fr->WriteSource(cv, nullptr))) return false;
    }
    return SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
}

}  // namespace ve
