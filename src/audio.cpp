#include "audio.hpp"
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace ve {

void AudioMixer::mix(const Project& p, const Timeline& tl, double t, float* out, int n, int rate) {
    mediaInit();
    std::fill(out, out + 2 * n, 0.f);
    double t1 = t + (double)n / rate;
    auto active = [&](const Layer& L) {
        return L.end > t && L.start < t1 && (solo.empty() || L.clip->id == solo);
    };
    bool anyDuck = false;
    for (const Layer& L : tl.audio) if (active(L) && L.clip->duck && solo.empty()) anyDuck = true;
    // 1) everything that isn't ducked (voice, game sound, ...)
    for (const Layer& L : tl.audio) if (active(L) && !(L.clip->duck && anyDuck)) mixLayer(p, L, t, out, n, rate, nullptr);
    // 2) ducked clips (music) get quieter while step 1 is audible: envelope follower on its level
    if (anyDuck) {
        const int BL = 128;
        int nb = (n + BL - 1) / BL;
        duckG.assign((size_t)nb + 1, 0.f);
        if (duckT < 0 || std::fabs(t - duckT) > 2.0 / rate) { duckEnv = 0; duckHold = 0; }
        const double thr = 0.0056 * 0.0056;  // -45 dBFS
        const double blkSec = (double)BL / rate;
        const double att = 1 - std::exp(-blkSec / 0.02), rel = 1 - std::exp(-blkSec / 0.4);
        duckG[0] = (float)duckEnv;
        for (int b = 0; b < nb; b++) {
            int s0 = b * BL, s1 = std::min(n, s0 + BL);
            double e = 0;
            for (int i = 2 * s0; i < 2 * s1; i++) e += (double)out[i] * out[i];
            e /= std::max(1, 2 * (s1 - s0));
            if (e > thr) duckHold = 0.3; else duckHold -= blkSec;  // hold through short pauses between words
            double target = duckHold > 0 ? 1 : 0;
            duckEnv += (target - duckEnv) * (target > duckEnv ? att : rel);
            duckG[b + 1] = (float)duckEnv;
        }
        duckT = t1;
        for (const Layer& L : tl.audio) if (active(L) && L.clip->duck) mixLayer(p, L, t, out, n, rate, duckG.data());
    } else duckT = -1;
    for (int i = 0; i < 2 * n; i++) {  // soft limiter
        float v = out[i];
        if (v > 0.95f || v < -0.95f) v = std::tanh(v);
        out[i] = v;
    }
}

void AudioMixer::mixLayer(const Project& p, const Layer& L, double t, float* out, int n, int rate, const float* duckGain) {
    const Clip& c = *L.clip;
    int i0 = std::max(0, (int)std::ceil((L.start - t) * rate));
    int i1 = std::min(n, (int)std::ceil((L.end - t) * rate));
    if (i1 <= i0) return;
    std::string path = p.mediaPath(c);
    std::string key = c.id + "|" + path;
    auto& d = decs[key];
    if (!d) {
        d = std::make_unique<AudioDecoder>();
        MediaInfo mi = probeMedia(path);
        if (!mi.ok || !mi.hasAudio || !d->open(path)) { d->lastUse = nowSec(); return; }
    }
    if (c.freeze) return;  // freeze frames are silent
    int cnt = i1 - i0;
    tmp.resize((size_t)cnt * 2);
    double ts = t + (double)i0 / rate;
    double lt0 = ts - c.start;
    double sp = c.speedAt(std::clamp(lt0, 0.0, c.duration));
    bool variable = c.speedCurve.animated();
    double pitch = c.reverse ? 1 : voicePitch(c.voiceFx);
    bool stretchSpeed = c.keepPitch && (variable || std::fabs(sp - 1) > 0.02);
    if (!c.reverse && (stretchSpeed || pitch != 1)) {
        // without keep_pitch the speed still shifts the pitch, as it would when resampling
        stretchRead(*d, stretch[key], L, ts, tmp.data(), cnt, rate, c.keepPitch ? pitch : pitch * sp);
    } else if (!c.reverse && !variable) {
        d->read(Timeline::eval(L, ts).srcTime, sp / rate, tmp.data(), cnt);
    } else {
        // variable speed and/or reverse without pitch correction: piecewise in blocks of 256
        const int BLK = 256;
        std::vector<float> blk(BLK * 2);
        for (int b = 0; b < cnt; b += BLK) {
            int m = std::min(BLK, cnt - b);
            double sA = Timeline::eval(L, ts + (double)b / rate).srcTime, sB = Timeline::eval(L, ts + (double)(b + m) / rate).srcTime;
            double step = (sB - sA) / m;
            if (step >= 0) d->read(sA, step, tmp.data() + 2 * b, m);
            else {
                d->read(sB, -step, blk.data(), m);  // read forwards, then reverse the block
                for (int i = 0; i < m; i++) { tmp[2 * (b + i)] = blk[2 * (m - 1 - i)]; tmp[2 * (b + i) + 1] = blk[2 * (m - 1 - i) + 1]; }
            }
        }
    }
    // clip DSP: noise reduction, then the voice effect (state survives between calls while playback is continuous)
    if (c.denoise > 0 || (!c.voiceFx.empty() && pitch == 1)) {
        Dsp& s = dsp[key];
        if (s.expectT < 0 || std::fabs(ts - s.expectT) > 2.0 / rate) { s.dn.reset(); s.vf.reset(); }
        if (c.denoise > 0) s.dn.process(tmp.data(), cnt, rate, c.denoise);
        if (!c.voiceFx.empty()) s.vf.process(c.voiceFx, tmp.data(), cnt, rate);
        s.expectT = ts + (double)cnt / rate;
    }
    float extra = (float)std::pow(10.0, c.gainDb / 20);
    float duckLin = (float)std::pow(10.0, c.duckDb / 20);
    // gain in blocks of 128 samples with linear ramps
    const int BL = 128;
    for (int b = 0; b < cnt; b += BL) {
        int e = std::min(cnt, b + BL);
        double g0 = Timeline::eval(L, ts + (double)b / rate).volume * extra;
        double g1 = Timeline::eval(L, ts + (double)e / rate).volume * extra;
        for (int i = b; i < e; i++) {
            float g = (float)(g0 + (g1 - g0) * (i - b) / (double)(e - b));
            if (duckGain) {
                int gi = i0 + i;
                float f = (gi % BL) / (float)BL, env = duckGain[gi / BL] * (1 - f) + duckGain[gi / BL + 1] * f;
                g *= 1 + env * (duckLin - 1);
            }
            out[2 * (i0 + i)] += tmp[2 * i] * g;
            out[2 * (i0 + i) + 1] += tmp[2 * i + 1] * g;
        }
    }
}

// WSOLA time stretch: grains of Hs+O samples taken every Ha = Hs*speed input samples, aligned by
// cross-correlation (+-W) with the previous grain's natural continuation, cross-faded over O samples.
// Keeps the pitch while the playback speed changes (including speed ramps). Reading the grains at a
// different rate (pitch) shifts the voice up/down while the timing stays the same.
void AudioMixer::stretchRead(AudioDecoder& d, Stretch& st, const Layer& L, double ts, float* out, int n, int rate, double pitch) {
    const int O = 512, Hs = 1024, Wd = 256, G = Hs + O, R = G + 2 * Wd;
    const Clip& c = *L.clip;
    if (st.expectT < 0 || std::fabs(ts - st.expectT) > 2.0 / rate) {  // seek / first call: reset
        st.inPos = Timeline::eval(L, ts).srcTime;
        st.fifo.clear(); st.tail.clear();
    }
    double outT = ts + (double)(st.fifo.size() / 2) / rate;  // timeline time of the next grain's first output sample
    st.cand.resize((size_t)R * 2);
    while ((int)(st.fifo.size() / 2) < n) {
        d.read(st.inPos - Wd * pitch / rate, pitch / rate, st.cand.data(), R);  // pitch != 1: grains are resampled
        int best = 0;
        if (!st.tail.empty()) {  // best alignment with the previous grain's continuation
            double bestScore = -1e30;
            for (int dlt = -Wd; dlt <= Wd; dlt += 2) {
                double s = 0, e1 = 1e-9;
                const float* cp = st.cand.data() + 2 * (Wd + dlt);
                for (int i = 0; i < O; i += 4) {
                    float m1 = cp[2 * i] + cp[2 * i + 1], m2 = st.tail[2 * i] + st.tail[2 * i + 1];
                    s += m1 * m2; e1 += m1 * m1;
                }
                double score = s / std::sqrt(e1);
                if (score > bestScore) { bestScore = score; best = dlt; }
            }
        }
        const float* g = st.cand.data() + 2 * (Wd + best);
        size_t o = st.fifo.size();
        st.fifo.resize(o + 2 * Hs);
        for (int i = 0; i < Hs; i++) {
            float l = g[2 * i], r = g[2 * i + 1];
            if (!st.tail.empty() && i < O) {
                float w = (i + 0.5f) / O;
                l = st.tail[2 * i] * (1 - w) + l * w; r = st.tail[2 * i + 1] * (1 - w) + r * w;
            }
            st.fifo[o + 2 * i] = l; st.fifo[o + 2 * i + 1] = r;
        }
        st.tail.assign(g + 2 * Hs, g + 2 * (Hs + O));
        double lt = outT - c.start;
        double sp = c.speedAt(std::clamp(lt, 0.0, c.duration));
        st.inPos += Hs * sp / rate;
        outT += (double)Hs / rate;
    }
    memcpy(out, st.fifo.data(), sizeof(float) * 2 * n);
    st.fifo.erase(st.fifo.begin(), st.fifo.begin() + 2 * n);
    st.expectT = ts + (double)n / rate;
}

void AudioMixer::trimIdle(double idle) {
    double now = nowSec();
    for (auto it = decs.begin(); it != decs.end();) {
        if (now - it->second->lastUse > idle) { stretch.erase(it->first); dsp.erase(it->first); it = decs.erase(it); } else ++it;
    }
}

// ---------------- WAV ----------------
bool WavWriter::open(const std::string& path, int r) {
    rate = r; bytes = 0;
    f = _wfopen(widen(path).c_str(), L"wb");
    if (!f) return false;
    uint8_t hdr[44] = {0};
    fwrite(hdr, 1, 44, f);
    return true;
}
void WavWriter::write(const float* s, int frames) {
    if (!f) return;
    std::vector<int16_t> b((size_t)frames * 2);
    for (size_t i = 0; i < b.size(); i++) b[i] = (int16_t)std::lround(std::clamp(s[i], -1.f, 1.f) * 32767.f);
    fwrite(b.data(), 2, b.size(), f);
    bytes += (uint32_t)(b.size() * 2);
}
bool WavWriter::close() {
    if (!f) return false;
    auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); u32(36 + bytes); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); u32(16); u16(1); u16(2); u32(rate); u32(rate * 4); u16(4); u16(16);
    fwrite("data", 1, 4, f); u32(bytes);
    fclose(f); f = nullptr;
    return true;
}

// ---------------- waveOut playback ----------------
namespace {
const int NBUF = 4;
const int BUF_FRAMES = 1024;  // ~21ms @48k -> ~85ms total latency
}

bool AudioOut::start(int rate, Fill fill) {
    stop();
    rate_ = rate; fill_ = std::move(fill);
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 2; wf.nSamplesPerSec = rate;
    wf.wBitsPerSample = 16; wf.nBlockAlign = 4; wf.nAvgBytesPerSec = rate * 4;
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEOUT h;
    if (waveOutOpen(&h, WAVE_MAPPER, &wf, (DWORD_PTR)event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(event); event = nullptr; return false;
    }
    hwo = h;
    running_ = true;
    thread = CreateThread(nullptr, 0, threadProc, this, 0, nullptr);
    SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
    return true;
}
unsigned long __stdcall AudioOut::threadProc(void* self) { ((AudioOut*)self)->loop(); return 0; }

void AudioOut::loop() {
    mediaInit();
    HWAVEOUT h = (HWAVEOUT)hwo;
    WAVEHDR hdr[NBUF] = {};
    std::vector<int16_t> mem((size_t)NBUF * BUF_FRAMES * 2);
    std::vector<float> f((size_t)BUF_FRAMES * 2);
    for (int i = 0; i < NBUF; i++) {
        hdr[i].lpData = (LPSTR)(mem.data() + (size_t)i * BUF_FRAMES * 2);
        hdr[i].dwBufferLength = BUF_FRAMES * 4;
        hdr[i].dwFlags = WHDR_DONE;
    }
    bool first = true;
    while (running_) {
        bool any = false;
        for (int i = 0; i < NBUF && running_; i++) {
            if (!(hdr[i].dwFlags & WHDR_DONE)) continue;
            if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(h, &hdr[i], sizeof(WAVEHDR));
            fill_(f.data(), BUF_FRAMES);
            int16_t* d = (int16_t*)hdr[i].lpData;
            for (int k = 0; k < BUF_FRAMES * 2; k++) d[k] = (int16_t)std::lround(std::clamp(f[k], -1.f, 1.f) * 32767.f);
            hdr[i].dwFlags = 0;
            waveOutPrepareHeader(h, &hdr[i], sizeof(WAVEHDR));
            waveOutWrite(h, &hdr[i], sizeof(WAVEHDR));
            any = true;
        }
        (void)first; first = false;
        if (!any) WaitForSingleObject(event, 50);
    }
    waveOutReset(h);
    for (int i = 0; i < NBUF; i++) if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(h, &hdr[i], sizeof(WAVEHDR));
}

void AudioOut::stop() {
    if (!hwo) return;
    running_ = false;
    if (event) SetEvent((HANDLE)event);
    if (thread) { WaitForSingleObject(thread, 2000); CloseHandle(thread); thread = nullptr; }
    waveOutClose((HWAVEOUT)hwo); hwo = nullptr;
    if (event) { CloseHandle(event); event = nullptr; }
}

double AudioOut::playedSeconds() const {
    if (!hwo) return 0;
    MMTIME t{}; t.wType = TIME_SAMPLES;
    waveOutGetPosition((HWAVEOUT)hwo, &t, sizeof t);
    if (t.wType == TIME_SAMPLES) return (double)t.u.sample / rate_;
    if (t.wType == TIME_BYTES) return (double)t.u.cb / (rate_ * 4.0);
    return 0;
}

}  // namespace ve
