# Tablet pen input

The editor uses one active stylus. SDL3 reports tip contact, pressure, tilt,
eraser, proximity and barrel buttons. The engine exposes the current state
through `Input::pen()` and frame edges through `isPenPressed()` and
`isPenReleased()`. The editor also collects contacts between frames.

Sculpt, scatter and world channel brushes use pressure in the viewport
and the 2D map. Enable strength and radius independently. Each enabled
response runs from 5% at first contact to 100% at full pressure. A disabled
response stays at full effect. The eraser applies the tool's erase action
for that gesture. Tilt is available to input consumers and does not rotate
the brush.

A floating World Map uses pressure and eraser state from the UI even
when the scene has no pen in range. Crossing from the viewport into
another panel window ends the scene stroke at its last viewport contact.
A pen press in that panel stays local to the panel. SDL can also generate
a mouse click from the pen for selection tools. The UI handles the raw
contact once and ignores that extra mouse click.

## Repeatable checks without hardware

Build `Editor` and `EcotopeBrushTests` with Ninja. Run the CPU suite with
`ctest --test-dir out/build/x64-Release -R "^ecotope_brush_tests$" --output-on-failure`.
It compares a queued pen gesture with a mouse path supplied the same
strength and radius at each point. It also checks erasing against Ctrl,
barrel transitions, invalid reports, lift and loss of proximity.

For a live viewport use the [editor replay](editor_tcp.md#repeat-the-mouse-test-over-tcp) on a
**disposable project copy**. Start with a camera facing editable terrain
and a placement graph. Choose a fresh log and capture directory each time.

```text
python tests/editor_tcp_replay.py <Editor> <project-copy> <scene.tour> <new-log> --check-path --check-pixels <new-dir> --profile
```

The hidden replay queues simulated digitizer events through SDL. It checks
hover, four contacts with varying pressure and tilt, lift and exit on all
three tools. It simulates a separate panel window ID, checks that a
gesture there leaves scene input untouched, and releases a channel
stroke over that panel with SDL's compatibility mouse button enabled.
Scatter exercises loss of range without an explicit tip-up event.
The same editor then accepts an authenticated TCP replay of
each path. The client compares counts, sampled values, history and optional
image regions. Add `--paint X0 Z0 X1 Z1` for 2D map checks.

[`editor_pen_simulator.h`](../editor/src/editor_pen_simulator.h) defines an
in-process HID report descriptor and a nine-byte report. The low four bits
of byte 0 encode range, contact, barrel and inverted tip. Three little-endian
16-bit fields hold absolute X and Y (0–10000 across the target canvas)
and contact pressure (0–1000). The final two signed bytes hold tilt in
degrees (−90 to +90). `Canvas::send` emits the SDL transitions between
two reports. Tests can pass several reports before the next UI frame.
The simulator installs no driver and sends no system-wide input.

## Physical tablet checks still required

- Verify driver calibration and hover at different display scales.
- Draw slow and fast curves in both the viewport and map. Check pressure
  ramp, eraser, barrel button and lift outside the canvas.
- Switch to a mouse after leaving proximity and check for a stuck drag.
- Check normal keyboard shortcuts, detached windows and gamepad input.
