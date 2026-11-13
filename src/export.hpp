// Export (compositor -> ffmpeg encoder pipe) and editing operations shared by GUI and CLI.
#pragma once
#include "project.hpp"
#include "compositor.hpp"
#include <functional>

namespace ve {

struct ExportOptions {
    std::string out;
    int width = 0, height = 0;   // 0 = project size
    double from = 0, to = -1;    // range (to<0 = end)
    int crf = 20;
    std::string preset = "medium";
    std::string encoder;         // explicit ffmpeg encoder; empty = chosen from codec + hw
    std::string codec;           // h264 (default) | hevc | av1 | prores | vp9 (webm default)
    std::string hw = "auto";     // auto: GPU encoder (NVENC/QSV/AMF) when it works, else CPU | gpu | cpu
    bool transparent = false;    // alpha channel: .mov -> ProRes 4444, .webm -> VP9 with alpha
    std::string audioBitrate = "192k";
    std::string soloClip;        // export only this clip's sound over the clip's range (audio formats)
    mutable std::string usedEncoder;  // out: encoder that produced the file ("" for audio-only), also after a GPU->CPU retry
};
// Encoder that exportProject would use for these options (may run a quick hardware test once).
std::string resolveEncoder(const ExportOptions& o, std::string& err);
// progress(0..1) returns false to cancel
bool exportProject(const Project& p, const ExportOptions& o, const std::function<bool(double)>& progress, std::string& err);
bool renderStill(const Project& p, double t, int w, int h, Frame& out);
// Contact sheet: grid of frames, for AI visual review.
bool renderContactSheet(const Project& p, const std::vector<double>& times, int cols, int thumbW, Frame& out);

// ---------- editing operations (all times in seconds) ----------
namespace ops {
// Loudness normalisation: sets gain_db so the clip's source audio reaches `target` LUFS (EBU R128).
// id "all" = every clip with audio. msg lists the measured values.
bool normalizeLoudness(Project& p, const std::string& id, double target, std::string& msg, std::string& err);
std::string addMedia(Project& p, const std::string& path, const std::string& trackId, double start, double in, double duration, std::string& err);
std::string addText(Project& p, const std::string& text, const std::string& trackId, double start, double duration, std::string& err);
bool split(Project& p, const std::string& id, double t, std::string* newId, std::string& err);
bool remove(Project& p, const std::string& id, bool ripple, std::string& err);
bool move(Project& p, const std::string& id, double start, const std::string& trackId, std::string& err);
bool rippleCut(Project& p, double from, double to, std::string& err);        // remove range on all tracks
bool patch(Project& p, const std::string& id, const Json& fields, std::string& err);  // merge JSON fields into a clip
bool closeGaps(Project& p, const std::string& trackId, std::string& err);
// Insert a freeze frame of `dur` seconds at timeline time t inside a video clip (later clips on the track shift right).
bool freezeFrame(Project& p, const std::string& id, double t, double dur, std::string* newId, std::string& err);
// Move a video clip's sound to its own audio clip (the video clip is muted).
bool detachAudio(Project& p, const std::string& id, std::string* newId, std::string& err);
// Speed-ramp presets: montage, hero, bullet, jump, flash_in, flash_out (keyframes over the clip).
bool speedPreset(Project& p, const std::string& id, const std::string& preset, std::string& err);
// Batch: array of {"op": ..., ...}. All-or-nothing. log receives one line per op.
bool apply(Project& p, const Json& opsArray, std::vector<std::string>& log, std::string& err);
}

}  // namespace ve
