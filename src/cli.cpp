// vedit — command-line interface for scripted / AI-driven editing.
#include "export.hpp"
#include "audiofx.hpp"
#include "audio.hpp"
#include "subtitles.hpp"
#include "tracker.hpp"
#include "stabilize.hpp"
#include "transcode.hpp"
#include "beats.hpp"
#include "matting.hpp"
#include "planar.hpp"
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <cstdio>
#include <cmath>
#include <algorithm>
#include <iostream>
#include <io.h>
#include <psapi.h>
#include <set>

using namespace ve;

static const char* USAGE = R"(vedit — scriptable video editor (projects are JSON, see `vedit schema`)

PROJECT
  vedit new <project.json> [--width 1920] [--height 1080] [--fps 30] [--bg #000]
  vedit info <project.json> [--json]          timeline summary (clip ids, times)
  vedit validate <project.json>               report problems (missing media, overlaps...)
EDIT  (every command saves the project; times are seconds on the timeline)
  vedit add   <p> <media> [--track V1] [--start S] [--in S] [--duration S] [--id name] [key=value ...]
  vedit text  <p> "<text>" [--start S] [--duration S] [--track T1] [key=value ...]
  vedit set   <p> <clipId> key=value [key=value ...]   e.g. scale=1.2 transition=crossfade crop.left=0.1
  vedit split <p> <clipId> <time>
  vedit rm    <p> <clipId> [--ripple]
  vedit move  <p> <clipId> <start> [--track V2]
  vedit cut   <p> <from> <to>                 ripple-delete a time range on all tracks
  vedit apply <p> <ops.json | ->              batch of operations, atomic (see `vedit schema`)
LOOK
  vedit frame <p> <time> <out.png> [--width 960]        render one frame (identical to export)
  vedit sheet <p> <out.png> [--count 12 | --every 2] [--cols 4] [--width 320]   contact sheet
  vedit probe <media...>                       duration, size, fps, audio
  vedit scenes <media> [--threshold 0.3]       scene-change timestamps (needs ffmpeg)
  vedit silence <media> [--noise -35] [--min 0.5]   silent ranges (needs ffmpeg)
  vedit beats <music> [--json]                 tempo + beat times (cut on the beat; effects with beat_sync use them)
SPEECH (word-accurate, offline: whisper.cpp; first run: vedit setup-whisper [--model turbo|small])
  vedit transcribe <media> [--lang auto|ru|en] [--model turbo|small] [--json]   words with exact start/end
  vedit subtitles <p> [--words 1] [--style classic|yellow|box|neon|minimal] [--upper] [--position bottom|center|top]
                  [--anim pop|fade|none] [--clips c1,c2] [--lang ru]   one-word captions synced to speech (track SUB)
EDITING EXTRAS (also as clip JSON fields / ops, see `vedit schema`)
  vedit stabilize <p> <videoClip> [--strength 0.6]    analyse camera shake and smooth it
  ops: freeze (at, duration), detach_audio, speed_preset (montage hero bullet jump flash_in flash_out),
       marker (at, label), effect (effect, start, duration, intensity), shape (shape, start, duration, width, height, fill)
AUDIO (clip fields: denoise 0..1, gain_db, duck, duck_db, voice_fx; see `vedit schema`)
  vedit loudness <media...>                    integrated loudness (LUFS, EBU R128)
  vedit normalize <p> [clipId|all] [--target -14]   set gain_db so clips hit the target loudness
ON THE FLOOR (perspective + character in front; first run of cutout: vedit setup-cutout, ~100 MB model)
  vedit pin    <p> <clip> x0,y0 x1,y1 x2,y2 x3,y3 [--blur 0.3] | --off   corner pin: corners TL TR BR BL as canvas
                                    fractions; the picture/text lies in that quad (e.g. on the floor)
  vedit floor  <p> <clip> [--video id] [--at s]   pinned clip sticks to the floor of the video under it (planar
                                    tracking of the quad over the clips' overlap; writes corner_pin keys)
  vedit cutout <p> <videoClip> [--off]          keep only the person/character of a video clip (AI matte)
  vedit occlude <p> <clip> [--by videoClip]     the character walks in front of <clip>: adds a muted cut-out copy
                                    of the video under it on a new track above it and analyses it
TRACKING (VitTrack + re-detection + bidirectional anchors; first run: vedit setup-tracker)
  vedit track  <p> <videoClip> --at <s> --box x,y,w,h [--tracker objN]   track object (box in canvas px at time s);
                                    repeat with --tracker objN at another time to add a correction anchor
  vedit attach <p> <clip> <objN> [--scale] [--offset dx,dy]   clip follows the object (offset in object sizes,
                                    e.g. --offset 0,-0.8 = just above it)
  vedit camera <p> <videoClip> <objN|none> [--zoom 2] [--smooth 0.3]   camera keeps the object centred
RENDER
  vedit render <p> <out.mp4|.mov|.mkv|.webm|.gif|.mp3|.wav> [--crf 20] [--preset medium] [--width W] [--from S] [--to S]
               [--codec h264|hevc|av1|prores|vp9] [--hw auto|gpu|cpu] [--transparent] [--encoder <ffmpeg name>]
               default: H.264 on the GPU (NVENC / Quick Sync / AMF) when available, else CPU (libx264).
               --transparent: alpha channel (.mov = ProRes 4444, .webm = VP9 alpha); use with a transparent
               project background (settings.background "#00000000") or just the flag (background is ignored).
               --clip <id>: only that clip's sound over its range (use with .mp3/.wav/.m4a)
  vedit encoders                               hardware encoders that work on this PC
MEDIA
  vedit prepare <p | media...> [--no-proxies]  convert formats Windows can't decode (MKV/WebM/VP9/AV1/ProRes...)
               to a cached H.264 copy, and make 720p preview proxies for >1080p video (GUI uses them for
               smooth playback; export always uses the originals). `vedit add` converts automatically.
  vedit schema                                 full project format + ops reference
)";

extern const char* SCHEMA_TEXT;

struct Args {
    std::vector<std::string> pos;
    std::vector<std::pair<std::string, std::string>> kv;  // key=value pairs
    std::vector<std::pair<std::string, std::string>> flags;
    bool has(const std::string& f) const { for (auto& x : flags) if (x.first == f) return true; return false; }
    std::string flag(const std::string& f, const std::string& def = {}) const { for (auto& x : flags) if (x.first == f) return x.second; return def; }
    double num(const std::string& f, double def) const { std::string v = flag(f); return v.empty() ? def : atof(v.c_str()); }
};

static const char* BOOL_FLAGS[] = {"--json", "--ripple", "--force", "--transparent", "--no-proxies"};

static bool isKv(const std::string& s) {
    size_t eq = s.find('=');
    if (eq == std::string::npos || eq == 0) return false;
    for (size_t i = 0; i < eq; i++) if (!(isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '.')) return false;
    return true;
}

static Args parseArgs(int argc, char** argv, int from) {
    Args a;
    for (int i = from; i < argc; i++) {
        std::string s = argv[i];
        if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
            bool isBool = false;
            for (auto b : BOOL_FLAGS) if (s == b) isBool = true;
            size_t eq = s.find('=');
            if (eq != std::string::npos) a.flags.push_back({s.substr(0, eq), s.substr(eq + 1)});
            else if (isBool || i + 1 >= argc) a.flags.push_back({s, "1"});
            else a.flags.push_back({s, argv[++i]});
        } else if (isKv(s) && !a.pos.empty()) {
            size_t eq = s.find('=');
            a.kv.push_back({s.substr(0, eq), s.substr(eq + 1)});
        } else a.pos.push_back(s);
    }
    return a;
}

static Json parseValue(const std::string& v) {
    Json j;
    if (Json::parse(v, j)) return j;
    return Json(v);
}
static Json kvToFields(const Args& a) {
    Json f = Json::object();
    for (auto& [k, v] : a.kv) {
        size_t dot = k.find('.');
        if (dot != std::string::npos) {
            Json& o = f[k.substr(0, dot)];
            if (!o.isObj()) o = Json::object();
            o[k.substr(dot + 1)] = parseValue(v);
        } else f[k] = parseValue(v);
    }
    return f;
}

static int fail(const std::string& m) { fprintf(stderr, "error: %s\n", m.c_str()); return 1; }

static bool loadP(const std::string& path, Project& p) {
    std::string err;
    if (!p.load(path, err)) { fail(err); return false; }
    return true;
}
// Commands that decode video first convert formats Windows can't decode (once; cached).
static bool loadPDecode(const std::string& path, Project& p) {
    if (!loadP(path, p)) return false;
    std::set<std::string> seen;
    for (auto& t : p.tracks) for (auto& c : t.clips) {
        if (c.src.empty() || c.type == ClipType::Image) continue;
        std::string m = p.mediaPath(c);
        if (!seen.insert(m).second || !needsCompat(m)) continue;
        fprintf(stderr, "converting %s (format not decodable by Windows, cached)...\n", fileName(m).c_str());
        std::string err;
        if (!makeCompat(m, [](double f, const std::string& s) { fprintf(stderr, _isatty(_fileno(stderr)) ? "\r%3d%% %s   " : "", (int)(f * 100), s.c_str()); return true; }, err)) { fail(err); return false; }
        fprintf(stderr, "\n");
    }
    return true;
}
static int saveP(Project& p) {
    if (!p.save()) return fail("cannot write " + p.path);
    for (auto& w : validateProject(p)) fprintf(stderr, "warning: %s\n", w.c_str());
    return 0;
}

static std::string clipLine(const Project& p, const Clip& c) {
    char b[512];
    snprintf(b, sizeof b, "  %-10s %-5s %8s - %-8s (%ss)", c.id.c_str(), clipTypeName(c.type), fmtNum(c.start).c_str(), fmtNum(c.end()).c_str(), fmtNum(c.duration).c_str());
    std::string s = b;
    if (c.type == ClipType::Text) {
        std::string t = c.text.size() > 60 ? c.text.substr(0, 60) + "..." : c.text;
        for (size_t k; (k = t.find('\n')) != std::string::npos;) t.replace(k, 1, " / ");
        s += "  \"" + t + "\"";
    }
    else if (c.type == ClipType::Color) s += "  " + colorToHex(c.fill);
    else if (c.type == ClipType::Effect) { s += "  effect=" + c.effect + (c.effect == "filter" ? " filter=" + c.filter : "") + (c.beatSync ? " beat_sync" : ""); }
    else if (c.type == ClipType::Shape) s += "  shape=" + c.shape;
    else {
        s += "  " + c.src;
        if (c.type != ClipType::Image) s += " in=" + fmtNum(c.in);
    }
    if (c.speed != 1) s += " speed=" + fmtNum(c.speed);
    if (c.volume != 1) s += " vol=" + fmtNum(c.volume);
    if (c.mute) s += " muted";
    if (!c.transition.type.empty()) s += " transition=" + c.transition.type + "/" + fmtNum(c.transition.dur);
    if (!c.animIn.type.empty()) s += " in:" + c.animIn.type;
    if (!c.animOut.type.empty()) s += " out:" + c.animOut.type;
    if (!c.filter.empty()) s += " filter=" + c.filter;
    if (c.x.animated() || c.y.animated() || c.scale.animated() || c.opacity.animated() || c.rotation.animated() || c.vol.animated()) s += " [keyframes]";
    (void)p;
    return s;
}

static int cmdInfo(const Args& a) {
    Project p;
    if (!loadP(a.pos[0], p)) return 1;
    if (a.has("--json")) { printf("%s\n", p.toJson().dump(2).c_str()); return 0; }
    printf("project %s\n  %dx%d @ %sfps, duration %ss (%s), bg %s\n", p.path.c_str(), p.settings.width, p.settings.height,
           fmtNum(p.settings.fps).c_str(), fmtNum(p.duration()).c_str(), fmtTime(p.duration()).c_str(), colorToHex(p.settings.background).c_str());
    printf("tracks (visual tracks listed bottom -> top; later = drawn on top):\n");
    for (auto& t : p.tracks) {
        printf("%s [%s]%s%s  %zu clips\n", t.id.c_str(), t.audio ? "audio" : "video", t.muted ? " muted" : "", t.hidden ? " hidden" : "", t.clips.size());
        for (auto& c : t.clips) printf("%s\n", clipLine(p, c).c_str());
    }
    return 0;
}

static int cmdProbe(const Args& a) {
    Json arr = Json::array();
    for (auto& f : a.pos) {
        MediaInfo m = probeMedia(absPath(f));
        Json j = Json::object();
        j["path"] = f;
        j["ok"] = m.ok;
        if (!m.ok) j["error"] = m.error;
        else {
            j["type"] = m.isImage ? "image" : m.hasVideo ? "video" : "audio";
            if (!m.isImage) j["duration"] = m.duration;
            if (m.hasVideo) { j["width"] = m.width; j["height"] = m.height; }
            if (m.fps > 0) j["fps"] = m.fps;
            j["has_audio"] = m.hasAudio;
            if (m.hasAudio) { j["sample_rate"] = m.sampleRate; j["channels"] = m.channels; }
        }
        arr.push(j);
    }
    printf("%s\n", (arr.size() == 1 ? arr[(size_t)0] : arr).dump(2).c_str());
    return 0;
}

static int runFfmpegAnalysis(const std::string& media, const std::string& filterArgs, std::string& out) {
    std::string ff = findTool("ffmpeg");
    if (ff.empty()) { fail("ffmpeg not found"); return -1; }
    std::string cmd = "\"" + ff + "\" -hide_banner -nostats -i \"" + absPath(media) + "\" " + filterArgs + " -f null -";
    return runCapture(cmd, out);
}

static int cmdScenes(const Args& a) {
    double th = a.num("--threshold", 0.3);
    std::string out;
    if (runFfmpegAnalysis(a.pos[0], "-an -vf \"select='gt(scene," + fmtNum(th) + ")',showinfo\"", out) < 0) return 1;
    Json arr = Json::array();
    size_t pos = 0;
    while ((pos = out.find("pts_time:", pos)) != std::string::npos) {
        pos += 9;
        arr.push(atof(out.c_str() + pos));
    }
    printf("%s\n", arr.dump(2).c_str());
    return 0;
}

static int cmdSilence(const Args& a) {
    std::string out;
    std::string f = "-vn -af silencedetect=noise=" + fmtNum(a.num("--noise", -35)) + "dB:d=" + fmtNum(a.num("--min", 0.5));
    if (runFfmpegAnalysis(a.pos[0], f, out) < 0) return 1;
    Json arr = Json::array();
    size_t pos = 0;
    double start = -1;
    for (;;) {
        size_t s = out.find("silence_start: ", pos), e = out.find("silence_end: ", pos);
        if (s == std::string::npos && e == std::string::npos) break;
        if (s != std::string::npos && (e == std::string::npos || s < e)) { start = atof(out.c_str() + s + 15); pos = s + 15; }
        else {
            double end = atof(out.c_str() + e + 13); pos = e + 13;
            Json r = Json::array(); r.push(std::max(0.0, start)); r.push(end); arr.push(r);
            start = -1;
        }
    }
    if (start >= 0) { MediaInfo m = probeMedia(absPath(a.pos[0])); Json r = Json::array(); r.push(start); r.push(m.duration); arr.push(r); }
    printf("%s\n", arr.dump(2).c_str());
    return 0;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    // re-read args as UTF-8 (argv is in the ANSI code page)
    int wargc; LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    std::vector<std::string> u8; std::vector<char*> ptrs;
    for (int i = 0; i < wargc; i++) u8.push_back(narrow(wargv[i]));
    for (auto& s : u8) ptrs.push_back(s.data());
    argc = wargc; argv = ptrs.data();
    if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help") || !strcmp(argv[1], "-h")) { printf("%s", USAGE); return 0; }
    mediaInit();
    std::string cmd = argv[1];
    Args a = parseArgs(argc, argv, 2);
    auto need = [&](size_t n, const char* usage) { if (a.pos.size() < n) { fprintf(stderr, "usage: vedit %s\n", usage); return false; } return true; };
    std::string err;

    if (cmd == "setup-whisper") {
        std::string model = a.flag("--model", "small");
        printf("installing speech recognition (whisper.cpp %s) + model '%s' into %s\\whisper ...\n", "b5454", model.c_str(), exeDir().c_str());
        int last = -1;
        bool ok = installWhisper(model, [&](double f, const std::string& s) {
            int pc = (int)(f * 100);
            if (pc != last && pc % 5 == 0) { fprintf(stderr, "%3d%%  %s\n", pc, s.c_str()); last = pc; }
            return true;
        }, err);
        if (!ok) return fail(err);
        WhisperSetup ws = findWhisper();
        printf("ok: %s\n    model %s\n", ws.cli.c_str(), ws.model.c_str());
        return 0;
    }
    if (cmd == "setup-tracker") {
        int last = -1;
        bool ok = installTracker([&](double f, const std::string& s) { int pc = (int)(f * 100); if (pc != last && pc % 5 == 0) { fprintf(stderr, "%3d%%  %s\n", pc, s.c_str()); last = pc; } return true; }, err);
        if (!ok) return fail(err);
        printf("ok: tracker installed in %s\\tracker\n", exeDir().c_str());
        return 0;
    }
    if (cmd == "setup-cutout") {
        int last = -1;
        bool ok = installMatting([&](double f, const std::string& s) { int pc = (int)(f * 100); if (pc != last && pc % 5 == 0) { fprintf(stderr, "%3d%%  %s\n", pc, s.c_str()); last = pc; } return true; }, err);
        if (!ok) return fail(err);
        printf("ok: cut-out model installed in %s\\tracker\n", exeDir().c_str());
        return 0;
    }
    if (cmd == "transcribe") {
        if (!need(1, "transcribe <media> [--lang auto|ru|en|...] [--model turbo|small|path] [--json] [--no-cache]")) return 2;
        TranscribeOptions o;
        o.language = a.flag("--lang", "auto");
        o.model = a.flag("--model");
        o.useCache = !a.has("--no-cache");
        bool tty = _isatty(_fileno(stderr));
        int last = -1;
        o.progress = [&](double f, const std::string& s) {
            int pc = (int)(f * 100);
            if (pc != last && (tty || pc % 10 == 0)) { fprintf(stderr, tty ? "\r%3d%% %s      " : "%d%% %s\n", pc, s.c_str()); last = pc; }
            return true;
        };
        std::vector<SubWord> words; std::string lang;
        bool ok = transcribe(absPath(a.pos[0]), o, words, lang, err);
        if (tty) fprintf(stderr, "\n");
        if (!ok) return fail(err);
        if (a.has("--json")) {
            Json j = Json::object(); j["language"] = lang;
            Json arr = Json::array();
            for (auto& w : words) { Json e = Json::object(); e["word"] = w.text; e["start"] = std::round(w.start * 1000) / 1000; e["end"] = std::round(w.end * 1000) / 1000; arr.push(e); }
            j["words"] = arr;
            printf("%s\n", j.dump(2).c_str());
        } else {
            printf("# language: %s, %zu words (start end word)\n", lang.c_str(), words.size());
            for (auto& w : words) printf("%8.3f %8.3f  %s\n", w.start, w.end, w.text.c_str());
        }
        return 0;
    }
    if (cmd == "_frames") {  // internal: dump decoded frames sequentially (for timestamp debugging)
        VideoDecoder dec;
        if (!dec.open(absPath(a.pos[0]), (int)a.num("--w", 1280), (int)a.num("--h", 720))) return fail("open");
        int n = (int)a.num("--n", 8); double fps = a.num("--fps", 30), start = a.num("--start", 0);
        for (int i = 0; i < n; i++) {
            const Frame* f = dec.frameAt(start + (i + 0.5) / fps);
            if (!f) break;
            std::string out = a.flag("--out") + std::to_string(i) + ".png";
            savePNG(out, *f);
        }
        return 0;
    }
    if (cmd == "_memtest") {  // internal: decoder memory benchmark
        auto priv = [] { PROCESS_MEMORY_COUNTERS_EX pm{}; GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm); return pm.PrivateUsage / 1048576.0; };
        printf("start %.1f MB\n", priv());
        std::vector<std::unique_ptr<VideoDecoder>> v;
        int n = (int)a.num("--n", 3), th = (int)a.num("--threads", 2), mw = (int)a.num("--max", 1280);
        for (int i = 0; i < n; i++) { v.push_back(std::make_unique<VideoDecoder>()); v.back()->open(absPath(a.pos[0]), mw, mw * 9 / 16, th); }
        for (int f = 0; f < 60; f++) for (auto& d : v) d->frameAt(f / 30.0);
        printf("%d decoders: %.1f MB (%.1f per decoder)\n", n, priv(), priv() / n);
        return 0;
    }
    if (cmd == "schema") { printf("%s", SCHEMA_TEXT); return 0; }
    if (cmd == "new") {
        if (!need(1, "new <project.json> [--width --height --fps --bg]")) return 2;
        if (fileExists(a.pos[0]) && !a.has("--force")) return fail(a.pos[0] + " exists (use --force to overwrite)");
        Project p;
        p.settings.width = (int)a.num("--width", 1920) & ~1;
        p.settings.height = (int)a.num("--height", 1080) & ~1;
        p.settings.fps = a.num("--fps", 30);
        if (p.settings.width < 16 || p.settings.height < 16 || p.settings.width > 8192 || p.settings.height > 8192) return fail("--width/--height must be 16..8192");
        if (!(p.settings.fps >= 1 && p.settings.fps <= 240)) return fail("--fps must be 1..240");
        if (a.has("--bg") && !parseColor(a.flag("--bg"), p.settings.background)) return fail("bad --bg color");
        Track v; v.id = "V1"; p.tracks.push_back(v);
        Track au; au.id = "A1"; au.audio = true; p.tracks.push_back(au);
        if (!p.save(a.pos[0])) return fail("cannot write " + a.pos[0]);
        printf("created %s (%dx%d @ %sfps)\n", p.path.c_str(), p.settings.width, p.settings.height, fmtNum(p.settings.fps).c_str());
        return 0;
    }
    if (cmd == "info") { if (!need(1, "info <project.json> [--json]")) return 2; return cmdInfo(a); }
    if (cmd == "probe") { if (!need(1, "probe <media...>")) return 2; return cmdProbe(a); }
    if (cmd == "scenes") { if (!need(1, "scenes <media> [--threshold 0.3]")) return 2; return cmdScenes(a); }
    if (cmd == "silence") { if (!need(1, "silence <media> [--noise -35] [--min 0.5]")) return 2; return cmdSilence(a); }
    if (cmd == "validate") {
        if (!need(1, "validate <project.json>")) return 2;
        Project p; if (!loadP(a.pos[0], p)) return 1;
        auto w = validateProject(p);
        for (auto& s : w) printf("warning: %s\n", s.c_str());
        printf(w.empty() ? "ok\n" : "%zu warning(s)\n", w.size());
        return w.empty() ? 0 : 3;
    }

    if (cmd == "beats") {
        if (!need(1, "beats <music> [--json]")) return 2;
        std::shared_ptr<const BeatInfo> b;
        if (!analyzeBeats(absPath(a.pos[0]), b, nullptr, err)) return fail(err);
        if (a.has("--json")) {
            Json j = Json::object(); j["bpm"] = std::round(b->bpm * 10) / 10;
            Json arr = Json::array();
            for (size_t i = 0; i < b->t.size(); i++) { Json e = Json::array(); e.push(std::round(b->t[i] * 1000) / 1000); e.push(std::round(b->strength[i] * 100) / 100); arr.push(e); }
            j["beats"] = arr;
            printf("%s\n", j.dump(2).c_str());
        } else {
            printf("tempo %.1f BPM, %zu beats (time strength)\n", b->bpm, b->t.size());
            for (size_t i = 0; i < b->t.size(); i++) printf("%8.3f %.2f\n", b->t[i], b->strength[i]);
        }
        return 0;
    }
    if (cmd == "encoders") {
        printf("ffmpeg: %s\n", findTool("ffmpeg").empty() ? "NOT FOUND" : findTool("ffmpeg").c_str());
        for (const char* c : {"h264", "hevc", "av1"}) {
            std::string e = hwEncoder(c);
            printf("%-5s GPU: %s\n", c, e.empty() ? "none (CPU will be used)" : (e + "  (" + encoderVendor(e) + ")").c_str());
        }
        return 0;
    }
    auto prepProgress = [](double f, const std::string& s) {
        fprintf(stderr, _isatty(_fileno(stderr)) ? "\r%3d%% %s   " : "%d%% %s\n", (int)(f * 100), s.c_str());
        return true;
    };
    if (cmd == "prepare") {
        if (!need(1, "prepare <project.json | media...> [--no-proxies]")) return 2;
        std::vector<std::string> files;
        if (a.pos.size() == 1 && extLower(a.pos[0]) == "json") {
            Project pp; if (!loadP(a.pos[0], pp)) return 1;
            std::set<std::string> seen;
            for (auto& t : pp.tracks) for (auto& c : t.clips) if (!c.src.empty() && seen.insert(pp.mediaPath(c)).second) files.push_back(pp.mediaPath(c));
            for (auto& m : pp.media) { std::string f = resolvePath(pp.dir, m); if (seen.insert(f).second) files.push_back(f); }
        } else for (auto& f : a.pos) files.push_back(absPath(f));
        int conv = 0, prox = 0, failed = 0;
        for (auto& f : files) {
            if (!fileExists(f)) continue;
            bool nc = needsCompat(f);
            bool np = !a.has("--no-proxies") && !nc && wantsProxy(f);
            if (!nc && !np) continue;
            std::string e;
            if (prepareMedia(f, !a.has("--no-proxies"), prepProgress, e)) { conv += nc; prox += np || (nc && fileExists(proxyPath(f))); fprintf(stderr, "\n"); }
            else { failed++; fprintf(stderr, "\nfailed: %s: %s\n", f.c_str(), e.c_str()); }
        }
        printf("converted %d, proxies %d, failed %d (cache: %s\\cache)\n", conv, prox, failed, appDataDir().c_str());
        return failed ? 1 : 0;
    }

    Project p;
    if (cmd == "add") {
        if (!need(2, "add <project> <media> [--track] [--start] [--in] [--duration] [--id] [key=value...]")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        {
            // a shell user means the path relative to the CURRENT folder; the project stores it relative to itself
            std::string arg = a.pos[1];
            if (!fileExists(resolvePath(p.dir, arg)) && fileExists(absPath(arg))) {
                std::string full = absPath(arg);
                wchar_t rel[MAX_PATH];
                if (PathRelativePathToW(rel, widen(p.dir).c_str(), FILE_ATTRIBUTE_DIRECTORY, widen(full).c_str(), 0)) {
                    std::string r = narrow(rel);
                    if (r.rfind(".\\", 0) == 0) r = r.substr(2);
                    a.pos[1] = r;
                } else a.pos[1] = full;  // another drive
            }
            std::string media = resolvePath(p.dir, a.pos[1]);
            if (needsCompat(media)) {
                fprintf(stderr, "format not decodable by Windows, converting once (cached)...\n");
                if (!makeCompat(media, prepProgress, err)) return fail(err);
                fprintf(stderr, "\n");
            }
        }
        Json op = kvToFields(a);
        op["op"] = "add"; op["src"] = a.pos[1];
        if (a.has("--track")) op["track"] = a.flag("--track");
        if (a.has("--start")) op["start"] = a.num("--start", 0);
        if (a.has("--in")) op["in"] = a.num("--in", 0);
        if (a.has("--duration")) op["duration"] = a.num("--duration", 0);
        if (a.has("--id")) op["id"] = a.flag("--id");
        if (a.has("--ripple")) op["ripple"] = true;
        Json ops = Json::array(); ops.push(op);
        std::vector<std::string> log;
        if (!ops::apply(p, ops, log, err)) return fail(err);
        printf("%s\n", log.back().c_str());
        return saveP(p);
    }
    if (cmd == "text") {
        if (!need(2, "text <project> \"text\" [--start] [--duration] [--track] [key=value...]")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        Json op = kvToFields(a);
        op["op"] = "text"; op["text"] = a.pos[1];
        op["start"] = a.num("--start", 0); op["duration"] = a.num("--duration", 3);
        if (a.has("--track")) op["track"] = a.flag("--track");
        if (a.has("--id")) op["id"] = a.flag("--id");
        Json ops = Json::array(); ops.push(op);
        std::vector<std::string> log;
        if (!ops::apply(p, ops, log, err)) return fail(err);
        printf("%s\n", log.back().c_str());
        return saveP(p);
    }
    if (cmd == "set") {
        if (!need(2, "set <project> <clipId> key=value ...")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        if (a.kv.empty()) return fail("nothing to set (use key=value)");
        if (!ops::patch(p, a.pos[1], kvToFields(a), err)) return fail(err);
        printf("updated %s\n%s\n", a.pos[1].c_str(), clipLine(p, *p.findClip(a.pos[1])).c_str());
        return saveP(p);
    }
    if (cmd == "split") {
        if (!need(3, "split <project> <clipId> <time>")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        std::string nid;
        if (!ops::split(p, a.pos[1], atof(a.pos[2].c_str()), &nid, err)) return fail(err);
        printf("split %s -> %s\n", a.pos[1].c_str(), nid.c_str());
        return saveP(p);
    }
    if (cmd == "rm" || cmd == "delete") {
        if (!need(2, "rm <project> <clipId> [--ripple]")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        for (size_t i = 1; i < a.pos.size(); i++)
            if (!ops::remove(p, a.pos[i], a.has("--ripple"), err)) return fail(err);
        printf("deleted\n");
        return saveP(p);
    }
    if (cmd == "move") {
        if (!need(3, "move <project> <clipId> <start> [--track]")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        if (!ops::move(p, a.pos[1], atof(a.pos[2].c_str()), a.flag("--track"), err)) return fail(err);
        printf("moved %s\n", a.pos[1].c_str());
        return saveP(p);
    }
    if (cmd == "cut") {
        if (!need(3, "cut <project> <from> <to>")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        if (!ops::rippleCut(p, atof(a.pos[1].c_str()), atof(a.pos[2].c_str()), err)) return fail(err);
        printf("cut %s-%s, new duration %ss\n", a.pos[1].c_str(), a.pos[2].c_str(), fmtNum(p.duration()).c_str());
        return saveP(p);
    }
    if (cmd == "apply") {
        if (!need(2, "apply <project> <ops.json | ->")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        std::string text;
        if (a.pos[1] == "-") { std::string line; while (std::getline(std::cin, line)) text += line + "\n"; }
        else if (!readFile(a.pos[1], text)) return fail("cannot read " + a.pos[1]);
        Json ops;
        if (!Json::parse(text, ops, &err)) return fail("ops JSON: " + err);
        std::vector<std::string> log;
        if (!ops::apply(p, ops, log, err)) return fail(err + " (nothing was changed)");
        for (auto& l : log) printf("%s\n", l.c_str());
        return saveP(p);
    }
    if (cmd == "track") {
        if (!need(2, "track <project> <clipId> --at <timeline s> --box x,y,w,h [--source] [--tracker objN] [--name text]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        Clip* c = p.findClip(a.pos[1]);
        if (!c || c->type != ClipType::Video) return fail("clip '" + a.pos[1] + "' is not a video clip");
        double at = a.num("--at", c->start);
        std::string bs = a.flag("--box");
        double bx, by, bw, bh;
        if (sscanf(bs.c_str(), "%lf,%lf,%lf,%lf", &bx, &by, &bw, &bh) != 4) return fail("--box x,y,w,h required (canvas pixels: top-left x,y + size; or with --source: normalised centre cx,cy,w,h of the source frame)");
        TrackAnchor an;
        if (a.has("--source")) { an.box = {bx, by, bw, bh}; an.t = c->sourceAt(at - c->start); }
        else {
            Timeline tl = Timeline::build(p);
            const Layer* L = nullptr;
            for (auto& l : tl.visual) if (l.clip->id == c->id) L = &l;
            if (!L) return fail("clip is hidden");
            at = std::clamp(at, c->start, c->end() - 1e-3);
            LayerState s = Timeline::eval(*L, at);
            double u0, v0, u1, v1, uc, vc;
            canvasToSource(*L, s, bx, by, u0, v0);
            canvasToSource(*L, s, bx + bw, by + bh, u1, v1);
            canvasToSource(*L, s, bx + bw / 2, by + bh / 2, uc, vc);
            an.box = {uc, vc, std::fabs(u1 - u0), std::fabs(v1 - v0)};
            an.t = s.srcTime;
        }
        std::string id = a.flag("--tracker");
        ObjTrack* o = id.empty() ? nullptr : p.findObjTrack(id);
        if (!id.empty() && !o) return fail("no tracker '" + id + "'");
        if (!o) {
            ObjTrack nt; nt.id = p.newObjTrackId(); nt.clip = c->id; nt.name = a.flag("--name");
            p.objTracks.push_back(nt);
            o = &p.objTracks.back();
        }
        o->anchors.erase(std::remove_if(o->anchors.begin(), o->anchors.end(), [&](const TrackAnchor& x) { return std::fabs(x.t - an.t) < 0.02; }), o->anchors.end());
        o->anchors.push_back(an);
        std::sort(o->anchors.begin(), o->anchors.end(), [](const TrackAnchor& x, const TrackAnchor& y) { return x.t < y.t; });
        id = o->id;
        bool tty = _isatty(_fileno(stderr));
        int last = -1;
        double t0 = nowSec();
        bool ok = runProjectTrack(p, id, [&](double f, const std::string& s) {
            int pc = (int)(f * 100);
            if (pc != last && (tty || pc % 10 == 0)) { fprintf(stderr, tty ? "\r%3d%% %s   " : "%d%% %s\n", pc, s.c_str()); last = pc; }
            return true;
        }, err);
        if (tty) fprintf(stderr, "\n");
        if (!ok) return fail(err);
        o = p.findObjTrack(id);
        int lostN = 0; double cs = 0;
        for (auto& q : o->pts) { if (q.conf <= 0) lostN++; cs += q.conf; }
        printf("tracker %s: %zu frames, %zu anchor(s), mean confidence %.2f, uncertain frames %d, %.1fs\n", id.c_str(), o->pts.size(), o->anchors.size(),
               o->pts.empty() ? 0.0 : cs / o->pts.size(), lostN, nowSec() - t0);
        return saveP(p);
    }
    if (cmd == "loudness") {
        if (!need(1, "loudness <media...>")) return 2;
        for (auto& f : a.pos) {
            double l = measureLufs(absPath(f), 0, 0);
            if (l <= -69) printf("%s: silent / no audio\n", f.c_str());
            else printf("%s: %.1f LUFS\n", f.c_str(), l);
        }
        return 0;
    }
    if (cmd == "normalize") {
        if (!need(1, "normalize <project> [clipId|all] [--target -14]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        std::string msg;
        if (!ops::normalizeLoudness(p, a.pos.size() > 1 ? a.pos[1] : "all", a.num("--target", -14), msg, err)) return fail(err);
        printf("%s\n", msg.c_str());
        return saveP(p);
    }
    if (cmd == "stabilize") {
        if (!need(2, "stabilize <project> <videoClip> [--strength 0.6]   (0 turns it off)")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        Clip* c = p.findClip(a.pos[1]);
        if (!c || c->type != ClipType::Video) return fail("not a video clip");
        double st = a.num("--strength", 0.6);
        if (st <= 0) { c->stabStrength = 0; c->stabData.clear(); printf("stabilisation off\n"); return saveP(p); }
        std::vector<std::array<float, 3>> data;
        double s0 = std::min(c->sourceAt(0), c->sourceAt(c->duration)), s1 = std::max(c->sourceAt(0), c->sourceAt(c->duration));
        bool ok = analyzeShake(p.mediaPath(*c), std::max(0.0, s0 - 0.5), s1 + 0.5, data, [&](double f, const std::string& s) { fprintf(stderr, "\r%3d%% %s   ", (int)(f * 100), s.c_str()); return true; }, err);
        fprintf(stderr, "\n");
        if (!ok) return fail(err);
        c = p.findClip(a.pos[1]);
        c->stabData = data; c->stabStrength = st;
        printf("stabilised %s (%zu frames analysed, strength %s)\n", c->id.c_str(), data.size(), fmtNum(st).c_str());
        return saveP(p);
    }
    if (cmd == "pin") {
        if (!need(2, "pin <project> <clip> x0,y0 x1,y1 x2,y2 x3,y3 [--blur 0.3] | --off   (TL TR BR BL, canvas fractions)")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        Clip* c = p.findClip(a.pos[1]);
        if (!c || !isVisual(c->type) || c->type == ClipType::Effect) return fail("not a picture clip");
        if (a.has("--off")) { c->pin.on = false; c->pin.keys.clear(); printf("corner pin off\n"); return saveP(p); }
        if (a.pos.size() >= 6) {
            for (int i = 0; i < 4; i++) if (sscanf(a.pos[2 + i].c_str(), "%lf,%lf", &c->pin.c[i * 2], &c->pin.c[i * 2 + 1]) != 2) return fail("corner " + std::to_string(i + 1) + ": expected x,y");
            c->pin.keys.clear();
        } else if (!c->pin.on) return fail("give 4 corners: x0,y0 x1,y1 x2,y2 x3,y3 (TL TR BR BL)");
        c->pin.on = true;
        if (a.has("--blur")) c->pin.depthBlur = std::clamp(a.num("--blur", 0), 0.0, 1.0);
        printf("corner pin on %s\n", c->id.c_str());
        return saveP(p);
    }
    if (cmd == "floor") {
        if (!need(2, "floor <project> <pinnedClip> [--video id] [--at s]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        Clip* c = p.findClip(a.pos[1]);
        if (!c) return fail("no clip " + a.pos[1]);
        double at = a.num("--at", c->start + std::min(0.1, c->duration / 2));
        double t0 = nowSec();
        bool ok = pinFollowVideo(p, c->id, a.flag("--video"), at, [&](double f, const std::string& s) { fprintf(stderr, "\r%3d%% %s   ", (int)(f * 100), s.c_str()); return true; }, err);
        fprintf(stderr, "\n");
        if (!ok) return fail(err);
        printf("%s sticks to the floor: %zu keys, %.1fs\n", a.pos[1].c_str(), p.findClip(a.pos[1])->pin.keys.size(), nowSec() - t0);
        return saveP(p);
    }
    if (cmd == "cutout" || cmd == "occlude") {
        bool occ = cmd == "occlude";
        if (!need(2, occ ? "occlude <project> <clip> [--by videoClip]" : "cutout <project> <videoClip> [--off]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        std::string id = a.pos[1];
        if (occ) {
            std::string nid;
            if (!makeOccluder(p, id, a.flag("--by"), nid, err)) return fail(err);
            printf("added %s: cut-out copy of the video above %s\n", nid.c_str(), id.c_str());
            id = nid;
        }
        Clip* c = p.findClip(id);
        if (!c || c->type != ClipType::Video) return fail("not a video clip");
        if (a.has("--off")) { c->cutout = false; printf("cutout off\n"); return saveP(p); }
        if (!mattingAvailable()) {
            fprintf(stderr, "downloading the cut-out model (~100 MB) ...\n");
            if (!installMatting([&](double f, const std::string& s) { fprintf(stderr, "\r%3d%% %s   ", (int)(f * 100), s.c_str()); return true; }, err)) return fail(err);
            fprintf(stderr, "\n");
        }
        c->cutout = true;
        double s0, s1;
        std::string media;
        if (!cutoutSourceRange(p, *c, s0, s1, &media)) return fail("the copy and its original clip do not overlap in time");
        double t0 = nowSec();
        bool ok = analyzeMatte(media, s0, s1, [&](double f, const std::string& s) { fprintf(stderr, "\r%3d%% %s   ", (int)(f * 100), s.c_str()); return true; }, err);
        fprintf(stderr, "\n");
        if (!ok) return fail(err);
        printf("cut-out of %s ready (%.1fs)\n", id.c_str(), nowSec() - t0);
        return saveP(p);
    }
    if (cmd == "attach") {
        if (!need(3, "attach <project> <clipId> <trackerId> [--scale] [--offset dx,dy]   (clip keeps its current offset from the object)")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        Clip* c = p.findClip(a.pos[1]);
        const ObjTrack* o = p.findObjTrack(a.pos[2]);
        if (!c || !o) return fail("no such clip or tracker");
        if (!isVisual(c->type)) return fail("only visual clips can be attached");
        Timeline tl = Timeline::build(p);
        double t = std::clamp(c->start, 0.0, tl.duration);
        double X, Y, sz;
        if (!objectOnCanvas(tl, *o, t, X, Y, sz)) return fail("tracked object is not visible at the clip's start");
        double W = p.settings.width, H = p.settings.height;
        c->followTrack = o->id;
        if (a.has("--offset")) { double dx, dy; if (sscanf(a.flag("--offset").c_str(), "%lf,%lf", &dx, &dy) == 2) { c->followDx = dx; c->followDy = dy; } }
        else { c->followDx = (c->x.at(0) * W - X) / std::max(1.0, sz); c->followDy = (c->y.at(0) * H - Y) / std::max(1.0, sz); }
        c->followScale = a.has("--scale");
        c->followRef = sz / H;
        printf("attached %s to %s (offset %s, %s)\n", c->id.c_str(), o->id.c_str(), (fmtNum(c->followDx) + "," + fmtNum(c->followDy)).c_str(), c->followScale ? "scales with object" : "fixed size");
        return saveP(p);
    }
    if (cmd == "camera") {
        if (!need(3, "camera <project> <videoClipId> <trackerId|none> [--zoom 2] [--smooth 0.3] [--allow-borders]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        Clip* c = p.findClip(a.pos[1]);
        if (!c || c->type != ClipType::Video) return fail("not a video clip");
        if (a.pos[2] == "none") { c->camTrack.clear(); printf("camera follow off\n"); return saveP(p); }
        if (!p.findObjTrack(a.pos[2])) return fail("no tracker '" + a.pos[2] + "'");
        c->camTrack = a.pos[2];
        c->camZoom = a.num("--zoom", 2.0);
        c->camSmooth = a.num("--smooth", 0.3);
        c->camInside = !a.has("--allow-borders");
        printf("camera follows %s (zoom %s)\n", c->camTrack.c_str(), fmtNum(c->camZoom).c_str());
        return saveP(p);
    }
    if (cmd == "subtitles" || cmd == "captions") {
        if (!need(1, "subtitles <project> [--clips c1,c2] [--lang auto] [--model turbo|small] [--words 1] [--style classic|yellow|box|neon|minimal] [--upper] [--position bottom|center|top] [--anim pop|fade|none] [--keep-punct]")) return 2;
        if (!loadP(a.pos[0], p)) return 1;
        TranscribeOptions o;
        o.language = a.flag("--lang", "auto");
        o.model = a.flag("--model");
        CaptionStyle st;
        st.wordsPerCaption = (int)a.num("--words", 1);
        st.preset = a.flag("--style", "classic");
        st.upper = a.has("--upper");
        st.position = a.flag("--position", "bottom");
        st.anim = a.flag("--anim", "pop");
        st.stripPunct = !a.has("--keep-punct");
        st.size = a.num("--size", 0);
        std::vector<std::string> ids;
        std::string cl = a.flag("--clips");
        for (size_t s = 0; !cl.empty() && s <= cl.size();) { size_t e = cl.find(',', s); if (e == std::string::npos) e = cl.size(); if (e > s) ids.push_back(cl.substr(s, e - s)); s = e + 1; }
        bool tty = _isatty(_fileno(stderr));
        int last = -1;
        o.progress = [&](double f, const std::string& s) {
            int pc = (int)(f * 100);
            if (pc != last && (tty || pc % 10 == 0)) { fprintf(stderr, tty ? "\r%3d%% %s      " : "%d%% %s\n", pc, s.c_str()); last = pc; }
            return true;
        };
        int n = 0;
        bool ok = generateSubtitles(p, ids, o, st, &n, err);
        if (tty) fprintf(stderr, "\n");
        if (!ok) return fail(err);
        printf("added %d caption clips on track SUB (one per %d word%s)\n", n, st.wordsPerCaption, st.wordsPerCaption > 1 ? "s" : "");
        return saveP(p);
    }
    if (cmd == "frame") {
        if (!need(3, "frame <project> <time> <out.png> [--width 960]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        Frame f;
        int w = (int)a.num("--width", std::min(960, p.settings.width));
        renderStill(p, atof(a.pos[1].c_str()), w, 0, f);
        if (!savePNG(a.pos[2], f)) return fail("cannot write " + a.pos[2]);
        printf("wrote %s (%dx%d)\n", a.pos[2].c_str(), f.w, f.h);
        return 0;
    }
    if (cmd == "sheet") {
        if (!need(2, "sheet <project> <out.png> [--count 12 | --every S] [--cols 4] [--width 320]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        double d = p.duration();
        if (d <= 0) return fail("empty timeline");
        std::vector<double> times;
        if (a.has("--every")) { double e = std::max(0.05, a.num("--every", 2)); for (double t = 0; t < d && times.size() < 200; t += e) times.push_back(t); }
        else { int n = std::max(1, (int)a.num("--count", 12)); for (int i = 0; i < n; i++) times.push_back(d * (i + 0.5) / n); }
        Frame f;
        renderContactSheet(p, times, (int)a.num("--cols", 4), (int)a.num("--width", 320), f);
        if (!savePNG(a.pos[1], f)) return fail("cannot write " + a.pos[1]);
        printf("wrote %s (%zu frames, %dx%d)\n", a.pos[1].c_str(), times.size(), f.w, f.h);
        return 0;
    }
    if (cmd == "render" || cmd == "export") {
        if (!need(2, "render <project> <out.mp4> [--crf] [--preset] [--encoder] [--width] [--from] [--to]")) return 2;
        if (!loadPDecode(a.pos[0], p)) return 1;
        for (auto& w : validateProject(p)) fprintf(stderr, "warning: %s\n", w.c_str());
        ExportOptions o;
        o.out = absPath(a.pos[1]);
        o.crf = (int)a.num("--crf", 20);
        o.preset = a.flag("--preset", "medium");
        o.encoder = a.flag("--encoder");
        o.codec = a.flag("--codec");
        o.hw = a.flag("--hw", "auto");
        o.transparent = a.has("--transparent");
        o.soloClip = a.flag("--clip");
        o.width = (int)a.num("--width", 0);
        o.from = a.num("--from", 0);
        o.to = a.num("--to", -1);
        double t0 = nowSec();
        int lastPct = -1;
        bool tty = _isatty(_fileno(stderr));
        bool ok = exportProject(p, o, [&](double f) {
            int pct = (int)(f * 100);
            if (pct != lastPct && (tty || pct % 10 == 0)) { fprintf(stderr, tty ? "\rrendering %3d%%" : "rendering %d%%\n", pct); lastPct = pct; }
            return true;
        }, err);
        if (tty) fprintf(stderr, "\n");
        if (!ok) return fail(err);
        printf("rendered %s (%ss of video in %.1fs, %s)\n", o.out.c_str(), fmtNum((o.to > 0 ? o.to : p.duration()) - o.from).c_str(), nowSec() - t0, o.usedEncoder.empty() ? "audio" : o.usedEncoder.c_str());
        return 0;
    }
    fprintf(stderr, "unknown command '%s'\n\n%s", cmd.c_str(), USAGE);
    return 2;
}
