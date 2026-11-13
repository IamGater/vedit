// Audio mixing (shared by preview playback and export) + waveOut playback + WAV writer.
#pragma once
#include "project.hpp"
#include "media.hpp"
#include "audiofx.hpp"
#include <map>
#include <memory>
#include <functional>
#include <cstdio>

namespace ve {

class AudioMixer {
public:
    // Mix n stereo frames starting at timeline time t into out (interleaved float).
    void mix(const Project& p, const Timeline& tl, double t, float* out, int n, int rate);
    void trimIdle(double idleSeconds);
    void clear() { decs.clear(); stretch.clear(); dsp.clear(); duckEnv = 0; duckT = -1; duckHold = 0; }
    std::string solo;  // non-empty: only this clip is heard (export one clip's sound)
private:
    std::map<std::string, std::unique_ptr<AudioDecoder>> decs;
    std::vector<float> tmp;
    // pitch-preserving time stretch state per clip (WSOLA)
    struct Stretch { double inPos = 0, expectT = -1; std::vector<float> tail, fifo, cand; };
    std::map<std::string, Stretch> stretch;
    void stretchRead(AudioDecoder& d, Stretch& st, const Layer& L, double ts, float* out, int n, int rate, double pitch);
    struct Dsp { double expectT = -1; Denoiser dn; VoiceFx vf; };
    std::map<std::string, Dsp> dsp;
    double duckEnv = 0, duckT = -1, duckHold = 0;  // "voice present" envelope 0..1 for ducking
    std::vector<float> duckG;        // per-block duck gain for the current mix call
    void mixLayer(const Project& p, const Layer& L, double t, float* out, int n, int rate, const float* duckGain);
};

class WavWriter {
public:
    bool open(const std::string& path, int rate);
    void write(const float* stereo, int frames);
    bool close();
private:
    FILE* f = nullptr; int rate = 48000; uint32_t bytes = 0;
};

// Low-latency waveOut playback. The callback fills interleaved stereo float frames.
class AudioOut {
public:
    using Fill = std::function<void(float* out, int frames)>;
    bool start(int rate, Fill fill);
    void stop();
    double playedSeconds() const;  // audio clock since start()
    bool running() const { return running_; }
    ~AudioOut() { stop(); }
private:
    static unsigned long __stdcall threadProc(void* self);
    void loop();
    void* hwo = nullptr; void* thread = nullptr; void* event = nullptr;
    int rate_ = 48000;
    volatile bool running_ = false;
    Fill fill_;
};

}  // namespace ve
