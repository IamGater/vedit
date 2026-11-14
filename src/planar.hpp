// "Stick to the floor": planar tracking of a quad in a video (corner pin follows the camera), and the
// occluder helper (a cut-out copy of the video above a sticker so the character walks in front of it).
#pragma once
#include "project.hpp"
#include <functional>
#include <array>

namespace ve {

using Progress = std::function<bool(double, const std::string&)>;

// Track a planar region (4 corners, normalised SOURCE coordinates at source time tAnchor) over [t0, t1].
// Shi-Tomasi features + pyramidal Lucas-Kanade (forward-backward checked) + RANSAC homography per frame.
// Features on the cut-out person (if the media has a matte) are ignored. out: [source t, 8 corner values].
bool trackPlane(const std::string& media, double tAnchor, const double corners[8], double t0, double t1,
                std::vector<std::array<double, 9>>& out, const Progress& progress, std::string& err);

// Source range [s0, s1] a cut-out clip shows (through its linked original when it has one).
bool cutoutSourceRange(const Project& p, const Clip& c, double& s0, double& s1, std::string* media = nullptr);

// The video clip shown under clip `over` at timeline time t (topmost lower visual track), or nullptr.
const Clip* videoUnder(const Project& p, const Clip& over, double t);

// Corner-pinned clip `pinId` follows the floor of `videoId` (empty = the video under it): corners at timeline
// time `at` are tracked over the overlap of both clips and written as pin keys.
bool pinFollowVideo(Project& p, const std::string& pinId, const std::string& videoId, double at, const Progress& progress, std::string& err);

// Put a muted cut-out copy of the video under `overId` on a new track right above it (over the overlap of
// both clips). Returns the copy's id. The copy still needs `analyzeMatte` for its source range.
bool makeOccluder(Project& p, const std::string& overId, const std::string& videoId, std::string& newId, std::string& err);

}  // namespace ve
