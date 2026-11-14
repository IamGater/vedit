# Editing video with VEdit (guide for AI agents)

VEdit projects are plain JSON. You edit them with `bin/vedit.exe` (or by writing the JSON yourself),
check the result visually with `vedit sheet` / `vedit frame`, and render with `vedit render`.
A human may have the GUI (`VEditStudio.exe project.json`) open — it live-reloads every change you make.

Run `vedit schema` for the complete format + operation reference (always up to date with the binary).

## Workflow

1. **Inspect media** — `vedit probe media/*.mp4` → duration, size, fps, audio.
   Find cut points: `vedit scenes clip.mp4 --threshold 0.3` (scene changes),
   `vedit silence voice.wav --noise -35 --min 0.4` (silent ranges `[[start,end],...]`).
2. **Create** — `vedit new p.json` (16:9 1080p) or `--width 1080 --height 1920` for Shorts/Reels/TikTok.
3. **Edit in batches** — write an ops file and run `vedit apply p.json ops.json` (atomic: all or nothing),
   or pipe it: `echo '[...]' | vedit apply p.json -`. Single-step commands also exist (`add`, `text`, `set`,
   `split`, `rm`, `move`, `cut`).
4. **Verify** — `vedit info p.json` (ids and times), `vedit validate p.json`,
   `vedit sheet p.json sheet.png --every 1 --cols 5` then look at the PNG; `vedit frame p.json 12.5 f.png`.
5. **Render** — `vedit render p.json out.mp4 [--crf 18]` (also .mov .mkv .webm .gif .mp3). The GPU encoder
   (NVENC / Quick Sync / AMF) is used automatically when it works, else the CPU. `--codec hevc|av1|prores`,
   `--hw cpu`, `--transparent` (.mov = ProRes 4444, .webm = VP9 alpha) for overlays with alpha.

Any input format ffmpeg reads is fine: MKV/WebM/AV1/ProRes etc. that Windows can't decode are converted once
to a cached H.264 copy automatically (`vedit add`, `render`, `frame`, or explicitly `vedit prepare p.json`).
Music sync: `vedit beats song.mp3 --json` gives the tempo and every beat (time, strength 0..1) — cut clips
on beats; effect clips with `"beat_sync": true` (zoom_pulse, flash, shake, glitch, ...) hit on the beats.

Audio: clip fields `denoise` (0..1), `gain_db`, `duck` (music ducks under voice), `voice_fx`; `vedit loudness f.wav`,
`vedit normalize p.json [clip|all]` (-14 LUFS); `vedit render p.json voice.mp3 --clip c3` exports one clip's sound.

Picture/editing fields (masks, chroma key, blend, colour, LUT, flips, freeze, reverse, speed ramps, effect
and shape clips, markers) are listed in `vedit schema` under "Editing & picture fields".

## Speech: transcripts and word-by-word captions

- `vedit transcribe clip.mp4 --lang ru --json` returns `{"words":[{"word","start","end"}...]}` in SOURCE time.
  Starts are acoustically aligned (~40 ms typical error), so you can cut exactly between words. To remove a
  filler word at timeline position, `cut` from its start to the next word's start (map source → timeline with
  `timeline = clip.start + (t - clip.in) / clip.speed`).
- `vedit subtitles p.json [--lang ru] [--words 1] [--style classic|yellow|box|neon|minimal] [--upper]
  [--position bottom|center|top] [--anim pop|fade|none] [--clips c1]` adds one caption clip per word on
  track `SUB` (note `"auto-subtitle"`); re-running replaces them, transcripts are cached so restyling is instant.
- First use needs the recogniser: `vedit setup-whisper --model turbo` (or `small` for speed).

## Object tracking (camera follow / stick text to an object)

1. Find the object: `vedit frame p.json 2.0 f.png --width 1280` (use the project's canvas width so pixel
   coordinates match), look at the PNG, pick a box `x,y,w,h` (top-left + size, canvas pixels).
2. `vedit track p.json <videoClip> --at 2.0 --box 610,300,140,160` → prints `tracker obj1` + confidence.
   Check it: attach a marker text and look at a contact sheet. If it drifts at time T, add a correction anchor:
   `vedit track p.json <videoClip> --tracker obj1 --at T --box ...` (re-tracks with both anchors).
3. Use it:
   - `vedit camera p.json <videoClip> obj1 --zoom 2 --smooth 0.3` keeps the object centred
     (`none` turns it off; `--allow-borders` lets black edges appear).
   - `vedit attach p.json <clip> obj1 --offset 0,-0.8 [--scale]` makes any visual clip follow the object;
     the offset is in object sizes (0,-0.8 = just above it).
JSON: project `"trackers":[{"id","clip","anchors","points"}]`; clip `"camera":{"tracker","zoom","smooth","inside"}`
and `"follow":{"tracker","dx","dy","scale","ref"}`. Positions are computed live, so moving or trimming clips keeps them in sync.

## On the floor (perspective + character in front)

A sticker / subscribe card / text lying on the floor of gameplay footage, with the character walking over it:

```
vedit pin     p.json card 0.38,0.60 0.62,0.60 0.85,0.90 0.15,0.90 --blur 0.3   # corners TL TR BR BL (canvas fractions)
vedit frame   p.json 2 look.png                     # check the corners against the floor lines, adjust
vedit floor   p.json card                           # moving camera: planar tracking, writes corner_pin keys
vedit occlude p.json card                           # cut-out copy of the video above the card (AI, ~0.1 s/frame)
```

`occlude` downloads the matting model once (~100 MB, or `vedit setup-cutout`). The copy (`"cutout": true`,
`"cutout_of": "<video>"`) follows the original clip's position/crop/colour automatically; if the video is moved
in time, run `vedit cutout p.json <copy>` again to analyse the new range. `blend: multiply` keeps the floor
texture visible through a dark card.

## Key rules

- Times are seconds. `start` = timeline position, `in` = source in-point, `duration` = timeline length,
  source consumed = `duration * speed`.
- Visual tracks: later tracks in the `tracks` array draw on top. Put text on its own track (the `text` op
  does this automatically). Clips on one track must not overlap.
- `x`, `y` are the clip centre in canvas fractions (0.5, 0.5 = centre). `scale` 1 = fit (`fit: contain`);
  `fit: "cover"` fills the frame (use for vertical video from horizontal sources).
- `transition` on clip B blends from the previous clip on the same track; the clips must touch
  (B.start == A.end). Timing is preserved — A is extended under B automatically.
- Keyframes: `"keyframes": {"scale": [[0,1],[4,1.15,"ease"]]}` — times relative to the clip start.
  Ken Burns zoom = scale keyframes (+ x/y drift). Volume ducking = `volume` keyframes.
- Removing pauses: `{"op":"cut","from":a,"to":b}` ripple-deletes a range on all tracks. Apply cuts from the
  END of the timeline backwards so earlier times stay valid.
- Every op response prints the new clip id (`added c7`); you can also choose ids: `"id":"intro"`.

## Example: 3-clip montage with music and titles

```json
[
  {"op":"add","src":"media/a.mp4","id":"shot1","in":2,"duration":4,"fit":"cover",
   "keyframes":{"scale":[[0,1],[4,1.12,"ease"]]}},
  {"op":"add","src":"media/b.mp4","id":"shot2","in":0,"duration":3.5,"transition":"crossfade","filter":"warm"},
  {"op":"add","src":"media/c.jpg","id":"shot3","duration":3,"transition":{"type":"slide_left","duration":0.6},
   "keyframes":{"scale":[[0,1.15],[3,1]]}},
  {"op":"text","text":"SUMMER 2026","start":0.3,"duration":3,"size":140,"y":0.45,"anim_in":"pop","anim_out":"fade","shadow":true},
  {"op":"text","text":"made with VEdit","start":7.6,"duration":2.9,"size":60,"y":0.88,"bg":"#000000a0","anim_in":"slide_up"},
  {"op":"add","src":"media/music.mp3","track":"A1","start":0,"duration":10.5,"volume":0.6,"fade_out":1.5}
]
```

Text clip fields: `text font size color bold italic align max_width bg stroke stroke_width shadow`.
Animations (`anim_in`/`anim_out`): fade zoom_in zoom_out pop slide_up slide_down slide_left slide_right wipe typewriter.
Transitions: crossfade fade_black fade_white flash blur zoom zoom_out zoom_blur spin slide_left/right/up/down
whip_left/right wipe_left/right/up/down circle diamond heart clock barn blinds stripes squares glitch pixelate rgb
swirl light. Effects: see `vedit schema` (28 kinds: shake, glitch, zoom_blur, old_film, snow, light_leak, ...).
Filters: bw sepia vintage warm cool vivid fade dramatic; plus brightness/contrast/saturation.
