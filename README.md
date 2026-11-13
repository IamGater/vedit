# VEdit — a lightweight video editor in C++

A native Windows video editor (Win32 + GDI, no browser engine, no GPU stack), built around two ideas:

1. **Speed and low memory use.** Video is decoded through Media Foundation straight at preview resolution; idle GUI ≈ 15–25 MB private memory, `VEditStudio.exe` ≈ 200 KB, no DLLs.
2. **Any terminal-based AI can edit with it.** Projects are readable JSON and the `vedit.exe` CLI does everything: batch operations, keyframes, transitions, scene and silence detection, and rendering a frame or contact sheet so the AI can "look" at the result. The GUI reloads file changes by itself.

## Build

Needs the Visual Studio Build Tools (MSVC) and the Windows SDK. Export needs `ffmpeg.exe` in PATH or next to the exe.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
# result: bin\VEditStudio.exe (GUI) and bin\vedit.exe (CLI)
```

## Features

- GUI: library (media, audio, text, transitions, filters, animation, effects, shapes), player, clip properties and a multi-track timeline with keyframes. Run `bin\VEditStudio.exe [project.json]`; without an argument it opens the start screen. The project is saved automatically.
- 32 transitions, 28 effects, filters with areas and masks, chroma key, curves and LUTs, speed ramps, stabilization.
- Audio: noise reduction, loudness normalization, auto-ducking, voice changer, voice recording.
- Word-by-word auto captions (whisper.cpp, offline), object tracking, "stick to the floor" perspective and character cut-out. Models are downloaded on first use.
- Export on the GPU (NVENC / Quick Sync / AMF) with a CPU fallback: MP4, MOV, MKV, WebM, GIF, MP3. Transparent background via ProRes 4444 or VP9 alpha.
- Interface in English and Russian (language button in the top bar); see [Localisation](#localisation).

## CLI for AIs

```bash
vedit new p.json --width 1080 --height 1920          # vertical video
vedit probe clip.mp4                                 # duration, size
vedit apply p.json ops.json                          # batch of operations (atomic)
vedit sheet p.json sheet.png --count 12              # "look at" the edit
vedit render p.json out.mp4
```

The full reference is built in: `vedit schema`. Instructions for agents are in [AGENTS.md](AGENTS.md).

## Code map

```
src/project.*     project model, JSON format, transitions and animations → envelopes (Timeline)
src/media.*       Media Foundation video/audio decoding, WIC for pictures
src/compositor.*  CPU compositor (multithreaded): transforms, crop, color, text, transitions
src/audio.*       mixer, waveOut player          src/audiofx.*   noise reduction, voice effects, LUFS, recording
src/export.*      compositor → raw frames → ffmpeg; editing operations (ops)
src/gui.cpp       immediate-mode UI into one back buffer, rendering in a separate thread
src/i18n.*        localisation                   src/transcode.* ffmpeg copies, proxies, encoder detection
src/subtitles.*   word-by-word captions          src/tracker.*   VitTrack object tracking (ONNX)
src/stabilize.*   stabilization                  src/matting.*   character cut-out (ONNX)
src/planar.*      floor tracking                 src/cli.cpp     vedit.exe
```

Preview and export share one compositor, so the editor frame matches the final video. Files Windows cannot decode (MKV/WebM/VP9/AV1/ProRes…) are re-encoded once through ffmpeg into a cached H.264 copy; 4K video gets a 720p preview proxy.

## Localisation

UI strings are English literals wrapped in `TR(L"…")`; the English text is the lookup key and a language is a table of `{English, translation}` pairs (Russian: `src/i18n_ru.inc`). To add a language, add an entry to `languages()` and a table in `src/i18n.cpp`. Untranslated strings stay in English.
