#include "project.hpp"
#include "media.hpp"
#include "beats.hpp"
#include <algorithm>
#include <cmath>
#include <set>

namespace ve {

const char* easeName(Ease e) {
    switch (e) { case Ease::InOut: return "ease"; case Ease::In: return "in"; case Ease::Out: return "out"; case Ease::Hold: return "hold"; default: return "linear"; }
}
Ease parseEase(const std::string& s) {
    if (s == "ease" || s == "inout" || s == "ease-in-out" || s == "smooth") return Ease::InOut;
    if (s == "in" || s == "ease-in") return Ease::In;
    if (s == "out" || s == "ease-out") return Ease::Out;
    if (s == "hold" || s == "step") return Ease::Hold;
    return Ease::Linear;
}
double applyEase(Ease e, double x) {
    x = std::clamp(x, 0.0, 1.0);
    switch (e) {
        case Ease::InOut: return x * x * (3 - 2 * x);
        case Ease::In: return x * x;
        case Ease::Out: return 1 - (1 - x) * (1 - x);
        case Ease::Hold: return x < 1 ? 0 : 1;
        default: return x;
    }
}
double Anim::at(double t) const {
    if (keys.empty()) return base;
    if (t <= keys.front().t) return keys.front().v;
    if (t >= keys.back().t) return keys.back().v;
    for (size_t i = 0; i + 1 < keys.size(); i++) {
        const Key& a = keys[i]; const Key& b = keys[i + 1];
        if (t < b.t) {
            double span = b.t - a.t;
            double f = span > 1e-9 ? (t - a.t) / span : 1;
            return a.v + (b.v - a.v) * applyEase(a.e, f);
        }
    }
    return keys.back().v;
}

const char* clipTypeName(ClipType t) {
    switch (t) {
        case ClipType::Image: return "image"; case ClipType::Audio: return "audio"; case ClipType::Text: return "text";
        case ClipType::Color: return "color"; case ClipType::Effect: return "effect"; case ClipType::Shape: return "shape"; default: return "video";
    }
}

double Clip::sourceAt(double lt) const {
    if (freeze) return in;
    lt = std::max(0.0, lt);
    double over = 0;  // beyond the clip end (transition tails) keep playing forward at the last speed
    if (lt > duration) { over = lt - duration; lt = duration; }
    auto integral = [&](double a) -> double {
        if (!speedCurve.animated()) return a * speed;
        // integrate the (piecewise eased) speed curve numerically; keys are few
        const int N = 64;
        double s = 0, h = a / N;
        for (int i = 0; i < N; i++) s += std::max(0.01, speedCurve.at((i + 0.5) * h)) * h;
        return s;
    };
    if (!reverse) return in + integral(lt) + over * (speedCurve.animated() ? std::max(0.01, speedCurve.at(duration)) : speed);
    return std::max(in, in + integral(duration) - integral(lt) - 1e-4 - over * speed);
}
double Clip::localOf(double src) const {
    if (freeze) return 0;
    double a = sourceAt(0), b = sourceAt(duration);
    bool up = b >= a;
    double lo = 0, hi = duration;
    for (int k = 0; k < 40; k++) {
        double m = (lo + hi) / 2;
        if ((sourceAt(m) < src) == up) lo = m; else hi = m;
    }
    return (lo + hi) / 2;
}
bool isVisual(ClipType t) { return t != ClipType::Audio; }
ClipType guessTypeFromPath(const std::string& path) {
    std::string e = extLower(path);
    static const std::set<std::string> img{"png", "jpg", "jpeg", "bmp", "gif", "tif", "tiff", "webp", "heic", "jxr", "ico"};
    static const std::set<std::string> aud{"mp3", "wav", "aac", "m4a", "flac", "ogg", "opus", "wma", "aiff", "aif"};
    if (img.count(e)) return ClipType::Image;
    if (aud.count(e)) return ClipType::Audio;
    return ClipType::Video;
}

// ---------------- JSON <-> model ----------------
static bool animFromJson(const Json& j, Anim& a) {
    if (j.isNum()) { a.base = j.num(); a.keys.clear(); return true; }
    return false;
}
static void keysFromJson(const Json& arr, Anim& a) {
    a.keys.clear();
    for (auto& k : arr.items()) {
        Key key;
        if (k.isArr()) {
            key.t = k[0].num(); key.v = k[1].num();
            if (k[2].isStr()) key.e = parseEase(k[2].str());
        } else if (k.isObj()) {
            key.t = k.get("t", 0.0); key.v = k.get("v", 0.0);
            key.e = parseEase(k.get("ease", "linear"));
        } else continue;
        a.keys.push_back(key);
    }
    std::sort(a.keys.begin(), a.keys.end(), [](const Key& x, const Key& y) { return x.t < y.t; });
    if (!a.keys.empty()) a.base = a.keys.front().v;
}
static Json keysToJson(const Anim& a) {
    Json arr = Json::array();
    for (auto& k : a.keys) {
        Json e = Json::array();
        e.push(k.t); e.push(k.v);
        if (k.e != Ease::Linear) e.push(easeName(k.e));
        arr.push(e);
    }
    return arr;
}
static void effectFromJson(const Json& j, Effect& e, double defDur) {
    if (j.isStr()) { e.type = j.str(); e.dur = defDur; }
    else if (j.isObj()) { e.type = j.get("type", ""); e.dur = j.get("duration", defDur); }
    else if (j.isNull()) { e.type.clear(); }
    if (e.type == "none") e.type.clear();
}
static Json effectToJson(const Effect& e, double defDur) {
    if (std::fabs(e.dur - defDur) < 1e-9) return Json(e.type);
    Json o = Json::object(); o["type"] = e.type; o["duration"] = e.dur; return o;
}
static bool colorField(const Json& j, const char* k, RGBA& c, std::string& err) {
    if (!j.has(k)) return true;
    if (!parseColor(j[k].str(), c)) { err = std::string("bad color for '") + k + "': " + j[k].dump(0); return false; }
    return true;
}

bool clipFromJson(const Json& j, Clip& c, std::string& err) {
    if (!j.isObj()) { err = "clip must be an object"; return false; }
    c.id = j.get("id", c.id.c_str());
    c.src = j.get("src", c.src.c_str());
    c.note = j.get("note", c.note.c_str());
    if (j.has("type")) {
        std::string t = j["type"].str();
        if (t == "video") c.type = ClipType::Video; else if (t == "image") c.type = ClipType::Image;
        else if (t == "audio") c.type = ClipType::Audio; else if (t == "text") c.type = ClipType::Text;
        else if (t == "color") c.type = ClipType::Color;
        else if (t == "effect") c.type = ClipType::Effect;
        else if (t == "shape") c.type = ClipType::Shape;
        else { err = "unknown clip type '" + t + "'"; return false; }
    } else if (j.has("text")) c.type = ClipType::Text;
    else if (j.has("effect") && !j.has("src")) c.type = ClipType::Effect;
    else if (j.has("shape") && !j.has("src")) c.type = ClipType::Shape;
    else if (j.has("fill") && !j.has("src")) c.type = ClipType::Color;
    else if (!c.src.empty()) c.type = guessTypeFromPath(c.src);
    c.start = j.get("start", c.start);
    c.in = j.get("in", c.in);
    c.duration = j.get("duration", c.duration);
    if (j.has("end") && !j.has("duration")) c.duration = j["end"].num() - c.start;
    c.speed = j.get("speed", c.speed);
    if (c.speed <= 0.01) c.speed = 0.01;
    c.volume = j.get("volume", c.volume);
    c.vol.base = c.volume;
    c.mute = j.getBool("mute", c.mute);
    c.fadeIn = j.get("fade_in", c.fadeIn);
    c.fadeOut = j.get("fade_out", c.fadeOut);
    animFromJson(j["x"], c.x); animFromJson(j["y"], c.y); animFromJson(j["scale"], c.scale);
    animFromJson(j["rotation"], c.rotation); animFromJson(j["opacity"], c.opacity);
    const Json& kf = j["keyframes"];
    if (kf.isObj()) {
        for (auto& [k, v] : kf.members()) {
            Anim* a = k == "x" ? &c.x : k == "y" ? &c.y : k == "scale" ? &c.scale : k == "rotation" ? &c.rotation
                    : k == "opacity" ? &c.opacity : k == "volume" ? &c.vol : k == "speed" ? &c.speedCurve : nullptr;
            if (!a) { err = "unknown keyframe property '" + k + "' (x,y,scale,rotation,opacity,volume,speed)"; return false; }
            keysFromJson(v, *a);
        }
    }
    c.fit = j.get("fit", c.fit.c_str());
    const Json& cr = j["crop"];
    if (cr.isObj()) { c.cropL = cr.get("left", 0.0); c.cropT = cr.get("top", 0.0); c.cropR = cr.get("right", 0.0); c.cropB = cr.get("bottom", 0.0); }
    c.brightness = j.get("brightness", c.brightness);
    c.contrast = j.get("contrast", c.contrast);
    c.saturation = j.get("saturation", c.saturation);
    c.filter = j.get("filter", c.filter.c_str());
    if (c.filter == "none") c.filter.clear();
    if (j.has("transition")) effectFromJson(j["transition"], c.transition, 0.5);
    if (j.has("anim_in")) effectFromJson(j["anim_in"], c.animIn, 0.4);
    if (j.has("anim_out")) effectFromJson(j["anim_out"], c.animOut, 0.4);
    c.flipH = j.getBool("flip_h", c.flipH); c.flipV = j.getBool("flip_v", c.flipV);
    c.freeze = j.getBool("freeze", c.freeze); c.reverse = j.getBool("reverse", c.reverse);
    c.keepPitch = j.getBool("keep_pitch", c.keepPitch);
    c.denoise = std::clamp(j.get("denoise", c.denoise), 0.0, 1.0);
    c.gainDb = std::clamp(j.get("gain_db", c.gainDb), -30.0, 30.0);
    c.duck = j.getBool("duck", c.duck);
    c.duckDb = std::clamp(j.get("duck_db", c.duckDb), -40.0, 0.0);
    c.voiceFx = j.get("voice_fx", c.voiceFx.c_str());
    if (c.voiceFx == "none") c.voiceFx.clear();
    c.group = j.get("group", c.group.c_str());
    c.bgFill = j.get("background_fill", c.bgFill.c_str());
    c.bgBlur = j.get("background_blur", c.bgBlur);
    if (!colorField(j, "background_color", c.bgColor, err)) return false;
    c.blend = j.get("blend", c.blend.c_str());
    if (j.has("chroma")) {
        const Json& k = j["chroma"];
        c.chroma = !k.isNull() && !(k.isBool() && !k.boolean());
        if (k.isObj()) {
            if (!colorField(k, "color", c.chromaColor, err)) return false;
            c.chromaSim = k.get("similarity", c.chromaSim); c.chromaSmooth = k.get("smoothness", c.chromaSmooth); c.chromaSpill = k.get("spill", c.chromaSpill);
        }
    }
    if (j.has("mask")) {
        const Json& m = j["mask"];
        if (m.isNull() || (m.isStr() && (m.str().empty() || m.str() == "none"))) c.maskType.clear();
        else if (m.isStr()) c.maskType = m.str();
        else {
            c.maskType = m.get("type", c.maskType.c_str());
            c.maskX = m.get("x", c.maskX); c.maskY = m.get("y", c.maskY); c.maskW = m.get("w", c.maskW); c.maskH = m.get("h", c.maskH);
            c.maskRot = m.get("rotation", c.maskRot); c.maskFeather = m.get("feather", c.maskFeather); c.maskRound = m.get("round", c.maskRound);
            c.maskInvert = m.getBool("invert", c.maskInvert);
        }
    }
    c.temperature = j.get("temperature", c.temperature); c.tint = j.get("tint", c.tint); c.hue = j.get("hue", c.hue);
    c.highlights = j.get("highlights", c.highlights); c.shadows = j.get("shadows", c.shadows);
    c.vignette = j.get("vignette", c.vignette); c.sharpen = j.get("sharpen", c.sharpen);
    if (j.has("curve")) {
        c.curve.clear();
        for (auto& pt : j["curve"].items()) if (pt.isArr()) c.curve.push_back({pt[(size_t)0].num(), pt[(size_t)1].num()});
        std::sort(c.curve.begin(), c.curve.end());
    }
    c.lut = j.get("lut", c.lut.c_str()); c.lutMix = j.get("lut_mix", c.lutMix);
    if (j.has("stabilize")) {
        const Json& s = j["stabilize"];
        if (s.isNum()) c.stabStrength = s.num();
        else if (s.isObj()) {
            c.stabStrength = s.get("strength", c.stabStrength);
            if (s["data"].isArr()) {
                c.stabData.clear();
                for (auto& d : s["data"].items()) c.stabData.push_back({(float)d[(size_t)0].num(), (float)d[(size_t)1].num(), (float)d[(size_t)2].num()});
            }
        } else if (s.isNull()) { c.stabStrength = 0; c.stabData.clear(); }
    }
    if (j.has("corner_pin")) {
        const Json& q = j["corner_pin"];
        auto corners = [&](const Json& a) {
            if (!a.isArr() || a.size() != 4) return false;
            for (size_t i = 0; i < 4; i++) { if (!a[i].isArr() || a[i].size() < 2) return false; c.pin.c[i * 2] = a[i][(size_t)0].num(); c.pin.c[i * 2 + 1] = a[i][(size_t)1].num(); }
            return true;
        };
        if (q.isNull() || (q.isBool() && !q.boolean())) { c.pin.on = false; c.pin.keys.clear(); }
        else if (q.isArr()) { if (!corners(q)) { err = "corner_pin: expected [[x,y],[x,y],[x,y],[x,y]] (TL TR BR BL)"; return false; } c.pin.on = true; }
        else if (q.isObj()) {
            c.pin.on = q.getBool("on", true);
            if (q.has("corners") && !corners(q["corners"])) { err = "corner_pin.corners: expected 4 [x,y] points (TL TR BR BL)"; return false; }
            c.pin.depthBlur = std::clamp(q.get("depth_blur", c.pin.depthBlur), 0.0, 1.0);
            if (q.has("keys")) {
                c.pin.keys.clear();
                for (auto& k : q["keys"].items()) {
                    if (!k.isArr() || k.size() != 9) { err = "corner_pin.keys: each key is [t, x0,y0, x1,y1, x2,y2, x3,y3]"; return false; }
                    std::array<double, 9> e; for (size_t i = 0; i < 9; i++) e[i] = k[i].num();
                    c.pin.keys.push_back(e);
                }
                std::sort(c.pin.keys.begin(), c.pin.keys.end(), [](auto& a, auto& b) { return a[0] < b[0]; });
            }
        }
    }
    c.cutout = j.getBool("cutout", c.cutout);
    c.cutoutOf = j.get("cutout_of", c.cutoutOf.c_str());
    c.effect = j.get("effect", c.effect.c_str());
    c.fxIntensity = j.get("intensity", c.fxIntensity); c.fxSpeed = j.get("fx_speed", c.fxSpeed);
    c.beatSync = j.getBool("beat_sync", c.beatSync); c.beatEvery = j.get("beat_every", c.beatEvery);
    c.shape = j.get("shape", c.shape.c_str());
    c.shapeW = j.get("width", c.shapeW); c.shapeH = j.get("height", c.shapeH);
    if (j.has("follow")) {
        const Json& f = j["follow"];
        if (f.isNull() || (f.isStr() && f.str().empty())) c.followTrack.clear();
        else if (f.isStr()) c.followTrack = f.str();
        else {
            c.followTrack = f.get("tracker", c.followTrack.c_str());
            c.followDx = f.get("dx", c.followDx); c.followDy = f.get("dy", c.followDy);
            c.followScale = f.getBool("scale", c.followScale); c.followRef = f.get("ref", c.followRef);
        }
    }
    if (j.has("camera")) {
        const Json& f = j["camera"];
        if (f.isNull() || (f.isStr() && f.str().empty())) c.camTrack.clear();
        else if (f.isStr()) c.camTrack = f.str();
        else {
            c.camTrack = f.get("tracker", c.camTrack.c_str());
            c.camZoom = f.get("zoom", c.camZoom); c.camSmooth = f.get("smooth", c.camSmooth);
            c.camInside = f.getBool("inside", c.camInside);
        }
    }
    c.text = j.get("text", c.text.c_str());
    c.font = j.get("font", c.font.c_str());
    c.align = j.get("align", c.align.c_str());
    c.size = j.get("size", c.size);
    c.strokeWidth = j.get("stroke_width", c.strokeWidth);
    c.maxWidth = j.get("max_width", c.maxWidth);
    c.bold = j.getBool("bold", c.bold);
    c.italic = j.getBool("italic", c.italic);
    c.shadow = j.getBool("shadow", c.shadow);
    if (!colorField(j, "color", c.color, err) || !colorField(j, "bg", c.bg, err) ||
        !colorField(j, "stroke", c.stroke, err) || !colorField(j, "fill", c.fill, err)) return false;
    // keep values in ranges the renderer can handle (hand/AI-written JSON can contain anything)
    c.speed = std::clamp(c.speed, 0.01, 100.0);
    c.in = std::max(0.0, c.in);
    c.fadeIn = std::max(0.0, c.fadeIn); c.fadeOut = std::max(0.0, c.fadeOut);
    c.size = std::clamp(c.size, 1.0, 2000.0);
    c.strokeWidth = std::clamp(c.strokeWidth, 0.0, 200.0);
    c.maxWidth = std::clamp(c.maxWidth, 0.05, 10.0);
    c.shapeW = std::clamp(c.shapeW, 1.0, 16384.0); c.shapeH = std::clamp(c.shapeH, 1.0, 16384.0);
    c.camZoom = std::clamp(c.camZoom, 0.1, 20.0);
    c.lutMix = std::clamp(c.lutMix, 0.0, 1.0);
    c.fxIntensity = std::clamp(c.fxIntensity, 0.0, 2.0); c.fxSpeed = std::clamp(c.fxSpeed, 0.05, 20.0);
    c.beatEvery = c.beatEvery < 0.75 ? 0.5 : c.beatEvery < 1.5 ? 1 : c.beatEvery < 3 ? 2 : 4;
    c.maskFeather = std::clamp(c.maskFeather, 0.0, 1.0);
    for (auto& k : c.speedCurve.keys) k.v = std::clamp(k.v, 0.01, 100.0);
    return true;
}

Json clipToJson(const Clip& c) {
    Clip d;  // defaults
    Json j = Json::object();
    j["id"] = c.id;
    j["type"] = clipTypeName(c.type);
    if (!c.src.empty()) j["src"] = c.src;
    if (c.type == ClipType::Text) j["text"] = c.text;
    j["start"] = c.start;
    j["duration"] = c.duration;
    if (c.type == ClipType::Video || c.type == ClipType::Audio) {
        j["in"] = c.in;
        if (c.speed != 1) j["speed"] = c.speed;
        if (c.volume != 1) j["volume"] = c.volume;
        if (c.mute) j["mute"] = true;
    }
    if (c.fadeIn > 0) j["fade_in"] = c.fadeIn;
    if (c.fadeOut > 0) j["fade_out"] = c.fadeOut;
    if (isVisual(c.type)) {
        auto put = [&](const char* k, const Anim& a, double def) { if (!a.animated() && std::fabs(a.base - def) > 1e-9) j[k] = a.base; };
        put("x", c.x, 0.5); put("y", c.y, 0.5); put("scale", c.scale, 1); put("rotation", c.rotation, 0); put("opacity", c.opacity, 1);
        if (c.fit != d.fit && c.type != ClipType::Text) j["fit"] = c.fit;
        if (c.cropL || c.cropT || c.cropR || c.cropB) {
            Json cr = Json::object(); cr["left"] = c.cropL; cr["top"] = c.cropT; cr["right"] = c.cropR; cr["bottom"] = c.cropB;
            j["crop"] = cr;
        }
        if (c.brightness != 0) j["brightness"] = c.brightness;
        if (c.contrast != 1) j["contrast"] = c.contrast;
        if (c.saturation != 1) j["saturation"] = c.saturation;
        if (!c.filter.empty()) j["filter"] = c.filter;
        if (!c.transition.type.empty()) j["transition"] = effectToJson(c.transition, 0.5);
        if (!c.animIn.type.empty()) j["anim_in"] = effectToJson(c.animIn, 0.4);
        if (!c.animOut.type.empty()) j["anim_out"] = effectToJson(c.animOut, 0.4);
    }
    if (c.type == ClipType::Text) {
        j["font"] = c.font; j["size"] = c.size; j["color"] = colorToHex(c.color);
        if (!c.bold) j["bold"] = false;
        if (c.italic) j["italic"] = true;
        if (c.align != "center") j["align"] = c.align;
        if (c.bg.a) j["bg"] = colorToHex(c.bg);
        if (c.strokeWidth > 0) { j["stroke"] = colorToHex(c.stroke); j["stroke_width"] = c.strokeWidth; }
        if (c.shadow) j["shadow"] = true;
        if (c.maxWidth != d.maxWidth) j["max_width"] = c.maxWidth;
    }
    if (c.type == ClipType::Color) j["fill"] = colorToHex(c.fill);
    Json kf = Json::object();
    auto putk = [&](const char* k, const Anim& a) { if (a.animated()) kf[k] = keysToJson(a); };
    putk("x", c.x); putk("y", c.y); putk("scale", c.scale); putk("rotation", c.rotation); putk("opacity", c.opacity); putk("volume", c.vol); putk("speed", c.speedCurve);
    if (kf.size()) j["keyframes"] = kf;
    if (c.flipH) j["flip_h"] = true;
    if (c.flipV) j["flip_v"] = true;
    if (c.freeze) j["freeze"] = true;
    if (c.reverse) j["reverse"] = true;
    if (!c.keepPitch) j["keep_pitch"] = false;
    if (c.denoise > 0) j["denoise"] = c.denoise;
    if (std::fabs(c.gainDb) > 1e-6) j["gain_db"] = std::round(c.gainDb * 100) / 100;
    if (c.duck) { j["duck"] = true; if (c.duckDb != -12) j["duck_db"] = c.duckDb; }
    if (!c.voiceFx.empty()) j["voice_fx"] = c.voiceFx;
    if (!c.group.empty()) j["group"] = c.group;
    if (!c.bgFill.empty()) { j["background_fill"] = c.bgFill; if (c.bgFill == "blur") j["background_blur"] = c.bgBlur; else j["background_color"] = colorToHex(c.bgColor); }
    if (c.blend != "normal" && !c.blend.empty()) j["blend"] = c.blend;
    if (c.chroma) {
        Json k = Json::object(); k["color"] = colorToHex(c.chromaColor); k["similarity"] = c.chromaSim; k["smoothness"] = c.chromaSmooth; k["spill"] = c.chromaSpill;
        j["chroma"] = k;
    }
    if (!c.maskType.empty()) {
        Json m = Json::object(); m["type"] = c.maskType; m["x"] = c.maskX; m["y"] = c.maskY; m["w"] = c.maskW; m["h"] = c.maskH;
        if (c.maskRot) m["rotation"] = c.maskRot;
        m["feather"] = c.maskFeather;
        if (c.maskRound) m["round"] = c.maskRound;
        if (c.maskInvert) m["invert"] = true;
        j["mask"] = m;
    }
    auto putd = [&](const char* k, double v) { if (std::fabs(v) > 1e-9) j[k] = v; };
    putd("temperature", c.temperature); putd("tint", c.tint); putd("hue", c.hue); putd("highlights", c.highlights);
    putd("shadows", c.shadows); putd("vignette", c.vignette); putd("sharpen", c.sharpen);
    if (!c.curve.empty()) { Json a = Json::array(); for (auto& pt : c.curve) { Json e = Json::array(); e.push(pt.first); e.push(pt.second); a.push(e); } j["curve"] = a; }
    if (!c.lut.empty()) { j["lut"] = c.lut; if (c.lutMix != 1) j["lut_mix"] = c.lutMix; }
    if (c.pin.on || !c.pin.keys.empty()) {
        auto r5 = [](double v) { return std::round(v * 100000) / 100000; };
        Json q = Json::object();
        if (!c.pin.on) q["on"] = false;
        Json cs = Json::array();
        for (int i = 0; i < 4; i++) { Json e = Json::array(); e.push(r5(c.pin.c[i * 2])); e.push(r5(c.pin.c[i * 2 + 1])); cs.push(e); }
        q["corners"] = cs;
        if (c.pin.depthBlur > 0) q["depth_blur"] = c.pin.depthBlur;
        if (!c.pin.keys.empty()) {
            Json ks = Json::array();
            for (auto& k : c.pin.keys) { Json e = Json::array(); e.push(std::round(k[0] * 1000) / 1000); for (int i = 1; i < 9; i++) e.push(r5(k[i])); ks.push(e); }
            q["keys"] = ks;
        }
        j["corner_pin"] = q;
    }
    if (c.cutout) j["cutout"] = true;
    if (!c.cutoutOf.empty()) j["cutout_of"] = c.cutoutOf;
    if (c.stabStrength > 0 || !c.stabData.empty()) {
        Json s = Json::object(); s["strength"] = c.stabStrength;
        Json d = Json::array();
        for (auto& q : c.stabData) { Json e = Json::array(); e.push(std::round(q[0] * 1000) / 1000); e.push(std::round(q[1] * 100000) / 100000); e.push(std::round(q[2] * 100000) / 100000); d.push(e); }
        s["data"] = d;
        j["stabilize"] = s;
    }
    if (c.type == ClipType::Effect) {
        j["effect"] = c.effect; j["intensity"] = c.fxIntensity; if (c.fxSpeed != 1) j["fx_speed"] = c.fxSpeed;
        if (c.beatSync) { j["beat_sync"] = true; if (c.beatEvery != 1) j["beat_every"] = c.beatEvery; }
    }
    if (c.type == ClipType::Shape) { j["shape"] = c.shape; j["width"] = c.shapeW; j["height"] = c.shapeH; j["fill"] = colorToHex(c.fill);
        if (c.strokeWidth > 0) { j["stroke"] = colorToHex(c.stroke); j["stroke_width"] = c.strokeWidth; } }
    if (!c.followTrack.empty()) {
        Json f = Json::object(); f["tracker"] = c.followTrack; f["dx"] = c.followDx; f["dy"] = c.followDy;
        if (c.followScale) { f["scale"] = true; f["ref"] = c.followRef; }
        j["follow"] = f;
    }
    if (!c.camTrack.empty()) {
        Json f = Json::object(); f["tracker"] = c.camTrack; f["zoom"] = c.camZoom; f["smooth"] = c.camSmooth;
        if (!c.camInside) f["inside"] = false;
        j["camera"] = f;
    }
    if (!c.note.empty()) j["note"] = c.note;
    return j;
}

Json Project::toJson() const {
    Json j = Json::object();
    j["format"] = "vedit-project";
    j["version"] = 1;
    Json s = Json::object();
    s["width"] = settings.width; s["height"] = settings.height; s["fps"] = settings.fps;
    s["background"] = colorToHex(settings.background);
    s["sample_rate"] = settings.sampleRate;
    j["settings"] = s;
    Json tr = Json::array();
    for (auto& t : tracks) {
        Json tj = Json::object();
        tj["id"] = t.id;
        tj["kind"] = t.audio ? "audio" : "video";
        if (t.muted) tj["muted"] = true;
        if (t.hidden) tj["hidden"] = true;
        Json cl = Json::array();
        for (auto& c : t.clips) cl.push(clipToJson(c));
        tj["clips"] = cl;
        tr.push(tj);
    }
    j["tracks"] = tr;
    if (!markers.empty()) {
        Json ma = Json::array();
        for (auto& m : markers) { Json e = Json::object(); e["t"] = std::round(m.t * 1000) / 1000; if (!m.label.empty()) e["label"] = m.label; e["color"] = colorToHex(m.color); ma.push(e); }
        j["markers"] = ma;
    }
    if (!objTracks.empty()) {
        Json arr = Json::array();
        auto r4 = [](double v) { return std::round(v * 10000) / 10000; };
        for (auto& o : objTracks) {
            Json oj = Json::object();
            oj["id"] = o.id; oj["clip"] = o.clip;
            if (!o.src.empty()) oj["src"] = o.src;
            if (!o.name.empty()) oj["name"] = o.name;
            Json an = Json::array();
            for (auto& a : o.anchors) { Json e = Json::array(); e.push(r4(a.t)); e.push(r4(a.box.cx)); e.push(r4(a.box.cy)); e.push(r4(a.box.w)); e.push(r4(a.box.h)); an.push(e); }
            oj["anchors"] = an;
            Json pts = Json::array();
            for (auto& q : o.pts) { Json e = Json::array(); e.push(r4(q.t)); e.push(r4(q.cx)); e.push(r4(q.cy)); e.push(r4(q.w)); e.push(r4(q.h)); e.push(std::round(q.conf * 100) / 100); pts.push(e); }
            oj["points"] = pts;
            arr.push(oj);
        }
        j["trackers"] = arr;
    }
    if (!media.empty()) {
        Json m = Json::array();
        for (auto& s : media) m.push(s);
        j["media"] = m;
    }
    return j;
}

bool Project::fromJson(const Json& j, std::string& err) {
    if (!j.isObj()) { err = "project root must be an object"; return false; }
    Settings st;
    const Json& s = j["settings"];
    st.width = (int)s.get("width", 1920.0); st.height = (int)s.get("height", 1080.0);
    st.fps = s.get("fps", 30.0); st.sampleRate = (int)s.get("sample_rate", 48000.0);
    if (s.has("background") && !parseColor(s["background"].str(), st.background)) { err = "bad settings.background"; return false; }
    if (st.width < 16 || st.height < 16 || st.width > 8192 || st.height > 8192) { err = "settings.width/height out of range"; return false; }
    if (st.fps < 1 || st.fps > 240) { err = "settings.fps out of range"; return false; }
    st.width &= ~1; st.height &= ~1;
    std::vector<Track> tr;
    std::set<std::string> ids;
    int autoId = 1;
    for (auto& tj : j["tracks"].items()) {
        Track t;
        t.id = tj.get("id", "");
        std::string kind = tj.get("kind", tj.get("type", "video").c_str());
        t.audio = kind == "audio";
        t.muted = tj.getBool("muted", false);
        t.hidden = tj.getBool("hidden", false);
        for (auto& cj : tj["clips"].items()) {
            Clip c;
            if (!clipFromJson(cj, c, err)) { err = "track '" + t.id + "': " + err; return false; }
            if (c.id.empty() || ids.count(c.id)) {
                while (ids.count("c" + std::to_string(autoId))) autoId++;
                c.id = "c" + std::to_string(autoId);
            }
            ids.insert(c.id);
            if (t.audio && c.type != ClipType::Audio && c.type != ClipType::Video) { err = "clip '" + c.id + "': only audio/video clips allowed on audio track"; return false; }
            if (!t.audio && c.type == ClipType::Audio) { err = "clip '" + c.id + "': audio clip on a video track (use a track with kind=audio)"; return false; }
            t.clips.push_back(std::move(c));
        }
        tr.push_back(std::move(t));
    }
    // fill missing track ids
    int vn = 1, an = 1;
    std::set<std::string> tids;
    for (auto& t : tr) if (!t.id.empty()) tids.insert(t.id);
    for (auto& t : tr) if (t.id.empty()) {
        std::string id;
        do id = t.audio ? "A" + std::to_string(an++) : "V" + std::to_string(vn++); while (tids.count(id));
        t.id = id; tids.insert(id);
    }
    settings = st;
    tracks = std::move(tr);
    markers.clear();
    for (auto& mj : j["markers"].items()) {
        Marker m; m.t = mj.get("t", 0.0); m.label = mj.get("label", "");
        if (mj.has("color")) parseColor(mj["color"].str(), m.color);
        markers.push_back(m);
    }
    std::sort(markers.begin(), markers.end(), [](const Marker& a, const Marker& b) { return a.t < b.t; });
    objTracks.clear();
    for (auto& oj : j["trackers"].items()) {
        ObjTrack o;
        o.id = oj.get("id", ""); o.clip = oj.get("clip", ""); o.name = oj.get("name", ""); o.src = oj.get("src", "");
        for (auto& a : oj["anchors"].items()) o.anchors.push_back({a[(size_t)0].num(), {a[(size_t)1].num(), a[(size_t)2].num(), a[(size_t)3].num(), a[(size_t)4].num()}});
        for (auto& q : oj["points"].items()) {
            TrackPoint tp; tp.t = q[(size_t)0].num(); tp.cx = (float)q[(size_t)1].num(); tp.cy = (float)q[(size_t)2].num();
            tp.w = (float)q[(size_t)3].num(); tp.h = (float)q[(size_t)4].num(); tp.conf = (float)q[(size_t)5].num(1);
            o.pts.push_back(tp);
        }
        if (!o.id.empty()) objTracks.push_back(o);
    }
    media.clear();
    for (auto& m : j["media"].items()) if (m.isStr()) media.push_back(m.str());
    sortClips();
    return true;
}

bool Project::load(const std::string& p, std::string& err) {
    std::string text;
    if (!readFile(p, text)) { err = "cannot read " + p; return false; }
    Json j;
    if (!Json::parse(text, j, &err)) { err = "JSON error: " + err; return false; }
    path = absPath(p); dir = dirOf(path);
    return fromJson(j, err);
}
bool Project::save(const std::string& p) {
    if (!p.empty()) { path = absPath(p); dir = dirOf(path); }
    if (path.empty()) return false;
    return writeFileAtomic(path, toJson().dump(2) + "\n");
}

double Project::duration() const {
    double d = 0;
    for (auto& t : tracks) for (auto& c : t.clips) d = std::max(d, c.end());
    return d;
}
Clip* Project::findClip(const std::string& id, int* ti) {
    for (size_t i = 0; i < tracks.size(); i++)
        for (auto& c : tracks[i].clips) if (c.id == id) { if (ti) *ti = (int)i; return &c; }
    return nullptr;
}
const Clip* Project::findClip(const std::string& id, int* ti) const { return const_cast<Project*>(this)->findClip(id, ti); }
ObjTrack* Project::findObjTrack(const std::string& id) {
    for (auto& o : objTracks) if (o.id == id) return &o;
    return nullptr;
}
std::string Project::newObjTrackId() const {
    for (int n = 1;; n++) { std::string id = "obj" + std::to_string(n); if (!findObjTrack(id)) return id; }
}
Track* Project::findTrack(const std::string& id) {
    for (auto& t : tracks) if (t.id == id) return &t;
    return nullptr;
}
std::string Project::newClipId() const {
    for (int n = 1;; n++) { std::string id = "c" + std::to_string(n); if (!findClip(id)) return id; }
}
std::string Project::newTrackId(bool audio) const {
    for (int n = 1;; n++) {
        std::string id = (audio ? "A" : "V") + std::to_string(n);
        bool used = false;
        for (auto& t : tracks) if (t.id == id) used = true;
        if (!used) return id;
    }
}
void Project::addToBin(const std::string& src) {
    if (src.empty()) return;
    for (auto& m : media) if (m == src) return;
    media.push_back(src);
}
void Project::sortClips() {
    for (auto& t : tracks) std::stable_sort(t.clips.begin(), t.clips.end(), [](const Clip& a, const Clip& b) { return a.start < b.start; });
}

void CornerPin::at(double lt, double out[8]) const {
    if (keys.empty()) { for (int i = 0; i < 8; i++) out[i] = c[i]; return; }
    if (lt <= keys.front()[0]) { for (int i = 0; i < 8; i++) out[i] = keys.front()[i + 1]; return; }
    if (lt >= keys.back()[0]) { for (int i = 0; i < 8; i++) out[i] = keys.back()[i + 1]; return; }
    size_t lo = 0, hi = keys.size() - 1;
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (keys[m][0] <= lt) lo = m; else hi = m; }
    double f = (lt - keys[lo][0]) / std::max(1e-9, keys[hi][0] - keys[lo][0]);
    for (int i = 0; i < 8; i++) out[i] = keys[lo][i + 1] + (keys[hi][i + 1] - keys[lo][i + 1]) * f;
}
void CornerPin::setAt(double lt, const double v[8]) {
    if (keys.empty()) { for (int i = 0; i < 8; i++) c[i] = v[i]; return; }
    // a corner moved on a keyed (tracked) pin: shift every key by the same offset, so the tracking motion stays
    double cur[8];
    at(lt, cur);
    for (auto& k : keys) for (int i = 0; i < 8; i++) k[i + 1] += v[i] - cur[i];
    for (int i = 0; i < 8; i++) c[i] = v[i];
}

// ---------------- timeline resolution ----------------
double Layer::env(EnvKind k, double local) const {
    bool mul = k == EnvKind::Opacity || k == EnvKind::Scale || k == EnvKind::Volume || k == EnvKind::Reveal || k == EnvKind::Shape;
    double r = mul ? 1 : 0;
    if (k == EnvKind::WipeL || k == EnvKind::WipeU) r = 0;
    if (k == EnvKind::WipeR || k == EnvKind::WipeD) r = 1;
    for (auto& e : envs) {
        if (e.kind != k) continue;
        double v;
        if (local <= e.t0) v = e.v0;
        else if (local >= e.t1) v = e.v1;
        else v = e.v0 + (e.v1 - e.v0) * applyEase(e.e, (local - e.t0) / (e.t1 - e.t0));
        if (mul) r *= v;
        else if (k == EnvKind::DX || k == EnvKind::DY || k == EnvKind::Rot) r += v;
        else if (k == EnvKind::WipeL || k == EnvKind::WipeU) r = std::max(r, v);
        else r = std::min(r, v);
    }
    return r;
}

int transitionShape(const std::string& t) {
    static const char* names[] = {"", "circle", "diamond", "clock", "blinds", "barn", "squares", "heart", "stripes"};
    for (int i = 1; i < (int)(sizeof(names) / sizeof(*names)); i++) if (t == names[i]) return i;
    return 0;
}

static inline float hashCell(int x, int y) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xFFFFFF) / 16777216.f;
}

float transitionCoverage(int shape, float u, float v, float p, float aspect) {
    if (p >= 1) return 1;
    if (p <= 0) return 0;
    auto edge = [](float x, float soft) { float t = std::clamp(x / soft, 0.f, 1.f); return t * t * (3 - 2 * t); };
    float dx = (u - 0.5f) * aspect, dy = v - 0.5f;
    switch (shape) {
        case 1: {  // circle growing from the centre
            float maxR = std::sqrt(0.25f * aspect * aspect + 0.25f) + 0.02f;
            return edge(p * maxR - std::sqrt(dx * dx + dy * dy), 0.02f);
        }
        case 2: {  // diamond
            float maxR = 0.5f * aspect + 0.5f + 0.02f;
            return edge(p * maxR - (std::fabs(dx) + std::fabs(dy)), 0.02f);
        }
        case 3: {  // clock hand sweeping from 12 o'clock
            float a = std::atan2(dx, -dy);
            if (a < 0) a += 6.2831853f;
            return edge(p * 1.02f - a / 6.2831853f, 0.01f);
        }
        case 4: {  // horizontal blinds
            float f = v * 6 - std::floor(v * 6);
            return edge(p * 1.06f - f, 0.06f);
        }
        case 5: {  // barn doors opening from the centre line
            return edge(p * 1.04f - std::fabs(u - 0.5f) * 2, 0.04f);
        }
        case 6: {  // squares appearing in random order
            int n = 12, cx = (int)(u * n), cy = (int)(v * n / std::max(0.2f, aspect));
            return edge(p * 1.15f - hashCell(cx, cy), 0.15f);
        }
        case 7: {  // heart growing from the centre
            float R = p * p * 3.5f;  // classic heart curve (x^2+y^2-1)^3 - x^2 y^3 <= 0, about 2.3 units wide
            float x = dx / R * 2.6f, y = -dy / R * 2.6f + 0.25f;
            float a = x * x + y * y - 1;
            float f = a * a * a - x * x * y * y * y;
            if (f <= 0) return 1;
            // distance to the curve ~ f / |grad f|, converted back to layer uv for a ~1% soft edge
            float gx = 6 * a * a * x - 2 * x * y * y * y, gy = 6 * a * a * y - 3 * x * x * y * y;
            float d = f / std::max(1e-4f, std::sqrt(gx * gx + gy * gy)) * R / 2.6f;
            return 1 - edge(d, 0.012f);
        }
        case 8: {  // vertical bars dropping in one after another
            int n = 10, i = std::min(n - 1, (int)(u * n));
            float local = (p - i * 0.5f / n) / 0.5f;
            return edge(local * 1.05f - v, 0.05f);
        }
    }
    return 1;
}

static void addAnimPreset(Layer& L, const Effect& fx, bool in, double dur) {
    if (fx.type.empty()) return;
    double d = std::min(fx.dur, dur);
    if (d <= 0) return;
    double a = in ? 0 : dur - d, b = in ? d : dur;
    auto env = [&](EnvKind k, double from, double to, Ease e = Ease::Out) {
        if (in) L.envs.push_back({k, a, b, from, to, e});
        else L.envs.push_back({k, a, b, to, from, e == Ease::Out ? Ease::In : e});
    };
    const std::string& t = fx.type;
    bool fade = true;
    if (t == "fade") {}
    else if (t == "zoom_in") env(EnvKind::Scale, 0.6, 1);
    else if (t == "zoom_out") env(EnvKind::Scale, 1.5, 1);
    else if (t == "pop") { env(EnvKind::Scale, 0.3, 1, Ease::Out); }
    else if (t == "slide_up") env(EnvKind::DY, 0.08, 0);
    else if (t == "slide_down") env(EnvKind::DY, -0.08, 0);
    else if (t == "slide_left") env(EnvKind::DX, 0.08, 0);
    else if (t == "slide_right") env(EnvKind::DX, -0.08, 0);
    else if (t == "typewriter") { env(EnvKind::Reveal, 0, 1, Ease::Linear); fade = false; }
    else if (t == "spin") { env(EnvKind::Rot, in ? -180 : 180, 0, Ease::Out); env(EnvKind::Scale, 0.4, 1, Ease::Out); }
    else if (t == "drop") { env(EnvKind::DY, in ? -0.25 : 0.25, 0, Ease::Out); env(EnvKind::Scale, 1.15, 1, Ease::Out); }
    else if (int sh = transitionShape(t)) { if (!L.shape || in) L.shape = sh; env(EnvKind::Shape, 0, 1, Ease::InOut); fade = false; }
    else if (t == "wipe") { if (in) L.envs.push_back({EnvKind::WipeR, a, b, 0, 1, Ease::InOut}); else L.envs.push_back({EnvKind::WipeL, a, b, 0, 1, Ease::InOut}); fade = false; }
    if (fade) env(EnvKind::Opacity, 0, 1, Ease::Linear);
}

Timeline Timeline::build(const Project& p) {
    Timeline tl;
    int order = 0;
    for (size_t ti = 0; ti < p.tracks.size(); ti++) {
        const Track& tr = p.tracks[ti];
        std::vector<Layer> layers;
        for (size_t ci = 0; ci < tr.clips.size(); ci++) {
            const Clip* cp = &tr.clips[ci];
            if (cp->duration <= 0) continue;
            double spanA = cp->start, spanB = cp->end();
            if (cp->cutout && !cp->cutoutOf.empty()) {
                // linked cut-out copy: draw the original clip (same frame, position, crop, colour) through the
                // matte, only inside the copy's own span
                const Clip* o = p.findClip(cp->cutoutOf);
                if (o && o != cp && o->type == ClipType::Video && !o->cutout) {
                    if (!tl.synth) tl.synth = std::make_shared<std::deque<Clip>>();
                    Clip& e = tl.synth->emplace_back(*o);
                    e.id = cp->id; e.cutout = true; e.cutoutOf = o->id; e.mute = true;
                    e.transition = {}; e.pin = {}; e.bgFill.clear(); e.group = cp->group;
                    spanA = std::max(cp->start, o->start); spanB = std::min(cp->end(), o->end());
                    if (spanB - spanA < 1e-3) continue;
                    cp = &e;
                }
            }
            const Clip& c = *cp;
            Layer L; L.clip = &c; L.track = (int)ti; L.order = order++;
            L.start = spanA; L.end = spanB;
            if (c.fadeIn > 0) L.envs.push_back({EnvKind::Opacity, 0, c.fadeIn, 0, 1, Ease::Linear});
            if (c.fadeOut > 0) L.envs.push_back({EnvKind::Opacity, c.duration - c.fadeOut, c.duration, 1, 0, Ease::Linear});
            if (c.fadeIn > 0) L.envs.push_back({EnvKind::Volume, 0, c.fadeIn, 0, 1, Ease::Linear});
            if (c.fadeOut > 0) L.envs.push_back({EnvKind::Volume, c.duration - c.fadeOut, c.duration, 1, 0, Ease::Linear});
            addAnimPreset(L, c.animIn, true, c.duration);
            addAnimPreset(L, c.animOut, false, c.duration);
            layers.push_back(std::move(L));
        }
        // transitions: clip B with transition joins the previous clip A on the same track
        std::vector<Layer> fxLayers;  // effect layers some transitions add over the cut (blur, glitch, flash...)
        for (size_t i = 1; i < layers.size(); i++) {
            Layer& B = layers[i]; Layer& A = layers[i - 1];
            const Clip& bc = *B.clip; const Clip& ac = *A.clip;
            if (bc.transition.type.empty()) continue;
            if (bc.start - ac.end() > 0.05) continue;  // not adjacent
            double D = std::clamp(bc.transition.dur, std::min(0.05, bc.duration), std::min(bc.duration, 10.0));  // lo <= hi even for very short clips
            const std::string& t = bc.transition.type;
            double aEnd = ac.duration;  // A local time of the cut
            // an effect over both clips: rises to its peak at `peak` (fraction of D) and falls back
            auto addFx = [&](const char* eff, double inten, double peak = 0.5, double from = 0, double to = 1) {
                if (!tl.synth) tl.synth = std::make_shared<std::deque<Clip>>();
                Clip& e = tl.synth->emplace_back();
                e.type = ClipType::Effect; e.effect = eff; e.fxIntensity = inten; e.fxSpeed = 1;
                e.start = bc.start; e.duration = D; e.id = "~tr:" + bc.id;
                Layer F; F.clip = &e; F.track = (int)ti; F.order = 0;
                F.start = bc.start; F.end = bc.start + D;
                F.envs.push_back({EnvKind::Opacity, D * from, D * peak, 0, 1, Ease::InOut});
                F.envs.push_back({EnvKind::Opacity, D * peak, D * to, 1, 0, Ease::InOut});
                fxLayers.push_back(std::move(F));
            };
            if (t == "fade_black" || t == "dip") {
                double h = D / 2;
                A.envs.push_back({EnvKind::Opacity, aEnd - h, aEnd, 1, 0, Ease::InOut});
                B.envs.push_back({EnvKind::Opacity, 0, h, 0, 1, Ease::InOut});
                A.envs.push_back({EnvKind::Volume, aEnd - h, aEnd, 1, 0, Ease::Linear});
                B.envs.push_back({EnvKind::Volume, 0, h, 0, 1, Ease::Linear});
                continue;
            }
            // overlapping transitions: extend A's tail under B
            double overlap = std::max(0.0, ac.end() - bc.start);
            double ext = std::max(0.0, D - overlap);
            A.end = std::max(A.end, bc.start + D);
            (void)ext;
            double a0 = bc.start - ac.start, a1 = a0 + D;  // A-local window of the transition
            A.envs.push_back({EnvKind::Volume, a0, a1, 1, 0, Ease::Linear});
            B.envs.push_back({EnvKind::Volume, 0, D, 0, 1, Ease::Linear});
            auto cutMid = [&] { B.envs.push_back({EnvKind::Opacity, D * 0.47, D * 0.53, 0, 1, Ease::Linear}); };
            auto mixMid = [&](double w) { B.envs.push_back({EnvKind::Opacity, D * (0.5 - w / 2), D * (0.5 + w / 2), 0, 1, Ease::InOut}); };
            if (t == "crossfade" || t == "dissolve" || t == "fade") {
                B.envs.push_back({EnvKind::Opacity, 0, D, 0, 1, Ease::InOut});
            } else if (int sh = transitionShape(t)) {
                B.shape = sh;
                B.envs.push_back({EnvKind::Shape, 0, D, 0, 1, Ease::InOut});
            } else if (t == "fade_white") { cutMid(); addFx("whiteout", 1.0); }
            else if (t == "flash") { cutMid(); addFx("whiteout", 1.0, 0.5, 0.3, 0.85); }
            else if (t == "blur") { mixMid(0.5); addFx("blur", 1.0); }
            else if (t == "glitch") { cutMid(); addFx("glitch", 1.3); addFx("rgb_split", 1.0); }
            else if (t == "pixelate") { cutMid(); addFx("pixelate", 1.2); }
            else if (t == "rgb") { mixMid(0.6); addFx("rgb_split", 1.6); }
            else if (t == "swirl") { mixMid(0.3); addFx("swirl", 1.4); }
            else if (t == "light") { mixMid(0.7); addFx("light_leak", 1.2); }
            else if (t == "zoom_blur") {
                cutMid();
                A.envs.push_back({EnvKind::Scale, a0, a0 + D / 2, 1, 1.3, Ease::In});
                B.envs.push_back({EnvKind::Scale, D / 2, D, 1.3, 1, Ease::Out});
                addFx("zoom_blur", 1.5);
            } else if (t == "zoom_out") {
                // B grows from a small card over A, A drifts back a little
                B.envs.push_back({EnvKind::Opacity, 0, D * 0.35, 0, 1, Ease::InOut});
                B.envs.push_back({EnvKind::Scale, 0, D, 0.3, 1, Ease::InOut});
                A.envs.push_back({EnvKind::Scale, a0, a1, 1, 1.15, Ease::InOut});
            } else if (t == "spin") {
                mixMid(0.4);
                A.envs.push_back({EnvKind::Rot, a0, a0 + D / 2, 0, 90, Ease::In});
                A.envs.push_back({EnvKind::Scale, a0, a0 + D / 2, 1, 1.4, Ease::In});
                B.envs.push_back({EnvKind::Rot, D / 2, D, -90, 0, Ease::Out});
                B.envs.push_back({EnvKind::Scale, D / 2, D, 1.4, 1, Ease::Out});
                addFx("zoom_blur", 0.8);
            } else if (t == "whip_left" || t == "whip_right") {
                double s = t == "whip_left" ? 1 : -1;
                B.envs.push_back({EnvKind::DX, 0, D, s, 0, Ease::InOut});
                A.envs.push_back({EnvKind::DX, a0, a1, 0, -s, Ease::InOut});
                addFx("motion_blur", 1.5);
            } else if (t == "slide_left" || t == "push_left") {
                B.envs.push_back({EnvKind::DX, 0, D, 1, 0, Ease::InOut});
                A.envs.push_back({EnvKind::DX, a0, a1, 0, -1, Ease::InOut});
            } else if (t == "slide_right" || t == "push_right") {
                B.envs.push_back({EnvKind::DX, 0, D, -1, 0, Ease::InOut});
                A.envs.push_back({EnvKind::DX, a0, a1, 0, 1, Ease::InOut});
            } else if (t == "slide_up" || t == "push_up") {
                B.envs.push_back({EnvKind::DY, 0, D, 1, 0, Ease::InOut});
                A.envs.push_back({EnvKind::DY, a0, a1, 0, -1, Ease::InOut});
            } else if (t == "slide_down" || t == "push_down") {
                B.envs.push_back({EnvKind::DY, 0, D, -1, 0, Ease::InOut});
                A.envs.push_back({EnvKind::DY, a0, a1, 0, 1, Ease::InOut});
            } else if (t == "wipe_left") {    // revealed from right edge towards left
                B.envs.push_back({EnvKind::WipeL, 0, D, 1, 0, Ease::InOut});
            } else if (t == "wipe_right") {
                B.envs.push_back({EnvKind::WipeR, 0, D, 0, 1, Ease::InOut});
            } else if (t == "wipe_up") {
                B.envs.push_back({EnvKind::WipeU, 0, D, 1, 0, Ease::InOut});
            } else if (t == "wipe_down") {
                B.envs.push_back({EnvKind::WipeD, 0, D, 0, 1, Ease::InOut});
            } else if (t == "zoom" || t == "zoom_in") {
                B.envs.push_back({EnvKind::Opacity, 0, D, 0, 1, Ease::InOut});
                B.envs.push_back({EnvKind::Scale, 0, D, 1.3, 1, Ease::Out});
                A.envs.push_back({EnvKind::Scale, a0, a1, 1, 1.3, Ease::In});
            } else {
                B.envs.push_back({EnvKind::Opacity, 0, D, 0, 1, Ease::InOut});
            }
        }
        for (auto& F : fxLayers) { F.order = order++; layers.push_back(std::move(F)); }
        for (auto& L : layers) {
            tl.duration = std::max(tl.duration, L.clip->end());
            L.canvasW = p.settings.width; L.canvasH = p.settings.height;
            const Clip& c = *L.clip;
            if (c.type == ClipType::Video || c.type == ClipType::Image) {
                MediaInfo mi = probeMedia(p.mediaPath(c));
                L.nativeW = mi.width; L.nativeH = mi.height;
            } else if (c.type == ClipType::Color) { L.nativeW = p.settings.width; L.nativeH = p.settings.height; }
            if (!c.camTrack.empty() && c.type == ClipType::Video) {
                if (const ObjTrack* ot = p.findObjTrack(c.camTrack); ot && !ot->pts.empty()) {
                    L.cam = ot;
                    // smoothed camera path (confidence-weighted gaussian, sigma grows with "smooth")
                    double sig = 0.04 + std::clamp(c.camSmooth, 0.0, 1.0) * 0.8;
                    auto path = std::make_shared<std::vector<TrackPoint>>(ot->pts);
                    const auto& src = ot->pts;
                    size_t lo = 0;
                    for (size_t i = 0; i < src.size(); i++) {
                        double t0 = src[i].t;
                        while (lo < src.size() && src[lo].t < t0 - 3 * sig) lo++;
                        double sw = 0, sx = 0, sy = 0, sw2 = 0, sh2 = 0;
                        for (size_t k = lo; k < src.size() && src[k].t <= t0 + 3 * sig; k++) {
                            double d = (src[k].t - t0) / sig;
                            double w = std::exp(-0.5 * d * d) * (0.05 + src[k].conf);
                            sw += w; sx += w * src[k].cx; sy += w * src[k].cy; sw2 += w * src[k].w; sh2 += w * src[k].h;
                        }
                        if (sw > 0) { (*path)[i].cx = (float)(sx / sw); (*path)[i].cy = (float)(sy / sw); (*path)[i].w = (float)(sw2 / sw); (*path)[i].h = (float)(sh2 / sw); }
                    }
                    L.camPath = path;
                }
            }
            if (c.type == ClipType::Video && c.stabStrength > 0 && c.stabData.size() > 2) {
                // smooth the camera path; correction = smooth - raw (moving the image against the shake)
                const auto& D = c.stabData;
                double sig = 0.15 + std::clamp(c.stabStrength, 0.0, 1.0) * 1.5;  // seconds
                auto corr = std::make_shared<std::vector<std::array<float, 3>>>(D.size());
                double maxC = 0;
                size_t lo = 0;
                for (size_t i = 0; i < D.size(); i++) {
                    while (lo < D.size() && D[lo][0] < D[i][0] - 3 * sig) lo++;
                    double sw = 0, sx = 0, sy = 0;
                    for (size_t k = lo; k < D.size() && D[k][0] <= D[i][0] + 3 * sig; k++) {
                        double d = (D[k][0] - D[i][0]) / sig, w = std::exp(-0.5 * d * d);
                        sw += w; sx += w * D[k][1]; sy += w * D[k][2];
                    }
                    float cx = (float)(sx / sw - D[i][1]), cy = (float)(sy / sw - D[i][2]);
                    (*corr)[i] = {D[i][0], cx, cy};
                    maxC = std::max({maxC, std::fabs((double)cx), std::fabs((double)cy)});
                }
                L.stabCorr = corr;
                L.stabZoom = 1 + std::min(0.25, 2.0 * maxC);
            }
            if (!tr.hidden && isVisual(L.clip->type) && !tr.audio) tl.visual.push_back(L);
            if (!tr.muted && L.clip->hasAudio()) tl.audio.push_back(L);
        }
    }
    // music beats for beat-synced effects (cached analysis only; see beats.hpp)
    if (projectUsesBeats(p)) {
        std::vector<std::string> srcs = beatSources(p);
        double per = 0; int perN = 0;
        for (auto& t : p.tracks) for (auto& c : t.clips) {
            if (c.src.empty() || c.freeze || c.mute) continue;
            std::string mp = p.mediaPath(c);
            if (std::find(srcs.begin(), srcs.end(), mp) == srcs.end()) continue;
            auto bi = cachedBeats(mp);
            if (!bi) continue;
            double s0 = std::min(c.sourceAt(0), c.sourceAt(c.duration)), s1 = std::max(c.sourceAt(0), c.sourceAt(c.duration));
            for (double b : bi->t) if (b >= s0 && b <= s1) tl.beats.push_back(c.start + c.localOf(b));
            if (bi->bpm > 0) { per += 60.0 / bi->bpm / std::max(0.01, c.speedAt(0)); perN++; }
        }
        std::sort(tl.beats.begin(), tl.beats.end());
        std::vector<double> u;  // two sources on the same beat: keep one
        for (double b : tl.beats) if (u.empty() || b - u.back() > 0.08) u.push_back(b);
        tl.beats.swap(u);
        if (perN) tl.beatPeriod = per / perN;
    }
    // attachments: link layers to the layers that show the tracked object (vectors are final now)
    for (auto& L : tl.visual) {
        const Clip& c = *L.clip;
        if (c.followTrack.empty()) continue;
        const ObjTrack* ot = p.findObjTrack(c.followTrack);
        if (!ot || ot->pts.empty()) continue;
        L.followSrcs = trackSourceLayers(tl, *ot, &L);
        if (!L.followSrcs.empty()) { L.follow = ot; L.followSrc = L.followSrcs.front(); }
    }
    return tl;
}

// Layers able to show a tracked object: the tracked clip itself and any other clip of the same media
// (the clip may have been split, cut or duplicated; tracking data is in source time, so all of them fit).
std::vector<const Layer*> trackSourceLayers(const Timeline& tl, const ObjTrack& ot, const Layer* except) {
    std::string src = ot.src;
    for (auto& S : tl.visual) if (S.clip->id == ot.clip) { src = S.clip->src; break; }
    std::vector<const Layer*> v;
    for (auto& S : tl.visual) {
        if (&S == except) continue;
        if (S.clip->id == ot.clip || (!src.empty() && S.clip->type == ClipType::Video && S.clip->src == src)) v.push_back(&S);
    }
    return v;
}
// the candidate active at t, else the nearest one in time
static const Layer* pickSource(const std::vector<const Layer*>& v, double t) {
    const Layer* best = nullptr; double bd = 1e18;
    for (auto* S : v) {
        if (t >= S->start && t < S->end) return S;
        double d = t < S->start ? S->start - t : t - S->end;
        if (d < bd) { bd = d; best = S; }
    }
    return best;
}

bool ObjTrack::sample(double t, TrackPoint& out) const {
    if (pts.empty()) return false;
    if (t <= pts.front().t) { out = pts.front(); return true; }
    if (t >= pts.back().t) { out = pts.back(); return true; }
    size_t lo = 0, hi = pts.size() - 1;
    while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (pts[m].t <= t) lo = m; else hi = m; }
    const TrackPoint& a = pts[lo]; const TrackPoint& b = pts[hi];
    float f = (float)((t - a.t) / std::max(1e-9, b.t - a.t));
    out.t = t;
    out.cx = a.cx + (b.cx - a.cx) * f; out.cy = a.cy + (b.cy - a.cy) * f;
    out.w = a.w + (b.w - a.w) * f; out.h = a.h + (b.h - a.h) * f;
    out.conf = std::min(a.conf, b.conf);
    return true;
}

static void cropOf(const Clip& c, double& cl, double& ct, double& cwf, double& chf) {
    cl = std::clamp(c.cropL, 0.0, 0.95); ct = std::clamp(c.cropT, 0.0, 0.95);
    double cr = std::clamp(c.cropR, 0.0, 0.95), cb = std::clamp(c.cropB, 0.0, 0.95);
    if (cl + cr > 0.98) cr = 0.98 - cl;
    if (ct + cb > 0.98) cb = 0.98 - ct;
    cwf = 1 - cl - cr; chf = 1 - ct - cb;
}

bool layerDisplaySize(const Layer& L, double scale, double& dw, double& dh) {
    const Clip& c = *L.clip;
    if (L.nativeW <= 0 || L.nativeH <= 0) return false;
    double W = L.canvasW, H = L.canvasH;
    double cl, ct, cwf, chf; cropOf(c, cl, ct, cwf, chf);
    double cw = L.nativeW * cwf, ch = L.nativeH * chf;
    double sx = 1, sy = 1;
    std::string fit = c.type == ClipType::Color ? std::string("stretch") : c.fit;
    if (fit == "cover" || fit == "fill") sx = sy = std::max(W / cw, H / ch);
    else if (fit == "stretch") { sx = W / cw; sy = H / ch; }
    else if (fit == "none") sx = sy = 1;
    else sx = sy = std::min(W / cw, H / ch);
    dw = cw * sx * scale; dh = ch * sy * scale;
    return true;
}

void sourceToCanvas(const Layer& L, const LayerState& s, double u0, double v0, double& X, double& Y) {
    double dw, dh;
    if (!layerDisplaySize(L, s.scale, dw, dh)) { X = s.x * L.canvasW; Y = s.y * L.canvasH; return; }
    double cl, ct, cwf, chf; cropOf(*L.clip, cl, ct, cwf, chf);
    double u = (u0 - cl) / cwf, v = (v0 - ct) / chf;
    double lx = (u - 0.5) * dw, ly = (v - 0.5) * dh;
    double r = s.rotation * 3.14159265358979 / 180.0, cs = std::cos(r), sn = std::sin(r);
    X = s.x * L.canvasW + lx * cs - ly * sn;
    Y = s.y * L.canvasH + lx * sn + ly * cs;
}

void canvasToSource(const Layer& L, const LayerState& s, double X, double Y, double& u0, double& v0) {
    double dw, dh;
    if (!layerDisplaySize(L, s.scale, dw, dh) || dw <= 0 || dh <= 0) { u0 = v0 = 0.5; return; }
    double cl, ct, cwf, chf; cropOf(*L.clip, cl, ct, cwf, chf);
    double r = s.rotation * 3.14159265358979 / 180.0, cs = std::cos(r), sn = std::sin(r);
    double dx = X - s.x * L.canvasW, dy = Y - s.y * L.canvasH;
    double lx = dx * cs + dy * sn, ly = -dx * sn + dy * cs;
    u0 = cl + (lx / dw + 0.5) * cwf;
    v0 = ct + (ly / dh + 0.5) * chf;
}

bool objectOnCanvas(const Timeline& tl, const ObjTrack& tr, double t, double& X, double& Y, double& size) {
    if (const Layer* Sp = pickSource(trackSourceLayers(tl, tr, nullptr), t)) {
        const Layer& S = *Sp;
        double ts = std::clamp(t, S.start, std::max(S.start, S.end - 1e-6));
        LayerState ss = Timeline::eval(S, ts);
        TrackPoint tp;
        if (!tr.sample(ss.srcTime, tp)) return false;
        sourceToCanvas(S, ss, tp.cx, tp.cy, X, Y);
        double dw, dh, cl, ct, cwf, chf;
        cropOf(*S.clip, cl, ct, cwf, chf);
        if (!layerDisplaySize(S, ss.scale, dw, dh)) return false;
        size = std::sqrt(std::max(1e-9, (double)tp.w * dw / cwf * (double)tp.h * dh / chf));
        return true;
    }
    return false;
}

LayerState Timeline::eval(const Layer& L, double t, int depth) {
    const Clip& c = *L.clip;
    double lt = t - c.start;
    LayerState s;
    double ct = std::min(lt, c.duration);  // keyframes hold after clip end (tail)
    s.x = c.x.at(ct) + L.env(EnvKind::DX, lt);
    s.y = c.y.at(ct) + L.env(EnvKind::DY, lt);
    s.scale = c.scale.at(ct) * L.env(EnvKind::Scale, lt);
    s.rotation = c.rotation.at(ct) + L.env(EnvKind::Rot, lt);
    s.shape = L.shape; s.shapeP = L.shape ? std::clamp(L.env(EnvKind::Shape, lt), 0.0, 1.0) : 1;
    s.opacity = std::clamp(c.opacity.at(ct) * L.env(EnvKind::Opacity, lt), 0.0, 1.0);
    s.volume = std::max(0.0, (c.vol.animated() ? c.vol.at(ct) : c.volume) * L.env(EnvKind::Volume, lt));
    s.wipeL = L.env(EnvKind::WipeL, lt); s.wipeR = L.env(EnvKind::WipeR, lt);
    s.wipeT = L.env(EnvKind::WipeU, lt); s.wipeB = L.env(EnvKind::WipeD, lt);
    s.reveal = std::clamp(L.env(EnvKind::Reveal, lt), 0.0, 1.0);
    s.srcTime = c.sourceAt(lt);
    // stabilisation: shift by the smoothed-minus-raw camera path and zoom in to hide edges
    if (L.stabCorr && !L.stabCorr->empty() && c.type == ClipType::Video) {
        const auto& P = *L.stabCorr;
        double st = s.srcTime, dx, dy;
        if (st <= P.front()[0]) { dx = P.front()[1]; dy = P.front()[2]; }
        else if (st >= P.back()[0]) { dx = P.back()[1]; dy = P.back()[2]; }
        else {
            size_t lo = 0, hi = P.size() - 1;
            while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (P[m][0] <= st) lo = m; else hi = m; }
            double f = (st - P[lo][0]) / std::max(1e-9, (double)(P[hi][0] - P[lo][0]));
            dx = P[lo][1] + (P[hi][1] - P[lo][1]) * f; dy = P[lo][2] + (P[hi][2] - P[lo][2]) * f;
        }
        s.scale *= L.stabZoom;
        double dw, dh;
        if (layerDisplaySize(L, s.scale, dw, dh)) { s.x += dx * dw / L.canvasW; s.y += dy * dh / L.canvasH; }
    }
    // camera follow: move/zoom this clip so the tracked object stays in the centre
    if (L.cam && L.camPath && !L.camPath->empty()) {
        const auto& P = *L.camPath;
        TrackPoint tp;
        double st = s.srcTime;
        if (st <= P.front().t) tp = P.front();
        else if (st >= P.back().t) tp = P.back();
        else {
            size_t lo = 0, hi = P.size() - 1;
            while (hi - lo > 1) { size_t m = (lo + hi) / 2; if (P[m].t <= st) lo = m; else hi = m; }
            float f = (float)((st - P[lo].t) / std::max(1e-9, P[hi].t - P[lo].t));
            tp.cx = P[lo].cx + (P[hi].cx - P[lo].cx) * f; tp.cy = P[lo].cy + (P[hi].cy - P[lo].cy) * f;
        }
        s.scale *= std::max(0.1, c.camZoom);
        double dw, dh;
        if (layerDisplaySize(L, s.scale, dw, dh)) {
            double cl, ct, cwf, chf; cropOf(c, cl, ct, cwf, chf);
            double u = (tp.cx - cl) / cwf, v = (tp.cy - ct) / chf;
            double W = L.canvasW, H = L.canvasH;
            double x = 0.5 - (u - 0.5) * dw / W, y = 0.5 - (v - 0.5) * dh / H;
            if (c.camInside) {
                x = dw >= W ? std::clamp(x, 1 - dw / (2 * W), dw / (2 * W)) : 0.5;
                y = dh >= H ? std::clamp(y, 1 - dh / (2 * H), dh / (2 * H)) : 0.5;
            }
            s.x = x + L.env(EnvKind::DX, lt); s.y = y + L.env(EnvKind::DY, lt);
        }
    }
    // attached to an object: follow its position on the canvas (+ offset)
    if (L.follow && !L.followSrcs.empty() && depth < 4) {
        const Layer& S = *pickSource(L.followSrcs, t);
        double ts = std::clamp(t, S.start, std::max(S.start, S.end - 1e-6));
        LayerState ss = eval(S, ts, depth + 1);
        TrackPoint tp;
        if (L.follow->sample(ss.srcTime, tp)) {
            double X, Y;
            sourceToCanvas(S, ss, tp.cx, tp.cy, X, Y);
            // offsets are in units of the object's size, so "above the object" stays above it when it grows/shrinks
            double szPx = 0, dw, dh, cl, ct, cwf, chf;
            cropOf(*S.clip, cl, ct, cwf, chf);
            if (layerDisplaySize(S, ss.scale, dw, dh)) szPx = std::sqrt(std::max(1e-9, (double)tp.w * dw / cwf * (double)tp.h * dh / chf));
            s.x = (X + c.followDx * szPx) / L.canvasW + L.env(EnvKind::DX, lt);
            s.y = (Y + c.followDy * szPx) / L.canvasH + L.env(EnvKind::DY, lt);
            if (c.followScale && c.followRef > 0 && szPx > 0) s.scale *= (szPx / L.canvasH) / c.followRef;
        }
    }
    return s;
}

std::vector<std::string> validateProject(const Project& p) {
    std::vector<std::string> w;
    for (auto& t : p.tracks) {
        for (size_t i = 0; i < t.clips.size(); i++) {
            const Clip& c = t.clips[i];
            std::string tag = "clip '" + c.id + "' (track " + t.id + "): ";
            if (c.duration <= 0) w.push_back(tag + "duration must be > 0");
            if (c.start < 0) w.push_back(tag + "negative start");
            if (i > 0 && c.start < t.clips[i - 1].end() - 1e-3)
                w.push_back(tag + "overlaps previous clip '" + t.clips[i - 1].id + "' (ends " + fmtNum(t.clips[i - 1].end()) + ")");
            if (c.type == ClipType::Video || c.type == ClipType::Audio || c.type == ClipType::Image) {
                std::string mp = p.mediaPath(c);
                if (c.src.empty()) w.push_back(tag + "missing src");
                else if (!fileExists(mp)) w.push_back(tag + "media not found: " + mp);
                else if (c.type != ClipType::Image) {
                    MediaInfo mi = probeMedia(mp);
                    if (!mi.ok && needsCompat(mp)) w.push_back(tag + "format not decodable by Windows: run `vedit prepare <project>` (makes a compatible copy)");
                    else if (!mi.ok) w.push_back(tag + "cannot decode media: " + mi.error);
                    else if (needsCompat(mp)) w.push_back(tag + "codec not decodable by Windows: run `vedit prepare <project>` (makes a compatible copy)");
                    else {
                        double need = std::max(c.sourceAt(0), c.sourceAt(c.duration));  // speed curves, reverse, freeze
                        if (need > mi.duration + 0.1)
                            w.push_back(tag + "needs source up to " + fmtNum(need) + "s but media is " + fmtNum(mi.duration) + "s long (last frame will hold)");
                        if (c.type == ClipType::Video && !mi.hasVideo) w.push_back(tag + "media has no video stream");
                    }
                }
            }
            if (c.type == ClipType::Text && c.text.empty()) w.push_back(tag + "empty text");
        }
    }
    return w;
}

}  // namespace ve
