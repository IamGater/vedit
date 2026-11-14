// Reference text printed by `vedit schema` — written for AI agents driving the editor.
extern const char* SCHEMA_TEXT;
const char* SCHEMA_TEXT =
R"(# vedit project format (JSON, UTF-8; // line comments allowed)

Times are SECONDS (floats). Positions are canvas-normalised: x,y = centre of the clip, (0,0)=top-left,
(1,1)=bottom-right, 0.5/0.5 = centre. Media paths may be relative to the project file.

{
  "settings": {"width":1920, "height":1080, "fps":30, "background":"#000000", "sample_rate":48000},
  "tracks": [                         // visual tracks: LATER track = drawn ON TOP
    {"id":"V1", "kind":"video", "clips":[ ... ]},
    {"id":"T1", "kind":"video", "clips":[ {"type":"text", ...} ]},
    {"id":"A1", "kind":"audio", "muted":false, "clips":[ ... ]}
  ]
}
Tracks: "kind" video|audio, optional "muted", "hidden". Clips on one track must not overlap
(except what a transition creates automatically). Audio of video clips plays automatically.

## Clip fields (all optional except type-specific ones; defaults shown)
 id        "c1"            unique id (auto)          type   video|image|audio|text|color (auto from src)
 src       "media/a.mp4"   video/image/audio file    note   free text for yourself
 start     0               timeline position         duration  timeline length (required)
 in        0               source in-point (video/audio)
 speed     1               0.25 = slow-mo, 2 = fast (audio pitch changes)
 volume    1               0..4 ; "mute": true
 fade_in   0 / fade_out 0  seconds; fades opacity AND audio
 x 0.5  y 0.5  scale 1  rotation 0 (degrees, clockwise)  opacity 1
 fit       "contain"       contain | cover (fill frame, crop) | stretch
 crop      {"left":0,"top":0,"right":0,"bottom":0}   fractions of the source
 brightness 0 (-1..1)  contrast 1 (0..3)  saturation 1 (0..3)
 filter    bw | sepia | vintage | warm | cool | vivid | fade | dramatic
 transition  joins this clip with the PREVIOUS clip on the same track (they must touch):
           smooth:  crossfade | fade_black | fade_white | flash | blur
           motion:  zoom | zoom_out | zoom_blur | spin | slide_left|right|up|down (push) | whip_left|right (push + smear)
           shapes:  wipe_left|right|up|down | circle | diamond | heart | clock | barn | blinds | stripes | squares
           fx:      glitch | pixelate | rgb | swirl | light (light leak)
           string, or {"type":"crossfade","duration":0.8}; default duration 0.5. The fx ones (and flash, blur,
           fade_white, zoom_blur, whip, spin) put an effect over the cut that also hits tracks below.
           Timing stays intact: the previous clip is extended under this one automatically.
 anim_in / anim_out   fade | zoom_in | zoom_out | pop | slide_up | slide_down | slide_left | slide_right
           | wipe | spin | drop | circle | diamond | clock | barn | heart | blinds | stripes | squares
           | typewriter(text)   string or {"type":"pop","duration":0.4}
 keyframes {"scale":[[0,1],[5,1.25,"ease"]], "x":[[0,0.45],[5,0.55]], "volume":[[0,1],[2,0.2]]}
           props: x y scale rotation opacity volume. [time_from_clip_start, value, ease?]
           ease (applies from that key to the next): linear | ease | in | out | hold
### text clips  ("type":"text", put them on their own visual track above video)
 text "Hello\nWorld"   font "Segoe UI"   size 80 (px on the project canvas)   color "#ffffff"
 bold true  italic false  align center|left|right  max_width 0.9 (wrap, fraction of width)
 bg "#00000099" (rounded box)  stroke "#000000"  stroke_width 0  shadow false
 default y for new text = 0.85 (lower third). Colours: #rgb #rrggbb #rrggbbaa or names.
### color clips ("type":"color")   fill "#202020"  — solid background/cards

## Editing & picture fields (video/image clips unless noted)
 flip_h / flip_v  false     mirror;  rotate 90° = "rotation":90
 freeze    false            hold the frame at `in` for the whole clip (op "freeze" inserts one)
 reverse   false            play backwards (audio too)
 keyframes.speed [[0,1],[1,0.3,"ease"],[2,1]]   speed ramp (speed_preset op makes good ones)
 keep_pitch true            time-stretch keeps the voice pitch when speed != 1
## Audio fields (video/audio clips)
 denoise   0..1             spectral noise reduction (0 = off, 0.6 typical)
 gain_db   -30..30          extra gain; op "normalize" / `vedit normalize` sets it to reach -14 LUFS
 duck      false            this clip (music) gets quieter while other audio (voice) plays; duck_db -12
 voice_fx  ""|chipmunk|deep|robot|echo|radio|telephone|megaphone|hall
 group     "g1"             clips with the same group move together in the GUI
 background_fill ""|blur|color   fill the frame behind the clip: "blur" = blurred copy (vertical video
           from horizontal); background_blur 0..1 (0.6); background_color "#000"
 blend     normal | multiply | screen | overlay | add | lighten | darken | soft_light | difference
 chroma    true | {"color":"#00d000","similarity":0.25,"smoothness":0.08,"spill":0.6}   green/blue screen
 mask      "circle" | {"type":"rect|circle|line|band","x":0.5,"y":0.5,"w":0.6,"h":0.6,"rotation":0,
           "feather":0.03,"round":0,"invert":false}   x,y,w,h = fractions of the clip; line = half-plane
 temperature -1..1  tint -1..1  hue -180..180  highlights -1..1  shadows -1..1  vignette -1..1  sharpen 0..2
 curve     [[0.25,0.18],[0.75,0.82]]   tone curve points (in,out) 0..1 (that one = S-contrast)
 lut       "looks/teal.cube"  lut_mix 1     3D LUT (.cube)
 stabilize {"strength":0.6}   data is filled by `vedit stabilize p.json <clip>` (analysis, needs the clip)
 corner_pin  perspective: the picture/text/video is drawn into 4 corners (TL TR BR BL, canvas fractions),
           e.g. lying on the floor: [[0.38,0.6],[0.62,0.6],[0.85,0.9],[0.15,0.9]]  or
           {"corners":[...], "depth_blur":0.3 (softer far edge), "keys":[[t, x0,y0,x1,y1,x2,y2,x3,y3],...]}
           keys (clip-local t) are written by `vedit floor` (planar tracking: sticks to the moving floor).
           x/y/scale/rotation are ignored while the pin is on.  null = off
 cutout    true: show only the person/character of a video (AI matte, `vedit cutout` / `vedit occlude`)
 cutout_of clip id: this cut-out copy draws that clip (same frame, position, crop, colour) — made by `occlude`
### effect clips ("type":"effect") — adjustment layer: processes everything on tracks BELOW it
 mask      same object as above, but x,y,w,h are fractions of the CANVAS: the effect (or filter strip)
           applies only inside that area, e.g. blur a licence plate, invert a circle; invert = outside
 effect    shake | zoom_pulse | blur | rgb_split | glitch | vhs | flash | pixelate | letterbox | invert
           | grain | vignette | mirror | zoom_blur | motion_blur | strobe | wave | fisheye | swirl | kaleido
           | grid (2x2, 3x3 when intensity > 0.9) | old_film | crt | sketch | halftone | snow | rain | light_leak
           | whiteout        intensity 0.5 (0..1.5)   fx_speed 1
           beat_sync true = hit on the music's beats (audio-track clips; else video sound), beat_every 1|2|4|0.5
           (every beat / every 2nd / once a bar / twice per beat). `vedit beats music.mp3` lists tempo + beat times.
           | filter = colour strip: "filter":"vivid" + any colour fields (brightness, temperature, curve, lut...)
             graded onto everything below; intensity 1 = full. {"op":"effect","effect":"filter","filter":"warm","start":2,"duration":4,"intensity":1}
### shape clips ("type":"shape") — stickers/callouts
 shape     arrow | circle | ring | rect | star | heart | triangle | check | cross | line | bubble
 width 300  height 300 (canvas px)  fill "#ffd60a"  stroke "#000"  stroke_width 0   (+ x y scale rotation)
### project "markers": [{"t":12.5,"label":"drop","color":"#ffd60a"}]   (op "marker")

## Media formats, proxies, export
 Any format ffmpeg reads works: files Windows can't decode (MKV/WebM/VP9/AV1/ProRes/FFV1...) are converted
 once to a cached H.264 copy (%LOCALAPPDATA%\VEdit\cache) by `vedit add` / `render` / `frame` / `prepare`;
 the project keeps the original path. `vedit prepare p.json` also makes 720p preview proxies for >1080p video
 (GUI playback only; export always reads the originals).
 Export: `vedit render p.json out.mp4` uses the GPU (NVENC / Quick Sync / AMF) when available, else CPU.
 --codec h264|hevc|av1|prores|vp9   --hw auto|gpu|cpu   --transparent (.mov ProRes 4444 / .webm VP9 alpha;
 empty canvas areas become transparent)   `vedit encoders` lists working GPU encoders.
)"
R"(
## Batch operations:  vedit apply project.json ops.json   (or pipe JSON to `vedit apply p.json -`)
Editing extras: {"op":"freeze","id":"c1","at":3.2,"duration":2}  {"op":"detach_audio","id":"c1"}
 {"op":"speed_preset","id":"c1","preset":"montage|hero|bullet|jump|flash_in|flash_out"}
 {"op":"marker","at":12.5,"label":"drop"} ("remove":true deletes)
 {"op":"effect","effect":"glitch","start":4,"duration":1,"intensity":0.8}
 {"op":"shape","shape":"arrow","start":2,"duration":3,"width":400,"height":220,"fill":"#ffd60a","x":0.3,"y":0.4}
All ops run on a copy; if any fails nothing is saved. Array or {"ops":[...]}.
 {"op":"add",  "src":"a.mp4", "track":"V1", "start":0, "in":2, "duration":4, "id":"intro", ...any clip fields}
     start omitted = append at end of track; "ripple":true shifts later clips on that track.
 {"op":"text", "text":"Title", "start":0, "duration":3, "track":"T1", "size":96, "anim_in":"pop"}
 {"op":"color","fill":"#111", "start":0, "duration":2, "track":"V1"}
 {"op":"set",  "id":"c3", "scale":1.2, "transition":"crossfade", "keyframes":{"scale":[[0,1],[4,1.2]]}}
     a field set to null resets it to default; keyframes merge per property ([] removes one).
 {"op":"split","id":"c3", "at":12.5}              -> new clip gets next free id (see output)
 {"op":"delete","id":"c3", "ripple":true}
 {"op":"move", "id":"c3", "start":8, "track":"V2"}
 {"op":"cut",  "from":10.2, "to":11.0}            ripple-delete range on ALL tracks (remove pauses)
 {"op":"close_gaps", "track":"V1"}                pack clips from t=0
 {"op":"normalize", "id":"all", "target":-14}     loudness: set gain_db per clip (id or "all")
 {"op":"track", "id":"V2", "kind":"video"}        {"op":"track_set","id":"A1","muted":true}
 {"op":"settings", "width":1080, "height":1920, "fps":30}   (vertical 9:16 video)

## Recommended agent workflow
 1. vedit probe media/*           know durations / sizes
 2. vedit scenes clip.mp4 / vedit silence voice.wav    find cut points
 3. vedit new p.json ; write ops.json ; vedit apply p.json ops.json
 4. vedit info p.json ; vedit validate p.json
 5. vedit sheet p.json sheet.png --count 12   (look at it) ; vedit frame p.json 3.5 f.png
 6. vedit render p.json out.mp4
Tracking: `vedit track p.json <videoClip> --at <s> --box x,y,w,h` (canvas px) creates tracker objN;
`vedit camera p.json <videoClip> objN --zoom 2` = camera follows; `vedit attach p.json <clip> objN --offset 0,-0.8`
= clip follows the object (offset in object sizes). Clip JSON: "camera":{"tracker","zoom","smooth","inside"},
"follow":{"tracker","dx","dy","scale"}.
Speech: `vedit transcribe clip.mp4 --json` gives every word with start/end (cut on words, remove filler words);
`vedit subtitles p.json --words 1 --style classic` adds word-by-word captions (clips with note "auto-subtitle"
on track SUB; re-running replaces them). Captions are normal text clips: restyle them with set/apply.
The GUI (VEditStudio.exe p.json) live-reloads the file whenever it changes on disk, so a human
can watch and tweak while the agent edits.
)";
