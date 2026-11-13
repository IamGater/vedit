#include "audio.hpp"
#include <windows.h>
#include <mmsystem.h>
#include <algorithm>
#include <cmath>

namespace ve {

void AudioMixer::mix(const Project& p, const Timeline& tl, double t, float* out, int n, int rate) {
    mediaInit();
    std::fill(out, out + 2 * n, 0.f);
    double t1 = t + (double)n / rate;
    for (const Layer& L : tl.audio) {
        if (L.end <= t || L.start >= t1) continue;
        const Clip& c = *L.clip;
        int i0 = std::max(0, (int)std::ceil((L.start - t) * rate));
        int i1 = std::min(n, (int)std::ceil((L.end - t) * rate));
        if (i1 <= i0) continue;
        std::string path = p.mediaPath(c);
        std::string key = c.id + "|" + path;
        auto& d = decs[key];
        if (!d) {
            d = std::make_unique<AudioDecoder>();
            MediaInfo mi = probeMedia(path);
            if (!mi.ok || !mi.hasAudio || !d->open(path)) { d->lastUse = nowSec(); continue; }
        }
        int cnt = i1 - i0;
        tmp.resize((size_t)cnt * 2);
        double ts = t + (double)i0 / rate;
        LayerState s0 = Timeline::eval(L, ts);
        d->read(s0.srcTime, c.speed / rate, tmp.data(), cnt);
        // gain in blocks of 128 samples with linear ramps
        const int BL = 128;
        for (int b = 0; b < cnt; b += BL) {
            int e = std::min(cnt, b + BL);
            double g0 = Timeline::eval(L, ts + (double)b / rate).volume;
            double g1 = Timeline::eval(L, ts + (double)e / rate).volume;
            for (int i = b; i < e; i++) {
                float g = (float)(g0 + (g1 - g0) * (i - b) / (double)(e - b));
                out[2 * (i0 + i)] += tmp[2 * i] * g;
                out[2 * (i0 + i) + 1] += tmp[2 * i + 1] * g;
            }
        }
    }
    for (int i = 0; i < 2 * n; i++) {  // soft limiter
        float v = out[i];
        if (v > 0.95f || v < -0.95f) v = std::tanh(v);
        out[i] = v;
    }
}

void AudioMixer::trimIdle(double idle) {
    double now = nowSec();
    for (auto it = decs.begin(); it != decs.end();) {
        if (now - it->second->lastUse > idle) it = decs.erase(it); else ++it;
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
