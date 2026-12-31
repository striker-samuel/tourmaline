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

## Export

The export tool takes a reel JSON file. The host can map each cue to
`{start, end, text, speaker}` and choose its own display controls. Here
is a complete input for the exporter.

```json
{
  "fps": 48,
  "shots": [{"frames": 432}],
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
warm-up and settling frames, pairing samples, cropping and grading.
Keep the camera frames free of UI when exporting to avoid double captions.
