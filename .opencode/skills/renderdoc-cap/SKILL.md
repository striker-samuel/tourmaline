---
name: RenderDoc Capture Settings
description: Create RenderDoc `.cap` capture-settings files (launch executable + working dir + args + environment) that a user loads in the RenderDoc GUI to reproduce a capture
---

# RenderDoc `.cap` capture-settings files

RenderDoc (the graphics debugger) persists its "Launch Application" dialog as a
`.cap` file — a JSON document describing the executable, working directory,
command line, environment modifications, and capture options. A user loads it
via **File → Capture Settings → Load Settings** (or the "Load Settings" button
on the capture dialog), or by double-clicking the `.cap` if RenderDoc file
associations are set up. With `"autoStart": true` the capture launches
immediately on load.

## File format

The `.cap` is JSON with this shape (version marker `rdocCaptureSettings: 1`):

```json
{
  "rdocCaptureSettings": 1,
  "settings": {
    "autoStart": false,
    "executable": "F:/path/to/App.exe",
    "workingDir": "F:/path/to/workdir",
    "commandLine": "--pak content/paks/game.pak --disable_control --present immediate",
    "inject": false,
    "environment": [
      { "type": "Set", "separator": "Platform style", "variable": "MY_ENV_VAR", "value": "1" }
    ],
    "options": {
      "allowFullscreen": true,
      "allowVSync": true,
      "apiValidation": false,
      "captureAllCmdLists": false,
      "captureCallstacks": false,
      "captureCallstacksOnlyDraws": false,
      "debugOutputMute": true,
      "delayForDebugger": 0,
      "hookIntoChildren": false,
      "refAllResources": false,
      "softMemoryLimit": 0,
      "verifyBufferAccess": false
    }
  }
}
```

## Field reference

| Field | Type | Meaning |
| --- | --- | --- |
| `rdocCaptureSettings` | int | Always `1` (format version). |
| `settings.autoStart` | bool | Launch the capture immediately when the `.cap` loads. |
| `settings.executable` | string | Absolute path to the program (forward slashes). |
| `settings.workingDir` | string | Working directory; `""` means the executable's directory. |
| `settings.commandLine` | string | Command-line arguments (a single string, not an array). |
| `settings.inject` | bool | `false` = launch the executable; `true` = inject into a running PID. |
| `settings.environment` | list | `EnvironmentModification` entries (see below). |
| `settings.options` | object | `CaptureOptions` (booleans and integers, see the block above). |

### Environment modifications

Each `environment` entry has four keys:

```json
{ "type": "Set", "separator": "Platform style", "variable": "VAR", "value": "1" }
```

- `type` — how to change the variable. String values: `"Set"`, `"Append"`,
  `"Prepend"`.
- `separator` — separator for Append/Prepend (ignored by `Set`). String values
  such as `"Platform style"` (the GUI default) and `"No separator"`.
- `variable` — environment variable name.
- `value` — the value to set/append/prepend.

To set a plain variable, use `"type": "Set"` with the default separator:

```json
{ "type": "Set", "separator": "Platform style", "variable": "VAR", "value": "1" }
```

**Do not guess the enum serialisation.** The key names are `type` / `separator` /
`variable` (NOT `mod` / `sep` / `name`), and `separator` is a human-readable
string such as `"Platform style"` (NOT the enum name `"NoSep"`). The exact
strings are RenderDoc's `ToStr` output — the reliable way is to save a `.cap`
from the GUI once and copy its `environment` array verbatim. A guessed format
corrupts the environment block and makes RenderDoc report "failed to launch
process".

The current `CaptureSettings` also carries `numQueuedFrames` / `queuedFrameCap`
(`0` when unused) and `options.softMemoryLimit` (`0` default); include them to
match a freshly saved file.

## RenderDoc GUI flow

1. **File → Launch Application** (or **File → Capture Settings**).
2. On the capture dialog, **Load Settings** and pick the `.cap`.
3. Verify executable / working dir / args / environment, then **Capture**.
4. Inspect the frame: find the draw call of interest in the Event Browser,
   select a pixel, and use the **Mesh Viewer** / **Pipeline State** / **Texture
   Viewer** to read the shader inputs and bound resources.

The dialog's "Load Last Settings - Executable" button re-applies the last
launch without a `.cap` file.

## Headless capture (renderdoccmd)

RenderDoc ships `renderdoccmd.exe` (typically
`C:\Program Files\RenderDoc\renderdoccmd.exe`) for command-line capture:

```sh
renderdoccmd.exe capture \
  -d <working-dir> \
  -c <capture-file-template> \
  -w \
  <executable.exe> --arg1 --arg2
```

Options: `-d/--working-dir`, `-c/--capture-file` (frame number is appended),
`-w/--wait-for-exit`, plus `--opt-*` capture options. Note: the executable and
its args come **after the options, with no `--` separator**.

Caveat: `renderdoccmd capture` captures the first presented frame only, and in
headless/offscreen situations it may run the app but produce no `.rdc` (no
present, or the injection doesn't hook the app's Vulkan). When a headless
capture produces no file, fall back to the GUI `.cap` flow above — that is the
reliable path.

## Conventions / gotchas

- Paths use **forward slashes** (`F:/repo/App.exe`).
- `commandLine` is one string; on Windows RenderDoc re-parses it into argv.
- Environment variables are *modifications* to the inherited environment, so a
  `Set` overwrites an existing value or creates the variable.
- To keep the app deterministic for a capture, pin camera, disable auto
  exposure, and turn off DLSS if the app supports a `--no-dlss`-style flag
  (DLSS's own injection can interfere with RenderDoc).
- Save the `.cap` next to the project (or any writable path) and tell the user
  its exact location.

## Reference template

A ready-to-edit template lives in
`references/capture-settings-template.cap`. Copy it, fill in `executable`,
`workingDir`, `commandLine`, and the `environment` entries, then hand it to the
user to load in the RenderDoc GUI.
