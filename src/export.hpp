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
    std::string encoder;         // default libx264 (mp4/mov/mkv) or libvpx-vp9 (webm)
    std::string audioBitrate = "192k";
};
// progress(0..1) returns false to cancel
bool exportProject(const Project& p, const ExportOptions& o, const std::function<bool(double)>& progress, std::string& err);
bool renderStill(const Project& p, double t, int w, int h, Frame& out);
// Contact sheet: grid of frames, for AI visual review.
bool renderContactSheet(const Project& p, const std::vector<double>& times, int cols, int thumbW, Frame& out);

// ---------- editing operations (all times in seconds) ----------
namespace ops {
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
