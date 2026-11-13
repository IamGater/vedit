// Project model: the JSON timeline format shared by the GUI and the CLI (see docs/FORMAT.md).
#pragma once
#include "json.hpp"
#include "util.hpp"
#include <string>
#include <vector>
#include <memory>

namespace ve {

enum class Ease { Linear, InOut, In, Out, Hold };
const char* easeName(Ease e);
Ease parseEase(const std::string& s);
double applyEase(Ease e, double x);

struct Key { double t = 0, v = 0; Ease e = Ease::Linear; };
struct Anim {
    double base = 0;
    std::vector<Key> keys;  // times are relative to clip start (timeline seconds)
    double at(double t) const;
    bool animated() const { return !keys.empty(); }
};

enum class ClipType { Video, Image, Audio, Text, Color };
const char* clipTypeName(ClipType t);
bool isVisual(ClipType t);
ClipType guessTypeFromPath(const std::string& path);

struct Effect { std::string type; double dur = 0.5; };  // transitions + in/out animation presets

struct Clip {
    std::string id, src, note;
    ClipType type = ClipType::Video;
    double start = 0;      // timeline position (s)
    double in = 0;         // source in-point (s)
    double duration = 0;   // timeline duration (s)
    double speed = 1;
    double volume = 1;
    bool mute = false;
    double fadeIn = 0, fadeOut = 0;
    // transform (canvas-normalised: x,y = centre of clip, 0..1)
    Anim x{0.5}, y{0.5}, scale{1}, rotation{0}, opacity{1}, vol{1};
    std::string fit = "contain";  // contain | cover | stretch
    double cropL = 0, cropT = 0, cropR = 0, cropB = 0;
    // colour
    double brightness = 0, contrast = 1, saturation = 1;
    std::string filter;  // bw sepia vintage warm cool vivid
    Effect transition, animIn, animOut;
    // text
    std::string text, font = "Segoe UI", align = "center";
    double size = 80;  // px on project canvas
    RGBA color{255, 255, 255, 255}, bg{0, 0, 0, 0}, stroke{0, 0, 0, 255};
    double strokeWidth = 0, maxWidth = 0.9;
    bool bold = true, italic = false, shadow = false;
    // color clip fill
    RGBA fill{0, 0, 0, 255};

    double end() const { return start + duration; }
    bool hasAudio() const { return (type == ClipType::Video || type == ClipType::Audio) && !mute; }
};

struct Track {
    std::string id;
    bool audio = false;  // false = visual track (video/image/text/color clips)
    bool muted = false, hidden = false;
    std::vector<Clip> clips;
};

struct Settings {
    int width = 1920, height = 1080;
    double fps = 30;
    RGBA background{0, 0, 0, 255};
    int sampleRate = 48000;
};

struct Project {
    Settings settings;
    std::vector<Track> tracks;  // visual tracks: later tracks are drawn on top
    std::vector<std::string> media;  // media bin (imported files, as written in clips)
    std::string path, dir;      // file location (dir used to resolve relative media paths)

    double duration() const;
    Clip* findClip(const std::string& id, int* trackIndex = nullptr);
    const Clip* findClip(const std::string& id, int* trackIndex = nullptr) const;
    Track* findTrack(const std::string& id);
    std::string newClipId() const;
    std::string newTrackId(bool audio) const;
    std::string mediaPath(const Clip& c) const { return resolvePath(dir, c.src); }
    void sortClips();
    void addToBin(const std::string& src);

    Json toJson() const;
    bool fromJson(const Json& j, std::string& err);
    bool load(const std::string& path, std::string& err);
    bool save(const std::string& path = {});
};

bool clipFromJson(const Json& j, Clip& c, std::string& err);
Json clipToJson(const Clip& c);

// ---- resolved timeline: transitions & animation presets turned into envelopes ----
enum class EnvKind { Opacity, Scale, DX, DY, WipeL, WipeR, WipeU, WipeD, Reveal, Volume };
struct Env { EnvKind kind; double t0, t1, v0, v1; Ease e = Ease::InOut; };

struct Layer {
    const Clip* clip = nullptr;
    int track = 0, order = 0;
    double start = 0, end = 0;  // timeline span incl. transition tail
    std::vector<Env> envs;
    double env(EnvKind k, double local) const;
};

struct LayerState {  // evaluated properties at a point in time
    double x, y, scale, rotation, opacity, volume;
    double wipeL = 0, wipeR = 1, wipeT = 0, wipeB = 1;  // visible uv window
    double reveal = 1;
    double srcTime;  // source time in seconds
};

struct Timeline {
    std::vector<Layer> visual;  // in draw order (bottom first)
    std::vector<Layer> audio;
    double duration = 0;
    static Timeline build(const Project& p);
    static LayerState eval(const Layer& l, double t);
};

// validation for CLI/AI: warnings (missing media, overlaps, out-of-range in/out)
std::vector<std::string> validateProject(const Project& p);

}  // namespace ve
