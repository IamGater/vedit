#include "export.hpp"
#include "audio.hpp"
#include <windows.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <cmath>
#include <set>

namespace ve {

static std::string q(const std::string& s) { return "\"" + s + "\""; }

bool renderStill(const Project& p, double t, int w, int h, Frame& out) {
    if (w <= 0) w = p.settings.width;
    if (h <= 0) h = (int)std::lround((double)w * p.settings.height / p.settings.width);
    Renderer r(std::max(w, 640), std::max(h, 360));
    Timeline tl = Timeline::build(p);
    r.render(p, tl, t, out, w, h);
    return true;
}

static void drawLabel(Frame& f, int x, int y, const std::string& text) {
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = f.w; bi.bmiHeader.biHeight = -f.h; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void* bits; HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    memcpy(bits, f.px.data(), f.px.size() * 4);
    HGDIOBJ ob = SelectObject(dc, bmp);
    HFONT font = CreateFontW(-14, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Consolas");
    HGDIOBJ of = SelectObject(dc, font);
    std::wstring w = widen(text);
    SIZE sz; GetTextExtentPoint32W(dc, w.c_str(), (int)w.size(), &sz);
    RECT rc{x, y, x + sz.cx + 8, y + sz.cy + 4};
    HBRUSH br = CreateSolidBrush(RGB(0, 0, 0)); FillRect(dc, &rc, br); DeleteObject(br);
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 230, 0));
    TextOutW(dc, x + 4, y + 2, w.c_str(), (int)w.size());
    GdiFlush();
    memcpy(f.px.data(), bits, f.px.size() * 4);
    for (auto& p : f.px) p |= 0xFF000000u;
    SelectObject(dc, of); DeleteObject(font); SelectObject(dc, ob); DeleteObject(bmp); DeleteDC(dc);
}

bool renderContactSheet(const Project& p, const std::vector<double>& times, int cols, int thumbW, Frame& out) {
    if (times.empty()) return false;
    cols = std::max(1, std::min(cols, (int)times.size()));
    int thumbH = std::max(2, (int)std::lround((double)thumbW * p.settings.height / p.settings.width));
    int rows = ((int)times.size() + cols - 1) / cols, gap = 4;
    out.w = cols * thumbW + (cols + 1) * gap; out.h = rows * thumbH + (rows + 1) * gap;
    out.px.assign((size_t)out.w * out.h, 0xFF202020u);
    Renderer r(thumbW * 2, thumbH * 2);
    Timeline tl = Timeline::build(p);
    Frame f;
    for (size_t i = 0; i < times.size(); i++) {
        r.render(p, tl, times[i], f, thumbW, thumbH);
        int cx = gap + (int)(i % cols) * (thumbW + gap), cy = gap + (int)(i / cols) * (thumbH + gap);
        for (int y = 0; y < thumbH; y++) memcpy(&out.px[(size_t)(cy + y) * out.w + cx], &f.px[(size_t)y * thumbW], thumbW * 4);
        drawLabel(out, cx + 2, cy + 2, fmtNum(times[i]) + "s");
    }
    return true;
}

bool exportProject(const Project& p, const ExportOptions& o, const std::function<bool(double)>& progress, std::string& err) {
    mediaInit();
    std::string ffmpeg = findTool("ffmpeg");
    if (ffmpeg.empty()) { err = "ffmpeg.exe not found (put it next to vedit.exe or in PATH)"; return false; }
    int W = o.width > 0 ? o.width : p.settings.width;
    int H = o.height > 0 ? o.height : (o.width > 0 ? (int)std::lround((double)o.width * p.settings.height / p.settings.width) : p.settings.height);
    W &= ~1; H &= ~1;
    double fps = p.settings.fps;
    double t0 = std::max(0.0, o.from), t1 = o.to > 0 ? o.to : p.duration();
    if (t1 <= t0) { err = "nothing to export (empty timeline or bad range)"; return false; }
    std::string ext = extLower(o.out);
    bool audioOnly = ext == "mp3" || ext == "wav" || ext == "m4a" || ext == "aac" || ext == "flac" || ext == "ogg";
    bool gif = ext == "gif";
    Timeline tl = Timeline::build(p);

    // 1) audio mixdown to temp WAV (streamed, small memory)
    int rate = p.settings.sampleRate;
    std::string wav = tempDir() + "\\vedit_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string((long long)(nowSec() * 1000)) + ".wav";
    if (!gif) {
        WavWriter ww;
        if (!ww.open(wav, rate)) { err = "cannot write temp audio " + wav; return false; }
        AudioMixer mixer;
        const int N = 4800;
        std::vector<float> buf(N * 2);
        int64_t total = (int64_t)std::ceil((t1 - t0) * rate);
        for (int64_t i = 0; i < total; i += N) {
            int n = (int)std::min<int64_t>(N, total - i);
            mixer.mix(p, tl, t0 + (double)i / rate, buf.data(), n, rate);
            ww.write(buf.data(), n);
            if (progress && !progress(audioOnly ? (double)i / total : 0.1 * i / total)) { ww.close(); DeleteFileW(widen(wav).c_str()); err = "cancelled"; return false; }
        }
        ww.close();
    }
    std::string log = tempDir() + "\\vedit_ffmpeg_" + std::to_string(GetCurrentProcessId()) + ".log";
    auto ffFail = [&](const std::string& what) {
        std::string l; readFile(log, l);
        if (l.size() > 1500) l = l.substr(l.size() - 1500);
        err = what + (l.empty() ? "" : ":\n" + l);
    };
    if (audioOnly) {
        std::string cmd = q(ffmpeg) + " -y -hide_banner -loglevel error -i " + q(wav) + (ext == "mp3" ? " -c:a libmp3lame -b:a " + o.audioBitrate : ext == "wav" ? " -c:a pcm_s16le" : ext == "flac" ? " -c:a flac" : ext == "ogg" ? " -c:a libvorbis" : " -c:a aac -b:a " + o.audioBitrate) + " " + q(o.out);
        std::string outp;
        int rc = runCapture(cmd, outp);
        DeleteFileW(widen(wav).c_str());
        if (rc != 0) { err = "ffmpeg failed: " + outp; return false; }
        if (progress) progress(1.0);
        return true;
    }

    // 2) ffmpeg encoder reading raw BGRA frames from stdin
    char head[256];
    snprintf(head, sizeof head, " -y -hide_banner -loglevel error -f rawvideo -pix_fmt bgra -s %dx%d -framerate %s -i pipe:0", W, H, fmtNum(fps).c_str());
    std::string cmd = q(ffmpeg) + head;
    if (!gif) cmd += " -i " + q(wav) + " -map 0:v -map 1:a";
    std::string vf = " -vf scale=out_color_matrix=bt709:out_range=tv,format=yuv420p -colorspace bt709 -color_primaries bt709 -color_trc bt709";
    if (gif) {
        cmd += " -vf \"fps=" + fmtNum(std::min(fps, 20.0)) + ",split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse=dither=bayer\"";
    } else if (ext == "webm") {
        cmd += " -c:v " + (o.encoder.empty() ? std::string("libvpx-vp9") : o.encoder) + " -b:v 0 -crf " + std::to_string(std::max(o.crf + 12, 15)) + " -row-mt 1 -deadline good -cpu-used 4" + vf + " -c:a libopus -b:a 160k";
    } else {
        std::string enc = o.encoder.empty() ? "libx264" : o.encoder;
        cmd += " -c:v " + enc;
        if (enc == "libx264" || enc == "libx265") cmd += " -preset " + o.preset + " -crf " + std::to_string(o.crf);
        else if (enc.find("nvenc") != std::string::npos) cmd += " -preset p5 -cq " + std::to_string(o.crf + 3) + " -b:v 0";
        else if (enc.find("qsv") != std::string::npos || enc.find("amf") != std::string::npos) cmd += " -global_quality " + std::to_string(o.crf + 3);
        cmd += vf + " -c:a aac -b:a " + o.audioBitrate;
        if (ext == "mp4" || ext == "mov" || ext == "m4v") cmd += " -movflags +faststart";
    }
    cmd += " -shortest " + q(o.out);
    PipeProcess ff;
    if (!ff.start(cmd, log)) { err = "cannot start ffmpeg"; DeleteFileW(widen(wav).c_str()); return false; }

    // 3) render frames; double-buffered: render N+1 while the writer thread pipes N
    Renderer r(std::max(W, 2), std::max(H, 2));
    int64_t frames = std::max<int64_t>(1, (int64_t)std::llround((t1 - t0) * fps));
    Frame bufs[2];
    std::mutex m; std::condition_variable cv;
    int ready = -1; bool writeFailed = false, done = false;
    int writing = -1;
    std::thread writer([&] {
        for (;;) {
            int idx;
            {
                std::unique_lock<std::mutex> lk(m);
                cv.wait(lk, [&] { return ready >= 0 || done; });
                if (ready < 0 && done) return;
                idx = ready; ready = -1; writing = idx;
            }
            cv.notify_all();
            bool ok = ff.write(bufs[idx].px.data(), bufs[idx].px.size() * 4);
            {
                std::lock_guard<std::mutex> lk(m);
                writing = -1;
                if (!ok) writeFailed = true;
            }
            cv.notify_all();
        }
    });
    bool cancelled = false;
    for (int64_t i = 0; i < frames; i++) {
        int slot = (int)(i & 1);
        {
            std::unique_lock<std::mutex> lk(m);
            cv.wait(lk, [&] { return writing != slot && ready != slot; });
            if (writeFailed) break;
        }
        r.render(p, tl, t0 + (double)i / fps, bufs[slot], W, H);
        {
            std::unique_lock<std::mutex> lk(m);
            cv.wait(lk, [&] { return ready < 0 || writeFailed; });
            if (writeFailed) break;
            ready = slot;
        }
        cv.notify_all();
        if ((i % 15) == 0) r.trimIdle(2.0);
        if (progress && (i % 5) == 0 && !progress(0.1 + 0.9 * (double)i / frames)) { cancelled = true; break; }
    }
    {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return (ready < 0 && writing < 0) || writeFailed; });
        done = true;
    }
    cv.notify_all();
    writer.join();
    int rc = ff.finish();
    DeleteFileW(widen(wav).c_str());
    if (cancelled) { err = "cancelled"; DeleteFileW(widen(o.out).c_str()); return false; }
    if (writeFailed || rc != 0) { ffFail("ffmpeg encoding failed (exit " + std::to_string(rc) + ")"); return false; }
    DeleteFileW(widen(log).c_str());
    if (progress) progress(1.0);
    return true;
}

// ======================= editing operations =======================
namespace ops {

static Track* ensureTrack(Project& p, const std::string& id, bool audio) {
    if (!id.empty()) {
        if (Track* t = p.findTrack(id)) return t;
        Track t; t.id = id; t.audio = audio;
        if (audio) p.tracks.push_back(t);
        else {  // insert after last visual track so it stacks on top
            size_t pos = 0;
            for (size_t i = 0; i < p.tracks.size(); i++) if (!p.tracks[i].audio) pos = i + 1;
            p.tracks.insert(p.tracks.begin() + pos, t);
        }
        return p.findTrack(id);
    }
    for (auto& t : p.tracks) if (t.audio == audio) return &t;
    return ensureTrack(p, p.newTrackId(audio), audio);
}

static double trackEnd(const Track& t) {
    double e = 0;
    for (auto& c : t.clips) e = std::max(e, c.end());
    return e;
}
static const Clip* overlapping(const Track& t, double s, double e, const std::string& ignore) {
    for (auto& c : t.clips) if (c.id != ignore && c.start < e - 1e-4 && c.end() > s + 1e-4) return &c;
    return nullptr;
}

std::string addMedia(Project& p, const std::string& path, const std::string& trackId, double start, double in, double duration, std::string& err) {
    Clip c;
    c.src = path;
    std::string full = resolvePath(p.dir, path);
    MediaInfo mi = probeMedia(full);
    if (!mi.ok) { err = "cannot open media '" + full + "': " + mi.error; return {}; }
    c.type = mi.isImage ? ClipType::Image : (mi.hasVideo ? ClipType::Video : ClipType::Audio);
    c.in = std::max(0.0, in);
    if (duration <= 0) duration = mi.isImage ? 5.0 : std::max(0.1, mi.duration - c.in);
    c.duration = duration;
    Track* t = nullptr;
    if (!trackId.empty()) {
        t = p.findTrack(trackId);
        if (t && t->audio && c.type != ClipType::Audio && c.type != ClipType::Video) { err = "track " + trackId + " is an audio track"; return {}; }
        if (t && !t->audio && c.type == ClipType::Audio) { err = "track " + trackId + " is a video track; audio files go on audio tracks"; return {}; }
        if (!t) t = ensureTrack(p, trackId, c.type == ClipType::Audio);
    } else t = ensureTrack(p, "", c.type == ClipType::Audio);
    c.start = start < 0 ? trackEnd(*t) : start;
    if (const Clip* o = overlapping(*t, c.start, c.end(), "")) {
        err = "would overlap clip '" + o->id + "' on track " + t->id + " [" + fmtNum(o->start) + "-" + fmtNum(o->end()) + "]; pick another start/track or use ripple";
        return {};
    }
    c.id = p.newClipId();
    t->clips.push_back(c);
    p.sortClips();
    p.addToBin(path);
    return c.id;
}

std::string addText(Project& p, const std::string& text, const std::string& trackId, double start, double duration, std::string& err) {
    Clip c;
    c.type = ClipType::Text;
    c.text = text;
    c.start = std::max(0.0, start);
    c.duration = duration > 0 ? duration : 3.0;
    c.y = Anim{0.85};
    Track* t = nullptr;
    if (!trackId.empty()) {
        t = ensureTrack(p, trackId, false);
        if (t->audio) { err = "cannot put text on audio track"; return {}; }
    } else {
        // reuse the top-most visual track that holds only text and has room; else create one on top
        for (int i = (int)p.tracks.size() - 1; i >= 0 && !t; i--) {
            Track& tr = p.tracks[i];
            if (tr.audio || tr.clips.empty()) continue;
            bool onlyText = std::all_of(tr.clips.begin(), tr.clips.end(), [](const Clip& x) { return x.type == ClipType::Text; });
            if (onlyText && !overlapping(tr, c.start, c.end(), "")) t = &tr;
        }
        if (!t) {
            std::string id;
            for (int n = 1;; n++) { id = "T" + std::to_string(n); if (!p.findTrack(id)) break; }
            t = ensureTrack(p, id, false);
        }
    }
    if (const Clip* o = overlapping(*t, c.start, c.end(), "")) { err = "would overlap clip '" + o->id + "' on track " + t->id; return {}; }
    c.id = p.newClipId();
    t->clips.push_back(c);
    p.sortClips();
    return c.id;
}

bool split(Project& p, const std::string& id, double t, std::string* newId, std::string& err) {
    int ti;
    Clip* c = p.findClip(id, &ti);
    if (!c) { err = "no clip '" + id + "'"; return false; }
    if (t <= c->start + 1e-3 || t >= c->end() - 1e-3) { err = "split time " + fmtNum(t) + " is outside clip '" + id + "' (" + fmtNum(c->start) + "-" + fmtNum(c->end()) + ")"; return false; }
    Clip b = *c;
    double off = t - c->start;
    b.id = p.newClipId();
    b.start = t; b.duration = c->end() - t;
    if (c->type == ClipType::Video || c->type == ClipType::Audio) b.in = c->in + off * c->speed;
    for (Anim* a : {&b.x, &b.y, &b.scale, &b.rotation, &b.opacity, &b.vol}) for (auto& k : a->keys) k.t -= off;
    b.transition = {}; b.fadeIn = 0; b.animIn = {};
    c->duration = off; c->fadeOut = 0; c->animOut = {};
    p.tracks[ti].clips.push_back(b);
    p.sortClips();
    if (newId) *newId = b.id;
    return true;
}

bool remove(Project& p, const std::string& id, bool ripple, std::string& err) {
    for (auto& t : p.tracks)
        for (size_t i = 0; i < t.clips.size(); i++)
            if (t.clips[i].id == id) {
                double s = t.clips[i].start, d = t.clips[i].duration;
                t.clips.erase(t.clips.begin() + i);
                if (ripple) for (auto& c : t.clips) if (c.start >= s - 1e-6) c.start = std::max(0.0, c.start - d);
                return true;
            }
    err = "no clip '" + id + "'";
    return false;
}

bool move(Project& p, const std::string& id, double start, const std::string& trackId, std::string& err) {
    int ti;
    Clip* c = p.findClip(id, &ti);
    if (!c) { err = "no clip '" + id + "'"; return false; }
    Clip copy = *c;
    copy.start = std::max(0.0, start);
    Track* dst = trackId.empty() ? &p.tracks[ti] : ensureTrack(p, trackId, copy.type == ClipType::Audio);
    p.findClip(id, &ti);  // ensureTrack may reallocate
    if (dst->audio && isVisual(copy.type) && copy.type != ClipType::Video) { err = "cannot move a visual clip to audio track"; return false; }
    if (!dst->audio && copy.type == ClipType::Audio) { err = "cannot move audio clip to video track"; return false; }
    if (const Clip* o = overlapping(*dst, copy.start, copy.end(), id)) { err = "would overlap clip '" + o->id + "' on track " + dst->id; return false; }
    std::string e2;
    std::string dstId = dst->id;
    remove(p, id, false, e2);
    p.findTrack(dstId)->clips.push_back(copy);
    p.sortClips();
    return true;
}

bool rippleCut(Project& p, double from, double to, std::string& err) {
    if (to <= from) { err = "cut: 'to' must be greater than 'from'"; return false; }
    double d = to - from;
    for (auto& t : p.tracks) {
        std::vector<Clip> out;
        for (auto& c : t.clips) {
            double s = c.start, e = c.end();
            if (e <= from + 1e-6) { out.push_back(c); continue; }
            if (s >= to - 1e-6) { Clip x = c; x.start -= d; out.push_back(x); continue; }
            if (s < from) {  // keep head
                Clip a = c; a.duration = from - s; a.fadeOut = 0; a.animOut = {};
                out.push_back(a);
            }
            if (e > to) {  // keep tail
                Clip b = c;
                double off = to - s;
                b.start = from; b.duration = e - to;
                if (c.type == ClipType::Video || c.type == ClipType::Audio) b.in = c.in + off * c.speed;
                for (Anim* a : {&b.x, &b.y, &b.scale, &b.rotation, &b.opacity, &b.vol}) for (auto& k : a->keys) k.t -= off;
                b.fadeIn = 0; b.animIn = {};
                if (s < from) { b.id = ""; b.transition = {}; }
                out.push_back(b);
            }
        }
        t.clips = out;
    }
    for (auto& t : p.tracks) for (auto& c : t.clips) if (c.id.empty()) c.id = p.newClipId();
    p.sortClips();
    return true;
}

bool patch(Project& p, const std::string& id, const Json& fields, std::string& err) {
    Clip* c = p.findClip(id);
    if (!c) { err = "no clip '" + id + "'"; return false; }
    if (!fields.isObj()) { err = "fields must be an object"; return false; }
    Clip tmp = *c;
    Json base = clipToJson(tmp);
    // keyframes patch replaces only the listed properties
    for (auto& [k, v] : fields.members()) {
        if (k == "id" || k == "op") continue;
        if (k == "keyframes" && v.isObj()) {
            Json& kf = base["keyframes"];
            if (!kf.isObj()) kf = Json::object();
            for (auto& [pk, pv] : v.members()) {
                if (pv.isNull() || (pv.isArr() && pv.size() == 0)) kf.erase(pk); else kf[pk] = pv;
            }
            continue;
        }
        if (v.isNull()) { base.erase(k); continue; }
        base[k] = v;
        // setting a static value removes keyframes for that property
        if ((k == "x" || k == "y" || k == "scale" || k == "rotation" || k == "opacity" || k == "volume") && v.isNum() && base["keyframes"].isObj())
            base["keyframes"].erase(k);
    }
    Clip res;
    if (!clipFromJson(base, res, err)) return false;
    res.id = c->id;
    *c = res;
    p.sortClips();
    return true;
}

bool closeGaps(Project& p, const std::string& trackId, std::string& err) {
    for (auto& t : p.tracks) {
        if (!trackId.empty() && t.id != trackId) continue;
        double pos = 0;
        for (auto& c : t.clips) {
            if (!c.transition.type.empty() && pos > 0 && c.start < pos) pos = c.start;  // keep overlaps
            c.start = pos; pos = c.end();
        }
        if (!trackId.empty()) return true;
    }
    if (!trackId.empty()) { err = "no track '" + trackId + "'"; return false; }
    return true;
}

static bool applyOne(Project& p, const Json& op, std::string& msg, std::string& err) {
    std::string kind = op.get("op", "");
    static const std::set<std::string> reserved{"op", "src", "track", "start", "in", "duration", "text", "ripple", "at"};
    auto extra = [&](const std::string& id) {
        Json f = Json::object();
        for (auto& [k, v] : op.members()) if (!reserved.count(k) && k != "id") f[k] = v;
        if (f.size() == 0) return true;
        return patch(p, id, f, err);
    };
    auto renameTo = [&](std::string& id) {
        std::string want = op.get("id", "");
        if (want.empty() || want == id) return true;
        if (p.findClip(want)) { err = "clip id '" + want + "' already exists"; return false; }
        p.findClip(id)->id = want; id = want;
        return true;
    };
    if (kind == "add") {
        std::string src = op.get("src", "");
        if (src.empty()) { err = "add: missing src"; return false; }
        double start = op.has("start") ? op["start"].num() : -1;
        if (op.getBool("ripple", false) && start >= 0) {
            // make room: shift clips at/after start on the destination track
            std::string tid = op.get("track", "");
            MediaInfo mi = probeMedia(resolvePath(p.dir, src));
            double dur = op.get("duration", mi.isImage ? 5.0 : mi.duration - op.get("in", 0.0));
            for (auto& t : p.tracks) if (t.id == tid || (tid.empty() && !t.audio)) {
                for (auto& c : t.clips) if (c.start >= start - 1e-6) c.start += dur;
                if (tid.empty()) break;
            }
        }
        std::string id = addMedia(p, src, op.get("track", ""), start, op.get("in", 0.0), op.get("duration", 0.0), err);
        if (id.empty() || !renameTo(id) || !extra(id)) return false;
        msg = "added " + id;
        return true;
    }
    if (kind == "text") {
        std::string id = addText(p, op.get("text", ""), op.get("track", ""), op.get("start", 0.0), op.get("duration", 3.0), err);
        if (id.empty() || !renameTo(id) || !extra(id)) return false;
        msg = "added text " + id;
        return true;
    }
    if (kind == "color") {
        Clip c; c.type = ClipType::Color; c.start = op.get("start", 0.0); c.duration = op.get("duration", 3.0);
        if (!parseColor(op.get("fill", "#000000"), c.fill)) { err = "bad fill"; return false; }
        Track* t = ensureTrack(p, op.get("track", ""), false);
        if (const Clip* o = overlapping(*t, c.start, c.end(), "")) { err = "would overlap clip '" + o->id + "'"; return false; }
        c.id = p.newClipId(); t->clips.push_back(c); p.sortClips();
        std::string id = c.id;
        if (!renameTo(id) || !extra(id)) return false;
        msg = "added color " + id;
        return true;
    }
    std::string id = op.get("id", "");
    if (kind == "set") {
        const Json& f = op["fields"];
        if (f.isObj()) { if (!patch(p, id, f, err)) return false; }
        else {
            Json g = Json::object();
            for (auto& [k, v] : op.members()) if (k != "op" && k != "id") g[k] = v;
            if (!patch(p, id, g, err)) return false;
        }
        msg = "updated " + id;
        return true;
    }
    if (kind == "split") {
        std::string nid;
        if (!split(p, id, op.get("at", op.get("time", -1.0)), &nid, err)) return false;
        msg = "split " + id + " -> " + nid;
        return true;
    }
    if (kind == "delete" || kind == "remove") {
        if (!remove(p, id, op.getBool("ripple", false), err)) return false;
        msg = "deleted " + id;
        return true;
    }
    if (kind == "move") {
        Clip* c = p.findClip(id);
        if (!c) { err = "no clip '" + id + "'"; return false; }
        if (!move(p, id, op.get("start", c->start), op.get("track", ""), err)) return false;
        msg = "moved " + id;
        return true;
    }
    if (kind == "cut") {
        if (!rippleCut(p, op.get("from", 0.0), op.get("to", 0.0), err)) return false;
        msg = "cut " + fmtNum(op.get("from", 0.0)) + "-" + fmtNum(op.get("to", 0.0));
        return true;
    }
    if (kind == "track") {
        std::string tid = op.get("id", p.newTrackId(op.get("kind", "video") == std::string("audio")).c_str());
        if (p.findTrack(tid)) { err = "track exists: " + tid; return false; }
        ensureTrack(p, tid, op.get("kind", "video") == std::string("audio"));
        Track* t = p.findTrack(tid);
        t->muted = op.getBool("muted", false); t->hidden = op.getBool("hidden", false);
        msg = "track " + tid;
        return true;
    }
    if (kind == "track_set") {
        Track* t = p.findTrack(id);
        if (!t) { err = "no track '" + id + "'"; return false; }
        t->muted = op.getBool("muted", t->muted); t->hidden = op.getBool("hidden", t->hidden);
        msg = "track " + id + " updated";
        return true;
    }
    if (kind == "settings") {
        Json j = p.toJson();
        for (auto& [k, v] : op.members()) if (k != "op") j["settings"][k] = v;
        Project q2 = p;
        if (!q2.fromJson(j, err)) return false;
        p.settings = q2.settings;
        msg = "settings updated";
        return true;
    }
    if (kind == "close_gaps") {
        if (!closeGaps(p, op.get("track", ""), err)) return false;
        msg = "gaps closed";
        return true;
    }
    err = "unknown op '" + kind + "' (add,text,color,set,split,delete,move,cut,track,track_set,settings,close_gaps)";
    return false;
}

bool apply(Project& p, const Json& arr, std::vector<std::string>& log, std::string& err) {
    const Json* list = &arr;
    if (arr.isObj() && arr["ops"].isArr()) list = &arr["ops"];
    if (!list->isArr()) { err = "ops must be a JSON array (or {\"ops\": [...]})"; return false; }
    Project work = p;
    for (size_t i = 0; i < list->size(); i++) {
        std::string msg;
        if (!applyOne(work, (*list)[i], msg, err)) { err = "op #" + std::to_string(i + 1) + ": " + err; return false; }
        log.push_back(msg);
    }
    std::string path = p.path, dir = p.dir;
    p = std::move(work);
    p.path = path; p.dir = dir;
    return true;
}

}  // namespace ops
}  // namespace ve
