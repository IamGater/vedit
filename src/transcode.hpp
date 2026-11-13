// ffmpeg-based helpers: compat copies of formats Media Foundation can't decode, 4K preview proxies,
// and hardware-encoder detection for export. See media.hpp for how decoders pick the cached files up.
#pragma once
#include <string>
#include <vector>
#include <functional>

namespace ve {

using TranscodeProgress = std::function<bool(double, const std::string&)>;  // return false to cancel

// Full-quality H.264/AAC copy (compatPath). No-op if not needed or already made.
bool makeCompat(const std::string& src, const TranscodeProgress& progress, std::string& err);
// True for video bigger than 1080p (by pixel count) without a proxy yet.
bool wantsProxy(const std::string& src);
// <=1280 px, short-GOP, video-only copy for smooth preview (proxyPath).
bool makeProxy(const std::string& src, const TranscodeProgress& progress, std::string& err);
// Make whatever the file needs (compat copy and/or proxy). proxies=false skips proxies.
bool prepareMedia(const std::string& src, bool proxies, const TranscodeProgress& progress, std::string& err);

// Hardware encoder for "h264" | "hevc" | "av1": first working of NVENC, Quick Sync, AMF ("" if none).
// Tested once with a tiny encode and cached (per ffmpeg build) in %LOCALAPPDATA%\VEdit\encoders.txt.
std::string hwEncoder(const std::string& codec);
// True when ffmpeg can actually encode with this encoder (same test + cache).
bool encoderWorks(const std::string& name);
// Human-readable vendor name for an encoder ("NVIDIA NVENC", "Intel Quick Sync", "AMD AMF", "CPU").
std::string encoderVendor(const std::string& name);

}  // namespace ve
