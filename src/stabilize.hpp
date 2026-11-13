// Video stabilisation analysis: global camera translation per frame via phase correlation.
#pragma once
#include "project.hpp"
#include <functional>
#include <array>

namespace ve {

// Measures cumulative camera motion over source range [t0, t1]. out: [source t, x, y] where x,y are the
// cumulative content displacement normalised to frame width/height. The project applies a smoothed
// correction (Clip::stabStrength) at render time.
bool analyzeShake(const std::string& media, double t0, double t1, std::vector<std::array<float, 3>>& out,
                  const std::function<bool(double, const std::string&)>& progress, std::string& err);

}  // namespace ve
