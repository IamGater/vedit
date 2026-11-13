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
           "crossfade" | "fade_black" | "slide_left|right|up|down" (push) | "wipe_left|right|up|down" | "zoom"
           string, or {"type":"crossfade","duration":0.8}; default duration 0.5.
           Timing stays intact: the previous clip is extended under this one automatically.
 anim_in / anim_out   fade | zoom_in | zoom_out | pop | slide_up | slide_down | slide_left | slide_right
           | wipe | typewriter(text)   string or {"type":"pop","duration":0.4}
 keyframes {"scale":[[0,1],[5,1.25,"ease"]], "x":[[0,0.45],[5,0.55]], "volume":[[0,1],[2,0.2]]}
           props: x y scale rotation opacity volume. [time_from_clip_start, value, ease?]
           ease (applies from that key to the next): linear | ease | in | out | hold
### text clips  ("type":"text", put them on their own visual track above video)
 text "Hello\nWorld"   font "Segoe UI"   size 80 (px on the project canvas)   color "#ffffff"
 bold true  italic false  align center|left|right  max_width 0.9 (wrap, fraction of width)
 bg "#00000099" (rounded box)  stroke "#000000"  stroke_width 0  shadow false
 default y for new text = 0.85 (lower third). Colours: #rgb #rrggbb #rrggbbaa or names.
### color clips ("type":"color")   fill "#202020"  — solid background/cards
)"
R"(
## Batch operations:  vedit apply project.json ops.json   (or pipe JSON to `vedit apply p.json -`)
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
