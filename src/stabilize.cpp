#include "stabilize.hpp"
#include "media.hpp"
#include <complex>
#include <cmath>
#include <algorithm>

namespace ve {

using cpx = std::complex<float>;

static void fft1(cpx* a, int n, bool inv) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (int len = 2; len <= n; len <<= 1) {
        float ang = 2 * 3.14159265358979f / len * (inv ? 1 : -1);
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
    if (inv) for (int i = 0; i < n; i++) a[i] /= (float)n;
}
static void fft2(std::vector<cpx>& m, int N, bool inv) {
    std::vector<cpx> col(N);
    for (int y = 0; y < N; y++) fft1(&m[(size_t)y * N], N, inv);
    for (int x = 0; x < N; x++) {
        for (int y = 0; y < N; y++) col[y] = m[(size_t)y * N + x];
        fft1(col.data(), N, inv);
        for (int y = 0; y < N; y++) m[(size_t)y * N + x] = col[y];
    }
}

bool analyzeShake(const std::string& media, double t0, double t1, std::vector<std::array<float, 3>>& out,
                  const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    mediaInit();
    MediaInfo mi = probeMedia(media);
    if (!mi.ok || !mi.hasVideo || mi.isImage) { err = "стабилизация работает только для видео"; return false; }
    const int N = 256;
    VideoDecoder dec;
    if (!dec.open(media, 640, 640, 0)) { err = "не удалось открыть видео"; return false; }
    double fps = mi.fps > 1 ? mi.fps : 30;
    t1 = std::min(t1, mi.duration);
    int n = std::max(2, (int)std::floor((t1 - t0) * fps));
    // Hann window over the analysed area
    std::vector<float> win((size_t)N * N);
    for (int y = 0; y < N; y++) for (int x = 0; x < N; x++)
        win[(size_t)y * N + x] = (0.5f - 0.5f * std::cos(2 * 3.14159265f * x / (N - 1))) * (0.5f - 0.5f * std::cos(2 * 3.14159265f * y / (N - 1)));
    std::vector<cpx> prevF, cur((size_t)N * N);
    double cx = 0, cy = 0;
    int fw = 0, fh = 0;
    out.clear();
    for (int i = 0; i < n; i++) {
        double t = t0 + (i + 0.5) / fps;
        const Frame* f = dec.frameAt(t);
        if (!f) break;
        fw = f->w; fh = f->h;
        // grayscale, centred N x N crop/stretch of the frame
        for (int y = 0; y < N; y++) {
            float fy = std::clamp((y + 0.5f) * fh / N - 0.5f, 0.f, (float)fh - 1.001f);
            int y0 = (int)fy; float ay = fy - y0;
            for (int x = 0; x < N; x++) {
                float fx = std::clamp((x + 0.5f) * fw / N - 0.5f, 0.f, (float)fw - 1.001f);
                int x0 = (int)fx; float ax = fx - x0;
                auto lum = [&](int xx, int yy) { uint32_t p = f->px[(size_t)yy * fw + xx]; return 0.299f * ((p >> 16) & 255) + 0.587f * ((p >> 8) & 255) + 0.114f * (p & 255); };
                float g = lum(x0, y0) * (1 - ax) * (1 - ay) + lum(x0 + 1, y0) * ax * (1 - ay) + lum(x0, y0 + 1) * (1 - ax) * ay + lum(x0 + 1, y0 + 1) * ax * ay;
                cur[(size_t)y * N + x] = cpx(g * win[(size_t)y * N + x], 0);
            }
        }
        fft2(cur, N, false);
        if (!prevF.empty()) {
            std::vector<cpx> R((size_t)N * N);
            for (size_t k = 0; k < R.size(); k++) {
                cpx v = cur[k] * std::conj(prevF[k]);
                float m = std::abs(v);
                R[k] = m > 1e-6f ? v / m : cpx(0);
            }
            fft2(R, N, true);
            int bi = 0; float bv = -1;
            for (size_t k = 0; k < R.size(); k++) if (R[k].real() > bv) { bv = R[k].real(); bi = (int)k; }
            int px = bi % N, py = bi / N;
            auto at = [&](int x, int y) { return R[(size_t)((y + N) % N) * N + (x + N) % N].real(); };
            // sub-pixel refinement (parabola)
            float l = at(px - 1, py), r = at(px + 1, py), u = at(px, py - 1), d = at(px, py + 1), c = at(px, py);
            float sx = px + (l - r) / (2 * (l - 2 * c + r) - 1e-9f);
            float sy = py + (u - d) / (2 * (u - 2 * c + d) - 1e-9f);
            if (sx > N / 2) sx -= N;
            if (sy > N / 2) sy -= N;
            cx += sx / N; cy += sy / N;  // cumulative content displacement (fraction of frame)
        }
        prevF.swap(cur);
        cur.assign((size_t)N * N, cpx(0));
        out.push_back({(float)(t0 + i / fps), (float)cx, (float)cy});  // frame START time: rendering at frame times hits samples exactly
        if (progress && (i % 5) == 0 && !progress((double)i / n, "Анализ дрожания камеры")) { err = "cancelled"; return false; }
    }
    if (progress) progress(1, "Готово");
    return out.size() > 2;
}

}  // namespace ve
