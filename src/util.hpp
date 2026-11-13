// Small shared helpers: UTF-8/UTF-16, files, processes, colors, time.
#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <functional>

namespace ve {

std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);

bool readFile(const std::string& path, std::string& out);
bool writeFileAtomic(const std::string& path, const std::string& data);
bool fileExists(const std::string& path);
int64_t fileMTime(const std::string& path);      // 0 if missing
std::string absPath(const std::string& p);
std::string dirOf(const std::string& p);
std::string fileName(const std::string& p);
std::string extLower(const std::string& p);
// Resolve a media path relative to the project file directory.
std::string resolvePath(const std::string& projectDir, const std::string& p);
std::string exeDir();
std::string tempDir();

// Locate ffmpeg/ffprobe (next to exe, then PATH). Empty if not found.
std::string findTool(const char* name);

// Run a command line, capture stdout+stderr (merged). Returns exit code, -1 on spawn failure.
int runCapture(const std::string& cmdline, std::string& output);

// Run a command, calling onLine for every stdout/stderr line as it arrives; onLine returns false to kill the process.
int runStreaming(const std::string& cmdline, const std::function<bool(const std::string&)>& onLine);
uint64_t hash64(const std::string& s);
std::string appDataDir();  // %LOCALAPPDATA%\VEdit (created)

// Child process with stdin pipe we can write to (used to feed ffmpeg raw frames).
struct PipeProcess {
    void* hProcess = nullptr;
    void* hStdinWrite = nullptr;
    bool start(const std::string& cmdline, const std::string& stderrFile = {});
    bool write(const void* data, size_t n);
    int finish();  // closes stdin, waits, returns exit code
};

struct RGBA { uint8_t r = 255, g = 255, b = 255, a = 255; };
bool parseColor(const std::string& s, RGBA& out);  // #rgb #rrggbb #rrggbbaa or names
std::string colorToHex(const RGBA& c);

std::string fmtTime(double sec, bool ms = true);  // mm:ss.mmm
std::string fmtNum(double v);                     // compact numeric repr
double nowSec();

}  // namespace ve
