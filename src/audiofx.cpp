#include "audiofx.hpp"
#include "media.hpp"
#include "util.hpp"
#include <windows.h>
#include <mmsystem.h>
#include <cmath>
#include <cstring>

namespace ve {

static const double PI = 3.14159265358979323846;

// ---------------- STFT ----------------
void Stft::init(int n, int hop) {
    N = n; H = hop;
    win.resize(N);
    for (int k = 0; k < N; k++) win[k] = (float)std::sqrt(0.5 - 0.5 * std::cos(2 * PI * k / N));  // periodic sqrt-Hann
    double s = 0;
    for (int k = 0; k < N; k += H) s += (double)win[k] * win[k];
    norm = (float)(1.0 / s);
    rev.resize(N);
    int bits = 0; while ((1 << bits) < N) bits++;
    for (int i = 0; i < N; i++) { int r = 0; for (int b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b); rev[i] = r; }
    tw.resize(N / 2);
    for (int i = 0; i < N / 2; i++) tw[i] = std::polar(1.f, (float)(-2 * PI * i / N));
    for (int c = 0; c < 2; c++) spec[c].assign(N, {});
    reset();
}
void Stft::reset() {
    fill = 0;
    for (int c = 0; c < 2; c++) { in[c].assign(N, 0.f); acc[c].assign(N, 0.f); ready[c].assign(H, 0.f); }
}
void Stft::fft(std::complex<float>* a, bool inverse) {
    for (int i = 0; i < N; i++) if (i < rev[i]) std::swap(a[i], a[rev[i]]);
    for (int len = 2; len <= N; len <<= 1) {
        int step = N / len;
        for (int i = 0; i < N; i += len)
            for (int j = 0; j < len / 2; j++) {
                std::complex<float> w = inverse ? std::conj(tw[j * step]) : tw[j * step];
                std::complex<float> u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v; a[i + j + len / 2] = u - v;
            }
    }
    if (inverse) { float s = 1.f / N; for (int i = 0; i < N; i++) a[i] *= s; }
}

// ---------------- denoiser ----------------
void Denoiser::reset() {
    if (st.size()) st.reset();
    P.clear(); frameNo = 0; sub = 0; warm = 0; hist.clear();
}
void Denoiser::process(float* s, int frames, int r, double strength) {
    if (r != rate || !st.size()) { rate = r; int n = r >= 32000 ? 1024 : 512; st.init(n, n / 2); reset(); }
    const int K = st.size() / 2 + 1;
    const int D = std::max(4, (int)std::lround(0.25 * rate / st.hop()));  // sub-window ~0.25 s; 6 of them = 1.5 s memory
    const float os = (float)(1.0 + 1.2 * strength);                        // over-subtraction
    const float floorG = (float)std::pow(10.0, -(8 + 22 * strength) / 20);  // -8 .. -30 dB
    st.process(s, frames, [&](Stft& f) {
        if (P.empty()) {
            P.assign(K, 0.f); noise.assign(K, 0.f); curMin.assign(K, 1e30f); prevG.assign(K, 1.f); prevPost.assign(K, 1.f);
        }
        double fe = 0;
        for (int k = 0; k < K; k++) fe += std::norm(f.spec[0][k]) + std::norm(f.spec[1][k]);
        if (fe < 1e-9 * K) return;  // digital silence: would pull the noise floor to zero
        if (++warm < st.size() / st.hop()) return;  // frames still half-empty after a reset look like quiet noise
        for (int k = 0; k < K; k++) {
            float pw = std::norm(f.spec[0][k]) + std::norm(f.spec[1][k]) + 1e-12f;
            P[k] = frameNo == 0 ? pw : 0.7f * P[k] + 0.3f * pw;
            curMin[k] = std::min(curMin[k], P[k]);
            float m = curMin[k];
            for (auto& h : hist) m = std::min(m, h[k]);
            noise[k] = m * 1.8f;  // the minimum of a smoothed periodogram underestimates the mean
            float post = pw / (noise[k] * os);
            float prio = 0.96f * prevG[k] * prevG[k] * prevPost[k] + 0.04f * std::max(post - 1.f, 0.f);
            float g = std::max(prio / (1 + prio), floorG);
            prevG[k] = g; prevPost[k] = std::min(post, 1e4f);
            f.spec[0][k] *= g; f.spec[1][k] *= g;
        }
        frameNo++;
        if (++sub >= D) {
            sub = 0;
            hist.push_back(curMin);
            if (hist.size() > 6) hist.erase(hist.begin());
            std::fill(curMin.begin(), curMin.end(), 1e30f);
            curMin.assign(P.begin(), P.end());
        }
    });
}

// ---------------- biquads ----------------
static void setBq(Biquad& q, double b0, double b1, double b2, double a0, double a1, double a2) {
    q.b0 = b0 / a0; q.b1 = b1 / a0; q.b2 = b2 / a0; q.a1 = a1 / a0; q.a2 = a2 / a0; q.clear();
}
void Biquad::lowpass(double f, double Q, int rate) {
    double w = 2 * PI * f / rate, al = std::sin(w) / (2 * Q), c = std::cos(w);
    setBq(*this, (1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al);
}
void Biquad::highpass(double f, double Q, int rate) {
    double w = 2 * PI * f / rate, al = std::sin(w) / (2 * Q), c = std::cos(w);
    setBq(*this, (1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al);
}
void Biquad::peak(double f, double Q, double db, int rate) {
    double A = std::pow(10, db / 40), w = 2 * PI * f / rate, al = std::sin(w) / (2 * Q), c = std::cos(w);
    setBq(*this, 1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
}

// ---------------- voice effects ----------------
const char* const kVoiceFx[] = {"chipmunk", "deep", "robot", "echo", "radio", "telephone", "megaphone", "hall"};
const int kVoiceFxCount = 8;

double voicePitch(const std::string& v) {
    if (v == "chipmunk") return 1.5;
    if (v == "deep") return 0.74;
    return 1;
}

void VoiceFx::reset() { kind.clear(); }

void VoiceFx::setup(const std::string& k, int r) {
    kind = k; rate = r; phase = 0;
    if (k == "radio") { f1.highpass(450, 0.8, r); f2.lowpass(3000, 0.8, r); f3.peak(1500, 1.0, 4, r); }
    else if (k == "telephone") { f1.highpass(320, 0.9, r); f2.lowpass(3400, 0.9, r); f3.lowpass(3400, 0.7, r); }
    else if (k == "megaphone") { f1.highpass(550, 0.9, r); f2.lowpass(4200, 0.8, r); f3.peak(1800, 1.2, 8, r); }
    else if (k == "echo") { delay.assign((size_t)(0.28 * r) * 2, 0.f); dpos = 0; }
    else if (k == "hall") {
        const double ms[4] = {29.7, 37.1, 41.1, 43.7}, ams[2] = {5.0, 1.7};
        for (int i = 0; i < 4; i++) { comb[i].assign((size_t)(ms[i] * r / 1000), 0.f); cpos[i] = 0; lp[i] = 0; }
        for (int i = 0; i < 2; i++) { ap[i].assign((size_t)(ams[i] * r / 1000), 0.f); apos[i] = 0; }
    } else if (k == "robot") {
        int n = r >= 32000 ? 1024 : 512;
        robot.init(n, n / 4);
    }
}

void VoiceFx::process(const std::string& k, float* s, int frames, int r) {
    if (k.empty() || voicePitch(k) != 1) return;
    if (k != kind || r != rate) setup(k, r);
    if (k == "radio" || k == "telephone" || k == "megaphone") {
        float drive = k == "radio" ? 1.8f : k == "telephone" ? 2.0f : 4.0f;
        float outG = (k == "megaphone" ? 0.45f : 0.75f) / std::tanh(drive * 0.5f) * 0.5f;
        bool mono = k == "telephone";
        for (int i = 0; i < frames; i++) {
            float m = 0.5f * (s[2 * i] + s[2 * i + 1]);
            for (int c = 0; c < 2; c++) {
                float x = mono ? m : s[2 * i + c];
                x = f3.run(f2.run(f1.run(x, c), c), c);
                s[2 * i + c] = std::tanh(x * drive) * outG;
            }
        }
    } else if (k == "echo") {
        size_t L = delay.size() / 2;
        for (int i = 0; i < frames; i++) {
            for (int c = 0; c < 2; c++) {
                float d = delay[2 * dpos + c], x = s[2 * i + c];
                delay[2 * dpos + c] = x + 0.38f * d;
                s[2 * i + c] = x + 0.5f * d;
            }
            if (++dpos >= L) dpos = 0;
        }
    } else if (k == "hall") {
        for (int i = 0; i < frames; i++) {
            float x = 0.5f * (s[2 * i] + s[2 * i + 1]) * 0.25f, wet = 0;
            for (int j = 0; j < 4; j++) {
                float y = comb[j][cpos[j]];
                lp[j] = y * 0.7f + lp[j] * 0.3f;  // damping: high frequencies die out faster
                comb[j][cpos[j]] = x + lp[j] * 0.82f;
                if (++cpos[j] >= comb[j].size()) cpos[j] = 0;
                wet += y;
            }
            for (int j = 0; j < 2; j++) {
                float b = ap[j][apos[j]], y = -0.7f * wet + b;
                ap[j][apos[j]] = wet + 0.7f * y;
                if (++apos[j] >= ap[j].size()) apos[j] = 0;
                wet = y;
            }
            s[2 * i] = s[2 * i] * 0.8f + wet * 0.9f;
            s[2 * i + 1] = s[2 * i + 1] * 0.8f + wet * 0.9f;
        }
    } else if (k == "robot") {
        // zero every bin's phase: each frame becomes a pulse, the hop rate (~190 Hz) becomes a monotone pitch
        robot.process(s, frames, [&](Stft& f) {
            int K = f.size() / 2 + 1;
            for (int c = 0; c < 2; c++)
                for (int b = 0; b < K; b++) f.spec[c][b] = std::abs(f.spec[c][b]) * 0.7f;
        });
    }
}

// ---------------- loudness (BS.1770) ----------------
double measureLufs(const std::string& path, double s0, double s1) {
    MediaInfo mi = probeMedia(path);
    if (!mi.ok || !mi.hasAudio) return -100;
    if (s1 <= s0 || s1 > mi.duration) s1 = mi.duration;
    s0 = std::max(0.0, s0);
    s1 = std::min(s1, s0 + 1800.0);  // the first 30 minutes are representative enough
    if (s1 - s0 < 0.05) return -100;
    AudioDecoder d;
    if (!d.open(path)) return -100;
    const int R = 48000, SEG = R / 10;  // 100 ms segments, 400 ms blocks with 75% overlap
    Biquad sh, hp;  // K-weighting at 48 kHz (coefficients from the standard)
    sh.b0 = 1.53512485958697; sh.b1 = -2.69169618940638; sh.b2 = 1.19839281085285; sh.a1 = -1.69065929318241; sh.a2 = 0.73248077421585;
    hp.b0 = 1; hp.b1 = -2; hp.b2 = 1; hp.a1 = -1.99004745483398; hp.a2 = 0.99007225036621;
    std::vector<float> buf((size_t)SEG * 2);
    std::vector<double> seg;
    int64_t total = (int64_t)((s1 - s0) * R);
    for (int64_t i = 0; i + SEG <= total; i += SEG) {
        d.read(s0 + (double)i / R, 1.0 / R, buf.data(), SEG);
        double e = 0;
        for (int k = 0; k < SEG; k++)
            for (int c = 0; c < 2; c++) { double y = hp.run(sh.run(buf[2 * k + c], c), c); e += y * y; }
        seg.push_back(e / SEG);
    }
    std::vector<double> blocks;
    for (size_t i = 0; i + 4 <= seg.size(); i++) blocks.push_back((seg[i] + seg[i + 1] + seg[i + 2] + seg[i + 3]) / 4);
    if (blocks.empty() && !seg.empty()) { double z = 0; for (double v : seg) z += v; blocks.push_back(z / seg.size()); }
    auto lufs = [](double z) { return -0.691 + 10 * std::log10(std::max(z, 1e-20)); };
    double sum = 0; int n = 0;
    for (double z : blocks) if (lufs(z) > -70) { sum += z; n++; }
    if (!n) return -100;
    double rel = lufs(sum / n) - 10;
    sum = 0; n = 0;
    for (double z : blocks) if (lufs(z) > -70 && lufs(z) > rel) { sum += z; n++; }
    return n ? lufs(sum / n) : -100;
}

// ---------------- microphone ----------------
namespace {
const int REC_RATE = 48000, REC_BUF = 4800, REC_NBUF = 4;
struct RecBufs { WAVEHDR hdr[REC_NBUF]; std::vector<int16_t> mem; };
}

bool Recorder::available() { return waveInGetNumDevs() > 0; }

bool Recorder::start(const std::string& p, std::string& err) {
    stop();
    path = p; frames = 0; peak = 0;
    f = _wfopen(widen(p).c_str(), L"wb");
    if (!f) { err = "cannot write " + p; return false; }
    uint8_t hdr[44] = {0};
    fwrite(hdr, 1, 44, f);
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 1; wf.nSamplesPerSec = REC_RATE;
    wf.wBitsPerSample = 16; wf.nBlockAlign = 2; wf.nAvgBytesPerSec = REC_RATE * 2;
    event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEIN h;
    MMRESULT mr = waveInOpen(&h, WAVE_MAPPER, &wf, (DWORD_PTR)event, 0, CALLBACK_EVENT);
    if (mr != MMSYSERR_NOERROR) {
        CloseHandle(event); event = nullptr; fclose(f); f = nullptr; DeleteFileW(widen(p).c_str());
        err = mr == MMSYSERR_BADDEVICEID || mr == MMSYSERR_NODRIVER ? "no microphone found" : "cannot open the microphone (code " + std::to_string(mr) + ")";
        return false;
    }
    hwi = h;
    running = true;
    thread = CreateThread(nullptr, 0, threadProc, this, 0, nullptr);
    SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
    return true;
}
unsigned long __stdcall Recorder::threadProc(void* self) { ((Recorder*)self)->loop(); return 0; }

void Recorder::loop() {
    HWAVEIN h = (HWAVEIN)hwi;
    RecBufs b{};
    b.mem.assign((size_t)REC_NBUF * REC_BUF, 0);
    for (int i = 0; i < REC_NBUF; i++) {
        b.hdr[i].lpData = (LPSTR)(b.mem.data() + (size_t)i * REC_BUF);
        b.hdr[i].dwBufferLength = REC_BUF * 2;
        waveInPrepareHeader(h, &b.hdr[i], sizeof(WAVEHDR));
        waveInAddBuffer(h, &b.hdr[i], sizeof(WAVEHDR));
    }
    waveInStart(h);
    auto drain = [&](bool requeue) {
        for (int i = 0; i < REC_NBUF; i++) {
            WAVEHDR& w = b.hdr[i];
            if (!(w.dwFlags & WHDR_DONE)) continue;
            int n = (int)(w.dwBytesRecorded / 2);
            if (n > 0) {
                const int16_t* s = (const int16_t*)w.lpData;
                int pk = 0;
                for (int k = 0; k < n; k++) pk = std::max(pk, std::abs((int)s[k]));
                peak = pk / 32768.f;
                fwrite(s, 2, n, f);
                frames += n;
            }
            w.dwFlags &= ~WHDR_DONE; w.dwBytesRecorded = 0;
            if (requeue) waveInAddBuffer(h, &w, sizeof(WAVEHDR));
        }
    };
    while (running) {
        WaitForSingleObject(event, 50);
        drain(true);
    }
    waveInStop(h);
    waveInReset(h);  // returns the partly filled buffer
    drain(false);
    for (int i = 0; i < REC_NBUF; i++) waveInUnprepareHeader(h, &b.hdr[i], sizeof(WAVEHDR));
}

bool Recorder::stop() {
    if (!hwi) return false;
    running = false;
    if (event) SetEvent((HANDLE)event);
    if (thread) { WaitForSingleObject(thread, 3000); CloseHandle(thread); thread = nullptr; }
    waveInClose((HWAVEIN)hwi); hwi = nullptr;
    if (event) { CloseHandle(event); event = nullptr; }
    uint32_t bytes = (uint32_t)(frames.load() * 2);
    auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); u32(36 + bytes); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); u32(16); u16(1); u16(1); u32(REC_RATE); u32(REC_RATE * 2); u16(2); u16(16);
    fwrite("data", 1, 4, f); u32(bytes);
    fclose(f); f = nullptr;
    peak = 0;
    if (frames.load() < REC_RATE / 4) { DeleteFileW(widen(path).c_str()); return false; }  // under 0.25 s: discard
    return true;
}

}  // namespace ve
