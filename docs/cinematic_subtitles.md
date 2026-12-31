# Cinematic subtitles

Add timed dialogue to `tour::CameraSequence::subtitles` before constructing
the player. Authored times are absolute seconds from the first shot. Order
the cues by start time. Each interval includes its start and excludes its
end. The player rejects overlaps, empty dialogue and out-of-range cues.
Speaker names are optional.

```cpp
edit.subtitles = {{1.5, 4.75, "Pier, why did you stop the pump?", "LOOKOUT"},
                  {5.25, 8.25, "Listen on channel four.", "PIER"}};
```

Include `<Engine/ImGui/subtitles.h>` in the presentation layer. Draw once
per UI frame using the displayed picture rectangle in UI coordinates.
Set the color from the speaker's palette. A null cue draws nothing.

```cpp
if (showCaptions) {
    auto style = box ? tour::SubtitleBackdrop::DarkBox : tour::SubtitleBackdrop::Outline;
    tour::DrawSubtitle(*ImGui::GetForegroundDrawList(), origin, extent,
                       player.CurrentSubtitle(), color, style);
}
```

The current cue comes from the same clock as the camera. Pause retains it.
Seek resamples it directly. Stop, skip and completion clear it. Keep each
line short and check the smallest intended viewport. The renderer wraps
long text and respects explicit newlines. DarkBox fits a separate 72% black
rectangle to the speaker and each displayed line, including soft wraps.
The outline is the default.

## Timing from game code

The host owns simulation time. Call `AdvanceTick(height)` once per fixed update
for 60 Hz. Pass a second argument to select another positive integer rate.
`NextTickTime(hz)` returns the next absolute sample time, clamped to the end of
the edit. Use it to update moving subjects before each tick. The player
derives time from an integer tick count. A change of rate, a seek or a
variable-time advance starts a new interval at the current time.

For a host with a fixed update loop, use the following two operations in
the simulation and render callbacks respectively.

```cpp
// Simulation. Supply the game's own fixed rate.
constexpr uint32_t hz = 60;
if (player.Active()) {
    updateSubjects(player.NextTickTime(hz));
    player.AdvanceTick(height, hz);
    for (auto id : player.TakeMarkers())
        onMarker(id);
    if (player.TakeCut())
        resetCameraHistory();
}

// Presentation. The fraction comes from the game's fixed-step accumulator.
const auto camera = view->Interpolated(alpha);
drawCamera(camera);
```

`alpha` is in [0, 1]. Zero is the previous tick, one is the latest tick.
Interpolation trades up to one tick of latency for smooth motion. The camera
eye, target, FOV, focus distance, focus range, blur radius, exposure and
motion blur interpolate together. Use the same fraction for the render
poses of controlled actors when `view->CanInterpolate()` is true. Otherwise
draw the current poses. Simulation bindings and subtitle cues stay on
the latest tick. Repeated draws leave markers, cuts and completion alone.

A cut, seek, lens availability change or view release clears interpolation
history. Use the current frame while paused or stepping through a shot.
A game that already provides an absolute time for each shutter sample
can keep using `Advance(deltaSeconds, height)` or `Seek` for direct evaluation.
Never tick twice for the same simulation interval.

## Export

The export tool takes a reel JSON file. The host can map each cue to
`{start, end, text, speaker}` and choose its own display controls. Here
is a complete input for the exporter.

```json
{
  "fps": 60,
  "shots": [{"frames": 540}],
  "speakerColors": {"LOOKOUT": "#FFD181", "PIER": "#FF9B86"},
  "subtitleBox": true,
  "subtitles": [
    {"start": 1.5, "end": 4.75, "speaker": "LOOKOUT", "text": "Pier, why did you stop the pump?"},
    {"start": 5.25, "end": 8.25, "speaker": "PIER", "text": "Listen on channel four."}
  ]
}
```

```console
python tools/cinematic_subtitles.py reel.json dialogue.vtt
python tools/cinematic_subtitles.py reel.json dialogue.ass --box --aspect 2.39
```

WebVTT supplies switchable text. ASS carries the speaker colors and box
for FFmpeg with libass. Use `--no-box` to force outlines. Set aspect to
final picture width divided by height. Apply the ASS filter after trimming
warm-up and settling frames, cropping and grading. At 60 fps, render one
camera sample per output frame.
Keep the camera frames free of UI when exporting to avoid double captions.
