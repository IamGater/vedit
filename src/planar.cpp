// Planar tracking + occluder helper (see planar.hpp).
#include "planar.hpp"
#include "media.hpp"
#include "matting.hpp"
#include <algorithm>
#include <cmath>
#include <random>

namespace ve {

namespace {

// grey image with a small pyramid
struct Gray {
    int w = 0, h = 0;
    std::vector<float> px;
    float at(float x, float y) const {  // bilinear, clamped
        x = std::clamp(x, 0.f, (float)w - 1.001f); y = std::clamp(y, 0.f, (float)h - 1.001f);
        int x0 = (int)x, y0 = (int)y; float fx = x - x0, fy = y - y0;
        const float* p = px.data() + (size_t)y0 * w + x0;
        return (p[0] * (1 - fx) + p[1] * fx) * (1 - fy) + (p[w] * (1 - fx) + p[w + 1] * fx) * fy;
    }
};
struct Pyr { Gray L[4]; int n = 0; };

void toGray(const Frame& f, Gray& g) {
    g.w = f.w; g.h = f.h; g.px.resize((size_t)f.w * f.h);
    for (size_t i = 0; i < g.px.size(); i++) {
        uint32_t p = f.px[i];
        g.px[i] = 0.114f * (p & 255) + 0.587f * ((p >> 8) & 255) + 0.299f * ((p >> 16) & 255);
    }
}
void buildPyr(const Frame& f, Pyr& P) {
    toGray(f, P.L[0]);
    P.n = 1;
    while (P.n < 4 && P.L[P.n - 1].w >= 80 && P.L[P.n - 1].h >= 80) {
        const Gray& a = P.L[P.n - 1]; Gray& b = P.L[P.n];
        b.w = a.w / 2; b.h = a.h / 2; b.px.resize((size_t)b.w * b.h);
        for (int y = 0; y < b.h; y++) for (int x = 0; x < b.w; x++) {
            const float* r = a.px.data() + (size_t)(y * 2) * a.w + x * 2;
            b.px[(size_t)y * b.w + x] = (r[0] + r[1] + r[a.w] + r[a.w + 1]) * 0.25f;
        }
        P.n++;
    }
}

bool inQuad(const double q[8], double x, double y) {
    bool pos = false, neg = false;
    for (int i = 0; i < 4; i++) {
        int j = (i + 1) % 4;
        double c = (q[j * 2] - q[i * 2]) * (y - q[i * 2 + 1]) - (q[j * 2 + 1] - q[i * 2 + 1]) * (x - q[i * 2]);
        if (c > 0) pos = true; else if (c < 0) neg = true;
    }
    return !(pos && neg);
}

// Shi-Tomasi corners inside `allowed` (per pixel), grid non-maximum suppression
std::vector<std::pair<float, float>> detect(const Gray& g, const std::vector<uint8_t>& allowed, int maxN) {
    int w = g.w, h = g.h;
    std::vector<float> xx((size_t)w * h, 0), yy(xx.size(), 0), xy(xx.size(), 0);
    for (int y = 1; y < h - 1; y++) for (int x = 1; x < w - 1; x++) {
        size_t i = (size_t)y * w + x;
        float ix = (g.px[i + 1] - g.px[i - 1]) * 0.5f, iy = (g.px[i + w] - g.px[i - w]) * 0.5f;
        xx[i] = ix * ix; yy[i] = iy * iy; xy[i] = ix * iy;
    }
    // 7x7 box sums via integral images
    auto integ = [&](std::vector<float>& a) {
        std::vector<double> I((size_t)(w + 1) * (h + 1), 0);
        for (int y = 0; y < h; y++) { double rs = 0; for (int x = 0; x < w; x++) { rs += a[(size_t)y * w + x]; I[(size_t)(y + 1) * (w + 1) + x + 1] = I[(size_t)y * (w + 1) + x + 1] + rs; } }
        return I;
    };
    auto Ixx = integ(xx), Iyy = integ(yy), Ixy = integ(xy);
    auto box = [&](const std::vector<double>& I, int x, int y) {
        int x0 = x - 3, y0 = y - 3, x1 = x + 4, y1 = y + 4;
        return I[(size_t)y1 * (w + 1) + x1] - I[(size_t)y0 * (w + 1) + x1] - I[(size_t)y1 * (w + 1) + x0] + I[(size_t)y0 * (w + 1) + x0];
    };
    const int cell = 12;
    int gw = (w + cell - 1) / cell, gh = (h + cell - 1) / cell;
    std::vector<std::pair<float, std::pair<float, float>>> best((size_t)gw * gh, {0.f, {0.f, 0.f}});
    float mx = 0;
    for (int y = 12; y < h - 12; y++) for (int x = 12; x < w - 12; x++) {
        if (!allowed[(size_t)y * w + x]) continue;
        double a = box(Ixx, x, y), c = box(Iyy, x, y), b = box(Ixy, x, y);
        float e = (float)((a + c) / 2 - std::sqrt((a - c) * (a - c) / 4 + b * b));
        auto& B = best[(size_t)(y / cell) * gw + x / cell];
        if (e > B.first) B = {e, {(float)x, (float)y}};
        mx = std::max(mx, e);
    }
    std::sort(best.begin(), best.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::vector<std::pair<float, float>> out;
    for (auto& b : best) { if (b.first < mx * 0.01f || b.first <= 1e-3f || (int)out.size() >= maxN) break; out.push_back(b.second); }
    return out;
}

// pyramidal Lucas-Kanade from A to B; false if lost
bool lk(const Pyr& A, const Pyr& B, float x, float y, float& ox, float& oy) {
    const int R = 7;
    float dx = 0, dy = 0;
    int top = std::min(A.n, B.n) - 1;
    for (int l = top; l >= 0; l--) {
        float s = 1.f / (1 << l);
        const Gray& a = A.L[l]; const Gray& b = B.L[l];
        float px = x * s, py = y * s;
        if (l != top) { dx *= 2; dy *= 2; }
        float gxx = 0, gyy = 0, gxy = 0;
        float tg[(2 * R + 1) * (2 * R + 1)][3];
        int k = 0;
        for (int j = -R; j <= R; j++) for (int i = -R; i <= R; i++, k++) {
            float ix = (a.at(px + i + 1, py + j) - a.at(px + i - 1, py + j)) * 0.5f, iy = (a.at(px + i, py + j + 1) - a.at(px + i, py + j - 1)) * 0.5f;
            tg[k][0] = a.at(px + i, py + j); tg[k][1] = ix; tg[k][2] = iy;
            gxx += ix * ix; gyy += iy * iy; gxy += ix * iy;
        }
        float det = gxx * gyy - gxy * gxy;
        if (det < 1e-3f) return false;
        for (int it = 0; it < 12; it++) {
            float bx = 0, by = 0;
            k = 0;
            for (int j = -R; j <= R; j++) for (int i = -R; i <= R; i++, k++) {
                float d = tg[k][0] - b.at(px + i + dx, py + j + dy);
                bx += d * tg[k][1]; by += d * tg[k][2];
            }
            float ux = (gyy * bx - gxy * by) / det, uy = (gxx * by - gxy * bx) / det;
            dx += ux; dy += uy;
            if (ux * ux + uy * uy < 0.0009f) break;
        }
    }
    ox = x + dx; oy = y + dy;
    return ox >= 0 && oy >= 0 && ox < A.L[0].w && oy < A.L[0].h;
}

// homography from point pairs (least squares, normalised DLT with h33 = 1)
bool solveH(const std::vector<std::array<double, 4>>& m, double H[9]) {
    size_t n = m.size();
    if (n < 4) return false;
    double ax = 0, ay = 0, bx = 0, by = 0;
    for (auto& p : m) { ax += p[0]; ay += p[1]; bx += p[2]; by += p[3]; }
    ax /= n; ay /= n; bx /= n; by /= n;
    double sa = 0, sb = 0;
    for (auto& p : m) { sa += std::hypot(p[0] - ax, p[1] - ay); sb += std::hypot(p[2] - bx, p[3] - by); }
    sa = std::sqrt(2.0) * n / std::max(1e-9, sa); sb = std::sqrt(2.0) * n / std::max(1e-9, sb);
    double N[8][9] = {};
    for (auto& p : m) {
        double x = (p[0] - ax) * sa, y = (p[1] - ay) * sa, u = (p[2] - bx) * sb, v = (p[3] - by) * sb;
        double r1[9] = {x, y, 1, 0, 0, 0, -u * x, -u * y, u}, r2[9] = {0, 0, 0, x, y, 1, -v * x, -v * y, v};
        for (double* r : {r1, r2}) for (int i = 0; i < 8; i++) { for (int j = 0; j < 8; j++) N[i][j] += r[i] * r[j]; N[i][8] += r[i] * r[8]; }
    }
    for (int c = 0; c < 8; c++) {  // Gaussian elimination with partial pivoting
        int piv = c;
        for (int r = c + 1; r < 8; r++) if (std::fabs(N[r][c]) > std::fabs(N[piv][c])) piv = r;
        if (std::fabs(N[piv][c]) < 1e-12) return false;
        for (int j = 0; j < 9; j++) std::swap(N[c][j], N[piv][j]);
        for (int r = 0; r < 8; r++) if (r != c) { double f = N[r][c] / N[c][c]; for (int j = c; j < 9; j++) N[r][j] -= f * N[c][j]; }
    }
    double h[9];
    for (int i = 0; i < 8; i++) h[i] = N[i][8] / N[i][i];
    h[8] = 1;
    // denormalise: H = Tb^-1 * h * Ta
    double Ta[9] = {sa, 0, -sa * ax, 0, sa, -sa * ay, 0, 0, 1}, Tbi[9] = {1 / sb, 0, bx, 0, 1 / sb, by, 0, 0, 1};
    double t[9];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { t[i * 3 + j] = 0; for (int k = 0; k < 3; k++) t[i * 3 + j] += h[i * 3 + k] * Ta[k * 3 + j]; }
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { H[i * 3 + j] = 0; for (int k = 0; k < 3; k++) H[i * 3 + j] += Tbi[i * 3 + k] * t[k * 3 + j]; }
    if (std::fabs(H[8]) < 1e-12) return false;
    for (int i = 0; i < 9; i++) H[i] /= H[8];
    return true;
}
void applyH(const double H[9], double x, double y, double& ox, double& oy) {
    double w = H[6] * x + H[7] * y + H[8];
    if (std::fabs(w) < 1e-12) w = 1e-12;
    ox = (H[0] * x + H[1] * y + H[2]) / w; oy = (H[3] * x + H[4] * y + H[5]) / w;
}

// one step: corners q (pixels in A) -> corners in B. False = keep previous (too few points).
bool step(const Pyr& A, const Pyr& B, const std::vector<uint8_t>* personA, double q[8], std::mt19937& rng) {
    const Gray& g = A.L[0];
    int w = g.w, h = g.h;
    // search area: the quad grown around its centre (the floor around the sticker helps)
    double cx = (q[0] + q[2] + q[4] + q[6]) / 4, cy = (q[1] + q[3] + q[5] + q[7]) / 4, big[8];
    for (int i = 0; i < 4; i++) { big[i * 2] = cx + (q[i * 2] - cx) * 1.8; big[i * 2 + 1] = cy + (q[i * 2 + 1] - cy) * 1.8; }
    std::vector<uint8_t> allowed((size_t)w * h, 0);
    int bx0 = std::max(0, (int)std::min({big[0], big[2], big[4], big[6]})), bx1 = std::min(w, (int)std::max({big[0], big[2], big[4], big[6]}) + 1);
    int by0 = std::max(0, (int)std::min({big[1], big[3], big[5], big[7]})), by1 = std::min(h, (int)std::max({big[1], big[3], big[5], big[7]}) + 1);
    for (int y = by0; y < by1; y++) for (int x = bx0; x < bx1; x++)
        if (inQuad(big, x + 0.5, y + 0.5) && !(personA && (*personA)[(size_t)y * w + x] > 60)) allowed[(size_t)y * w + x] = 1;
    auto pts = detect(g, allowed, 400);
    std::vector<std::array<double, 4>> m;
    for (auto& p : pts) {
        float x2, y2, x3, y3;
        if (!lk(A, B, p.first, p.second, x2, y2) || !lk(B, A, x2, y2, x3, y3)) continue;
        if ((x3 - p.first) * (x3 - p.first) + (y3 - p.second) * (y3 - p.second) > 1.0f) continue;  // forward-backward check
        m.push_back({p.first, p.second, x2, y2});
    }
    if (m.size() < 6) {
        if (m.size() < 2) return false;
        // too few for a homography: median translation
        std::vector<double> dx, dy;
        for (auto& e : m) { dx.push_back(e[2] - e[0]); dy.push_back(e[3] - e[1]); }
        std::nth_element(dx.begin(), dx.begin() + dx.size() / 2, dx.end()); std::nth_element(dy.begin(), dy.begin() + dy.size() / 2, dy.end());
        for (int i = 0; i < 4; i++) { q[i * 2] += dx[dx.size() / 2]; q[i * 2 + 1] += dy[dy.size() / 2]; }
        return true;
    }
    // RANSAC
    double thr = std::max(1.5, w / 400.0);
    std::vector<int> bestIn;
    std::uniform_int_distribution<int> U(0, (int)m.size() - 1);
    for (int it = 0; it < 300; it++) {
        int id[4] = {U(rng), U(rng), U(rng), U(rng)};
        if (id[0] == id[1] || id[0] == id[2] || id[0] == id[3] || id[1] == id[2] || id[1] == id[3] || id[2] == id[3]) continue;
        std::vector<std::array<double, 4>> s4 = {m[id[0]], m[id[1]], m[id[2]], m[id[3]]};
        double H[9];
        if (!solveH(s4, H)) continue;
        std::vector<int> in;
        for (int i = 0; i < (int)m.size(); i++) {
            double ux, uy; applyH(H, m[i][0], m[i][1], ux, uy);
            if (std::hypot(ux - m[i][2], uy - m[i][3]) < thr) in.push_back(i);
        }
        if (in.size() > bestIn.size()) bestIn = in;
    }
    if (bestIn.size() < 6) return false;
    std::vector<std::array<double, 4>> inl;
    for (int i : bestIn) inl.push_back(m[i]);
    double H[9];
    if (!solveH(inl, H)) return false;
    // refine with a shrinking threshold: points moving almost like the floor (a character walking slowly) pass
    // the RANSAC threshold and would bias the fit
    for (double t2 : {thr * 0.6, thr * 0.4}) {
        std::vector<std::array<double, 4>> in2;
        for (auto& e : m) { double ux, uy; applyH(H, e[0], e[1], ux, uy); if (std::hypot(ux - e[2], uy - e[3]) < t2) in2.push_back(e); }
        double H2[9];
        if (in2.size() < 8 || !solveH(in2, H2)) break;
        std::copy(H2, H2 + 9, H);
    }
    double nq[8];
    for (int i = 0; i < 4; i++) applyH(H, q[i * 2], q[i * 2 + 1], nq[i * 2], nq[i * 2 + 1]);
    // reject explosive solutions (a corner jumping by more than a quarter of the frame in one frame)
    for (int i = 0; i < 4; i++) if (std::hypot(nq[i * 2] - q[i * 2], nq[i * 2 + 1] - q[i * 2 + 1]) > 0.25 * std::max(w, h)) return false;
    for (int i = 0; i < 8; i++) q[i] = nq[i];
    return true;
}

}  // namespace

bool trackPlane(const std::string& media, double tAnchor, const double corners[8], double t0, double t1,
                std::vector<std::array<double, 9>>& out, const Progress& progress, std::string& err) {
    mediaInit();
    MediaInfo mi = probeMedia(media);
    if (!mi.ok || !mi.hasVideo || mi.isImage) { err = "floor pinning only works with video"; return false; }
    double fps = mi.fps > 1 ? mi.fps : 30;
    t0 = std::clamp(t0, 0.0, mi.duration); t1 = std::clamp(t1, t0, mi.duration);
    tAnchor = std::clamp(tAnchor, t0, t1);
    int n = std::max(1, (int)std::ceil((t1 - t0) * fps - 1e-6));
    auto timeOf = [&](int i) { return std::min(t1, t0 + (i + 0.5) / fps); };
    int ai = std::clamp((int)std::floor((tAnchor - t0) * fps), 0, n - 1);
    VideoDecoder dec;
    if (!dec.open(media, 960, 960, 0)) { err = "could not open the video"; return false; }
    auto matte = loadMatte(media);
    std::vector<uint8_t> mbuf, person;
    auto personAt = [&](double t, int w, int h) -> const std::vector<uint8_t>* {
        if (!matte || !matte->frameAt(t, mbuf)) return nullptr;
        person.resize((size_t)w * h);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            int mx = std::min(matte->w - 1, x * matte->w / w), my = std::min(matte->h - 1, y * matte->h / h);
            person[(size_t)y * w + x] = mbuf[(size_t)my * matte->w + mx];
        }
        return &person;
    };
    std::vector<std::array<double, 9>> res(n);
    std::vector<char> filled(n, 0);
    std::mt19937 rng(12345);
    int done = 0;
    auto report = [&] { return !progress || progress((double)++done / n, "Floor pinning: frame " + std::to_string(done) + " of " + std::to_string(n)); };
    int W = 0, H = 0;
    auto put = [&](int i, const double q[8]) { filled[i] = 1; res[i][0] = timeOf(i); for (int k = 0; k < 4; k++) { res[i][1 + k * 2] = q[k * 2] / W; res[i][2 + k * 2] = q[k * 2 + 1] / H; } };
    // forward from the anchor
    Pyr A, B;
    double q0[8], q[8];
    {
        const Frame* f = dec.frameAt(timeOf(ai));
        if (!f || !f->valid()) { err = "could not read the frame"; return false; }
        W = f->w; H = f->h;
        for (int k = 0; k < 4; k++) { q0[k * 2] = corners[k * 2] * W; q0[k * 2 + 1] = corners[k * 2 + 1] * H; }
        buildPyr(*f, A);
    }
    std::copy(q0, q0 + 8, q);
    put(ai, q);
    if (!report()) { err = "cancelled"; return false; }
    for (int i = ai + 1; i < n; i++) {
        const Frame* f = dec.frameAt(timeOf(i));
        if (!f || !f->valid()) break;
        buildPyr(*f, B);
        step(A, B, personAt(timeOf(i - 1), W, H), q, rng);
        put(i, q);
        std::swap(A, B);
        if (!report()) { err = "cancelled"; return false; }
    }
    // backward in chunks (decoding is forward-only, so read a chunk, then walk it in reverse)
    std::copy(q0, q0 + 8, q);
    const int CH = 48;
    int hi = ai;  // frame `hi` is known (corners in q)
    while (hi > 0) {
        int lo = std::max(0, hi - CH);
        std::vector<Pyr> chunk(hi - lo + 1);
        for (int i = lo; i <= hi; i++) {
            const Frame* f = dec.frameAt(timeOf(i));
            if (!f || !f->valid()) { err = "could not read the frame"; return false; }
            buildPyr(*f, chunk[i - lo]);
        }
        for (int i = hi - 1; i >= lo; i--) {
            step(chunk[i + 1 - lo], chunk[i - lo], personAt(timeOf(i + 1), W, H), q, rng);
            put(i, q);
            if (!report()) { err = "cancelled"; return false; }
        }
        hi = lo;
    }
    out.clear();
    for (int i = 0; i < n; i++) if (filled[i]) out.push_back(res[i]);
    return !out.empty();
}

bool cutoutSourceRange(const Project& p, const Clip& c, double& s0, double& s1, std::string* media) {
    const Clip* o = c.cutoutOf.empty() ? nullptr : p.findClip(c.cutoutOf);
    double a = c.start, b = c.end();
    if (o && o->type == ClipType::Video) {
        a = std::max(a, o->start); b = std::min(b, o->end());
        if (b - a < 1e-3) return false;
        double x = o->sourceAt(a - o->start), y = o->sourceAt(b - o->start);
        s0 = std::min(x, y); s1 = std::max(x, y);
        if (media) *media = p.mediaPath(*o);
        return true;
    }
    s0 = std::min(c.sourceAt(0), c.sourceAt(c.duration)); s1 = std::max(c.sourceAt(0), c.sourceAt(c.duration));
    if (media) *media = p.mediaPath(c);
    return true;
}

const Clip* videoUnder(const Project& p, const Clip& over, double t) {
    int ti = -1;
    p.findClip(over.id, &ti);
    if (ti < 0) return nullptr;
    for (int k = ti - 1; k >= 0; k--) {
        const Track& tr = p.tracks[k];
        if (tr.audio || tr.hidden) continue;
        for (auto& c : tr.clips) if (c.type == ClipType::Video && !c.cutout && t >= c.start && t < c.end()) return &c;
    }
    return nullptr;
}

static const Layer* layerOf(const Timeline& tl, const std::string& id) {
    for (auto& l : tl.visual) if (l.clip->id == id) return &l;
    return nullptr;
}

bool pinFollowVideo(Project& p, const std::string& pinId, const std::string& videoId, double at, const Progress& progress, std::string& err) {
    Clip* pc = p.findClip(pinId);
    if (!pc || !pc->pin.on) { err = "first enable perspective on the clip"; return false; }
    const Clip* vc = videoId.empty() ? videoUnder(p, *pc, at) : p.findClip(videoId);
    if (!vc || vc->type != ClipType::Video) { err = "there is no video under the clip whose floor can be tracked"; return false; }
    double T0 = std::max(pc->start, vc->start), T1 = std::min(pc->end(), vc->end());
    if (T1 - T0 < 0.05) { err = "the clip and the video do not overlap in time"; return false; }
    at = std::clamp(at, T0, T1 - 1e-3);
    Timeline tl = Timeline::build(p);
    const Layer* VL = layerOf(tl, vc->id);
    if (!VL) { err = "the video is hidden"; return false; }
    double cw = p.settings.width, ch = p.settings.height;
    // corners at `at`: canvas -> source uv of the video
    double q[8], src[8];
    pc->pin.at(at - pc->start, q);
    LayerState s = Timeline::eval(*VL, at);
    for (int i = 0; i < 4; i++) canvasToSource(*VL, s, q[i * 2] * cw, q[i * 2 + 1] * ch, src[i * 2], src[i * 2 + 1]);
    double sA = vc->sourceAt(T0 - vc->start), sB = vc->sourceAt(T1 - vc->start);
    std::vector<std::array<double, 9>> tr;
    std::string media = p.mediaPath(*vc);
    std::string vid = vc->id;
    if (!trackPlane(media, s.srcTime, src, std::min(sA, sB), std::max(sA, sB), tr, progress, err)) return false;
    // back to canvas, as keys in the pinned clip's local time
    pc = p.findClip(pinId); vc = p.findClip(vid);
    tl = Timeline::build(p);
    VL = layerOf(tl, vid);
    if (!pc || !vc || !VL) { err = "the clip was deleted during analysis"; return false; }
    std::vector<std::array<double, 9>> keys;
    for (auto& r : tr) {
        double T = vc->start + vc->localOf(r[0]);
        if (T < T0 - 1e-6 || T > T1 + 1e-6) continue;
        LayerState st = Timeline::eval(*VL, std::clamp(T, VL->start, VL->end - 1e-6));
        std::array<double, 9> k;
        k[0] = T - pc->start;
        for (int i = 0; i < 4; i++) {
            double X, Y;
            sourceToCanvas(*VL, st, r[1 + i * 2], r[2 + i * 2], X, Y);
            k[1 + i * 2] = X / cw; k[2 + i * 2] = Y / ch;
        }
        keys.push_back(k);
    }
    std::sort(keys.begin(), keys.end(), [](auto& a, auto& b) { return a[0] < b[0]; });
    if (keys.empty()) { err = "could not track"; return false; }
    pc->pin.keys = keys;
    return true;
}

bool makeOccluder(Project& p, const std::string& overId, const std::string& videoId, std::string& newId, std::string& err) {
    int ti = -1;
    Clip* oc = p.findClip(overId, &ti);
    if (!oc) { err = "no clip " + overId; return false; }
    const Clip* vc = videoId.empty() ? nullptr : p.findClip(videoId);
    if (!vc) {
        // the video under the middle of the overlay (or any overlapping one)
        vc = videoUnder(p, *oc, oc->start + oc->duration / 2);
        if (!vc) for (double f : {0.05, 0.95}) if (!vc) vc = videoUnder(p, *oc, oc->start + oc->duration * f);
    }
    if (!vc || vc->type != ClipType::Video) { err = "there is no video with a character under the clip"; return false; }
    double T0 = std::max(oc->start, vc->start), T1 = std::min(oc->end(), vc->end());
    if (T1 - T0 < 0.05) { err = "the clip and the video do not overlap in time"; return false; }
    Clip cp = *vc;
    cp.id = p.newClipId();
    cp.start = T0;
    cp.in = vc->sourceAt(T0 - vc->start);
    if (vc->reverse) cp.in = vc->sourceAt(T1 - vc->start);  // reverse clips count `in` from the other end
    cp.duration = T1 - T0;
    cp.mute = true; cp.cutout = true;
    cp.transition = {}; cp.animIn = {}; cp.animOut = {};
    cp.fadeIn = cp.fadeOut = 0;
    cp.bgFill.clear(); cp.maskType.clear(); cp.pin = {};
    cp.group.clear();
    cp.note = "character in front of " + overId;
    cp.cutoutOf = vc->id;  // stays in sync with the original (position, crop, colour, timing)
    if (vc->speedCurve.animated()) {
        // speed ramps are mapped from the clip head: copy the whole clip unchanged
        cp.start = vc->start; cp.in = vc->in; cp.duration = vc->duration;
    } else {
        // keyframes are clip-local: shift them by the trimmed head
        double sh = T0 - vc->start;
        for (Anim* a : {&cp.x, &cp.y, &cp.scale, &cp.rotation, &cp.opacity}) for (auto& k : a->keys) k.t -= sh;
    }
    Track nt; nt.id = p.newTrackId(false);
    nt.clips.push_back(cp);
    p.tracks.insert(p.tracks.begin() + ti + 1, nt);
    newId = cp.id;
    return true;
}

}  // namespace ve
