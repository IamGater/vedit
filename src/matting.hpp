// Person / character cut-out: RobustVideoMatting (ResNet-50, ONNX, ~100 MB, downloaded on demand) computes an
// alpha matte per source frame. The analysis is cached per media file (%LOCALAPPDATA%\VEdit\cache\*.matte);
// clips with "cutout": true are drawn through it, e.g. a copy of the video above a sticker, so the character
// walks in front of the sticker.
#pragma once
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <cstdint>

namespace ve {

bool mattingAvailable(std::string* err = nullptr);
// Downloads ONNX Runtime (if missing) and the matting model into <exe>\tracker.
bool installMatting(const std::function<bool(double, const std::string&)>& progress, std::string& err);

// Analyse source range [t0, t1] of a video; merges into the cached matte of that file.
bool analyzeMatte(const std::string& media, double t0, double t1,
                  const std::function<bool(double, const std::string&)>& progress, std::string& err);

// Cached matte of a media file (compressed frames, a few KB each). Immutable once loaded; shared.
struct MatteIndex {
    int w = 0, h = 0;
    double fps = 30;
    struct Fr { double t; uint32_t off, size; };
    std::vector<Fr> frames;  // sorted by t
    std::string data;        // RLE-compressed alpha frames
    // decode the frame nearest to source time t (false if that time was not analysed)
    bool frameAt(double t, std::vector<uint8_t>& out) const;
    int indexAt(double t) const;
    double coverage(double t0, double t1) const;  // fraction of [t0, t1] that is analysed
};
std::shared_ptr<const MatteIndex> loadMatte(const std::string& media);  // nullptr if none; reloads when updated

}  // namespace ve
