// Project model: the JSON timeline format shared by the GUI and the CLI (see docs/FORMAT.md).
#pragma once
#include "json.hpp"
#include "util.hpp"
#include <string>
#include <vector>
#include <memory>
#include <array>
#include <deque>
#include <cmath>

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

enum class ClipType { Video, Image, Audio, Text, Color, Effect, Shape };
const char* clipTypeName(ClipType t);
bool isVisual(ClipType t);
ClipType guessTypeFromPath(const std::string& path);

struct Effect { std::string type; double dur = 0.5; };

// ---- object tracking data (normalised to the source video frame, times in SOURCE seconds) ----
struct TrackBox { double cx = 0.5, cy = 0.5, w = 0.1, h = 0.1; };
struct TrackAnchor { double t = 0; TrackBox box; };
struct TrackPoint { double t = 0; float cx = 0.5f, cy = 0.5f, w = 0.1f, h = 0.1f, conf = 0; };
struct ObjTrack {
    std::string id, clip, name;
    std::string src;  // media of the tracked clip: any clip showing this file can carry the object (after split/cut)
    std::vector<TrackAnchor> anchors;
    std::vector<TrackPoint> pts;
    bool sample(double t, TrackPoint& out) const;  // linear interpolation, clamps to ends
};  // transitions + in/out animation presets

// Corner pin (perspective): the clip is drawn into a quad. Corners TL, TR, BR, BL as x,y canvas fractions.
// Keys (local clip time + 8 values, e.g. from planar tracking) override the static corners when present.
struct CornerPin {
    bool on = false;
    double c[8] = {0.3, 0.3, 0.7, 0.3, 0.7, 0.7, 0.3, 0.7};
    std::vector<std::array<double, 9>> keys;  // [t, x0,y0, x1,y1, x2,y2, x3,y3], sorted by t
    double depthBlur = 0;                     // extra softening of the far (compressed) part, 0..1
    void at(double lt, double out[8]) const;
    void setAt(double lt, const double v[8]);  // writes a key at lt when keyed, else the static corners
};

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
    // attach to a tracked object: position follows the object (+offset in canvas fractions)
    std::string followTrack;
    double followDx = 0, followDy = 0, followRef = 0;  // ref = object size (canvas fraction) at attach time
    bool followScale = false;
    // camera follow: this (video) clip is moved/zoomed so the tracked object stays centred
    std::string camTrack;
    double camZoom = 2.0, camSmooth = 0.3;
    bool camInside = true;
    // ---- basic editing extras ----
    bool flipH = false, flipV = false;
    bool freeze = false;     // show the frame at `in` for the whole duration (no audio)
    bool reverse = false;    // play the source range backwards
    bool keepPitch = true;   // speed changes keep the voice pitch
    // ---- audio ----
    double denoise = 0;      // 0 = off .. 1 = strong spectral noise reduction
    double gainDb = 0;       // extra gain (set by loudness normalisation)
    bool duck = false;       // get quieter while other (non-ducked) audio plays, e.g. music under a voice
    double duckDb = -12;
    std::string voiceFx;     // "" chipmunk deep robot echo radio telephone megaphone hall
    Anim speedCurve{1};      // keyframes "speed": variable speed (ramps); overrides `speed` when animated
    std::string group;       // clips with the same group move/select together
    // ---- picture ----
    std::string bgFill;      // "" | "blur" | "color": fill the canvas behind this clip
    double bgBlur = 0.6;
    RGBA bgColor{0, 0, 0, 255};
    std::string blend = "normal";  // normal multiply screen overlay add lighten darken soft_light difference
    bool chroma = false;
    RGBA chromaColor{0, 255, 0, 255};
    double chromaSim = 0.25, chromaSmooth = 0.08, chromaSpill = 0.6;
    std::string maskType;    // "" | rect | circle | line | band
    double maskX = 0.5, maskY = 0.5, maskW = 0.6, maskH = 0.6, maskRot = 0, maskFeather = 0.03, maskRound = 0;
    bool maskInvert = false;
    double temperature = 0, tint = 0, hue = 0, highlights = 0, shadows = 0, vignette = 0, sharpen = 0;
    std::vector<std::pair<double, double>> curve;  // master tone curve points (0..1)
    std::string lut; double lutMix = 1;            // .cube 3D LUT
    CornerPin pin;                                 // perspective: draw into 4 corners
    bool cutout = false;                           // keep only the person/character (needs `vedit cutout` analysis)
    std::string cutoutOf;                          // linked cut-out copy: picture, timing and look follow this clip
    double stabStrength = 0;                       // 0 = off
    std::vector<std::array<float, 3>> stabData;    // [source t, x, y] cumulative camera motion (normalised)
    // ---- effect clip (adjustment layer: processes everything below it) ----
    std::string effect;      // shake zoom_pulse blur glitch rgb_split flash vhs pixelate letterbox invert grain vignette mirror
    double fxIntensity = 0.5, fxSpeed = 1;
    bool beatSync = false;   // pulse on the music's beats instead of a fixed rate
    double beatEvery = 1;    // 1 = every beat, 2 = every 2nd, 4 = once a bar, 0.5 = twice per beat
    // ---- shape clip ----
    std::string shape;       // rect circle ring triangle star heart arrow line check cross bubble
    double shapeW = 300, shapeH = 300;

    double end() const { return start + duration; }
    // source time at local timeline time lt (handles speed curves, reverse and freeze)
    double sourceAt(double lt) const;
    // inverse of sourceAt: local timeline time showing source time src (clamped to the clip)
    double localOf(double src) const;
    double sourceSpan() const { return std::fabs(sourceAt(duration) - sourceAt(0)); }
    double speedAt(double lt) const { return speedCurve.animated() ? std::max(0.01, speedCurve.at(lt)) : speed; }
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

struct Marker { double t = 0; std::string label; RGBA color{255, 204, 0, 255}; };

struct Project {
    Settings settings;
    std::vector<Marker> markers;
    std::vector<Track> tracks;  // visual tracks: later tracks are drawn on top
    std::vector<std::string> media;  // media bin (imported files, as written in clips)
    std::vector<ObjTrack> objTracks; // tracked objects
    std::string path, dir;      // file location (dir used to resolve relative media paths)

    double duration() const;
    Clip* findClip(const std::string& id, int* trackIndex = nullptr);
    const Clip* findClip(const std::string& id, int* trackIndex = nullptr) const;
    Track* findTrack(const std::string& id);
    ObjTrack* findObjTrack(const std::string& id);
    const ObjTrack* findObjTrack(const std::string& id) const { return const_cast<Project*>(this)->findObjTrack(id); }
    std::string newObjTrackId() const;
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
enum class EnvKind { Opacity, Scale, DX, DY, WipeL, WipeR, WipeU, WipeD, Reveal, Volume, Rot, Shape };
struct Env { EnvKind kind; double t0, t1, v0, v1; Ease e = Ease::InOut; };

struct Layer {
    const Clip* clip = nullptr;
    int track = 0, order = 0;
    double start = 0, end = 0;  // timeline span incl. transition tail
    std::vector<Env> envs;
    // geometry context (for tracking-driven positions)
    double canvasW = 1920, canvasH = 1080;
    int nativeW = 0, nativeH = 0;
    const ObjTrack* follow = nullptr;      // object this layer is attached to
    const Layer* followSrc = nullptr;      // layer showing that object
    std::vector<const Layer*> followSrcs;  // all layers that can show it (split parts); the active one is used
    const ObjTrack* cam = nullptr;         // camera-follow track
    std::shared_ptr<std::vector<TrackPoint>> camPath;  // smoothed path for the camera
    std::shared_ptr<std::vector<std::array<float, 3>>> stabCorr;  // [t, dx, dy] stabilisation correction (normalised)
    double stabZoom = 1;
    int shape = 0;  // transition reveal shape (see transitionCoverage), progress = env(Shape)
    double env(EnvKind k, double local) const;
};

struct LayerState {  // evaluated properties at a point in time
    double x, y, scale, rotation, opacity, volume;
    double wipeL = 0, wipeR = 1, wipeT = 0, wipeB = 1;  // visible uv window
    double reveal = 1;
    int shape = 0; double shapeP = 1;  // transition reveal shape and its progress (1 = fully shown)
    double srcTime;  // source time in seconds
};

struct Timeline {
    std::vector<Layer> visual;  // in draw order (bottom first)
    std::vector<Layer> audio;
    double duration = 0;
    std::vector<double> beats;  // music beats on the timeline (seconds), when beat-synced effects exist
    double beatPeriod = 0.5;
    std::shared_ptr<std::deque<Clip>> synth;  // effect layers made by transitions (blur, glitch, flash...)
    static Timeline build(const Project& p);
    static LayerState eval(const Layer& l, double t, int depth = 0);
};

// Transition reveal shapes: coverage (0..1) of the incoming clip at layer uv (0..1), progress p (0..1).
// aspect = layer width / height. Shared by the renderer and the GUI previews.
int transitionShape(const std::string& type);
float transitionCoverage(int shape, float u, float v, float p, float aspect);

// Displayed size (canvas px) of a visual layer at a given scale; false if unknown (e.g. text).
bool layerDisplaySize(const Layer& l, double scale, double& dw, double& dh);
// Map a point given in normalised SOURCE coordinates of layer l (state s) to canvas pixels.
void sourceToCanvas(const Layer& l, const LayerState& s, double u, double v, double& X, double& Y);
// Inverse: canvas pixel -> normalised source coordinates.
void canvasToSource(const Layer& l, const LayerState& s, double X, double Y, double& u, double& v);

// Where a tracked object is on the canvas at timeline time t (pixels; size = sqrt(w*h) in canvas px).
bool objectOnCanvas(const Timeline& tl, const ObjTrack& tr, double t, double& X, double& Y, double& size);
std::vector<const Layer*> trackSourceLayers(const Timeline& tl, const ObjTrack& ot, const Layer* except);

// validation for CLI/AI: warnings (missing media, overlaps, out-of-range in/out)
std::vector<std::string> validateProject(const Project& p);

}  // namespace ve
