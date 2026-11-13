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
    attr->SetUINT32(MF_LOW_LATENCY, TRUE);  // smaller decoder queues -> less RAM
    return MFCreateSourceReaderFromURL(widen(path).c_str(), attr, out);
}

// ---------------- probe ----------------
MediaInfo probeMedia(const std::string& path) {
    static std::mutex mtx;
    static std::map<std::string, std::pair<int64_t, MediaInfo>> cache;
    int64_t mt = fileMTime(path);
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = cache.find(path);
        if (it != cache.end() && it->second.first == mt) return it->second.second;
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
    cache[path] = {mt, mi};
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
            ta->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
        }
    }
}

bool VideoDecoder::open(const std::string& path, int maxW, int maxH, int threads) {
    // Preferred path: raw NV12 from the decoder (no MF video processor = far fewer frame buffers),
    // our own YUV->RGB + downscale. Fallback: MF advanced video processing to RGB32.
    if (openImpl(path, maxW, maxH, threads, true)) return true;
    return openImpl(path, maxW, maxH, threads, false);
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
    for (int guard = 0; guard < 50; guard++) {
        DWORD idx, flags = 0; LONGLONG ts = 0;
        Com<IMFSample> s;
        if (FAILED(r->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &flags, &ts, &s))) return false;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) readOutputFormat(r, d);
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
        if (!s) continue;
        d->t0 = ts / 1e7;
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

bool AudioDecoder::open(const std::string& path) {
    delete d; d = new Impl;
    buf.clear(); eof = false;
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
