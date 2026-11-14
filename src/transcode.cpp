#include "transcode.hpp"
#include "media.hpp"
#include "util.hpp"
#include <windows.h>
#include <mutex>
#include <map>
#include <cmath>
#include <algorithm>

namespace ve {

static std::string q(const std::string& s) { return "\"" + s + "\""; }

// Runs ffmpeg with -progress on stdout; duration comes from the banner ("Duration: 00:01:02.50").
static bool runFF(const std::string& args, const std::string& out, const std::string& stage, const TranscodeProgress& progress, std::string& err) {
    std::string ff = findTool("ffmpeg");
    if (ff.empty()) { err = "ffmpeg.exe is required (next to vedit.exe or in PATH)"; return false; }
    std::string tmp = out + ".part.mp4";
    DeleteFileW(widen(tmp).c_str());
    std::string cmd = q(ff) + " -y -hide_banner -nostats -progress pipe:1 " + args + " " + q(tmp);
    double dur = 0;
    std::string tail;
    bool cancelled = false;
    int rc = runStreaming(cmd, [&](const std::string& line) {
        size_t p = line.find("Duration: ");
        if (p != std::string::npos && dur <= 0) {
            int h = 0, m = 0; double s = 0;
            if (sscanf(line.c_str() + p + 10, "%d:%d:%lf", &h, &m, &s) == 3) dur = h * 3600 + m * 60 + s;
        }
        if (line.rfind("out_time_us=", 0) == 0 && dur > 0 && progress) {
            double t = atof(line.c_str() + 12) / 1e6;
            if (!progress(std::clamp(t / dur, 0.0, 0.999), stage)) { cancelled = true; return false; }
        }
        if (line.find('=') == std::string::npos || line.find("rror") != std::string::npos) { tail += line + "\n"; if (tail.size() > 1500) tail.erase(0, tail.size() - 1500); }
        return true;
    });
    if (cancelled) { DeleteFileW(widen(tmp).c_str()); err = "cancelled"; return false; }
    if (rc != 0 || !fileExists(tmp)) { DeleteFileW(widen(tmp).c_str()); err = "ffmpeg could not re-encode the file:\n" + tail; return false; }
    if (!MoveFileExW(widen(tmp).c_str(), widen(out).c_str(), MOVEFILE_REPLACE_EXISTING)) { err = "could not write " + out; return false; }
    if (progress) progress(1, stage);
    return true;
}

bool makeCompat(const std::string& src, const TranscodeProgress& progress, std::string& err) {
    if (!needsCompat(src)) return true;
    std::string enc = hwEncoder("h264");
    std::string v = enc.empty() ? "-c:v libx264 -preset fast -crf 16" : "-c:v " + enc + (enc.find("nvenc") != std::string::npos ? " -preset p5 -rc vbr -cq 17 -b:v 0" : " -global_quality 18");
    std::string args = "-i " + q(src) + " -map 0:v:0? -map 0:a:0? " + v + " -pix_fmt yuv420p -fps_mode passthrough -c:a aac -b:a 256k -movflags +faststart";
    bool ok = runFF(args, compatPath(src), "Converting " + fileName(src), progress, err);
    if (!ok && !enc.empty() && err != "cancelled") {  // hardware encoder refused this input: CPU
        args = "-i " + q(src) + " -map 0:v:0? -map 0:a:0? -c:v libx264 -preset fast -crf 16 -pix_fmt yuv420p -fps_mode passthrough -c:a aac -b:a 256k -movflags +faststart";
        ok = runFF(args, compatPath(src), "Converting " + fileName(src), progress, err);
    }
    if (ok && probeMedia(src).ok == false) { err = "the file is still unreadable after conversion"; return false; }
    return ok;
}

bool wantsProxy(const std::string& src) {
    MediaInfo mi = probeMedia(src);
    if (!mi.ok || !mi.hasVideo || mi.isImage) return false;
    if ((int64_t)mi.width * mi.height <= 1920LL * 1088) return false;
    return !fileExists(proxyPath(src));
}

bool makeProxy(const std::string& src, const TranscodeProgress& progress, std::string& err) {
    if (fileExists(proxyPath(src))) return true;
    const std::string& in = src;  // ffmpeg reads every format directly
    // all-I-ish short GOP, no B-frames: instant seeking while scrubbing; passthrough keeps the timing identical
    std::string args = "-hwaccel auto -i " + q(in) + " -map 0:v:0 -an -vf \"scale=w='min(1280,iw)':h='min(1280,ih)':force_original_aspect_ratio=decrease:force_divisible_by=2\""
                       " -c:v libx264 -preset veryfast -tune fastdecode -crf 23 -g 10 -bf 0 -pix_fmt yuv420p -fps_mode passthrough";
    return runFF(args, proxyPath(src), "Proxy " + fileName(src), progress, err);
}

bool prepareMedia(const std::string& src, bool proxies, const TranscodeProgress& progress, std::string& err) {
    if (needsCompat(src) && !makeCompat(src, progress, err)) return false;
    if (proxies && wantsProxy(src) && !makeProxy(src, progress, err)) return false;
    return true;
}

// ---------------- encoder detection ----------------
static std::mutex gEncMx;
static std::map<std::string, bool> gEnc;
static bool gEncLoaded = false;
static std::string gEncStamp;

static std::string encCacheFile() { return appDataDir() + "\\encoders.txt"; }

bool encoderWorks(const std::string& name) {
    std::string ff = findTool("ffmpeg");
    if (ff.empty()) return false;
    std::lock_guard<std::mutex> lk(gEncMx);
    if (!gEncLoaded) {
        gEncLoaded = true;
        gEncStamp = ff + "|" + std::to_string(fileMTime(ff));
        std::string s;
        if (readFile(encCacheFile(), s)) {
            size_t nl = s.find('\n');
            if (nl != std::string::npos && s.substr(0, nl) == gEncStamp) {
                size_t p = nl + 1;
                while (p < s.size()) {
                    size_t e = s.find('\n', p);
                    if (e == std::string::npos) e = s.size();
                    std::string l = s.substr(p, e - p);
                    size_t sp = l.find(' ');
                    if (sp != std::string::npos) gEnc[l.substr(0, sp)] = l.substr(sp + 1) == "1";
                    p = e + 1;
                }
            }
        }
    }
    auto it = gEnc.find(name);
    if (it != gEnc.end()) return it->second;
    // a real (tiny) encode: listing encoders isn't enough, NVENC/QSV/AMF are compiled in even without the GPU
    std::string out;
    int rc = runCapture(q(ff) + " -hide_banner -loglevel error -f lavfi -i color=c=black:s=640x360:r=30:d=0.2 -frames:v 4 -pix_fmt yuv420p -c:v " + name + " -f null -", out);
    bool ok = rc == 0;
    gEnc[name] = ok;
    std::string s = gEncStamp + "\n";
    for (auto& [k, v] : gEnc) s += k + (v ? " 1\n" : " 0\n");
    writeFileAtomic(encCacheFile(), s);
    return ok;
}

std::string hwEncoder(const std::string& codec) {
    std::string base = codec == "hevc" || codec == "h265" ? "hevc" : codec == "av1" ? "av1" : "h264";
    for (const char* sfx : {"_nvenc", "_qsv", "_amf"})
        if (encoderWorks(base + sfx)) return base + sfx;
    return {};
}

std::string encoderVendor(const std::string& n) {
    if (n.find("nvenc") != std::string::npos) return "NVIDIA NVENC";
    if (n.find("qsv") != std::string::npos) return "Intel Quick Sync";
    if (n.find("amf") != std::string::npos) return "AMD AMF";
    return "CPU";
}

}  // namespace ve
