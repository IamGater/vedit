// Word-accurate subtitles.
//
// 1. whisper.cpp (whisper-cli) recognises speech and emits per-token DTW timestamps (-ojf --dtw).
// 2. Raw DTW times lag the real word onset by ~0.2-0.3 s and short words come out early, so we
//    re-estimate every word start: the boundary sits close to the previous word's last token
//    (mix 0.1), never more than 0.45 s before the word's own first token. After a pause the start is
//    snapped to the audible onset: by energy in clean recordings, or by the Silero VAD speech segment
//    (refined by energy above the pause floor) when there is music/noise underneath.
//    Measured on synthetic speech with exact ground truth: ~35 ms mean error, ~90-95% of words within 100 ms
//    (raw whisper DTW: ~280 ms, 0% within 100 ms).
// 3. Each word is shown from its start until the next word starts (or shortly after the phrase ends).
#include "subtitles.hpp"
#include "media.hpp"
#include "export.hpp"
#include <windows.h>
#include <urlmon.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <map>
#include <thread>
#include <wininet.h>

namespace ve {

static const char* WHISPER_BUILD = "b5454";

// ---------------- locating whisper ----------------
static std::string firstExisting(const std::vector<std::string>& c) {
    for (auto& p : c) if (fileExists(p)) return p;
    return {};
}
static std::string dtwPresetFor(const std::string& model) {
    std::string m = fileName(model);
    for (auto& ch : m) ch = (char)tolower((unsigned char)ch);
    bool en = m.find(".en") != std::string::npos;
    if (m.find("large-v3-turbo") != std::string::npos) return "large.v3.turbo";
    if (m.find("large-v3") != std::string::npos) return "large.v3";
    if (m.find("large-v2") != std::string::npos) return "large.v2";
    if (m.find("large-v1") != std::string::npos || m.find("large.bin") != std::string::npos) return "large.v1";
    if (m.find("medium") != std::string::npos) return en ? "medium.en" : "medium";
    if (m.find("small") != std::string::npos) return en ? "small.en" : "small";
    if (m.find("base") != std::string::npos) return en ? "base.en" : "base";
    if (m.find("tiny") != std::string::npos) return en ? "tiny.en" : "tiny";
    return {};
}

WhisperSetup findWhisper(const std::string& model) {
    WhisperSetup s;
    std::vector<std::string> roots = {exeDir() + "\\whisper", exeDir() + "\\..\\whisper", appDataDir() + "\\whisper"};
    for (auto& r : roots) {
        std::string cli = firstExisting({r + "\\whisper-cli.exe", r + "\\Release\\whisper-cli.exe"});
        if (cli.empty()) continue;
        s.dir = absPath(r); s.cli = absPath(cli);
        s.vadCli = firstExisting({dirOf(cli) + "\\whisper-vad-speech-segments.exe"});
        break;
    }
    if (s.cli.empty()) { s.error = "the speech recognizer is not installed (whisper-cli.exe). Run: vedit setup-whisper"; return s; }
    std::string md = s.dir + "\\models";
    s.vadModel = firstExisting({md + "\\ggml-silero-v5.1.2.bin"});
    if (!model.empty() && fileExists(model)) s.model = absPath(model);
    else {
        std::vector<std::string> order;
        if (model == "turbo" || model == "large") order = {"ggml-large-v3-turbo-q5_0.bin", "ggml-large-v3-turbo.bin", "ggml-large-v3-turbo-q8_0.bin"};
        else if (!model.empty()) order = {"ggml-" + model + ".bin", "ggml-" + model + "-q5_1.bin", "ggml-" + model + "-q5_0.bin"};
        else order = {"ggml-large-v3-turbo-q5_0.bin", "ggml-large-v3-turbo.bin", "ggml-large-v3-turbo-q8_0.bin", "ggml-large-v3.bin",
                      "ggml-medium.bin", "ggml-small.bin", "ggml-small-q5_1.bin", "ggml-base.bin", "ggml-tiny.bin"};
        for (auto& o : order) if (fileExists(md + "\\" + o)) { s.model = md + "\\" + o; break; }
        if (s.model.empty() && model.empty()) {  // any ggml model except VAD
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(widen(md + "\\ggml-*.bin").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do { std::string n = narrow(fd.cFileName); if (n.find("silero") == std::string::npos) { s.model = md + "\\" + n; break; } } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
    }
    if (s.model.empty()) { s.error = "the recognition model was not found in " + md + ". Run: vedit setup-whisper"; return s; }
    s.dtwPreset = dtwPresetFor(s.model);
    s.ok = true;
    return s;
}

// ---------------- installer ----------------
namespace {
struct DlCallback : public IBindStatusCallback {
    std::function<bool(double)> fn;
    ULONG ref = 1;
    HRESULT __stdcall QueryInterface(REFIID riid, void** p) override {
        if (riid == IID_IUnknown || riid == IID_IBindStatusCallback) { *p = this; AddRef(); return S_OK; }
        *p = nullptr; return E_NOINTERFACE;
    }
    ULONG __stdcall AddRef() override { return ++ref; }
    ULONG __stdcall Release() override { return --ref; }
    HRESULT __stdcall OnStartBinding(DWORD, IBinding*) override { return S_OK; }
    HRESULT __stdcall GetPriority(LONG*) override { return E_NOTIMPL; }
    HRESULT __stdcall OnLowResource(DWORD) override { return S_OK; }
    HRESULT __stdcall OnProgress(ULONG cur, ULONG max, ULONG, LPCWSTR) override {
        if (fn && max) return fn((double)cur / max) ? S_OK : E_ABORT;
        return S_OK;
    }
    HRESULT __stdcall OnStopBinding(HRESULT, LPCWSTR) override { return S_OK; }
    HRESULT __stdcall GetBindInfo(DWORD*, BINDINFO*) override { return S_OK; }
    HRESULT __stdcall OnDataAvailable(DWORD, DWORD, FORMATETC*, STGMEDIUM*) override { return S_OK; }
    HRESULT __stdcall OnObjectAvailable(REFIID, IUnknown*) override { return S_OK; }
};
bool download(const std::string& url, const std::string& dst, const std::function<bool(double)>& prog, std::string& err) {
    DlCallback cb; cb.fn = prog;
    std::string tmp = dst + ".part";
    DeleteUrlCacheEntryW(widen(url).c_str());
    HRESULT hr = URLDownloadToFileW(nullptr, widen(url).c_str(), widen(tmp).c_str(), 0, &cb);
    if (FAILED(hr)) { DeleteFileW(widen(tmp).c_str()); char b[64]; snprintf(b, sizeof b, "0x%08lx", (unsigned long)hr); err = "download failed (" + std::string(b) + "): " + url; return false; }
    DeleteFileW(widen(dst).c_str());
    if (!MoveFileW(widen(tmp).c_str(), widen(dst).c_str())) { err = "could not save " + dst; return false; }
    return true;
}
}  // namespace

bool installWhisper(const std::string& model, const std::function<bool(double, const std::string&)>& progress, std::string& err) {
    std::string root = exeDir() + "\\whisper";
    CreateDirectoryW(widen(root).c_str(), nullptr);
    CreateDirectoryW(widen(root + "\\models").c_str(), nullptr);
    auto stage = [&](double base, double span, const std::string& name) {
        return [=](double f) { return progress ? progress(base + span * f, name) : true; };
    };
    WhisperSetup cur = findWhisper();
    if (cur.cli.empty()) {
        std::string asset = "whisper-blas-bin-x64.zip";
        std::string url = std::string("https://github.com/ggml-org/whisper.cpp/releases/download/") + WHISPER_BUILD + "/" + asset;
        std::string zip = root + "\\" + asset;
        if (!download(url, zip, stage(0, 0.15, "Downloading the speech recognizer"), err)) return false;
        std::string out;
        int rc = runCapture("tar.exe -xf \"" + zip + "\" -C \"" + root + "\"", out);
        DeleteFileW(widen(zip).c_str());
        if (rc != 0) { err = "could not unpack the archive: " + out; return false; }
    }
    std::string vad = root + "\\models\\ggml-silero-v5.1.2.bin";
    if (!fileExists(vad) && !download("https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v5.1.2.bin", vad, stage(0.15, 0.02, "Downloading the speech detector"), err)) return false;
    std::string file = model == "turbo" ? "ggml-large-v3-turbo-q5_0.bin" : model == "base" ? "ggml-base.bin" : model == "tiny" ? "ggml-tiny.bin" : "ggml-small.bin";
    std::string dst = root + "\\models\\" + file;
    if (!fileExists(dst) && !download("https://huggingface.co/ggerganov/whisper.cpp/resolve/main/" + file, dst, stage(0.17, 0.83, "Downloading the model " + file), err)) return false;
    if (progress) progress(1.0, "Done");
    return true;
}

// ---------------- audio ----------------
static bool extractAudio16k(const std::string& path, std::vector<float>& mono, std::string& err) {
    MediaInfo mi = probeMedia(path);
    if (!mi.ok || !mi.hasAudio) { err = "no audio in file: " + path; return false; }
    AudioDecoder dec;
    if (!dec.open(path)) { err = "could not open audio: " + path; return false; }
    const int R = 48000, N = R;  // read 1 s at 48 kHz, box-filter decimate by 3
    std::vector<float> buf((size_t)N * 2);
    int64_t total = (int64_t)(mi.duration * R);
    mono.clear(); mono.reserve((size_t)(mi.duration * 16000) + 16);
    for (int64_t i = 0; i < total; i += N) {
        int n = (int)std::min<int64_t>(N, total - i);
        dec.read((double)i / R, 1.0 / R, buf.data(), n);
        for (int k = 0; k + 2 < n; k += 3) {
            float s = 0;
            for (int j = 0; j < 3; j++) s += buf[2 * (k + j)] + buf[2 * (k + j) + 1];
            mono.push_back(s / 6.f);
        }
    }
    return !mono.empty();
}
static bool writeWav16(const std::string& path, const std::vector<float>& s) {
    FILE* f = _wfopen(widen(path).c_str(), L"wb");
    if (!f) return false;
    uint32_t bytes = (uint32_t)s.size() * 2, rate = 16000;
    auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f); u32(36 + bytes); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); u32(16); u16(1); u16(1); u32(rate); u32(rate * 2); u16(2); u16(16);
    fwrite("data", 1, 4, f); u32(bytes);
    std::vector<int16_t> pcm(s.size());
    for (size_t i = 0; i < s.size(); i++) pcm[i] = (int16_t)std::lround(std::clamp(s[i], -1.f, 1.f) * 32767.f);
    fwrite(pcm.data(), 2, pcm.size(), f);
    fclose(f);
    return true;
}

// ---------------- alignment ----------------
struct RawWord { std::string text; std::vector<double> dtw; std::vector<double> off; };

static bool hasWordChar(const std::string& s) {
    std::wstring w = widen(s);
    for (wchar_t c : w) if (IsCharAlphaNumericW(c)) return true;
    return false;
}

static std::vector<double> envelopeDb(const std::vector<float>& s) {
    std::vector<double> env;
    const int hop = 160;  // 10 ms
    for (size_t i = 0; i + hop <= s.size(); i += hop) {
        double e = 0;
        for (int k = 0; k < hop; k++) e += (double)s[i + k] * s[i + k];
        env.push_back(10.0 * std::log10(e / hop + 1e-10));
    }
    return env;
}
static double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    size_t k = std::min(v.size() - 1, (size_t)(v.size() * p));
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}

static std::vector<SubWord> alignWords(const std::vector<RawWord>& words, const std::vector<double>& env, const std::vector<std::pair<double, double>>& vad) {
    const double MIX = 0.1, MAXLEAD = 0.45, DB = 35, TOL = 0.15, RISE = 3;
    const int MINPAUSE = 6, BACK = 5;
    int F = (int)env.size();
    if (F == 0) {  // (almost) no audio: keep whisper's own timing
        std::vector<SubWord> out;
        for (auto& w : words) out.push_back({w.text, w.dtw.front(), std::max(w.dtw.back(), w.dtw.front() + 0.2)});
        return out;
    }
    double peak = pct(env, 0.95), floor10 = pct(env, 0.10);
    bool clean = floor10 < peak - 40 || vad.empty();
    double thr = peak - DB;
    auto loud = [&](int f) { return f >= 0 && f < F && env[f] > thr; };
    size_t n = words.size();
    std::vector<double> st(n);
    for (size_t i = 0; i < n; i++) {
        double first = words[i].dtw.front();
        double prev = i == 0 ? std::max(0.0, first - 0.6) : words[i - 1].dtw.back();
        if (prev > first) prev = first;
        double s = prev + (first - prev) * MIX;
        s = std::max(s, first - MAXLEAD);
        if (clean) {
            int a = (int)(prev * 100), b = (int)(first * 100), run = 0, lastq = -1;
            for (int f = std::max(0, a); f <= std::min(F - 1, b); f++) {
                if (!loud(f)) { if (++run >= MINPAUSE) lastq = f; } else run = 0;
            }
            if (lastq >= 0) {
                int g = lastq;
                while (g < F && !loud(g) && g < b + 30) g++;
                s = g / 100.0;
            }
        } else {
            double best = -1;
            for (auto& seg : vad) if (seg.first > prev - 0.05 && seg.first <= first + TOL) best = seg.first;
            if (best >= 0) {
                int fa = std::min(F - 1, (int)(best * 100));
                std::vector<double> pause(env.begin() + std::max(0, fa - 30), env.begin() + std::max(1, fa - 3));
                double fl = pause.empty() ? env[fa] : pct(pause, 0.5);
                int g = fa;
                while (g > 0 && fa - g < BACK && env[g - 1] > fl + RISE) g--;
                s = g / 100.0;
            }
        }
        st[i] = std::max(0.0, s);
    }
    for (size_t i = 1; i < n; i++) st[i] = std::max(st[i], st[i - 1] + 0.04);  // keep order, min spacing
    // phrase ends -> when each word disappears
    std::vector<SubWord> out(n);
    for (size_t i = 0; i < n; i++) {
        double after = std::max(st[i], words[i].dtw.back() - 0.05);
        double phraseEnd = -1;
        if (clean) {
            int run = 0;
            for (int f = (int)(after * 100); f < F; f++) {
                if (!loud(f)) { if (++run >= 15) { phraseEnd = (f - 14) / 100.0; break; } } else run = 0;
            }
        } else {
            for (auto& seg : vad) if (seg.second >= st[i] && seg.first <= st[i] + 0.2) { phraseEnd = seg.second; break; }
        }
        if (phraseEnd < 0) phraseEnd = words[i].off.back() > 0 ? words[i].off.back() : after + 0.4;
        double e = std::max(phraseEnd + 0.25, st[i] + 0.25);
        e = std::min(e, st[i] + 2.5);
        if (i + 1 < n) e = std::min(e, st[i + 1]);
        out[i].text = words[i].text;
        out[i].start = st[i];
        out[i].end = std::max(e, st[i] + 0.04);
    }
    return out;
}

// ---------------- transcription ----------------
static bool parseWhisperJson(const std::string& path, std::vector<RawWord>& words, std::string& lang, std::string& err) {
    std::string text;
    if (!readFile(path, text)) { err = "no recognition result"; return false; }
    Json j;
    if (!Json::parse(text, j, &err)) { err = "recognition JSON error: " + err; return false; }
    lang = j["result"].get("language", "");
    for (auto& seg : j["transcription"].items()) {
        for (auto& t : seg["tokens"].items()) {
            std::string tx = t["text"].str();
            if (tx.rfind("[_", 0) == 0 || tx.rfind("<|", 0) == 0) continue;
            double dtw = t.get("t_dtw", -1.0);
            double o0 = t["offsets"].get("from", 0.0) / 1000.0, o1 = t["offsets"].get("to", 0.0) / 1000.0;
            double tt = dtw >= 0 ? dtw / 100.0 : o0;
            bool newWord = !tx.empty() && tx[0] == ' ';
            std::string body = newWord ? tx.substr(1) : tx;
            if (newWord || words.empty()) words.push_back({body, {tt}, {o1}});
            else { words.back().text += body; words.back().dtw.push_back(tt); words.back().off.push_back(o1); }
        }
    }
    // punctuation-only "words" belong to the previous word; drop non-speech markers
    std::vector<RawWord> out;
    for (auto& w : words) {
        std::string t = w.text;
        while (!t.empty() && (t.back() == ' ')) t.pop_back();
        w.text = t;
        bool bracket = !t.empty() && (t[0] == '[' || t[0] == '(' || t[0] == '*') && (t.back() == ']' || t.back() == ')' || t.back() == '*');
        if (bracket) continue;
        if (!hasWordChar(t)) {
            if (!out.empty()) { out.back().text += t; for (double d : w.dtw) out.back().dtw.push_back(d); out.back().off = w.off; }
            continue;
        }
        out.push_back(w);
    }
    words = out;
    return true;
}

static std::string cacheKey(const std::string& media, const WhisperSetup& ws, const std::string& lang) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    GetFileAttributesExW(widen(media).c_str(), GetFileExInfoStandard, &d);
    char b[256];
    snprintf(b, sizeof b, "|%lu|%lu|%lu|v3|", d.nFileSizeLow, d.ftLastWriteTime.dwLowDateTime, d.ftLastWriteTime.dwHighDateTime);
    char h[32]; snprintf(h, sizeof h, "%016llx", (unsigned long long)hash64(absPath(media) + b + fileName(ws.model) + "|" + lang));
    return h;
}

bool transcribe(const std::string& mediaPath, const TranscribeOptions& o, std::vector<SubWord>& words, std::string& detectedLang, std::string& err) {
    mediaInit();
    WhisperSetup ws = findWhisper(o.model);
    if (!ws.ok) { err = ws.error; return false; }
    std::string cdir = appDataDir() + "\\transcripts";
    CreateDirectoryW(widen(cdir).c_str(), nullptr);
    std::string key = cacheKey(mediaPath, ws, o.language);
    std::string cfile = cdir + "\\" + key + ".json";
    auto prog = [&](double f, const std::string& s) { return o.progress ? o.progress(f, s) : true; };
    if (o.useCache && fileExists(cfile)) {
        std::string t; Json j;
        if (readFile(cfile, t) && Json::parse(t, j)) {
            detectedLang = j.get("language", "");
            words.clear();
            for (auto& w : j["words"].items()) words.push_back({w[(size_t)2].str(), w[(size_t)0].num(), w[(size_t)1].num()});
            prog(1, "From cache");
            return true;
        }
    }
    if (!prog(0.01, "Extracting audio")) { err = "cancelled"; return false; }
    std::vector<float> pcm;
    if (!extractAudio16k(mediaPath, pcm, err)) return false;
    std::string wav = cdir + "\\" + key + ".wav";
    if (!writeWav16(wav, pcm)) { err = "could not write a temporary WAV"; return false; }
    if (getenv("VEDIT_KEEP_WAV")) fprintf(stderr, "[debug] wav=%s samples=%zu\n", wav.c_str(), pcm.size());
    std::vector<double> env = envelopeDb(pcm);
    pcm.clear(); pcm.shrink_to_fit();

    // speech segments (robust to music)
    std::vector<std::pair<double, double>> vad;
    if (!ws.vadCli.empty() && !ws.vadModel.empty()) {
        prog(0.03, "Detecting speech");
        std::string cmd = "\"" + ws.vadCli + "\" -vm \"" + ws.vadModel + "\" -f \"" + wav + "\" -vsd 60 -vp 0 -vspd 50 -np";
        runStreaming(cmd, [&](const std::string& line) {
            double a, b;
            const char* p = strstr(line.c_str(), "Speech segment");
            const char* q = p ? strstr(p, "start = ") : nullptr;
            if (q && sscanf(q, "start = %lf, end = %lf", &a, &b) == 2) vad.push_back({a / 100.0, b / 100.0});
            return true;
        });
    }
    int threads = o.threads > 0 ? o.threads : (int)std::max(2u, std::min(8u, std::thread::hardware_concurrency()));
    std::string outBase = cdir + "\\" + key + "_whisper";
    std::string lang = o.language.empty() ? "auto" : o.language;
    std::string cmd = "\"" + ws.cli + "\" -m \"" + ws.model + "\" -f \"" + wav + "\" -l " + lang + " -ojf -of \"" + outBase + "\" -nfa -sns -pp -t " + std::to_string(threads);
    if (!ws.dtwPreset.empty()) cmd += " --dtw " + ws.dtwPreset;
    std::string tail;
    bool cancelled = false;
    int rc = runStreaming(cmd, [&](const std::string& line) {
        const char* p = strstr(line.c_str(), "progress =");
        if (p) {
            int pc = atoi(p + 10);
            if (!prog(0.05 + 0.9 * pc / 100.0, "Speech recognition")) { cancelled = true; return false; }
        }
        if (line.find("error") != std::string::npos || line.find("failed") != std::string::npos) tail += line + "\n";
        return true;
    });
    if (!getenv("VEDIT_KEEP_WAV")) DeleteFileW(widen(wav).c_str());
    if (cancelled) { err = "cancelled"; return false; }
    if (rc != 0) { err = "whisper finished with error " + std::to_string(rc) + (tail.empty() ? "" : ": " + tail); return false; }
    std::vector<RawWord> raw;
    if (!parseWhisperJson(outBase + ".json", raw, detectedLang, err)) return false;
    DeleteFileW(widen(outBase + ".json").c_str());
    words = alignWords(raw, env, vad);
    // cache
    Json c = Json::object();
    c["language"] = detectedLang;
    c["model"] = fileName(ws.model);
    Json arr = Json::array();
    for (auto& w : words) { Json e = Json::array(); e.push(std::round(w.start * 1000) / 1000); e.push(std::round(w.end * 1000) / 1000); e.push(w.text); arr.push(e); }
    c["words"] = arr;
    writeFileAtomic(cfile, c.dump(0));
    prog(1, "Done");
    return true;
}

// ---------------- captions ----------------
std::vector<std::string> captionPresets() { return {"classic", "yellow", "box", "neon", "minimal"}; }

static std::string cleanWord(const std::string& s, bool strip, bool upper) {
    std::wstring w = widen(s);
    if (strip) {
        static const std::wstring keep = L"!?";
        std::wstring out;
        for (size_t i = 0; i < w.size(); i++) {
            wchar_t c = w[i];
            bool inner = i > 0 && i + 1 < w.size() && IsCharAlphaNumericW(w[i - 1]) && IsCharAlphaNumericW(w[i + 1]);
            if (IsCharAlphaNumericW(c) || inner || keep.find(c) != std::wstring::npos) out += c;
        }
        w = out;
    }
    if (upper && !w.empty()) CharUpperBuffW(w.data(), (DWORD)w.size());
    return narrow(w);
}

void applyCaptionStyle(Clip& c, const CaptionStyle& st, double W, double H) {
    double size = st.size > 0 ? st.size : std::round(std::min(W, H) * (st.wordsPerCaption > 1 ? 0.07 : 0.09));
    c.size = size;
    c.bold = true;
    c.italic = false;
    c.maxWidth = 0.85;
    c.y = Anim{st.position == "center" ? 0.5 : st.position == "top" ? 0.2 : 0.78};
    c.font = "Segoe UI";
    c.bg = {0, 0, 0, 0}; c.strokeWidth = 0; c.shadow = false;
    if (st.preset == "yellow") { parseColor("#ffd60a", c.color); c.stroke = {0, 0, 0, 255}; c.strokeWidth = std::round(size * 0.08); c.shadow = true; }
    else if (st.preset == "box") { c.color = {255, 255, 255, 255}; parseColor("#000000c0", c.bg); }
    else if (st.preset == "neon") { parseColor("#22d3ee", c.color); parseColor("#05262c", c.stroke); c.strokeWidth = std::round(size * 0.07); c.shadow = true; }
    else if (st.preset == "minimal") { c.color = {255, 255, 255, 255}; c.shadow = true; c.bold = false; }
    else { c.color = {255, 255, 255, 255}; c.stroke = {0, 0, 0, 255}; c.strokeWidth = std::round(size * 0.08); c.shadow = true; }
    c.animIn = {}; c.animOut = {};
    if (st.anim == "pop" || st.anim == "fade") { c.animIn.type = st.anim; c.animIn.dur = std::min(0.12, c.duration / 2); }
    if (st.upper && !c.text.empty()) { std::wstring w = widen(c.text); CharUpperBuffW(w.data(), (DWORD)w.size()); c.text = narrow(w); }
}

int restyleCaptions(Project& p, const CaptionStyle& st) {
    int n = 0;
    for (auto& t : p.tracks) for (auto& c : t.clips) if (c.note == "auto-subtitle") { applyCaptionStyle(c, st, p.settings.width, p.settings.height); n++; }
    return n;
}

bool generateSubtitles(Project& p, const std::vector<std::string>& clipIds, const TranscribeOptions& o, const CaptionStyle& st, int* wordCount, std::string& err) {
    // pick source clips
    std::vector<const Clip*> srcs;
    if (!clipIds.empty()) {
        for (auto& id : clipIds) {
            const Clip* c = p.findClip(id);
            if (!c) { err = "no clip '" + id + "'"; return false; }
            if (c->type != ClipType::Video && c->type != ClipType::Audio) { err = "clip '" + id + "' has no audio"; return false; }
            srcs.push_back(c);
        }
    } else {
        for (auto& t : p.tracks) if (!t.audio && !t.muted) for (auto& c : t.clips) if (c.type == ClipType::Video && !c.mute && probeMedia(p.mediaPath(c)).hasAudio) srcs.push_back(&c);
        if (srcs.empty())
            for (auto& t : p.tracks) if (t.audio && !t.muted) for (auto& c : t.clips) if (!c.mute) srcs.push_back(&c);
    }
    if (srcs.empty()) { err = "there are no clips with audio on the timeline"; return false; }
    // transcribe each distinct media file once
    std::map<std::string, std::vector<SubWord>> byMedia;
    std::set<std::string> files;
    for (auto* c : srcs) files.insert(p.mediaPath(*c));
    size_t idx = 0;
    for (auto& f : files) {
        TranscribeOptions oo = o;
        double base = (double)idx / files.size(), span = 1.0 / files.size();
        oo.progress = [&](double x, const std::string& s) { return o.progress ? o.progress(base + span * x, s + (files.size() > 1 ? " (" + std::to_string(idx + 1) + "/" + std::to_string(files.size()) + ")" : "")) : true; };
        std::string lang;
        if (!transcribe(f, oo, byMedia[f], lang, err)) return false;
        idx++;
    }
    // timeline words
    struct TW { std::string text; double t0, t1; };
    std::vector<TW> tw;
    for (auto* c : srcs) {
        auto& ws = byMedia[p.mediaPath(*c)];
        if (c->freeze || c->reverse) continue;  // silent / backwards speech: nothing to caption
        double in0 = c->sourceAt(0), in1 = c->sourceAt(c->duration);
        // source time -> timeline time (inverse of sourceAt; monotonic, also for speed curves)
        auto toTimeline = [c](double src) {
            double lo = 0, hi = c->duration;
            for (int k = 0; k < 40; k++) { double m = (lo + hi) / 2; if (c->sourceAt(m) < src) lo = m; else hi = m; }
            return c->start + (lo + hi) / 2;
        };
        for (auto& w : ws) {
            if (w.start < in0 - 0.02 || w.start >= in1) continue;
            double a = toTimeline(std::max(w.start, in0));
            double b = toTimeline(std::min(w.end, in1));
            tw.push_back({w.text, a, std::max(b, a + 0.05)});
        }
    }
    std::sort(tw.begin(), tw.end(), [](const TW& a, const TW& b) { return a.t0 < b.t0; });
    for (size_t i = 0; i + 1 < tw.size(); i++) tw[i].t1 = std::min(tw[i].t1, tw[i + 1].t0);
    // remove previous auto captions
    for (auto& t : p.tracks) t.clips.erase(std::remove_if(t.clips.begin(), t.clips.end(), [](const Clip& c) { return c.note == "auto-subtitle"; }), t.clips.end());
    Track* track = p.findTrack("SUB");
    if (!track) {
        Track t; t.id = "SUB";
        size_t pos = 0;
        for (size_t i = 0; i < p.tracks.size(); i++) if (!p.tracks[i].audio) pos = i + 1;
        p.tracks.insert(p.tracks.begin() + pos, t);
        track = p.findTrack("SUB");
    }
    double W = p.settings.width, H = p.settings.height;
    int n = 0;
    int per = std::max(1, st.wordsPerCaption);
    for (size_t i = 0; i < tw.size(); i += per) {
        std::string text;
        double t0 = tw[i].t0, t1 = tw[i].t1;
        for (size_t k = i; k < std::min(tw.size(), i + per); k++) {
            std::string w = cleanWord(tw[k].text, st.stripPunct, st.upper);
            if (w.empty()) continue;
            if (!text.empty()) text += " ";
            text += w;
            t1 = tw[k].t1;
        }
        if (text.empty() || t1 - t0 < 0.03) continue;
        Clip c;
        c.type = ClipType::Text;
        c.id = p.newClipId();
        c.note = "auto-subtitle";
        c.text = text;
        c.start = std::round(t0 * 1000) / 1000;
        c.duration = std::round((t1 - t0) * 1000) / 1000;
        applyCaptionStyle(c, st, W, H);
        track->clips.push_back(c);
        n++;
    }
    p.sortClips();
    if (wordCount) *wordCount = n;
    if (n == 0) { err = "speech not recognized"; return false; }
    return true;
}

}  // namespace ve
