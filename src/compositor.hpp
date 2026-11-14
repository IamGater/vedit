// CPU compositor: renders a timeline frame. The same code path is used by preview and export,
// so what you see in the editor is exactly what gets rendered.
#pragma once
#include "project.hpp"
#include "media.hpp"
#include <map>
#include <memory>
#include <functional>
#include <thread>

namespace ve {

class ThreadPool {
public:
    explicit ThreadPool(int n = 0);
    ~ThreadPool();
    void parallelFor(int count, const std::function<void(int)>& fn);
    int size() const { return (int)workers.size() + 1; }
private:
    struct State; State* st;
    std::vector<std::thread> workers;
};

// Apply a named colour filter preset (bw, sepia, ...) to a frame in place — used for UI previews.
void applyColorPreview(const std::string& filter, Frame& f);

class Renderer {
public:
    // decodeMaxW/H bound decode resolution (preview: small → low RAM; export: project size).
    Renderer(int decodeMaxW, int decodeMaxH, int threads = 0);
    ~Renderer();
    void render(const Project& p, const Timeline& tl, double t, Frame& out, int outW, int outH);
    void trimIdle(double idleSeconds);  // close decoders not used recently
    void clear();
    size_t openSources() const { return sources.size(); }
    struct Box { double cx, cy, w, h, rot; };
    std::map<std::string, Box> boxes;
    int decoderThreads = 0;  // per-video decoder threads (preview uses few to save RAM)
    bool transparent = false; // render with a transparent background (alpha export)
    bool useProxies = false;  // preview only: decode 4K sources from their proxy files when present
private:
    struct Source;
    Source* getSource(const Project& p, const Clip& c);
    const Frame* textBitmap(const Project& p, const Clip& c, double k, double reveal, int* nw, int* nh);
    const Frame* shapeBitmap(const Clip& c, double k, int* nw, int* nh);
    const Frame* sourceFrame(Source* src, const Clip& c, double srcTime);
    void applyEffect(const Clip& c, double lt, double strength, Frame& out, const Timeline& tl, double t);
    void applyEffectFull(const Clip& c, double lt, double strength, Frame& out, const Timeline& tl, double t);
    Frame fxKeep;  // frame before a masked effect (reused buffer)
    std::vector<Frame> pinMips;  // mip chain of the corner-pinned layer being drawn
    std::vector<uint32_t> fxTmp;
    std::string fxDir;  // project folder (LUT paths of filter strips)
    std::map<std::string, std::unique_ptr<Source>> sources;
    struct TextEntry { std::string key; Frame f; double lastUse; };
    std::map<std::string, TextEntry> texts;  // per clip id
    int maxW, maxH;
    ThreadPool pool;
};

}  // namespace ve
