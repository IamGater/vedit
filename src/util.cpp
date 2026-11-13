#include "util.hpp"
#include <windows.h>
#include <shlwapi.h>
#include <cstdio>
#include <cmath>
#include <algorithm>

namespace ve {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

bool readFile(const std::string& path, std::string& out) {
    HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0; bool ok = true;
    if (sz.QuadPart) ok = ReadFile(h, out.data(), (DWORD)sz.QuadPart, &rd, nullptr) && rd == sz.QuadPart;
    CloseHandle(h);
    // strip UTF-8 BOM
    if (out.size() >= 3 && (uint8_t)out[0] == 0xEF && (uint8_t)out[1] == 0xBB && (uint8_t)out[2] == 0xBF) out.erase(0, 3);
    return ok;
}

bool writeFileAtomic(const std::string& path, const std::string& data) {
    std::wstring wp = widen(path), tmp = wp + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr) && wr == data.size();
    CloseHandle(h);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    return MoveFileExW(tmp.c_str(), wp.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

bool fileExists(const std::string& path) {
    DWORD a = GetFileAttributesW(widen(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
int64_t fileMTime(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(widen(path).c_str(), GetFileExInfoStandard, &d)) return 0;
    return ((int64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
}
std::string absPath(const std::string& p) {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(widen(p).c_str(), MAX_PATH * 4, buf, nullptr);
    if (!n) return p;
    return narrow(std::wstring(buf, n));
}
std::string dirOf(const std::string& p) {
    size_t k = p.find_last_of("/\\");
    return k == std::string::npos ? std::string(".") : p.substr(0, k);
}
std::string fileName(const std::string& p) {
    size_t k = p.find_last_of("/\\");
    return k == std::string::npos ? p : p.substr(k + 1);
}
std::string extLower(const std::string& p) {
    size_t k = p.find_last_of('.');
    if (k == std::string::npos) return {};
    std::string e = p.substr(k + 1);
    for (auto& c : e) c = (char)tolower((unsigned char)c);
    return e;
}
std::string resolvePath(const std::string& projectDir, const std::string& p) {
    if (p.empty()) return p;
    bool absolute = (p.size() > 1 && p[1] == ':') || p[0] == '\\' || p[0] == '/';
    if (absolute) return p;
    return absPath(projectDir + "\\" + p);
}
std::string exeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return dirOf(narrow(buf));
}
std::string tempDir() {
    wchar_t buf[MAX_PATH];
    GetTempPathW(MAX_PATH, buf);
    std::string t = narrow(buf);
    while (!t.empty() && (t.back() == '\\' || t.back() == '/')) t.pop_back();
    return t;
}

std::string findTool(const char* name) {
    std::string local = exeDir() + "\\" + name + ".exe";
    if (fileExists(local)) return local;
    wchar_t buf[MAX_PATH];
    if (SearchPathW(nullptr, widen(name).c_str(), L".exe", MAX_PATH, buf, nullptr)) return narrow(buf);
    return {};
}

int runCapture(const std::string& cmdline, std::string& output) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr; si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::wstring cmd = widen(cmdline);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    char buf[4096]; DWORD n;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) output.append(buf, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
}

bool PipeProcess::start(const std::string& cmdline, const std::string& stderrFile) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return false;
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = nul;
    HANDLE errF = stderrFile.empty() ? nullptr
        : CreateFileW(widen(stderrFile).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
    if (errF == INVALID_HANDLE_VALUE) errF = nullptr;
    si.hStdError = errF ? errF : nul;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = widen(cmdline);
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(rd); CloseHandle(nul);
    if (errF) CloseHandle(errF);
    if (!ok) { CloseHandle(wr); return false; }
    CloseHandle(pi.hThread);
    hProcess = pi.hProcess; hStdinWrite = wr;
    return true;
}
bool PipeProcess::write(const void* data, size_t n) {
    const char* p = (const char*)data;
    while (n) {
        DWORD w = 0, chunk = (DWORD)std::min<size_t>(n, 1 << 24);
        if (!WriteFile(hStdinWrite, p, chunk, &w, nullptr)) return false;
        p += w; n -= w;
    }
    return true;
}
int PipeProcess::finish() {
    if (hStdinWrite) { CloseHandle(hStdinWrite); hStdinWrite = nullptr; }
    if (!hProcess) return -1;
    WaitForSingleObject(hProcess, INFINITE);
    DWORD code = 0; GetExitCodeProcess(hProcess, &code);
    CloseHandle(hProcess); hProcess = nullptr;
    return (int)code;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
bool parseColor(const std::string& s0, RGBA& o) {
    std::string s = s0;
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    struct N { const char* n; uint32_t v; };
    static const N names[] = {{"white", 0xffffff}, {"black", 0x000000}, {"red", 0xff3b30}, {"green", 0x34c759},
                              {"blue", 0x0a84ff}, {"yellow", 0xffd60a}, {"orange", 0xff9f0a}, {"purple", 0xbf5af2},
                              {"pink", 0xff375f}, {"gray", 0x8e8e93}, {"grey", 0x8e8e93}, {"cyan", 0x64d2ff}};
    for (auto& n : names) if (s == n.n) { o = {uint8_t(n.v >> 16), uint8_t(n.v >> 8), uint8_t(n.v), 255}; return true; }
    if (s == "transparent" || s == "none") { o = {0, 0, 0, 0}; return true; }
    if (s.empty() || s[0] != '#') return false;
    std::string h = s.substr(1);
    for (char c : h) if (hexv(c) < 0) return false;
    if (h.size() == 3 || h.size() == 4) {
        o.r = uint8_t(hexv(h[0]) * 17); o.g = uint8_t(hexv(h[1]) * 17); o.b = uint8_t(hexv(h[2]) * 17);
        o.a = h.size() == 4 ? uint8_t(hexv(h[3]) * 17) : 255;
        return true;
    }
    if (h.size() == 6 || h.size() == 8) {
        auto b = [&](int i) { return uint8_t(hexv(h[i]) * 16 + hexv(h[i + 1])); };
        o.r = b(0); o.g = b(2); o.b = b(4); o.a = h.size() == 8 ? b(6) : 255;
        return true;
    }
    return false;
}
std::string colorToHex(const RGBA& c) {
    char buf[16];
    if (c.a == 255) snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
    else snprintf(buf, sizeof buf, "#%02x%02x%02x%02x", c.r, c.g, c.b, c.a);
    return buf;
}

std::string fmtTime(double sec, bool ms) {
    if (sec < 0) sec = 0;
    int total = (int)sec;
    char buf[32];
    if (ms) snprintf(buf, sizeof buf, "%02d:%02d.%02d", total / 60, total % 60, (int)((sec - total) * 100));
    else snprintf(buf, sizeof buf, "%02d:%02d", total / 60, total % 60);
    return buf;
}
std::string fmtNum(double v) {
    char buf[64];
    if (!std::isfinite(v)) return "0";
    if (std::fabs(v) >= 1e15) { snprintf(buf, sizeof buf, "%.17g", v); return buf; }  // %.4f would not fit
    snprintf(buf, sizeof buf, "%.4f", v);
    std::string s = buf;
    while (s.size() > 1 && s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    if (s == "-0") s = "0";
    return s;
}
double nowSec() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

}  // namespace ve

namespace ve {
int runStreaming(const std::string& cmdline, const std::function<bool(const std::string&)>& onLine) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr; si.hStdError = wr;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = widen(cmdline);
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    std::string line; char buf[4096]; DWORD n;
    bool killed = false;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) {
        for (DWORD i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {
                if (!line.empty() && !killed && !onLine(line)) { TerminateProcess(pi.hProcess, 1); killed = true; }
                line.clear();
            } else line += c;
        }
    }
    if (!line.empty() && !killed) onLine(line);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return killed ? -2 : (int)code;
}
uint64_t hash64(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}
std::string appDataDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::string d = n ? narrow(buf) : tempDir();
    d += "\\VEdit";
    CreateDirectoryW(widen(d).c_str(), nullptr);
    return d;
}
}  // namespace ve
