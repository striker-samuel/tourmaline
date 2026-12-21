// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Camera/physical_camera.h>

namespace tour::ui {
// The scene inspector records undoable commands. The viewer edits its
// local snapshot. Both present the same units, ranges and drag increments.
struct LensControl {
    LensProperty property;
    const char* label;
    float speed;
    const char* format;
    const char* hint;
};
inline constexpr LensControl kLensControls[] = {
    {*FindLensProperty("focalLengthMm"),
     "Focal length",
     .25f,
     "%.1f mm",
     "Longer lenses narrow the field of view"},
    {*FindLensProperty("sensorHeightMm"),
     "Sensor height",
     .1f,
     "%.2f mm",
     "Vertical film fit, 24 mm for full frame"},
    {*FindLensProperty("aperture"),
     "Aperture",
     .05f,
     "f/%.2f",
     "Lower f-numbers admit more light and reduce depth of field"},
    {*FindLensProperty("focusDistance"),
     "Focus distance",
     .05f,
     "%.3f m",
     "Distance along the optical axis to the sharp plane"},
    {*FindLensProperty("shutterSpeed"),
     "Shutter speed",
     1.f,
     "1/%.0f s",
     "Exposure time and motion blur when the motion pass is enabled"},
    {*FindLensProperty("iso"),
     "ISO",
     5.f,
     "%.0f",
     "Doubling sensitivity brightens the shot by one stop"},
    {*FindLensProperty("exposureCompensation"),
     "Compensation",
     .05f,
     "%+.2f EV",
     "Positive values brighten the shot"},
};
} // namespace tour::ui
