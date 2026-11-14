// Object tracking: VitTrack (ONNX, loaded at runtime) + motion model, occlusion-aware re-acquisition,
// global re-detection, bidirectional tracking between user anchors with confidence fusion, smoothing.
#pragma once
#include "project.hpp"
#include <functional>

namespace ve {

bool trackerAvailable(std::string* err = nullptr);
std::string modelDir();  // <exe>/tracker: onnxruntime.dll and the ONNX models
bool downloadFile(const std::string& url, const std::string& dst, std::function<bool(double)> fn, std::string& err);
// Downloads onnxruntime.dll (from the official release zip) and the VitTrack model into <exe>/tracker.
bool installTracker(const std::function<bool(double, const std::string&)>& progress, std::string& err);

// Track an object in a media file between source times [t0, t1]. Anchors are user selections (source time +
// normalised box in the source frame). Produces one point per source frame.
bool trackObject(const std::string& mediaPath, const std::vector<TrackAnchor>& anchors, double t0, double t1,
                 std::vector<TrackPoint>& out, const std::function<bool(double, const std::string&)>& progress, std::string& err);

// Convenience: (re)compute an ObjTrack in a project from its anchors over its clip's source range.
bool runProjectTrack(Project& p, const std::string& trackId, const std::function<bool(double, const std::string&)>& progress, std::string& err);

}  // namespace ve
