// Audio processing: spectral denoiser, voice effects, loudness (EBU R128) measurement, microphone recorder.
// Everything streams in small blocks (no whole-file buffers), so preview and export share the same code.
#pragma once
#include <string>
#include <vector>
#include <complex>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <algorithm>

namespace ve {

// Streaming STFT (sqrt-Hann analysis + synthesis, overlap-add) on interleaved stereo.
// Latency: n samples. The callback edits both channels' spectra (bins 0..n/2) in place.
class Stft {
public:
    void init(int n, int hop);
    void reset();
    template <class F> void process(float* stereo, int frames, F&& onFrame);
    int size() const { return N; }
    int hop() const { return H; }
    std::vector<std::complex<float>> spec[2];
private:
    int N = 0, H = 0, fill = 0;
    float norm = 1;
    std::vector<float> win, in[2], acc[2], ready[2];
    std::vector<std::complex<float>> tw;
    std::vector<int> rev;
    void fft(std::complex<float>* a, bool inverse);
};

// Noise reduction: minimum-statistics noise floor + decision-directed Wiener gain.
class Denoiser {
public:
    void process(float* stereo, int frames, int rate, double strength);
    void reset();
private:
    Stft st;
    int rate = 0;
    std::vector<float> P, noise, curMin, prevG, prevPost;
    std::vector<std::vector<float>> hist;
    int frameNo = 0, sub = 0, warm = 0;
};

// Simple biquad (RBJ cookbook), one per channel.
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1[2] = {0, 0}, z2[2] = {0, 0};
    void lowpass(double f, double q, int rate);
    void highpass(double f, double q, int rate);
    void peak(double f, double q, double db, int rate);
    float run(float x, int ch) {
        double y = b0 * x + z1[ch];
        z1[ch] = b1 * x - a1 * y + z2[ch];
        z2[ch] = b2 * x - a2 * y;
        return (float)y;
    }
    void clear() { z1[0] = z1[1] = z2[0] = z2[1] = 0; }
};

// Voice effects that don't change timing. Pitch effects (chipmunk / deep) are done by the mixer's
// WSOLA reader, see voicePitch().
class VoiceFx {
public:
    void process(const std::string& kind, float* stereo, int frames, int rate);
    void reset();
private:
    std::string kind; int rate = 0;
    Biquad f1, f2, f3;
    std::vector<float> delay; size_t dpos = 0;
    std::vector<float> comb[4], ap[2]; size_t cpos[4] = {0, 0, 0, 0}, apos[2] = {0, 0}; float lp[4] = {0, 0, 0, 0};
    double phase = 0;
    Stft robot;
    void setup(const std::string& k, int r);
};
double voicePitch(const std::string& voiceFx);  // 1 = no pitch change
// Names in the order the UI shows them.
extern const char* const kVoiceFx[];
extern const int kVoiceFxCount;

// Integrated loudness (LUFS, EBU R128 / ITU BS.1770 with gating) of a media file's audio
// over source range [s0, s1) (s1 <= s0 = to the end). Returns -100 for silence / no audio.
double measureLufs(const std::string& path, double s0, double s1);

// Microphone recording to a 16-bit WAV (waveIn, 48 kHz).
class Recorder {
public:
    bool start(const std::string& wavPath, std::string& err);
    bool stop();               // finishes the file; false if nothing was recorded
    bool recording() const { return running; }
    double seconds() const { return (double)frames.load() / 48000.0; }
    float level() const { return peak.load(); }  // last ~100 ms peak, 0..1
    static bool available();
    ~Recorder() { stop(); }
private:
    static unsigned long __stdcall threadProc(void* self);
    void loop();
    void* hwi = nullptr; void* thread = nullptr; void* event = nullptr;
    FILE* f = nullptr;
    std::atomic<bool> running{false};
    std::atomic<int64_t> frames{0};
    std::atomic<float> peak{0};
    std::string path;
};

// ---- template body ----
template <class F> void Stft::process(float* s, int frames, F&& onFrame) {
    for (int i = 0; i < frames; i++) {
        for (int c = 0; c < 2; c++) {
            in[c][N - H + fill] = s[2 * i + c];
            s[2 * i + c] = ready[c][fill];
        }
        if (++fill == H) {
            fill = 0;
            for (int c = 0; c < 2; c++)
                for (int k = 0; k < N; k++) spec[c][k] = std::complex<float>(in[c][k] * win[k], 0);
            fft(spec[0].data(), false); fft(spec[1].data(), false);
            onFrame(*this);
            for (int c = 0; c < 2; c++) {
                for (int k = 1; k < N / 2; k++) spec[c][N - k] = std::conj(spec[c][k]);  // keep the output real
                fft(spec[c].data(), true);
                for (int k = 0; k < N; k++) acc[c][k] += spec[c][k].real() * win[k] * norm;
                for (int k = 0; k < H; k++) ready[c][k] = acc[c][k];
                std::copy(acc[c].begin() + H, acc[c].end(), acc[c].begin());
                std::fill(acc[c].end() - H, acc[c].end(), 0.f);
                std::copy(in[c].begin() + H, in[c].end(), in[c].begin());
            }
        }
    }
}

}  // namespace ve
