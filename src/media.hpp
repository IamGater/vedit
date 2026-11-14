// Media decoding via Windows Media Foundation (video/audio) and WIC (images). In-process, no extra deps.
#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <memory>

namespace ve {

void mediaInit();      // per-thread COM + MF startup (safe to call repeatedly)

struct MediaInfo {
    bool ok = false;
    bool hasVideo = false, hasAudio = false, isImage = false;
    int width = 0, height = 0;
    double duration = 0, fps = 0;
    int sampleRate = 0, channels = 0;
    std::string error;
};
MediaInfo probeMedia(const std::string& path);  // cached by path+mtime, thread-safe

// Derived media cache (%LOCALAPPDATA%\VEdit\cache). Decoders pick these up transparently:
//  - compat copy: full-quality H.264/AAC MP4 of a file Media Foundation can't decode (MKV/WebM/VP9/AV1/ProRes...);
//    used everywhere (preview, export, analysis) instead of the original.
//  - proxy: small (<=1280 px) short-GOP copy of heavy video (4K); used only by the preview when proxies are on.
// They are made by transcode.hpp (ffmpeg). Names derive from path+size+mtime, so edits to the source invalidate them.
std::string compatPath(const std::string& src);
std::string proxyPath(const std::string& src);
std::string derivedPath(const std::string& src, const std::string& suffix);  // other per-file analysis data (mattes...)
void setProxiesEnabled(bool on);
bool proxiesEnabled();
// True when the file is media Media Foundation can't fully decode and no compat copy exists yet.
bool needsCompat(const std::string& path);

// Premultiplied BGRA frame
struct Frame {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    bool valid() const { return w > 0 && h > 0; }
};

// Sequential-friendly video decoder: frameAt() reads forward when possible, seeks otherwise.
class VideoDecoder {
public:
    ~VideoDecoder();
    // maxW/maxH: decode is downscaled (by MF) to fit within this box, keeps memory low for preview.
    // allowProxy: use the preview proxy when one exists (preview only; export must see the original).
    bool open(const std::string& path, int maxW, int maxH, int threads = 0, bool allowProxy = false);  // threads 0 = decoder default
    bool usingProxy = false;
    const Frame* frameAt(double t);  // nullptr on failure; holds last frame past EOF
    double lastUse = 0;
    struct Impl;
private:
    bool openImpl(const std::string& path, int maxW, int maxH, int threads, bool nv12);
    bool readFirst();
    bool readUntil(double t);
    bool convert(void* sample);
    Impl* d = nullptr;
    Frame frame_;
    double curPts = -1, curEnd = -1;
    bool eof = false;
};

// Audio decoder producing interleaved stereo float at an arbitrary rate/speed.
class AudioDecoder {
public:
    ~AudioDecoder();
    bool open(const std::string& path);
    // Fill n stereo frames starting at source time t, advancing `step` source-seconds per output frame.
    void read(double t, double step, float* out, int n);
    double lastUse = 0;
private:
    bool openImpl(const std::string& path);
    bool fill(double until);
    void seek(double t);
    struct Impl; Impl* d = nullptr;
    std::vector<float> buf;  // stereo, source rate
    double bufStart = 0;     // source time of buf[0]
    int rate = 48000;
    bool eof = false;
    double skip = 0;  // seconds of priming/decoder delay to drop (AAC in MP4)
};

// Still image loaded via WIC, downscaled to fit maxW x maxH.
bool loadImage(const std::string& path, int maxW, int maxH, Frame& out, int* nativeW = nullptr, int* nativeH = nullptr);
bool savePNG(const std::string& path, const Frame& f);

}  // namespace ve
