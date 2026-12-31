#!/usr/bin/env python3
"""Export an authored sequence's timed dialogue as WebVTT or styled ASS."""

import argparse
import html
import json
import math
from pathlib import Path
import re


def validate(spec):
    duration = sum(s["frames"] for s in spec["shots"]) / spec["fps"]
    if not isinstance(spec.get("subtitleBox", False), bool):
        raise ValueError("Expected a boolean subtitleBox")
    colors = spec.get("speakerColors", {})
    if not isinstance(colors, dict) or any(
        not isinstance(c, str) or not re.fullmatch(r"#[a-fA-F0-9]{6}", c) for c in colors.values()
    ):
        raise ValueError("Expected #RRGGBB speaker colors")
    previous = 0
    for i, cue in enumerate(spec.get("subtitles", []), 1):
        start, end = cue["start"], cue["end"]
        text, speaker = cue["text"], cue.get("speaker", "")
        if not (
            all(type(t) in (float, int) and math.isfinite(t) for t in (start, end))
            and previous <= start < end <= duration
            and isinstance(text, str) and text.strip() and "\0" not in text
            and isinstance(speaker, str) and not re.search(r"[\n\r\0]", speaker)
        ):
            raise ValueError(f"Invalid or overlapping subtitle {i}")
        previous = end


def _time(t, rate):
    h, rest = divmod(round(t * rate), 3600 * rate)
    m, rest = divmod(rest, 60 * rate)
    s, f = divmod(rest, rate)
    if rate == 100:
        return f"{h}:{m:02}:{s:02}.{f:02}"
    return f"{h:02}:{m:02}:{s:02}.{f:03}"


def _ass_text(value):
    # Treat braces and backslash commands in authored text as literal text.
    return value.replace("\\", "\\\u200b").replace("{", r"\{").replace("}", r"\}")


def export(spec, dest, aspect=2.39):
    validate(spec)
    ass = dest.suffix.lower() == ".ass"
    if not ass and dest.suffix.lower() != ".vtt":
        raise ValueError("Use a .vtt or .ass destination")
    if not math.isfinite(aspect) or aspect <= 0:
        raise ValueError("Expected a positive picture aspect ratio")
    rate = 100 if ass else 1000
    rows = ["WEBVTT", ""]
    if ass:
        # Style 3 follows each line. Keep vertical borders at zero so
        # adjacent backgrounds never stack their alpha at the seam.
        boxed = spec.get("subtitleBox", False)
        colors = "&H47000000,&HFF000000" if boxed else "&H300B0704,&H70080402"
        border = "3,1,0" if boxed else "1,3.2,2"
        padding = r"\xbord14\ybord0" if boxed else ""
        gap = r"\N{\fs5\bord0}\h\N" if boxed else r"\N"
        rows = [
            "[Script Info]", "ScriptType: v4.00+", "ScaledBorderAndShadow: yes",
            f"PlayResX: {round(1080 * aspect)}", "PlayResY: 1080", "WrapStyle: 0", "",
            "[V4+ Styles]",
            "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, "
            "BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, "
            "BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding",
            "Style: Dialogue,Segoe UI Semibold,69,&H00FFFFFF,&H00FFFFFF,"
            f"{colors},0,0,0,0,100,100,0,0,{border},2,100,100,92,1", "",
            "[Events]",
            "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text",
        ]
    for cue in spec.get("subtitles", []):
        a, b = (_time(cue[key], rate) for key in ("start", "end"))
        if a == b:
            raise ValueError(f"Subtitle at {a} too short for {dest.suffix} precision")
        speaker = cue.get("speaker", "")
        lines = [line.strip() for line in cue["text"].splitlines() if line.strip()]
        if ass:
            parts = []
            if speaker:
                rgb = spec.get("speakerColors", {}).get(speaker, "#FFFFFF")
                bgr = rgb[5:7] + rgb[3:5] + rgb[1:3]
                parts.append("{" + padding + r"\fs43\fsp3\c&H" + bgr + "&}" + _ass_text(speaker))
            reset = r"{\rDialogue" + padding + "}"
            parts.extend(reset + _ass_text(line) for line in lines)
            rows.append(f"Dialogue: 0,{a},{b},Dialogue,,0,0,0,,{gap.join(parts)}")
        else:
            rows.append(f"{a} --> {b}")
            if speaker:
                rows.append(html.escape(speaker, quote=False))
            rows.extend(html.escape(line, quote=False) for line in lines)
            rows.append("")
    dest.write_text("\n".join(rows) + "\n", encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reel", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--aspect", type=float, default=2.39, help="Final width divided by height")
    parser.add_argument("--box", action=argparse.BooleanOptionalAction, default=None,
                        help="Override the reel's translucent black subtitle backdrop in ASS")
    args = parser.parse_args()
    reel = json.loads(args.reel.read_text(encoding="utf-8"))
    if args.box is not None:
        reel["subtitleBox"] = args.box
    export(reel, args.output, args.aspect)
