#include "beats.hpp"
#include "project.hpp"
#include "media.hpp"
#include "util.hpp"
#include <windows.h>
#include <complex>
#include <mutex>
#include <map>
#include <cmath>
#include <algorithm>

namespace ve {

static std::mutex gMx;
static std::map<std::string, std::pair<int64_t, std::shared_ptr<const BeatInfo>>> gCache;

static std::string diskKey(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    GetFileAttributesExW(widen(path).c_str(), GetFileExInfoStandard, &d);
    char b[160];
    snprintf(b, sizeof b, "|%lu|%lu|%lu|%lu|b3", d.nFileSizeHigh, d.nFileSizeLow, d.ftLastWriteTime.dwHighDateTime, d.ftLastWriteTime.dwLowDateTime);
    char h[24];
    snprintf(h, sizeof h, "%016llx", (unsigned long long)hash64(absPath(path) + b));
    return h;
}
static std::string diskFile(const std::string& path) {
    std::string dir = appDataDir() + "\\beats";
    CreateDirectoryW(widen(dir).c_str(), nullptr);
    return dir + "\\" + diskKey(path) + ".json";
}

std::shared_ptr<const BeatInfo> cachedBeats(const std::string& path) {
    // called per clip on every timeline repaint: answer from memory (also "not analysed") for 2 s
    static std::map<std::string, double> checkedAt;
    double now = nowSec();
    {
        std::lock_guard<std::mutex> lk(gMx);
        auto c = checkedAt.find(path);
        if (c != checkedAt.end() && now - c->second < 2.0) {
            auto it = gCache.find(path);
            return it != gCache.end() ? it->second.second : nullptr;
        }
        checkedAt[path] = now;
    }
    int64_t mt = fileMTime(path);
    if (!mt) return nullptr;
    {
        std::lock_guard<std::mutex> lk(gMx);
        auto it = gCache.find(path);
        if (it != gCache.end() && it->second.first == mt) return it->second.second;
    }
    // disk cache
    std::string s; Json j;
    if (!readFile(diskFile(path), s) || !Json::parse(s, j)) {
        std::lock_guard<std::mutex> lk(gMx);
        gCache.erase(path);  // nothing analysed (yet)
        return nullptr;
    }
    auto bi = std::make_shared<BeatInfo>();
    bi->bpm = j.get("bpm", 0.0);
    for (auto& v : j["beats"].items()) { bi->t.push_back(v[(size_t)0].num()); bi->strength.push_back((float)v[(size_t)1].num(1)); }
    std::lock_guard<std::mutex> lk(gMx);
    gCache[path] = {mt, bi};
    return bi;
}

using cpx = std::complex<float>;
static void fft(std::vector<cpx>& a) {
    int n = (int)a.size();
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (int len = 2; len <= n; len <<= 1) {
        float ang = -2 * 3.14159265358979f / len;
        cpx wl(std::cos(ang), std::sin(ang));
        for (int i = 0; i < n; i += len) {
            cpx w(1);
            for (int k = 0; k < len / 2; k++) {
                cpx u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v; a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

bool analyzeBeats(const std::string& path, std::shared_ptr<const BeatInfo>& out, const std::function<bool(double)>& progress, std::string& err) {
    if (auto c = cachedBeats(path)) { out = c; return true; }
    mediaInit();
    MediaInfo mi = probeMedia(path);
    if (!mi.ok || !mi.hasAudio) { err = "в файле нет звука"; return false; }
    AudioDecoder dec;
    if (!dec.open(path)) { err = "не удалось открыть звук"; return false; }
    const int SR = 11025, HOP = 128, WIN = 1024;
    const double hopSec = (double)HOP / SR;
    double dur = std::min(mi.duration, 20 * 60.0);
    int64_t total = (int64_t)(dur * SR);
    // 1) mono signal at 11 kHz (enough for kicks/snares; small and fast)
    std::vector<float> mono((size_t)std::max<int64_t>(total, 0));
    std::vector<float> buf(SR * 2);
    for (int64_t i = 0; i < total; i += SR) {
        int n = (int)std::min<int64_t>(SR, total - i);
        dec.read((double)i / SR, 1.0 / SR, buf.data(), n);
        for (int k = 0; k < n; k++) mono[(size_t)(i + k)] = 0.5f * (buf[2 * k] + buf[2 * k + 1]);
        if (progress && !progress(0.4 * i / std::max<int64_t>(1, total))) { err = "cancelled"; return false; }
    }
    int frames = total > WIN ? (int)((total - WIN) / HOP) : 0;
    if (frames < 32) { err = "звук слишком короткий для поиска ритма"; return false; }
    // 2) onset strength: positive log-spectral flux, 30 Hz .. 5 kHz
    std::vector<float> win(WIN), prev(WIN / 2 + 1, 0.f), on((size_t)frames, 0.f), lowOn((size_t)frames, 0.f);
    for (int i = 0; i < WIN; i++) win[i] = 0.5f - 0.5f * std::cos(2 * 3.14159265f * i / (WIN - 1));
    int b0 = std::max(1, 30 * WIN / SR), b1 = std::min(WIN / 2, 5000 * WIN / SR), bLow = std::max(b0 + 1, 220 * WIN / SR);
    std::vector<cpx> X(WIN);
    for (int f = 0; f < frames; f++) {
        const float* s = mono.data() + (size_t)f * HOP;
        for (int i = 0; i < WIN; i++) X[i] = cpx(s[i] * win[i], 0);
        fft(X);
        float flux = 0, low = 0;
        for (int b = b0; b <= b1; b++) {
            float m = std::log1p(100.f * std::abs(X[b]));
            if (f > 0) { float d = std::max(0.f, m - prev[b]); flux += d; if (b < bLow) low += d; }
            prev[b] = m;
        }
        // kicks/bass mark the beats, hats the off-beats: weight the low band (it has few bins)
        on[f] = flux + low * 6.f;
        lowOn[f] = low;
        if (progress && (f % 2000) == 0 && !progress(0.4 + 0.45 * f / frames)) { err = "cancelled"; return false; }
    }
    mono.clear(); mono.shrink_to_fit();
    // remove the slowly varying part (local mean over ~0.4 s), keep peaks, normalise to unit std
    {
        int r = (int)(0.2 / hopSec);
        std::vector<double> pre(frames + 1, 0);
        for (int f = 0; f < frames; f++) pre[f + 1] = pre[f] + on[f];
        std::vector<float> o2(frames);
        for (int f = 0; f < frames; f++) {
            int a = std::max(0, f - r), b = std::min(frames, f + r + 1);
            o2[f] = std::max(0.f, on[f] - (float)((pre[b] - pre[a]) / (b - a)));
        }
        double m = 0, v = 0;
        for (float x : o2) m += x;
        m /= frames;
        for (float x : o2) v += (x - m) * (x - m);
        float sd = (float)std::sqrt(v / frames) + 1e-6f;
        for (int f = 0; f < frames; f++) on[f] = o2[f] / sd;
    }
    // 3) tempo: autocorrelation weighted towards ~120 BPM (log-gaussian), 60..200 BPM
    int lagMin = (int)std::floor(60.0 / 200 / hopSec), lagMax = (int)std::ceil(60.0 / 60 / hopSec);
    // compressed envelope for tempo: alternating weak/strong beats (kick / kick+snare) must not make the
    // double period look stronger than the beat itself
    std::vector<float> oc(frames);
    double ocm = 0;
    for (int f = 0; f < frames; f++) { oc[f] = std::sqrt(on[f]); ocm += oc[f]; }
    ocm /= frames;
    for (auto& v : oc) v = (float)(v - ocm);
    std::vector<double> ac(lagMax + 2, 0);
    for (int lag = 1; lag <= lagMax + 1; lag++) {
        double s = 0;
        for (int f = lag; f < frames; f++) s += (double)oc[f] * oc[f - lag];
        ac[lag] = s / (frames - lag);
    }
    // harmonic sum: the true period also correlates at 2x and 3x; a mild prior around 120 BPM breaks ties
    auto acAt = [&](double L) {  // max of the autocorrelation near lag L (it may fall between frames)
        int a = (int)std::floor(L), b = a + 1;
        double v = 0;
        for (int q = a - 1; q <= b + 1; q++) {
            if (q < 1) continue;
            if (q >= (int)ac.size()) {  // beyond the precomputed range
                double s = 0;
                if (q >= frames) continue;
                for (int f = q; f < frames; f++) s += (double)oc[f] * oc[f - q];
                v = std::max(v, s / (frames - q));
            } else v = std::max(v, ac[q]);
        }
        return v;
    };
    double best = -1; int bl = lagMin;
    for (int lag = lagMin; lag <= lagMax; lag++) {
        double per = lag * hopSec, z = std::log2(per / 0.5) / 1.4;
        double sc = (ac[lag] + 0.5 * acAt(2.0 * lag) + 0.33 * acAt(3.0 * lag)) * std::exp(-0.5 * z * z);
        if (sc > best) { best = sc; bl = lag; }
    }
    if (getenv("VEDIT_DEBUG_BEATS")) fprintf(stderr, "[beats] harmonic best lag %d (%.1f BPM)\n", bl, 60.0 / (bl * hopSec));
    // strong periodicity at half the period means that IS the beat (we locked onto bars of two)
    // (judged on the low band only: off-beat hats/claps must not double the tempo, kicks on every half do)
    double rm = 0;
    for (int f = 0; f < frames; f++) rm += lowOn[f];
    rm /= frames;
    auto acRaw = [&](double L) {
        double v = 0;
        for (int q = (int)std::floor(L) - 1; q <= (int)std::floor(L) + 2; q++) {
            if (q < 1 || q >= frames) continue;
            double s = 0;
            for (int f = q; f < frames; f++) s += (lowOn[f] - rm) * (lowOn[f - q] - rm);
            v = std::max(v, s / (frames - q));
        }
        return v;
    };
    for (int k = 0; k < 2; k++) {
        double half = bl / 2.0;
        if (half * hopSec < 60.0 / 200 || half < 2) break;
        if (getenv("VEDIT_DEBUG_BEATS")) fprintf(stderr, "[beats] half %.1f: raw %.3f vs %.3f\n", half, acRaw(half), acRaw(bl));
        if (acRaw(half) > 0.5 * acRaw(bl)) bl = (int)std::round(half); else break;
    }
    double P = bl;
    if (bl > lagMin && bl < lagMax) {  // parabolic refinement
        double l = ac[bl - 1], c = ac[bl], r = ac[bl + 1], den = l - 2 * c + r;
        if (std::fabs(den) > 1e-12) P = bl + 0.5 * (l - r) / den;
    }
    if (progress && !progress(0.9)) { err = "cancelled"; return false; }
    // 4) beat tracking by dynamic programming: each beat = its onset + best previous beat ~P frames earlier
    const double tight = 80;
    std::vector<double> score(frames);
    std::vector<int> from(frames, -1);
    int pmin = (int)std::round(P * 0.5), pmax = (int)std::round(P * 2);
    for (int f = 0; f < frames; f++) {
        double bestPrev = 0; int arg = -1;
        for (int q = f - pmax; q <= f - pmin; q++) {
            if (q < 0) continue;
            double lg = std::log((f - q) / P);
            double s = score[q] - tight * lg * lg;
            if (arg < 0 || s > bestPrev) { bestPrev = s; arg = q; }
        }
        score[f] = on[f] + (arg >= 0 ? std::max(0.0, bestPrev) : 0);
        from[f] = arg >= 0 && bestPrev > 0 ? arg : -1;
    }
    int end = frames - 1;
    {   // start the backtrack from the best-scoring frame within the last period
        double bs = -1e18;
        for (int f = std::max(0, frames - (int)std::ceil(P)); f < frames; f++) if (score[f] > bs) { bs = score[f]; end = f; }
    }
    std::vector<int> bf;
    for (int f = end; f >= 0; f = from[f]) { bf.push_back(f); if (from[f] < 0) break; }
    std::reverse(bf.begin(), bf.end());
    // extend the grid backwards to the start if the chain stopped early (quiet intro)
    while (!bf.empty() && bf.front() - P > 0) bf.insert(bf.begin(), (int)std::round(bf.front() - P));
    auto bi = std::make_shared<BeatInfo>();
    bi->bpm = 60.0 / (P * hopSec);
    float mx = 1e-6f;
    for (int f : bf) mx = std::max(mx, on[std::clamp(f, 0, frames - 1)]);
    for (int f : bf) {
            bi->t.push_back(std::max(0.0, (f * (double)HOP + WIN * 0.7) / SR));  // measured: attack ~0.7 window after the frame start
        bi->strength.push_back(std::clamp(on[std::clamp(f, 0, frames - 1)] / mx, 0.f, 1.f));
    }
    // store
    Json j = Json::object();
    j["bpm"] = std::round(bi->bpm * 100) / 100;
    Json arr = Json::array();
    for (size_t i = 0; i < bi->t.size(); i++) { Json e = Json::array(); e.push(std::round(bi->t[i] * 1000) / 1000); e.push(std::round(bi->strength[i] * 100) / 100); arr.push(e); }
    j["beats"] = arr;
    writeFileAtomic(diskFile(path), j.dump(0));
    {
        std::lock_guard<std::mutex> lk(gMx);
        gCache[path] = {fileMTime(path), bi};
    }
    out = bi;
    if (progress) progress(1);
    return true;
}

std::vector<std::string> beatSources(const Project& p) {
    std::vector<std::string> v;
    for (auto& t : p.tracks) if (t.audio && !t.muted) for (auto& c : t.clips)
        if (!c.src.empty() && !c.mute && std::find(v.begin(), v.end(), p.mediaPath(c)) == v.end()) v.push_back(p.mediaPath(c));
    if (v.empty())
        for (auto& t : p.tracks) if (!t.audio) for (auto& c : t.clips)
            if (c.type == ClipType::Video && !c.mute && probeMedia(p.mediaPath(c)).hasAudio && std::find(v.begin(), v.end(), p.mediaPath(c)) == v.end()) v.push_back(p.mediaPath(c));
    return v;
}
bool projectUsesBeats(const Project& p) {
    for (auto& t : p.tracks) for (auto& c : t.clips) if (c.type == ClipType::Effect && c.beatSync) return true;
    return false;
}
std::vector<std::string> missingBeats(const Project& p) {
    std::vector<std::string> v;
    if (!projectUsesBeats(p)) return v;
    for (auto& s : beatSources(p)) if (!cachedBeats(s)) v.push_back(s);
    return v;
}
void ensureBeats(const Project& p) {
    for (auto& s : missingBeats(p)) {
        std::shared_ptr<const BeatInfo> b; std::string e;
        analyzeBeats(s, b, nullptr, e);
    }
}

}  // namespace ve
