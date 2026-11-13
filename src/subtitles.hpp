// Word-level speech recognition (whisper.cpp) + acoustic word alignment + one-word-at-a-time captions.
#pragma once
#include "project.hpp"
#include <functional>

namespace ve {

struct SubWord {
    std::string text;   // as recognised (with punctuation)
    double start = 0;   // seconds in the source media
    double end = 0;     // when the word should disappear (next word / end of phrase)
};

struct WhisperSetup {
    std::string dir, cli, vadCli, model, vadModel, dtwPreset;
    bool ok = false;
    std::string error;
};
// Looks for <exe>/whisper/[Release/]whisper-cli.exe and <exe>/whisper/models/ggml-*.bin.
// model: "" = best available, or "turbo" / "small" / "base" / a path.
WhisperSetup findWhisper(const std::string& model = {});

// Download whisper.cpp binaries and a model into <exe>/whisper (model: "small" ~470MB, "turbo" ~550MB, "base" ~140MB).
bool installWhisper(const std::string& model, const std::function<bool(double, const std::string&)>& progress, std::string& err);

struct TranscribeOptions {
    std::string language = "auto";  // "ru", "en", ... or "auto"
    std::string model;              // see findWhisper
    int threads = 0;
    bool useCache = true;
    std::function<bool(double, const std::string&)> progress;  // 0..1, stage text; return false to cancel
};
// Transcribe a media file's audio into timed words (source time). Cached per file+model+language.
bool transcribe(const std::string& mediaPath, const TranscribeOptions& o, std::vector<SubWord>& words, std::string& detectedLang, std::string& err);

struct CaptionStyle {
    int wordsPerCaption = 1;
    std::string preset = "classic";   // classic | yellow | box | neon | minimal
    bool upper = false;
    bool stripPunct = true;
    std::string position = "bottom";  // bottom | center | top
    std::string anim = "pop";         // pop | fade | none
    double size = 0;                  // px on canvas, 0 = auto
};
std::vector<std::string> captionPresets();
void applyCaptionStyle(Clip& c, const CaptionStyle& st, double canvasW, double canvasH);
int restyleCaptions(Project& p, const CaptionStyle& st);  // restyle all auto-generated captions, keeps their text

// Build caption text clips (track "SUB") for the given clips' speech; empty clipIds = every clip with audio
// on visual tracks (or all audio clips if there are none). Replaces previously generated captions.
bool generateSubtitles(Project& p, const std::vector<std::string>& clipIds, const TranscribeOptions& o,
                       const CaptionStyle& st, int* wordCount, std::string& err);

}  // namespace ve
