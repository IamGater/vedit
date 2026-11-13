// Beat tracking for music: onset envelope (spectral flux) -> tempo (autocorrelation) -> beat grid
// (dynamic programming, Ellis 2007). Results are cached per file (memory + %LOCALAPPDATA%\VEdit\beats).
#pragma once
#include <string>
#include <vector>
#include <memory>
#include <functional>

namespace ve {

struct Project;

struct BeatInfo {
    double bpm = 0;
    std::vector<double> t;         // beat times, seconds in the SOURCE file
    std::vector<float> strength;   // 0..1 accent of each beat (onset strength)
};

// Cached result only (no analysis); nullptr if the file hasn't been analysed yet.
std::shared_ptr<const BeatInfo> cachedBeats(const std::string& path);
// Analyse (or load from the disk cache) and remember. progress(0..1) may cancel.
bool analyzeBeats(const std::string& path, std::shared_ptr<const BeatInfo>& out,
                  const std::function<bool(double)>& progress, std::string& err);

// Media whose beats drive beat-synced effects: audio-track clips; if there are none, video clips with sound.
std::vector<std::string> beatSources(const Project& p);
bool projectUsesBeats(const Project& p);
// Sources of a beat-synced project that have no cached analysis yet.
std::vector<std::string> missingBeats(const Project& p);
// Analyse whatever is missing (blocking; used before export / CLI renders).
void ensureBeats(const Project& p);

}  // namespace ve
